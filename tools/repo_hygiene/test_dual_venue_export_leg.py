"""EXPORT-VENUE-LEG-1: the dual-venue chain's `export` leg type (CPU per-stage export shares, CDNG lossless and ProRes).

What is pinned here:
  * the schema and the runner's shape refusal (one predicate for the leg and the lease batch's preflight) admit the four committed
    export legs and refuse every malformed export spec, typed;
  * Get-DvLegSetPlan gives an export leg its own cell id per format, so two export legs of one clip never collide;
  * Resolve-DvJobOutcome maps every export job token (EXPORT_CAPTURED with a non-zero exit stays INVALID in the runner);
  * Get-DvExportEvidence, the pure reader of the published profile / stage-timing log / batch log / output manifest, over hand-written
    TEXT (no footage): the metrics, the per-stage shares, frames short -> FAIL, a missing profile -> INVALID, a dual-ISO class that
    disagrees with the leg -> INVALID CLIP_CLASS_MISMATCH;
  * offline end to end: Invoke-VenueLeg.ps1 -OfflineTestMode with a stub generator and a stub um-run returning each export token; a
    timeout / no-frames / profile-absent receipt is never PASS, and the happy receipt verifies (VERIFIED_OFFLINE_TEST);
  * mutation: without the export branch of Test-DvReceiptValid the happy receipt no longer verifies;
  * the export job generator (tools/profiling/bachelor/export-stage-job.ps1): every AttrCuda / GuiSmoke command its template calls is
    embedded, and it reuses the playback generator's resolver and the length gate instead of copying them.
No test launches MLVApp and no test opens a clip (owner rule 2026-10-11).
"""

from __future__ import annotations

import functools
import hashlib
import json
import re
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

from tools.repo_hygiene.test_dual_venue_evidence import (
    DV,
    ROOT,
    RunnerHarness,
    requires_windows_pwsh,
    run_pwsh,
    run_pwsh_json,
)
from tools.repo_hygiene.test_real_root_kill_trials import KILL_TRIAL_ROWS_PS, OLDER_CHILD_PIDS, KillTrial, first_valid_trial, names_the_older_children, survivors_from

CARD = "EXPORT-VENUE-LEG-1"
EXPORT_LEGS = ("m16-1243-export-cdng-lossless", "m16-1243-export-prores", "m16-1456-export-cdng-lossless", "m16-1456-export-prores")
RECEIPTS = {"dualiso": "look-receipts/export-owner-hq-dualiso.marxml", "nodualiso": "look-receipts/export-owner-hq-nodualiso.marxml"}
EXPORT_JOB = ROOT / "tools" / "profiling" / "bachelor" / "export-stage-job.ps1"
BUILD_ID = "e" * 40
# r11 (fable r9 B1(a)): the measured dual-ISO class of each clip an export leg ships on. M16-1243: 480 of 480 frames ran dual-ISO (receipts 638671c5, 0fc26d37, 2fcd3cf4, 64185ab8, dbd2fc28).
# M16-1456: 360 of 360 frames ran dual-ISO on the three Bachelor receipts f23fa981, 1e9153b6, 01905cfe (each INVALID CLIP_CLASS_MISMATCH against the first declaration, false).
KNOWN_CLIP_DUAL_ISO_CLASS = {"M16-1243": True, "M16-1456": True}


def leg(name: str) -> dict:
    return json.loads((DV / "legs" / f"{name}.json").read_text(encoding="utf-8"))


# --- fixture TEXT (hand-written; never real footage, no clip path) -------------------------------------------------------------
CDNG_STAGES = ("raw_read_ms", "raw_decode_ms", "raw_unpack_ms", "llrawproc_ms", "llrawproc_dark_frame_ms", "llrawproc_vertical_stripes_ms",
               "llrawproc_focus_pixels_ms", "llrawproc_bad_pixels_ms", "llrawproc_pattern_noise_ms", "llrawproc_pre_dualiso_fix_ms",
               "llrawproc_dual_iso_ms", "llrawproc_chroma_smooth_ms", "llrawproc_shared_lock_ms", "llrawproc_dualiso_refine_lock_ms",
               "llrawproc_publish_lock_ms", "llrawproc_other_ms", "dng_header_ms", "dng_pack_ms", "dng_compress_encode_ms", "payload_clone_ms",
               "disk_write_ms", "writer_queue_wait_ms", "writer_completion_lag_ms", "producer_frame_ms")


def cdng_profile(frames: int, dual_iso_ms: float = 30.0, success: bool = True, build_id: str = BUILD_ID, failed: int = 0) -> str:
    rows = []
    for i in range(frames):
        stage = {k: 1.0 for k in CDNG_STAGES}
        stage["raw_read_ms"] = 4.0
        stage["llrawproc_dual_iso_ms"] = dual_iso_ms
        stage["llrawproc_ms"] = 40.0   # r8: the llrawproc total contains its llrawproc_* children (the 30 ms dual-ISO one included)
        stage["llrawproc_other_ms"] = 4.0   # EXPORT-CDNG-TOTAL-CONTAINMENT-1: dng.c:579-604 sets other = total - the seven timed children (6 x 1 + 30 = 36), so 36 + 4 = the 40 ms total
        stage["dng_compress_encode_ms"] = 10.0
        stage["producer_frame_ms"] = 62.0 + (i % 3)   # r11: the 19 producer stages below total 60 ms, so producer_frame (which contains them all) is at least that
        row = {"clip": "view-0", "frame_index": i, "raw_input_state": "x", "raw_output_state": "y", "success": success and i >= failed}
        row.update(stage)
        rows.append(row)
    return json.dumps({"schema": "mlvapp.export_stage_profile.v1", "build_id": build_id, "frame_count": frames,
                       "dng_compress_placement": "producer", "async_writer_can_overlap_dng_compress": False, "stages": {}, "frames": rows})


def stage_log(frames: int) -> str:
    out = []
    for i in range(frames):
        for name, ms in (("raw_uint16_disk_read", 3.0), ("raw_uint16_decompress", 5.0), ("raw_uint16", 9.0), ("llrawproc", 20.0),
                         ("debayered_frame", 40.0), ("processing", 15.0), ("processed16_total", 56.0)):
            out.append(f"[mlv-stage-timing] frame={i} stage={name} ms={ms:.3f}")
    return "\n".join(out) + "\n"


# EXPORT-RENDER-PIPE-TIMING-1: the stages a rendered export emits from that card on (src/debug/StageTiming.h MLV_STAGE_LLRAWPROC_DUAL_ISO, MLV_STAGE_EXPORT_*):
# llrawproc_dual_iso (inside llrawproc) and export_pipe_write (plus export_scale when the frame plan is scaled) per frame, export_pipe_drain and export_verify once per
# clip on its last frame. llrawproc is 31 ms here so a 30 ms dual-ISO run fits inside it (raw_uint16 9 + llrawproc 31 = 40 still fits debayered_frame).
PIPE_CRITERIA = ({"metric": "dualIsoClassAgrees", "op": "eq", "value": True}, {"metric": "renderPipeTimed", "op": "eq", "value": True})

# EXPORT-RENDER-PIPE-TIMING-1 r3 (adversary A2 on c2da7e24): a llrawproc_dual_iso time above 0 ms is the ATTEMPT's (llrawproc.c:6019 times it, dualiso.c:7484-7487 can
# refuse the reconstruction inside it), and the rendered path publishes no producer signal that the reconstruction APPLIED. So a timed dual-ISO run reads a typed UNKNOWN,
# and on a dual-ISO leg the shipped criterion dualIsoClassAgrees eq true never passes (KNOWN GAP; successor EXPORT-RENDER-DUALISO-APPLIED-SIGNAL-1).
DUALISO_UNKNOWN = "DUALISO_APPLIED_UNKNOWN"
DUALISO_SUCCESSOR = "EXPORT-RENDER-DUALISO-APPLIED-SIGNAL-1"


def assert_clean_but_dual_iso_unknown(tc: unittest.TestCase, g: dict) -> None:
    """A clean log under the shipped ProRes criteria on a dual-ISO leg: no evidence problem, no class mismatch, and the verdict FAILs on dualIsoClassAgrees ALONE, with the
    typed UNKNOWN as the reason (the r3 fail-closed reading). Every other shipped criterion met."""
    tc.assertEqual(g["problems"], [], g)
    tc.assertFalse(g["classMismatch"], g)
    tc.assertEqual(g["outcome"], "FAIL", g)
    tc.assertTrue(g["detail"].startswith(f"EXPORT_CAPTURED: dualIsoClassAgrees: {DUALISO_UNKNOWN}:"), g)
    tc.assertNotIn("; ", g["detail"], "dualIsoClassAgrees is the only criterion that fails")


def piped_stage_log(frames: int, dual_iso_ms: float = 30.0, llrawproc_ms: float = 31.0, pipe_ms: float = 10.0, drain_ms: float = 100.0, verify_ms: float = 200.0,
                    drain_count: int = 1, verify_count: int = 1, pipe_frames=None, scale_ms: float | None = None, dual_iso: bool = True) -> str:
    out = []
    pipe_frames = range(frames) if pipe_frames is None else pipe_frames
    for i in range(frames):
        for name, ms in (("raw_uint16_disk_read", 3.0), ("raw_uint16_decompress", 5.0), ("raw_uint16", 9.0), ("llrawproc", llrawproc_ms),
                         ("debayered_frame", 40.0), ("processing", 15.0), ("processed16_total", 56.0)):
            out.append(f"[mlv-stage-timing] frame={i} stage={name} ms={ms:.3f}")
            if name == "llrawproc" and dual_iso:
                out.append(f"[mlv-stage-timing] frame={i} stage=llrawproc_dual_iso ms={dual_iso_ms:.3f}")
        if scale_ms is not None:
            out.append(f"[mlv-stage-timing] frame={i} stage=export_scale ms={scale_ms:.3f}")
        if i in pipe_frames:
            out.append(f"[mlv-stage-timing] frame={i} stage=export_pipe_write ms={pipe_ms:.3f}")
    out += [f"[mlv-stage-timing] frame={frames - 1} stage=export_pipe_drain ms={drain_ms:.3f}"] * drain_count
    out += [f"[mlv-stage-timing] frame={frames - 1} stage=export_verify ms={verify_ms:.3f}"] * verify_count
    return "\n".join(out) + "\n"


def with_pipe_stages(log: str, frames: int, dual_iso_ms: float = 5.0) -> str:
    """EXPORT-RENDER-PIPE-TIMING-1 forced companion: a test that judges a hand-written log under the SHIPPED ProRes criteria (which now gate dualIsoClassAgrees and
    renderPipeTimed) appends what a build of that card emits: a small dual-ISO figure on every frame, a 1 ms pipe write per frame, one drain and one verify.
    (r2, adversary A4 on a6f48506: on a frame that carries llrawproc the dual-ISO record is written right after it, as video_mlv.c writes it; a frame without llrawproc gets it appended.)"""
    # (r2 fix 1, pass 4 A2: and the pipe write closes each frame, after its last render record, as the frame loop writes it)
    # (r2 fix 2, adversary A1 on c2da7e24: and processed16_total is the render's LAST note, video_mlv.c:7656-7661, so it is moved to the end of its frame's block)
    out, paired, written = [], set(), set()
    blocks: list = []
    for l in log.splitlines():
        m = re.match(r"\[mlv-stage-timing\] frame=(\d+) ", l)
        f = int(m.group(1)) if m else None
        if blocks and f is not None and blocks[-1][0] == f:
            blocks[-1][1].append(l)
        else:
            blocks.append((f, [l]))
    for f, ls in blocks:
        if f is None or f >= frames or f in written:
            out += ls
            continue
        for line in ls:
            if " stage=processed16_total " in line:
                continue
            out.append(line)
            if " stage=llrawproc " in line:
                out.append(f"[mlv-stage-timing] frame={f} stage=llrawproc_dual_iso ms={dual_iso_ms:.3f}")
                paired.add(f)
        if f not in paired:
            out.append(f"[mlv-stage-timing] frame={f} stage=llrawproc_dual_iso ms={dual_iso_ms:.3f}")
            paired.add(f)
        out += [l for l in ls if " stage=processed16_total " in l]
        out.append(f"[mlv-stage-timing] frame={f} stage=export_pipe_write ms=1.000")
        written.add(f)
    per_frame = "".join(f"[mlv-stage-timing] frame={i} stage=llrawproc_dual_iso ms={dual_iso_ms:.3f}\n" for i in range(frames) if i not in paired)
    per_frame += "".join(f"[mlv-stage-timing] frame={i} stage=export_pipe_write ms=1.000\n" for i in range(frames) if i not in written)
    return "\n".join(out) + "\n" + per_frame + f"[mlv-stage-timing] frame={frames - 1} stage=export_pipe_drain ms=1.000\n[mlv-stage-timing] frame={frames - 1} stage=export_verify ms=1.000\n"


def batch_log(exported: int, skipped: int = 0, elapsed: float = 20.0, verified: int | None = None, scaled: bool | None = False) -> str:
    lines = ["[BATCH] Start"]
    if verified is not None:
        # (EXPORT-RENDER-PIPE-TIMING-1 r1 fix 2: the rendered runner's own RENDER_START line, BatchRunner.cpp, which declares whether the frame plan is scaled; scaled=None omits it)
        # (r2, adversary A5 on a6f48506: in the order BatchRunner.cpp writes them: RENDER_START before the frames, RENDER_VERIFIED after the verify, DONE last)
        if scaled is not None:
            lines.append(f"[BATCH] RENDER_START view-0 codec=prores container=mov source=1x1 output=1x1 scaled={'true' if scaled else 'false'} fps=24 frames={exported} "
                         f"cutIn=1 cutOut={exported} out=view-0.mov")
        lines.append(f"[BATCH] RENDER_VERIFIED view-0 decoded_frames={verified} decoded_duration=10.000 decoded_frame_bytes=1 dimensions=1x1 bytes=9 "
                     "container_probe=ffmpeg.exe probe_source=ffmpeg-i codec=prores container=mov sar=1:1 dar=16:9")
    lines.append(f"[BATCH] DONE view-0 exported={exported} skipped={skipped} elapsed={elapsed:.1f}")
    return "\n".join(lines) + "\n"


def verified_line(frames: int, dims: str, clip: str = "view-0") -> str:
    """EXPORT-RENDER-PIPE-TIMING-1 r6 (sol r5 B3 forced companion): a RENDER_VERIFIED line with the producer's fields through dimensions= in its order (BatchRunner.cpp:803).
    (EXPORT-RENDER-PIPE-TIMING-2 r2 forced companion: and the producer's whole trailer, container_probe= .. dar=, which the one line grammar requires.)"""
    return (f"[BATCH] RENDER_VERIFIED {clip} decoded_frames={frames} decoded_duration=1.000 decoded_frame_bytes=1 dimensions={dims} bytes=9"
            " container_probe=C:/venue/ffmpeg/bin/ffprobe.exe probe_source=ffprobe-json codec=prores container=mov sar=1:1 dar=4:3")


def output_manifest(count: int, kind: str = "dng", clip: str = "view-0") -> str:
    # r19 (sol r18 B3): the endpoint records carry their byte size, as export-stage-job.ps1 writes them, and agree with totalBytes (one file: first and last are that file)
    # (EXPORT-RENDER-PIPE-TIMING-1 r5, sol r4 B3 forced companion: a .mov manifest names the file the fixtures' RENDER_START out=view-0.mov declares, as export-stage-job.ps1
    # lists the leaf of the one .mov it found; the reader now binds the two)
    # (EXPORT-RENDER-PIPE-TIMING-3 r1 forced companion: a .dng manifest names the frames of the clip DONE names, <clip>_<frame6>.dng, as CdngSequenceExport.cpp:269-271
    # writes them, since DONE's clip is now bound to that witness)
    one = f"{clip}.mov" if kind == "mov" else f"{clip}_000000.dng"
    first = {"name": one, "bytes": 1000, "sha256": "1" * 64} if count > 0 else None
    last = ({"name": one, "bytes": 1000, "sha256": "1" * 64} if count == 1 else {"name": f"{clip}_{count - 1:06d}.dng", "bytes": 1000, "sha256": "2" * 64}) if count > 0 else None
    return json.dumps({"schema": "export-stage-output-manifest.v1", "kind": kind, "count": count, "totalBytes": count * 1000,
                       "first": first, "last": last, "deleted": True})


EVIDENCE_CALL = ("Get-DvExportEvidence -Format $c.format -MaxFrames ([int]$c.maxFrames) -DualIsoExpected ([bool]$c.dualIsoExpected) -ExpectedBuildId $c.buildId "
                 "-ProfileText ([string]$c.profile) -StageLogText ([string]$c.stage) -BatchLogText ([string]$c.batch) -OutputManifestText ([string]$c.manifest)")


def evidence_cases(cases: list[dict], prelude: str = "", **env: str):
    # (EXPORT-RENDER-PIPE-TIMING-3 r2: prelude runs after the module import and before the cases, e.g. to widen a module table for a defence-in-depth row; env feeds it)
    with tempfile.TemporaryDirectory() as d:
        path = Path(d) / "cases.json"
        path.write_text(json.dumps(cases), encoding="utf-8")
        return run_pwsh_json(prelude + "$cases = Get-Content -Raw -LiteralPath $env:DVE_CASES -Encoding utf8 | ConvertFrom-Json\n"
                             f"@($cases | ForEach-Object {{ $c = $_; $e = {EVIDENCE_CALL}; "
                             "$o = Get-DvExportOutcome -ResultToken $c.token -ExitCode ([int]$c.exit) -Evidence $e -Criteria @($c.criteria); "
                             "[ordered]@{ metrics = $e.metrics; problems = @($e.problems); classMismatch = $e.classMismatch; stages = $e.stages; outcome = $o.outcome; detail = $o.detail; "
                             "containmentAdvisory = @($e.containmentAdvisory) } }) "
                             "| ConvertTo-Json -Compress -Depth 8 -AsArray", DVE_CASES=str(path), **env)


def cdng_case(**over) -> dict:
    c = {"format": "cdng-lossless", "maxFrames": 30, "dualIsoExpected": True, "buildId": BUILD_ID, "profile": cdng_profile(30), "stage": None,
         "batch": batch_log(30), "manifest": output_manifest(30, clip="view-0"), "token": "EXPORT_CAPTURED", "exit": 0,
         "criteria": [{"metric": "framesExported", "op": "eq", "value": 30}, {"metric": "exportFramesFailed", "op": "eq", "value": 0},
                      {"metric": "profileFramesSucceeded", "op": "eq", "value": 30}, {"metric": "dualIsoClassAgrees", "op": "eq", "value": True}]}
    c.update(over)
    return c


def prores_case(**over) -> dict:
    c = {"format": "prores", "maxFrames": 30, "dualIsoExpected": False, "buildId": BUILD_ID, "profile": None, "stage": stage_log(30),
         "batch": batch_log(30, verified=30), "manifest": output_manifest(1, "mov"), "token": "EXPORT_CAPTURED", "exit": 0,
         "criteria": [{"metric": "framesExported", "op": "eq", "value": 30}, {"metric": "exportFramesFailed", "op": "eq", "value": 0},
                      {"metric": "stageFramesSeen", "op": "eq", "value": 30}]}
    c.update(over)
    return c


class ExportLegSchemaTests(unittest.TestCase):
    def setUp(self) -> None:
        try:
            import jsonschema
        except ImportError:
            self.skipTest("jsonschema is not installed")
        self.jsonschema = jsonschema
        self.schema = json.loads((DV / "leg-spec.schema.json").read_text(encoding="utf-8"))

    def bad(self, spec: dict) -> None:
        with self.assertRaises(self.jsonschema.ValidationError, msg=json.dumps(spec)[:400]):
            self.jsonschema.validate(spec, self.schema)

    def test_the_four_committed_export_legs_validate_and_bind_their_receipt(self) -> None:
        self.assertEqual(self.schema["properties"]["legType"]["enum"], ["speed", "look", "export"])
        for name in EXPORT_LEGS:
            spec = leg(name)
            self.jsonschema.validate(spec, self.schema)
            self.assertEqual((spec["card"], spec["legType"], spec["backends"], spec["scaleFactor"]), (CARD, "export", ["cpu"], 1), name)
            self.assertEqual(spec["timeouts"], {"queueWaitSec": 1800, "extraClaimedWaitSec": 2400}, name)
            self.assertEqual(spec["generatorArgs"], {"cpuQuiescenceThresholdPercent": 20}, name)
            ex = spec["export"]
            # (the committed blob is LF; an autocrlf checkout may hold CRLF: the runner reads the committed bytes)
            self.assertEqual(hashlib.sha256((DV / ex["receipt"]).read_bytes().replace(b"\r\n", b"\n")).hexdigest(), ex["receiptSha256"], name)
            self.assertEqual(spec["criteria"]["acceptance"], spec["criteria"]["supplementary"], name)
        self.assertEqual([(leg(n)["clipId"], leg(n)["playSeconds"], leg(n)["export"]["maxFrames"], leg(n)["export"]["dualIsoExpected"], leg(n)["export"]["format"])
                          for n in EXPORT_LEGS],
                         [("M16-1243", 20, 480, True, "cdng-lossless"), ("M16-1243", 20, 480, True, "prores"),
                          ("M16-1456", 10, 360, True, "cdng-lossless"), ("M16-1456", 10, 360, True, "prores")])
        # r11 (fable r9 B1(a)): each leg's declared class is the clip's MEASURED class, never a per-leg guess: one table, every export leg against it
        for name in EXPORT_LEGS:
            spec = leg(name)
            self.assertIn(spec["clipId"], KNOWN_CLIP_DUAL_ISO_CLASS, f"{name}: no measured dual-ISO class for {spec['clipId']}; measure it before shipping a leg")
            self.assertIs(spec["export"]["dualIsoExpected"], KNOWN_CLIP_DUAL_ISO_CLASS[spec["clipId"]], f"{name}: declared class differs from the clip's measured class")
        self.assertEqual(leg(EXPORT_LEGS[0])["export"]["receipt"], RECEIPTS["dualiso"])
        self.assertEqual(leg(EXPORT_LEGS[2])["export"]["receipt"], RECEIPTS["nodualiso"])

    def test_the_schema_refuses_every_malformed_export_spec(self) -> None:
        base = leg(EXPORT_LEGS[0])
        cases = {
            "no export block": lambda s: s.pop("export"),
            "cuda backend": lambda s: s.__setitem__("backends", ["cuda"]),
            "both backends": lambda s: s.__setitem__("backends", ["cpu", "cuda"]),
            "scale 2": lambda s: s.__setitem__("scaleFactor", 2),
            "displayMode": lambda s: s.__setitem__("displayMode", "windowed"),
            "look": lambda s: s.__setitem__("look", {"contactSheetFrames": 2, "lookFlavor": "classic"}),
            "visualCapture": lambda s: s.__setitem__("visualCapture", True),
            "a playback generator arg": lambda s: s["generatorArgs"].__setitem__("unpaced", True),
            "format h264": lambda s: s["export"].__setitem__("format", "h264"),
            "receipt outside look-receipts": lambda s: s["export"].__setitem__("receipt", "receipts/FastProxy.marxml"),
            "maxFrames 23": lambda s: s["export"].__setitem__("maxFrames", 23),
            "unknown export key": lambda s: s["export"].__setitem__("resize", 2),
        }
        for name, mutate in cases.items():
            with self.subTest(case=name):
                spec = json.loads(json.dumps(base))
                mutate(spec)
                self.bad(spec)
        speed = json.loads(json.dumps(leg("m16-1243-look")))
        speed["export"] = base["export"]
        self.bad(speed)

    def test_the_description_says_play_seconds_is_the_length_floor_and_max_frames_the_window(self) -> None:
        text = self.schema["properties"]["export"]["description"]
        self.assertIn("playSeconds", text)
        self.assertIn("maxFrames", text)
        self.assertIn("length gate", text)


@requires_windows_pwsh
class ExportShapeRefusalTests(unittest.TestCase):
    def test_the_shape_refusal_admits_the_legs_and_refuses_each_bad_shape_typed(self) -> None:
        base = leg(EXPORT_LEGS[1])

        def mut(f):
            s = json.loads(json.dumps(base))
            f(s)
            return s
        speed = json.loads(json.dumps(leg("m16-1243-look")))
        speed["legType"] = "speed"
        speed.pop("look")
        speed["export"] = base["export"]
        cases = [("ok-" + n, leg(n), None) for n in EXPORT_LEGS] + [
            ("no-export", mut(lambda s: s.pop("export")), "export"),
            ("cuda", mut(lambda s: s.__setitem__("backends", ["cuda"])), "backends"),
            ("scale2", mut(lambda s: s.__setitem__("scaleFactor", 2)), "scaleFactor"),
            ("display", mut(lambda s: s.__setitem__("displayMode", "fullscreen")), "displayMode"),
            ("look", mut(lambda s: s.__setitem__("look", {"contactSheetFrames": 2, "lookFlavor": "classic"})), "look"),
            ("visual", mut(lambda s: s.__setitem__("visualCapture", False)), "visualCapture"),
            ("genarg", mut(lambda s: s["generatorArgs"].__setitem__("telemetryArm", "LIGHT")), "generatorArgs.telemetryArm"),
            ("h264", mut(lambda s: s["export"].__setitem__("format", "h264")), "export.format"),
            ("receipt", mut(lambda s: s["export"].__setitem__("receipt", "../receipts/x.marxml")), "export.receipt"),
            ("frames-float", mut(lambda s: s["export"].__setitem__("maxFrames", 480.5)), "export.maxFrames"),
            ("dualiso-string", mut(lambda s: s["export"].__setitem__("dualIsoExpected", "true")), "export.dualIsoExpected"),
            ("export-array", mut(lambda s: s.__setitem__("export", [base["export"]])), "export must be a single JSON object"),
            ("speed-with-export", speed, "export"),
        ]
        with tempfile.TemporaryDirectory() as d:
            path = Path(d) / "c.json"
            path.write_text(json.dumps([{"name": n, "spec": s} for n, s, _ in cases]), encoding="utf-8")
            proc, got = run_pwsh_json("$cases = Get-Content -Raw -LiteralPath $env:C -Encoding utf8 | ConvertFrom-Json\n"
                                      "@($cases | ForEach-Object { [ordered]@{ name = $_.name; r = (Get-DvLegSpecShapeRefusal -Spec $_.spec) } }) | ConvertTo-Json -Compress -AsArray", C=str(path))
        self.assertIsNotNone(got, proc.stdout + proc.stderr)
        self.assertEqual(len(got), len(cases))
        for (name, _spec, want), row in zip(cases, got):
            with self.subTest(case=name):
                if want is None:
                    self.assertIsNone(row["r"], row)
                else:
                    self.assertIsNotNone(row["r"], name)
                    self.assertIn(want, row["r"])


@requires_windows_pwsh
class ExportPlanAndOutcomeTests(unittest.TestCase):
    def test_two_export_formats_of_one_clip_get_distinct_cells(self) -> None:
        with tempfile.TemporaryDirectory() as d:
            root = Path(d)
            (root / "legs").mkdir()
            (root / "legsets").mkdir()
            for n in EXPORT_LEGS[:2]:
                shutil.copyfile(DV / "legs" / f"{n}.json", root / "legs" / f"{n}.json")
            (root / "legsets" / "x.json").write_text(json.dumps({"schema": "mlv-app/dual-venue-legset/v1", "legSet": "export-x", "card": CARD, "clipId": "M16-1243",
                                                                 "legs": [f"legs/{n}.json" for n in EXPORT_LEGS[:2]]}), encoding="utf-8")
            proc, got = run_pwsh_json(f"@((Get-DvLegSetPlan -LegSetPath '{root / 'legsets' / 'x.json'}' -Repeats 1).plan | ForEach-Object {{ $_.cellId }}) | ConvertTo-Json -Compress -AsArray")
        self.assertIsNotNone(got, proc.stdout + proc.stderr)
        self.assertEqual(sorted(got), ["cpu-export-cdng-lossless", "cpu-export-prores"], proc.stdout + proc.stderr)

    def test_mr1_a1_a_legtype_declared_twice_in_any_spelling_is_refused_at_planning_like_the_strict_reader(self) -> None:
        # adversary-55dcf49e.json A1, its input: the export spec with "legType":"speed" inserted immediately before the literal "legType":"export". RED on 55dcf49e: the planner
        # counted the literal text "legType": (one), so it planned `export` where the strict reader (Get-VenuePlannedLegType, one JSON walk) says `unknown`, and a matching export
        # receipt then earned the host-load exemption. The planned type is now that reader's answer, so the two never differ: the plan, the chain, the baseline, the leg job.
        # adversary-6596e055.json A6 (NARROWED, R4-NARROW-1 r2): a spec the strict reader types `unknown` is no longer planned at all (it was planned `unknown` beside a cellId made by the
        # last-wins object); the planner refuses it, typed (DVE_LEGSET_INVALID), so no cell, plan row or downstream branch ever sees a leg whose type two readers disagree on.
        import re
        name = EXPORT_LEGS[1]
        original = (DV / "legs" / f"{name}.json").read_text(encoding="utf-8")
        self.assertEqual(len(re.findall(r'"legType"\s*:', original)), 1, "the shipped export spec declares legType once")
        variants = {
            "single": original,
            "escaped-first": re.sub(r'("legType"\s*:)', r'"leg\\u0054ype":"speed",\n  \1', original, count=1),
            "literal-first": re.sub(r'("legType"\s*:)', r'"legType":"speed",\n  \1', original, count=1),
            "escaped-last": re.sub(r'("legType"\s*:\s*"export"\s*,?)', r'\1\n  "leg\\u0054ype":"speed",', original, count=1),
        }
        results: dict[str, dict] = {}
        for label, text in variants.items():
            with tempfile.TemporaryDirectory() as d:
                root = Path(d)
                (root / "legs").mkdir()
                (root / "legsets").mkdir()
                (root / "legs" / f"{name}.json").write_text(text, encoding="utf-8", newline="")
                (root / "legsets" / "x.json").write_text(json.dumps({"schema": "mlv-app/dual-venue-legset/v1", "legSet": "export-x", "card": CARD, "clipId": "M16-1243",
                                                                     "legs": [f"legs/{name}.json"]}), encoding="utf-8")
                proc, got = run_pwsh_json(f"Import-Module '{DV / 'VenueChain.psm1'}' -Function Get-VenuePlannedLegType -DisableNameChecking\n"
                                          "try {\n"
                                          f"  $p = Get-DvLegSetPlan -LegSetPath '{root / 'legsets' / 'x.json'}' -Repeats 1 -Backend cpu\n"
                                          "  $typed = Get-VenuePlannedLegType -SpecText ([IO.File]::ReadAllText($p.plan[0].specPath))\n"
                                          "  [ordered]@{ refused = $false; planned = [string]$p.plan[0].plannedLegType; strict = [string]$typed; message = '' } | ConvertTo-Json -Compress\n"
                                          "} catch { [ordered]@{ refused = $true; planned = ''; strict = ''; message = [string]$_.Exception.Message } | ConvertTo-Json -Compress }")
                self.assertIsNotNone(got, label + proc.stdout + proc.stderr)
                results[label] = got
        self.assertFalse(results["single"]["refused"], results)
        self.assertEqual(results["single"]["planned"], "export", results)
        self.assertEqual(results["single"]["planned"], results["single"]["strict"], f"the plan and the strict reader disagree: {results}")
        for label in ("escaped-first", "literal-first", "escaped-last"):
            self.assertTrue(results[label]["refused"], f"{label}: a spec the strict reader types unknown is refused at planning: {results[label]}")
            self.assertIn("DVE_LEGSET_INVALID", results[label]["message"], label)
            self.assertIn("legType", results[label]["message"], label)

    def test_r4n2_a6_a_duplicated_legtype_spec_cannot_collide_with_an_unambiguous_export_cell(self) -> None:
        # adversary-6596e055.json A6, its input: the ProRes export spec with a "legType":"speed" member inserted before its "legType":"export", plus an unambiguous
        # second ProRes spec of the same card and clip. RED on 077be843: the first was planned plannedLegType=unknown but cellId=cpu-export-prores (the last-wins object), so the
        # set was refused as "two legs of the set make the cell" (or, with one spec, planned an export cell the strict reader calls unknown). Now the ambiguous spec itself is refused,
        # typed, with its own message, before any cell is made.
        import re
        name = EXPORT_LEGS[1]
        original = (DV / "legs" / f"{name}.json").read_text(encoding="utf-8")
        ambiguous = re.sub(r'("legType"\s*:)', r'"leg\\u0054ype":"speed",\n  \1', original, count=1)
        self.assertNotEqual(ambiguous, original)
        spec = json.loads(original)
        twin_id = "m16-1243-export-prores-b"
        twin = json.loads(original)
        twin["legId"] = twin_id
        with tempfile.TemporaryDirectory() as d:
            root = Path(d)
            (root / "legs").mkdir()
            (root / "legsets").mkdir()
            (root / "legs" / f"{name}.json").write_text(ambiguous, encoding="utf-8", newline="")
            (root / "legs" / f"{twin_id}.json").write_text(json.dumps(twin), encoding="utf-8", newline="")
            (root / "legsets" / "x.json").write_text(json.dumps({"schema": "mlv-app/dual-venue-legset/v1", "legSet": "export-x", "card": CARD, "clipId": "M16-1243",
                                                                 "legs": [f"legs/{name}.json", f"legs/{twin_id}.json"]}), encoding="utf-8")
            proc, got = run_pwsh_json(f"try {{ $p = Get-DvLegSetPlan -LegSetPath '{root / 'legsets' / 'x.json'}' -Repeats 1 -Backend cpu; [ordered]@{{ refused = $false; message = '' }} | ConvertTo-Json -Compress }} "
                                      "catch { [ordered]@{ refused = $true; message = [string]$_.Exception.Message } | ConvertTo-Json -Compress }")
        self.assertIsNotNone(got, proc.stdout + proc.stderr)
        self.assertTrue(got["refused"], got)
        self.assertIn("DVE_LEGSET_INVALID", got["message"])
        self.assertIn("legType", got["message"])
        self.assertNotIn("two legs of the set make the cell", got["message"], "the ambiguous spec is refused for its own reason, never as a cell collision")
        self.assertEqual(spec["legId"], name)

    def test_r4n2_p2_a5_a_legtype_that_is_not_one_enum_string_cannot_take_an_export_cell(self) -> None:
        # adversary-ac722a96.json A5, its input: the shipped ProRes export spec with "legType":["export"] (an array), or "ex­port" (a soft hyphen), plus the intact twin spec. RED on ac722a96: the
        # strict reader typed both `playback`, the planner only refused `unknown`, and the cell id came from the loose cast (an array cast to the string export; a culture-aware compare that skips the soft
        # hyphen): the one-leg plan was plannedLegType=playback with cellId=cpu-export-prores, and with the twin the invalid spec took the valid cell. Now a present legType must be one string of the
        # schema's enum (ordinal), else DVE_LEGSET_INVALID, and the cell comes from the strict planned type: the intact export spec still plans its export cell.
        name = EXPORT_LEGS[1]
        original = (DV / "legs" / f"{name}.json").read_text(encoding="utf-8")
        variants = {"array": original.replace('"legType": "export"', '"legType": ["export"]'),
                    "soft-hyphen": original.replace('"legType": "export"', '"legType": "ex\\u00adport"'),
                    "uppercase": original.replace('"legType": "export"', '"legType": "EXPORT"'),
                    # adversary-d10f5241.json A3: a present-but-null member is refused too (the child tests the property's presence, not a non-null value)
                    "null": original.replace('"legType": "export"', '"legType": null')}
        twin_id = "m16-1243-export-prores-b"
        twin = json.loads(original)
        twin["legId"] = twin_id
        for label, text in variants.items():
            self.assertNotEqual(text, original, f"{label}: the shipped spec spells legType as \"legType\": \"export\"")
            with self.subTest(label), tempfile.TemporaryDirectory() as d:
                root = Path(d)
                (root / "legs").mkdir()
                (root / "legsets").mkdir()
                (root / "legs" / f"{name}.json").write_text(text, encoding="utf-8", newline="")
                (root / "legs" / f"{twin_id}.json").write_text(json.dumps(twin), encoding="utf-8", newline="")
                (root / "legsets" / "x.json").write_text(json.dumps({"schema": "mlv-app/dual-venue-legset/v1", "legSet": "export-x", "card": CARD, "clipId": "M16-1243",
                                                                     "legs": [f"legs/{name}.json", f"legs/{twin_id}.json"]}), encoding="utf-8")
                proc, got = run_pwsh_json(f"try {{ $p = Get-DvLegSetPlan -LegSetPath '{root / 'legsets' / 'x.json'}' -Repeats 1 -Backend cpu; [ordered]@{{ refused = $false; message = '' }} | ConvertTo-Json -Compress }} "
                                          "catch { [ordered]@{ refused = $true; message = [string]$_.Exception.Message } | ConvertTo-Json -Compress }")
                self.assertIsNotNone(got, proc.stdout + proc.stderr)
                self.assertTrue(got["refused"], (label, got))
                self.assertIn("DVE_LEGSET_INVALID", got["message"])
                self.assertIn("legType", got["message"])
                self.assertNotIn("two legs of the set make the cell", got["message"], label)

    def test_every_export_token_maps_to_its_outcome(self) -> None:
        want = {"EXPORT_CAPTURED": "CAPTURED", "EXPORT_EXIT_NONZERO": "FAIL", "EXPORT_TIMEOUT": "FAIL", "EXPORT_NO_FRAMES": "FAIL",
                "EXPORT_FRAMES_SHORT": "FAIL", "EXPORT_PROFILE_ABSENT": "INVALID", "EXPORT_OUTPUT_MISMATCH": "INVALID",
                "EXPORT_TOOLING_ABSENT": "VENUE_TOOLING", "VENUE_NOT_QUIESCENT": "VENUE_NOT_QUIESCENT", "VENUE_HOST_MISMATCH": "VENUE_HOST_MISMATCH"}
        script = "$o = [ordered]@{}\n" + "".join(f"$o['{t}'] = (Resolve-DvJobOutcome -ResultToken '{t}' -ExitCode 7).outcome\n" for t in want) + "$o | ConvertTo-Json -Compress"
        proc, got = run_pwsh_json(script)
        self.assertEqual(got, want, proc.stdout + proc.stderr)
        proc, got = run_pwsh_json("(Resolve-DvJobOutcome -ResultToken 'EXPORT_TIMEOUT' -ExitCode 40).detail | ConvertTo-Json")
        self.assertIn("EXPORT_TIMEOUT", got or "", proc.stdout + proc.stderr)

    def test_a_length_refusal_or_unknown_token_is_invalid_for_an_export_leg(self) -> None:
        want = {"CLIP_TOO_SHORT": "INVALID", "CLIP_LENGTH_UNKNOWN": "INVALID", "OWNER_FOOTAGE_NOT_VERIFIED": "INVALID", "OWNER_WORK_NOT_CLEAN": "INVALID",
                "": "INVALID", "SOMETHING_ELSE": "INVALID", "EXPORT_TIMEOUT": "FAIL", "EXPORT_FRAMES_SHORT": "FAIL", "VENUE_NOT_QUIESCENT": "VENUE_NOT_QUIESCENT"}
        script = ("$e = [pscustomobject]@{ metrics = [pscustomobject]@{}; stages = $null; problems = @(); classMismatch = $false; classDetail = $null }\n$o = [ordered]@{}\n"
                  + "".join(f"$o['{t}'] = (Get-DvExportOutcome -ResultToken '{t}' -ExitCode 47 -Evidence $e -Criteria @()).outcome\n" for t in want)
                  + "$o | ConvertTo-Json -Compress")
        proc, got = run_pwsh_json(script)
        self.assertEqual(got, want, proc.stdout + proc.stderr)
        proc, got = run_pwsh_json("$e = [pscustomobject]@{ metrics = [pscustomobject]@{}; stages = $null; problems = @(); classMismatch = $false; classDetail = $null }\n"
                                  "(Get-DvExportOutcome -ResultToken 'CLIP_TOO_SHORT' -ExitCode 47 -Evidence $e -Criteria @()).detail | ConvertTo-Json")
        self.assertIn("length gate", got or "", proc.stdout + proc.stderr)

    def test_an_export_leg_never_runs_window_capture(self) -> None:
        proc, got = run_pwsh_json(f"Get-DvVisualCaptureRequest -Spec (Get-Content -Raw '{DV / 'legs' / (EXPORT_LEGS[0] + '.json')}' | ConvertFrom-Json) | ConvertTo-Json -Compress")
        self.assertIsNotNone(got, proc.stdout + proc.stderr)
        self.assertEqual((got["applies"], got["requested"]), (False, False), proc.stdout + proc.stderr)


MALFORMED_DECODED_FRAME_TOKENS = ("480.5", "480-1", "480/2", "480x", "480e0")


@requires_windows_pwsh
class ExportEvidenceTests(unittest.TestCase):
    def test_r15_pass14_a2_a_decoded_frame_token_that_is_not_a_whole_integer_verifies_nothing(self) -> None:
        """r13 adversary pass 14 A2: ``decoded_frames=480.5`` was read as 480 (the regex ended in a word boundary, which a '.' also satisfies), so a ProRes batch that
        verified a malformed count passed against 480 exported frames. The reader (Get-DvExportEvidence) and the emitted job (export-stage-job.ps1:345, which types the
        result from the same line) both end the token at whitespace or the end of the line, so such a line is no RENDER_VERIFIED line at all."""
        def prores_480(token) -> dict:
            return prores_case(maxFrames=480, stage=stage_log(480), batch=batch_log(480, verified=token, elapsed=60.0), criteria=[])
        proc, got = evidence_cases([prores_480(480)] + [prores_480(t) for t in MALFORMED_DECODED_FRAME_TOKENS])
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        self.assertEqual((got[0]["problems"], got[0]["outcome"]), ([], "PASS"), "the control: a whole integer token verifies")
        for token, row in zip(MALFORMED_DECODED_FRAME_TOKENS, got[1:]):
            with self.subTest(reader_token=token):
                self.assertTrue(any("RENDER_VERIFIED" in p for p in row["problems"]), row)
                self.assertNotEqual(row["outcome"], "PASS", row)
        # the emitted job reads the line by the reader's own grammar (EXPORT-RENDER-PIPE-TIMING-2 r4, sol r3 B2 forced companion: the job's private RENDER_VERIFIED regex
        # this test used to run is gone; the grammar it embeds is the module's, and its classification over such lines is ExportJobGeneratorTests'
        # test_t2_r4_b2_the_bachelor_classifier_reads_the_batch_log_by_the_modules_one_grammar), so the parsed decoded_frames below is the one the job compares
        job = EXPORT_JOB.read_text(encoding="utf-8")
        self.assertIn("$batchRead = ConvertFrom-DvBatchExportLog -BatchLogText $logText", job)
        self.assertIn("$batchRead.verified.fields['decoded_frames']", job)
        lines = [batch_log(480, verified=t) for t in (480,) + MALFORMED_DECODED_FRAME_TOKENS]
        with tempfile.TemporaryDirectory() as d:
            path = Path(d) / "lines.json"
            path.write_text(json.dumps(lines), encoding="utf-8")
            proc, counts = run_pwsh_json("$lines = Get-Content -Raw -LiteralPath $env:DVE_LINES -Encoding utf8 | ConvertFrom-Json\n"
                                         "$m = Get-Module DualVenueRunner\n"
                                         "@($lines | ForEach-Object { $v = (& $m { param($t) ConvertFrom-DvBatchExportLog -BatchLogText $t } ([string]$_)).verified; "
                                         "$(if ($null -eq $v.problem) { 1 } else { 0 }) }) | ConvertTo-Json -Compress -AsArray",
                                         DVE_LINES=str(path))
        self.assertIsNotNone(counts, proc.stdout[-2000:] + proc.stderr[-2000:])
        self.assertEqual(counts, [1] + [0] * len(MALFORMED_DECODED_FRAME_TOKENS), "the job reads a malformed decoded_frames token as a verification")

    def test_the_pure_reader_over_fixture_text(self) -> None:
        cases = [
            cdng_case(),                                                              # 0 happy CDNG
            cdng_case(batch=batch_log(24), manifest=output_manifest(24), profile=cdng_profile(24)),   # 1 frames short
            cdng_case(profile=None),                                                  # 2 profile absent
            cdng_case(dualIsoExpected=False),                                         # 3 dual-ISO frames on a no-dual-ISO leg
            prores_case(),                                                            # 4 happy ProRes
            prores_case(stage=None),                                                  # 5 stage log absent
            cdng_case(token="EXPORT_CAPTURED", exit=1),                               # 6 captured, exit 1
            cdng_case(token="EXPORT_TIMEOUT", exit=40),                               # 7 timeout
            cdng_case(manifest=output_manifest(29)),                                  # 8 output count disagrees
            cdng_case(profile=cdng_profile(30, build_id="f" * 40)),                   # 9 another build's profile
            cdng_case(dualIsoExpected=True, profile=cdng_profile(30, dual_iso_ms=0.0)),   # 10 no dual-ISO frames on a dual-ISO leg
            prores_case(batch=batch_log(30, verified=29)),                            # 11 ProRes verified frames disagree
            cdng_case(manifest="null"),                                               # 12 adversary r1 A2: a JSON-null output manifest
            cdng_case(profile="null"),                                                # 13 adversary r1 A2: a JSON-null CDNG profile
            prores_case(manifest="[]"),                                               # 14 adversary r1 A2: a manifest that is no object
        ]
        proc, got = evidence_cases(cases)
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        happy = got[0]
        self.assertEqual(happy["outcome"], "PASS", happy)
        m = happy["metrics"]
        self.assertEqual((m["framesRequested"], m["framesExported"], m["exportFramesFailed"], m["profileFramesSucceeded"], m["dualIsoActiveFrames"],
                          m["dualIsoClassAgrees"], m["outputFileCount"], m["outputBytes"]), (30, 30, 0, 30, 30, True, 30, 30000))
        self.assertAlmostEqual(m["wallSeconds"], 20.0)
        self.assertAlmostEqual(m["exportFps"], 1.5)
        st = happy["stages"]
        self.assertEqual(st["denominator"], "producer_frame_ms")
        self.assertAlmostEqual(st["rows"]["raw_read"]["medianMs"], 4.0)
        self.assertAlmostEqual(st["rows"]["raw_read"]["share"], 4.0 / 63.0, places=4)   # (producer_frame mean: 62 + the 0 / 1 / 2 cycle)
        self.assertAlmostEqual(st["rows"]["llrawproc_dual_iso"]["meanMs"], 30.0)
        self.assertIn("disk_write", st["writerRows"])
        self.assertNotIn("disk_write", st["rows"])
        self.assertEqual(st["largestStage"], "llrawproc_dual_iso")
        self.assertEqual(st["dngCompressPlacement"], "producer")
        self.assertIs(st["asyncWriterCanOverlapDngCompress"], False)
        self.assertEqual(got[1]["outcome"], "FAIL", got[1])
        self.assertEqual(got[2]["outcome"], "INVALID", got[2])
        self.assertTrue(any("EXPORT_PROFILE_ABSENT" in p for p in got[2]["problems"]), got[2])
        self.assertEqual(got[3]["outcome"], "INVALID", got[3])
        self.assertIn("CLIP_CLASS_MISMATCH", got[3]["detail"])
        self.assertTrue(got[3]["classMismatch"])
        pr = got[4]
        self.assertEqual(pr["outcome"], "PASS", pr)
        self.assertEqual((pr["metrics"]["stageFramesSeen"], pr["metrics"]["framesExported"], pr["metrics"]["outputFileCount"]), (30, 30, 1))
        self.assertIsNone(pr["metrics"]["dualIsoActiveFrames"])
        ps = pr["stages"]
        # adversary r1 A4: the batch's DONE elapsed also times clip open, finish and verify, so it is never the share denominator; the shares are of the
        # timed per-frame work (processed16_total), and what the wall adds is reported apart, untimed, never as a stage
        self.assertEqual(ps["denominator"], "processed16_total")
        self.assertAlmostEqual(ps["denominatorMeanMs"], 56.0)
        self.assertNotIn("residual", ps["rows"])
        self.assertAlmostEqual(ps["rows"]["debayered_frame"]["share"], 40.0 / 56.0, places=4)
        self.assertAlmostEqual(ps["batchWallPerFrameMs"], 20000.0 / 30.0, places=3)
        self.assertAlmostEqual(ps["untimedPerFrameMs"], 20000.0 / 30.0 - 56.0, places=3)
        # EXPORT-RENDER-PIPE-TIMING-1: a log with no pipe stage is a build before that card, and the text says what such a build leaves untimed
        self.assertIn("a build before EXPORT-RENDER-PIPE-TIMING-1", ps["untimed"])
        self.assertIn("pipe write", ps["untimed"])
        self.assertAlmostEqual(ps["disjointSumMs"], 55.0)
        self.assertTrue(ps["disjointWithin5Percent"])
        self.assertEqual(ps["largestStage"], "debayered_frame")
        self.assertEqual(pr["metrics"]["largestStage"], "debayered_frame")
        self.assertEqual(got[5]["outcome"], "INVALID", got[5])
        self.assertEqual(got[6]["outcome"], "INVALID", got[6])
        self.assertEqual(got[7]["outcome"], "FAIL", got[7])
        self.assertIn("EXPORT_TIMEOUT", got[7]["detail"])
        for i in (8, 9, 10, 11):
            self.assertEqual(got[i]["outcome"], "INVALID", got[i])
        self.assertIn("CLIP_CLASS_MISMATCH", got[10]["detail"])
        for i, token in ((12, "EXPORT_OUTPUT_MISMATCH"), (13, "EXPORT_PROFILE_ABSENT"), (14, "EXPORT_OUTPUT_MISMATCH")):
            self.assertEqual(got[i]["outcome"], "INVALID", got[i])
            self.assertTrue(any(token in p for p in got[i]["problems"]), got[i])

    def test_r6_adversary_a1_a2_disjoint_windows_and_unusable_timings_are_invalid_whatever_the_criteria(self) -> None:
        """adversary r6 A1/A2 (on f87b33f3): equal SAMPLE COUNTS hid disjoint frame windows (ProRes children on frames 30..59 against processed16_total on 0..29),
        a profile whose every frame failed, a negative or object-valued timing and a one-of-N writer population all read PASS under empty criteria. Each is INVALID."""
        def profile(mutate) -> str:
            doc = json.loads(cdng_profile(30))
            mutate(doc["frames"])
            return json.dumps(doc)

        def set_all(key, value):
            def go(rows):
                for r in rows:
                    r[key] = value
            return go

        def only_first(key):
            def go(rows):
                for r in rows[1:]:
                    r.pop(key, None)
            return go

        shifted = "".join(f"[mlv-stage-timing] frame={i if n == 'processed16_total' else i + 30} stage={n} ms={ms:.3f}\n"
                          for i in range(30) for n, ms in (("debayered_frame", 40.0), ("processing", 15.0), ("processed16_total", 56.0)))
        cases = [
            prores_case(stage=shifted, criteria=[]),                                                       # 0 disjoint child windows
            cdng_case(profile=cdng_profile(30, success=False), criteria=[]),                               # 1 every profile frame failed
            cdng_case(profile=profile(lambda rows: rows[0].update({"raw_read_ms": -1})), criteria=[]),     # 2 one negative producer timing
            cdng_case(dualIsoExpected=False, profile=profile(set_all("llrawproc_dual_iso_ms", -1)), criteria=[]),   # 3 negative dual-ISO figure on a no-dual-ISO leg
            cdng_case(profile=profile(set_all("dng_compress_encode_ms", {"ms": 10})), criteria=[]),        # 4 object-valued stage on every frame
            cdng_case(profile=profile(only_first("disk_write_ms")), criteria=[]),                          # 5 writer stage on one frame of 30
            cdng_case(criteria=[]),                                                                        # 6 control: the same case, well formed
            prores_case(criteria=[]),                                                                      # 7 control: ProRes, well formed
        ]
        proc, got = evidence_cases(cases)
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        # (r7: the record schema types each of these: a value or window that breaks it is EXPORT_RECORD_INVALID / EXPORT_STAGE_WINDOW_MISMATCH, a profile with no
        # successful frame stays EXPORT_PROFILE_ABSENT)
        typed = ("EXPORT_PROFILE_ABSENT", "EXPORT_RECORD_INVALID", "EXPORT_STAGE_WINDOW_MISMATCH")
        for i in range(6):
            self.assertEqual(got[i]["outcome"], "INVALID", (i, got[i]))
            self.assertTrue(any(t in p for p in got[i]["problems"] for t in typed), (i, got[i]))
        self.assertEqual((got[6]["outcome"], got[7]["outcome"]), ("PASS", "PASS"), got[6:])

    # --- r7: the validator CLASS (adversary r6 A1-A5 on a22d7786, Dot I2-EXPORT-NESTED-STAGE-WINDOW) -----------------------------------------
    @staticmethod
    def stage_lines(frames_by_stage: dict, ms: dict | None = None) -> str:
        default = {"raw_uint16_disk_read": 3.0, "raw_uint16_decompress": 5.0, "raw_uint16": 9.0, "llrawproc": 20.0, "debayered_frame": 40.0,
                   "processing": 15.0, "processed16_total": 56.0}
        default.update(ms or {})
        return "".join(f"[mlv-stage-timing] frame={i} stage={s} ms={default[s]:.3f}\n" for s, frames in frames_by_stage.items() for i in frames)

    def test_r7_a1_every_nested_rendered_stage_is_held_to_processed16_totals_frames(self) -> None:
        """adversary r6 A1 + Dot I2: only the two top-level children were held to processed16_total's frames; raw_uint16, raw_uint16_disk_read, raw_uint16_decompress and
        llrawproc published a share over any window. Every nested stage is parameterized over an unrelated singleton, an equal-sized disjoint set, a partial subset, a
        matching-frame control and a permitted absent stage, under empty AND the shipped criteria. The 480-frame shape from the finding is covered too."""
        nested = ("raw_uint16", "raw_uint16_disk_read", "raw_uint16_decompress", "llrawproc")
        everything = {s: range(30) for s in ("raw_uint16_disk_read", "raw_uint16_decompress", "raw_uint16", "llrawproc", "debayered_frame", "processing", "processed16_total")}
        scenarios = {"singleton": [100], "disjoint": range(30, 60), "partial": range(15), "control": range(30), "absent": []}
        cases, names = [], []
        for stage in nested:
            for name, frames in scenarios.items():
                for label, criteria in (("empty", []), ("shipped", None)):
                    over = dict(everything)
                    over[stage] = frames
                    case = prores_case(stage=self.stage_lines(over))
                    if criteria is not None:
                        case["criteria"] = criteria
                    cases.append(case)
                    names.append((stage, name, label))
        everything480 = {s: range(480) for s in everything}
        moved = dict(everything480)
        for s in nested:
            moved[s] = range(480, 960)
        only_first = dict(everything480)
        only_first["llrawproc"] = [0]
        for stage_map in (moved, only_first):
            cases.append(prores_case(maxFrames=480, stage=self.stage_lines(stage_map), batch=batch_log(480, verified=480), criteria=[]))
            names.append(("finding-480", "moved" if stage_map is moved else "llrawproc-one-frame", "empty"))
        proc, got = evidence_cases(cases)
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        for (stage, scenario, label), result in zip(names, got):
            with self.subTest(stage=stage, scenario=scenario, criteria=label):
                if scenario in ("control", "absent"):
                    self.assertEqual(result["outcome"], "PASS", result)
                else:
                    self.assertEqual(result["outcome"], "INVALID", result)
                    self.assertTrue(any("EXPORT_STAGE_WINDOW_MISMATCH" in p for p in result["problems"]), result)

    def test_r7_a2_a_null_or_negative_timing_record_is_invalid_whatever_the_criteria(self) -> None:
        """adversary r6 A2: a JSON null timing on every CDNG frame and a negative / non-finite ProRes stage-timing record read PASS (the value was dropped, never refused)."""
        def null_all(key):
            doc = json.loads(cdng_profile(30))
            for r in doc["frames"]:
                r[key] = None
            return json.dumps(doc)
        bad_lines = ("ms=-1.000", "ms=nan", "ms=inf", "ms=1e5", "ms=", "ms=1e999")
        cases = [cdng_case(profile=null_all("raw_read_ms"), criteria=[]),
                 cdng_case(profile=null_all("producer_frame_ms"), criteria=[]),
                 cdng_case(profile=null_all("llrawproc_dual_iso_ms"), criteria=[])]
        cases += [prores_case(stage=stage_log(30) + f"[mlv-stage-timing] frame=0 stage=processing {bad}\n", criteria=[]) for bad in bad_lines]
        cases += [cdng_case(criteria=[]), prores_case(criteria=[])]
        proc, got = evidence_cases(cases)
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        for i in range(len(cases) - 2):
            with self.subTest(case=i):
                self.assertEqual(got[i]["outcome"], "INVALID", got[i])
                self.assertTrue(any("EXPORT_RECORD_INVALID" in p for p in got[i]["problems"]), got[i])
        self.assertEqual((got[-2]["outcome"], got[-1]["outcome"]), ("PASS", "PASS"), got[-2:])

    def test_r7_a3_an_export_of_fewer_frames_than_requested_is_not_a_pass_under_empty_criteria(self) -> None:
        """adversary r6 A3: 30 exported of maxFrames=480 read PASS when both criteria arrays were empty. The receipt requires framesExported == the request unless a criterion
        of the leg names framesExported itself (then the criteria decide: the shipped legs' framesExported eq criterion still reads FAIL, see case 1 above). Decision:
        INVALID, because EXPORT_CAPTURED itself asserts the batch exported the requested window, so a short count under that token is evidence that disagrees with itself."""
        cases = [cdng_case(maxFrames=480, criteria=[]), prores_case(maxFrames=480, criteria=[]),
                 cdng_case(maxFrames=24, criteria=[]),                                       # 30 exported of a 24-frame request: more is not the request either
                 cdng_case(maxFrames=480, criteria=[{"metric": "framesExported", "op": "eq", "value": 480}]),   # the criterion decides: FAIL
                 cdng_case(criteria=[]), prores_case(criteria=[])]                           # controls: the count is the request
        proc, got = evidence_cases(cases)
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        for i in (0, 1, 2):
            with self.subTest(case=i):
                self.assertEqual(got[i]["outcome"], "INVALID", got[i])
                self.assertIn("EXPORT_FRAMES_MISMATCH", got[i]["detail"], got[i])
        self.assertEqual(got[3]["outcome"], "FAIL", got[3])
        self.assertEqual((got[4]["outcome"], got[5]["outcome"]), ("PASS", "PASS"), got[4:])

    def test_r8_a1_naming_framesexported_in_a_criterion_does_not_switch_off_the_window_check(self) -> None:
        """adversary r7 A1: valid evidence for 24 exported frames against maxFrames=30 read PASS with criteria=[framesExported ge 0] (the r7 check was skipped for any
        criterion that merely NAMED the metric). Only `framesExported eq <the request>` hands the verdict to the criteria (it fails every other count, so the shipped legs
        still read FAIL); every other criterion on the metric leaves the count to the outcome rule, INVALID. Both formats; the full-window controls still PASS."""
        def short(maker, criteria):
            if maker is cdng_case:
                return cdng_case(maxFrames=30, profile=cdng_profile(24), batch=batch_log(24), manifest=output_manifest(24), criteria=criteria)
            return prores_case(maxFrames=30, stage=stage_log(24), batch=batch_log(24, verified=24), criteria=criteria)
        def ge0(): return [{"metric": "framesExported", "op": "ge", "value": 0}]
        invalid_criteria = (ge0(), [{"metric": "framesExported", "op": "ne", "value": 99}], [{"metric": "framesExported", "op": "eq", "value": 24}],
                            [{"metric": "framesExported", "op": "eq", "value": "30"}], [{"metric": "framesExported", "op": "le", "value": 30}], [])
        cases = [short(maker, c) for maker in (cdng_case, prores_case) for c in invalid_criteria]
        cases += [short(cdng_case, [{"metric": "framesExported", "op": "eq", "value": 30}]), short(prores_case, [{"metric": "framesExported", "op": "eq", "value": 30}]),
                  cdng_case(criteria=ge0()), prores_case(criteria=ge0())]
        proc, got = evidence_cases(cases)
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        n = len(invalid_criteria) * 2
        for i in range(n):
            with self.subTest(case=i):
                self.assertEqual(got[i]["outcome"], "INVALID", got[i])
                self.assertIn("EXPORT_FRAMES_MISMATCH", got[i]["detail"], got[i])
        self.assertEqual((got[n]["outcome"], got[n + 1]["outcome"]), ("FAIL", "FAIL"), got[n:n + 2])   # the window gate itself decides
        self.assertEqual((got[n + 2]["outcome"], got[n + 3]["outcome"]), ("PASS", "PASS"), got[n + 2:])

    def test_r8_a2_repeated_records_that_sum_past_the_ceiling_are_invalid_not_dropped(self) -> None:
        """adversary r7 A2 + Dot: each of two stage-timing records for one frame conforms (ms=86400000 and ms=1) but their per-frame SUM passes the 24 h ceiling, so
        Get-DvExportStageRow dropped the frame (samples 0, share null) while the window check still counted it: PASS with no problem. Every stage the reader publishes is
        held to the ceiling on the per-frame accumulated value; a repeat that stays inside it is still a valid (summed) sample."""
        stages = ("raw_uint16", "raw_uint16_disk_read", "raw_uint16_decompress", "llrawproc", "debayered_frame", "processing", "processed16_total")
        def with_repeat(stage: str, ms: float, frames=range(30)) -> str:
            return stage_log(30) + "".join(f"[mlv-stage-timing] frame={i} stage={stage} ms={ms:.3f}\n" for i in frames)
        cases = [prores_case(stage=with_repeat(s, 86400000.0) + with_repeat(s, 1.0).replace(stage_log(30), ""), criteria=[]) for s in stages]
        cases += [prores_case(stage=with_repeat("processing", 86400000.0, [7]), criteria=[]), prores_case(stage=with_repeat("raw_uint16", 86400000.0), criteria=[{"metric": "stageFramesSeen", "op": "eq", "value": 30}])]
        cases += [prores_case(stage=with_repeat("processing", 1.0), criteria=[]), prores_case(criteria=[])]   # controls: a repeat inside the ceiling
        proc, got = evidence_cases(cases)
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        for i in range(len(cases) - 2):
            with self.subTest(case=i):
                self.assertEqual(got[i]["outcome"], "INVALID", got[i])
                self.assertTrue(any("EXPORT_RECORD_INVALID" in p and "accumulated" in p for p in got[i]["problems"]), got[i])
        self.assertEqual((got[-2]["outcome"], got[-1]["outcome"]), ("PASS", "PASS"), got[-2:])
        self.assertEqual(got[-2]["stages"]["rows"]["processing"]["samples"], 30, "the summed repeat is one sample per frame")

    def test_r8_a1_a_failed_profile_frame_the_batch_did_not_skip_is_contradictory_evidence(self) -> None:
        """adversary r7 pass A1: a profile with 480 successful frames plus one success=false row, beside a batch that says exported=480 skipped=0, read PASS (only the successful
        rows were reconciled with the batch, and exportFramesFailed read the batch alone). No more failed profile rows than batch-skipped frames; a skipped frame the profile
        never logged is not a contradiction. Matching and absent-failure controls still PASS."""
        def with_failed_row(n_failed: int) -> str:
            doc = json.loads(cdng_profile(30))
            for k in range(n_failed):
                row = dict(doc["frames"][-1])
                row["frame_index"] = 30 + k
                row["success"] = False
                doc["frames"].append(row)
            doc["frame_count"] = len(doc["frames"])
            return json.dumps(doc)
        shipped = [{"metric": "framesExported", "op": "eq", "value": 30}, {"metric": "exportFramesFailed", "op": "eq", "value": 0}, {"metric": "profileFramesSucceeded", "op": "eq", "value": 30}]
        cases = [cdng_case(profile=with_failed_row(1), batch=batch_log(30, skipped=0), criteria=shipped),    # 0: the finding
                 cdng_case(profile=with_failed_row(2), batch=batch_log(30, skipped=1), criteria=[]),         # 1: two failed rows, one skipped
                 cdng_case(profile=with_failed_row(1), batch=batch_log(30, skipped=1), criteria=[]),         # 2: control: the failure is the batch's skip too
                 cdng_case(profile=with_failed_row(0), batch=batch_log(30, skipped=2), criteria=[]),         # 3: control: skipped frames with no profile row
                 cdng_case(criteria=[])]                                                                     # 4: control: no failure anywhere
        proc, got = evidence_cases(cases)
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        for i in (0, 1):
            with self.subTest(case=i):
                self.assertEqual(got[i]["outcome"], "INVALID", got[i])
                self.assertTrue(any("EXPORT_OUTPUT_MISMATCH" in p and "failed frame" in p for p in got[i]["problems"]), got[i])
        for i in (2, 3, 4):
            with self.subTest(case=i):
                self.assertEqual(got[i]["outcome"], "PASS", got[i])

    def test_r8_a1b_a_stage_timed_longer_than_the_stage_that_contains_it_is_invalid(self) -> None:
        """adversary r8 pass 9 A1: raw_uint16 at 900 ms inside a 40 ms debayered_frame (share 16x), and a CDNG raw_read / llrawproc_other of 900 ms inside a 50 ms producer frame
        and a 5 ms llrawproc total, read PASS under empty criteria. Every child's mean is held to its parent's (5 % + 1 ms slack); an absent parent or child is skipped."""
        def stage_with(**ms) -> str:
            every = ("raw_uint16_disk_read", "raw_uint16_decompress", "raw_uint16", "llrawproc", "debayered_frame", "processing", "processed16_total")
            return self.stage_lines({s: range(30) for s in every}, ms)
        def cdng_with(**fields) -> str:
            doc = json.loads(cdng_profile(30))
            for r in doc["frames"]:
                r.update(fields)
            return json.dumps(doc)
        cases = [prores_case(stage=stage_with(raw_uint16=900.0), criteria=[]),                         # 0: the finding
                 prores_case(stage=stage_with(raw_uint16_disk_read=30.0), criteria=[]),                # 1: disk_read 30 > raw_uint16 9
                 prores_case(stage=stage_with(llrawproc=500.0), criteria=[]),                          # 2: llrawproc past debayered_frame
                 prores_case(stage=stage_with(processing=200.0), criteria=[]),                         # 3: a top-level child past processed16_total
                 cdng_case(profile=cdng_with(raw_read_ms=900.0), criteria=[]),                         # 4: a producer stage past producer_frame_ms
                 cdng_case(profile=cdng_with(llrawproc_ms=5.0, llrawproc_other_ms=20.0), criteria=[]), # 5: a llrawproc child past llrawproc_ms
                 cdng_case(profile=cdng_with(llrawproc_ms=900.0), criteria=[]),                        # 6: (pass 10 A1) the llrawproc TOTAL past producer_frame_ms
                 # (pass 10 A2) disjoint siblings that are each inside the parent but together are not:
                 prores_case(stage=stage_with(debayered_frame=10.0, processing=10.0, processed16_total=10.0, raw_uint16=2.0, raw_uint16_disk_read=1.0, raw_uint16_decompress=1.0, llrawproc=2.0), criteria=[]),  # 7
                 prores_case(stage=stage_with(raw_uint16=40.0, llrawproc=40.0, debayered_frame=40.0, raw_uint16_disk_read=3.0, raw_uint16_decompress=5.0), criteria=[]),                                    # 8
                 prores_case(stage=stage_with(raw_uint16_disk_read=9.0, raw_uint16_decompress=9.0), criteria=[])]                                                                                      # 9
        controls = [prores_case(criteria=[]), cdng_case(criteria=[])]
        proc, got = evidence_cases(cases + controls)
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        for i in range(len(cases)):
            with self.subTest(case=i):
                self.assertEqual(got[i]["outcome"], "INVALID", got[i])
                self.assertTrue(any("EXPORT_STAGE_CONTAINMENT_MISMATCH" in p for p in got[i]["problems"]), got[i])
        self.assertEqual((got[-2]["outcome"], got[-1]["outcome"]), ("PASS", "PASS"), got[-2:])

    def test_r8_a3_a_manifest_count_or_total_that_is_not_a_json_integer_is_invalid(self) -> None:
        """adversary r7 pass A3 (advisory): count [1] / "1" and totalBytes [1000] / "1000" were stringified and parsed, so a non-integer shape read PASS. Only a JSON integer is one."""
        def manifest(count, total) -> str:
            return json.dumps({"schema": "export-stage-output-manifest.v1", "kind": "mov", "count": count, "totalBytes": total, "deleted": True})
        cases = [prores_case(manifest=manifest([1], 1000), criteria=[]), prores_case(manifest=manifest("1", 1000), criteria=[]),
                 prores_case(manifest=manifest(1, [1000]), criteria=[]), prores_case(manifest=manifest(1, "1000"), criteria=[]),
                 prores_case(manifest=manifest(1, 1000.5), criteria=[]), prores_case(criteria=[])]
        proc, got = evidence_cases(cases)
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        for i in range(5):
            with self.subTest(case=i):
                self.assertEqual(got[i]["outcome"], "INVALID", got[i])
                self.assertTrue(any("EXPORT_OUTPUT_MISMATCH" in p and "integer" in p for p in got[i]["problems"]), got[i])
        self.assertEqual(got[5]["outcome"], "PASS", got[5])

    def test_r19_b3_a_manifest_total_that_contradicts_its_endpoint_records_is_invalid(self) -> None:
        """EXPORT-VENUE-LEG-1 r19 (sol r18 B3 = pass20-A3): totalBytes was checked for type and sign only, never against the first / last records the job writes beside it, so a MOV
        manifest count=1 totalBytes=1 naming one 1000-byte file, and a DNG manifest count=30 totalBytes=1 with two distinct 1000-byte endpoints, read PASS with outputBytes=1. One file
        is the whole total (first and last are that file); more files are two distinct endpoints inside the total. Anything else is INVALID EXPORT_OUTPUT_MISMATCH."""
        def manifest(count: int, kind: str, total: int, first, last) -> str:
            return json.dumps({"schema": "export-stage-output-manifest.v1", "kind": kind, "count": count, "totalBytes": total, "first": first, "last": last, "deleted": True})
        one = {"name": "view-0.mov", "bytes": 1000, "sha256": "1" * 64}
        a = {"name": "view-0_000000.dng", "bytes": 1000, "sha256": "1" * 64}   # (TIMING-3 r1 forced companion: the DONE clip's frame leaves)
        b = {"name": "view-0_000029.dng", "bytes": 1000, "sha256": "2" * 64}
        cases = [prores_case(manifest=manifest(1, "mov", 1, one, one)),                                             # 0 sol repro: MOV total 1, a 1000-byte file
                 cdng_case(manifest=manifest(30, "dng", 1, a, b)),                                                  # 1 sol repro: DNG total 1, two 1000-byte endpoints
                 prores_case(manifest=manifest(1, "mov", 1000, one, {**one, "name": "other.mov"})),                 # 2 one file, two names
                 cdng_case(manifest=manifest(30, "dng", 30000, a, a)),                                              # 3 thirty files, one endpoint twice
                 cdng_case(manifest=manifest(30, "dng", 30000, a, None)),                                           # 4 no last record
                 cdng_case(manifest=manifest(30, "dng", 30000, a, {**b, "bytes": "1000"})),                         # 5 a byte size that is no integer
                 prores_case(manifest=manifest(1, "mov", 1000, {**one, "sha256": "a" * 64}, {**one, "sha256": "b" * 64})),  # 6 adversary pass 22 A2: one file, two hashes
                 cdng_case(manifest=manifest(30, "dng", 30000, a, {**b, "sha256": "not a hash"})),                  # 7 an endpoint with no sha256
                 cdng_case(manifest=manifest(30, "dng", 2000, a, b)),                                               # 8 adversary pass 23 A1: endpoints use the whole total
                 cdng_case(manifest=manifest(30, "dng", 30000, {**a, "bytes": 0}, {**b, "bytes": 0})),              # 9 pass 23 A1: empty endpoint files
                 prores_case(manifest=manifest(1, "mov", 1000, one, one)),                                          # 10 control: one consistent file
                 cdng_case(manifest=manifest(30, "dng", 30000, a, b)),                                              # 11 control: sol's consistent DNG
                 cdng_case(manifest=manifest(30, "dng", 2028, a, b))]                                               # 12 control: the tightest consistent total (1 byte each between)
        proc, got = evidence_cases(cases)
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        for i in range(10):
            with self.subTest(case=i):
                self.assertEqual(got[i]["outcome"], "INVALID", got[i])
                self.assertTrue(any(p.startswith("EXPORT_OUTPUT_MISMATCH") for p in got[i]["problems"]), got[i])
        for i in (10, 11, 12):
            with self.subTest(case=i):
                self.assertEqual(got[i]["outcome"], "PASS", got[i])
                self.assertEqual(got[i]["problems"], [], got[i])

    def test_r20_a1_endpoints_near_int64_max_cannot_use_up_the_total_through_a_double_rounding(self) -> None:
        """EXPORT-VENUE-LEG-1 r20 (adversary pass 25 A1 on d65eec9b): first.bytes 9223372036854775806 + last.bytes 1 + one byte for each of the 28 files between overflowed Int64
        into a double, whose rounding read the sum as within totalBytes 9223372036854775807, so a manifest whose endpoints use the whole total read PASS. The sums are exact now."""
        top = 9223372036854775807
        doc = {"schema": "export-stage-output-manifest.v1", "kind": "dng", "count": 30, "totalBytes": top, "deleted": True,
               "first": {"name": "view-0_000000.dng", "bytes": top - 1, "sha256": "1" * 64}, "last": {"name": "view-0_000029.dng", "bytes": 1, "sha256": "2" * 64}}
        proc, got = evidence_cases([cdng_case(manifest=json.dumps(doc))])
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        self.assertEqual(got[0]["outcome"], "INVALID", got[0])
        self.assertTrue(any(p.startswith("EXPORT_OUTPUT_MISMATCH") for p in got[0]["problems"]), got[0])

    def test_r7_a5_a_malformed_profile_container_or_element_is_invalid_before_counting(self) -> None:
        """adversary r6 A5: a JSON null appended to profile frames (frame_count 481), or frames given as one object, read PASS because null elements were filtered and a
        lone object was wrapped. The container must be an array of objects, frame_count must be the array's length, and every element is a record."""
        def mutate(fn) -> str:
            doc = json.loads(cdng_profile(30))
            fn(doc)
            return json.dumps(doc)
        def append(value):
            def go(doc):
                doc["frames"].append(value)
                doc["frame_count"] = len(doc["frames"])
            return go
        def one_object(doc):
            doc["frames"] = doc["frames"][0]
        def wrong_count(doc):
            doc["frame_count"] = 29
        cases = [cdng_case(profile=mutate(append(None)), criteria=[]), cdng_case(profile=mutate(append(5)), criteria=[]),
                 cdng_case(profile=mutate(append("x")), criteria=[]), cdng_case(profile=mutate(append([])), criteria=[]),
                 cdng_case(profile=mutate(one_object), criteria=[]), cdng_case(profile=mutate(wrong_count), criteria=[]),
                 cdng_case(profile=mutate(append(None))),                                    # shipped-style criteria too
                 cdng_case(criteria=[])]                                                      # control
        proc, got = evidence_cases(cases)
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        for i in range(len(cases) - 1):
            with self.subTest(case=i):
                self.assertEqual(got[i]["outcome"], "INVALID", got[i])
                self.assertTrue(any("EXPORT_RECORD_INVALID" in p for p in got[i]["problems"]), got[i])
        self.assertEqual(got[-1]["outcome"], "PASS", got[-1])

    def test_a_capture_with_no_stage_measurement_or_with_footage_left_behind_is_invalid(self) -> None:
        """adversary r2 A2/A3 (on c3768da1): a captured export whose profile rows carry only frame_index and one dual-ISO figure (CDNG), or whose stage log has
        processed16_total and no child stage (ProRes), measured no stage share, yet read PASS; and a manifest that does not record the exported footage as
        deleted (deleted false or absent) read PASS with the derived owner footage still on the venue. Each is INVALID with a typed problem."""
        bare_profile = json.dumps({"schema": "mlvapp.export_stage_profile.v1", "build_id": BUILD_ID, "frame_count": 30, "dng_compress_placement": "producer",
                                   "async_writer_can_overlap_dng_compress": False, "stages": {},
                                   "frames": [{"clip": "view-0", "frame_index": i, "success": True, "llrawproc_dual_iso_ms": 1.0} for i in range(30)]})
        bare_stage = "".join(f"[mlv-stage-timing] frame={i} stage=processed16_total ms=56.000\n" for i in range(30))
        one_child = "".join(f"[mlv-stage-timing] frame={i} stage={s} ms={ms}\n" for i in range(30) for s, ms in (("processed16_total", 56.0), ("processing", 15.0)))

        def manifest(count: int, kind: str, **over) -> str:
            doc = json.loads(output_manifest(count, kind))
            doc.update(over)
            if over.get("deleted", 0) is None:
                del doc["deleted"]
            return json.dumps(doc)
        cases = [cdng_case(profile=bare_profile),                                              # 0 CDNG: no stage figure at all
                 prores_case(stage=bare_stage),                                                # 1 ProRes: no child stage
                 prores_case(stage=one_child),                                                 # 2 ProRes: only one of the two disjoint children
                 cdng_case(manifest=manifest(30, "dng", deleted=False)),                       # 3 CDNG footage left behind
                 prores_case(manifest=manifest(1, "mov", deleted=False)),                      # 4 ProRes footage left behind
                 cdng_case(manifest=manifest(30, "dng", deleted=None)),                        # 5 no deleted field
                 cdng_case(manifest=manifest(30, "dng", deleted="true"))]                      # 6 a string is not true
        proc, got = evidence_cases(cases)
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        for i, token in ((0, "EXPORT_PROFILE_ABSENT"), (1, "EXPORT_PROFILE_ABSENT"), (2, "EXPORT_PROFILE_ABSENT"), (3, "EXPORT_OUTPUT_NOT_DELETED"),
                         (4, "EXPORT_OUTPUT_NOT_DELETED"), (5, "EXPORT_OUTPUT_NOT_DELETED"), (6, "EXPORT_OUTPUT_NOT_DELETED")):
            with self.subTest(case=i):
                self.assertEqual(got[i]["outcome"], "INVALID", got[i])
                self.assertTrue(any(token in p for p in got[i]["problems"]), got[i])


    def test_a_stage_table_of_another_window_or_a_malformed_profile_is_invalid_and_never_throws(self) -> None:
        """adversary r2 pass 2 A1/A3/A4/A5: a stage timed on a few frames only (its share is of another window), a profile read with no expected build id, a
        profile with duplicate frame ids / a string success / no frames / an object-valued timing, and a negative output byte count each read INVALID with a
        typed problem and never PASS or a thrown cast."""
        def profile(rows: list[dict]) -> str:
            return json.dumps({"schema": "mlvapp.export_stage_profile.v1", "build_id": BUILD_ID, "frame_count": len(rows), "dng_compress_placement": "producer",
                               "async_writer_can_overlap_dng_compress": False, "stages": {}, "frames": rows})

        def row(i: int, **over) -> dict:
            r = {"clip": "view-0", "frame_index": i, "success": True, "llrawproc_dual_iso_ms": 30.0, "producer_frame_ms": 50.0, "raw_read_ms": 4.0}
            r.update(over)
            return r
        one_window = profile([row(i, **({"raw_read_ms": 10.0} if i == 0 else {})) for i in range(30)])
        one_window = json.loads(one_window)
        for r in one_window["frames"][1:]:
            r.pop("raw_read_ms")                       # raw_read is timed on frame 0 only
        children_late = "".join(f"[mlv-stage-timing] frame={i} stage=processed16_total ms=56.000\n" for i in range(30)) \
            + "".join(f"[mlv-stage-timing] frame={i} stage={s} ms=1000.000\n" for i, s in ((30, "debayered_frame"), (31, "processing")))
        neg_bytes = json.loads(output_manifest(30))
        neg_bytes["totalBytes"] = -1
        cases = [prores_case(stage=children_late),                                                                                    # 0 children outside processed16_total's frames
                 cdng_case(profile=json.dumps(one_window)),                                                                           # 1 raw_read timed on one frame
                 cdng_case(buildId=""),                                                                                               # 2 no expected build id
                 cdng_case(profile=profile([row(0) for _ in range(30)])),                                                             # 3 every frame_index 0
                 cdng_case(profile=profile([row(i, success="true") for i in range(30)])),                                             # 4 string success
                 cdng_case(profile=profile([]), criteria=[]),                                                                         # 5 no frames, informational criteria
                 cdng_case(profile=profile([row(i, **({"producer_frame_ms": {}} if i == 0 else {})) for i in range(30)])),            # 6 object-valued timing
                 cdng_case(manifest=json.dumps(neg_bytes)),                                                                           # 7 negative totalBytes
                 cdng_case(profile=profile([row(i, llrawproc_dual_iso_ms={}) for i in range(30)]))]                                   # 8 object-valued dual-ISO figure
        proc, got = evidence_cases(cases)
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        self.assertEqual(len(got), len(cases))
        for i in range(len(cases)):
            with self.subTest(case=i):
                self.assertEqual(got[i]["outcome"], "INVALID", got[i])
                self.assertTrue(got[i]["problems"], got[i])

    def test_r11_stage_evidence_is_held_inside_the_batch_elapsed_for_both_formats(self) -> None:
        """EXPORT-VENUE-LEG-1 r11 (sol r9 B2 (a)): a batch DONE elapsed shorter than the per-frame work the stage evidence measured is INVALID EXPORT_STAGE_CONTAINMENT_MISMATCH, for
        ProRes (processed16_total) and CDNG (producer_frame): elapsed=0.0 and 0.1 beside 480 frames used to PASS with a negative untimedPerFrameMs and an inflated exportFps. The control
        (elapsed=60.0) and the real-shaped tolerance (a few percent under, one decimal of logging) still PASS, and a slightly negative residual is reported as 0, never negative."""
        legs = {fmt: leg(name) for fmt, name in (("prores", "m16-1243-export-prores"), ("cdng-lossless", "m16-1243-export-cdng-lossless"))}
        shipped = {fmt: spec["criteria"]["acceptance"]["cpu"] for fmt, spec in legs.items()}
        frames = 480

        def case(fmt: str, elapsed: float, n: int = frames) -> dict:
            if fmt == "prores":
                return prores_case(maxFrames=n, dualIsoExpected=True, stage=with_pipe_stages(stage_log(n), n), batch=batch_log(n, verified=n, elapsed=elapsed),
                                   manifest=output_manifest(1, "mov"), criteria=shipped[fmt])
            return cdng_case(maxFrames=n, profile=cdng_profile(n), batch=batch_log(n, elapsed=elapsed), manifest=output_manifest(n), criteria=shipped[fmt])
        cases = [case(f, e) for f in ("prores", "cdng-lossless") for e in (0.0, 0.1, 60.0)]
        # tolerance: 30 frames of 56 ms is 1.68 s of work; an elapsed of 1.6 s is 5 % under (one decimal of logging, a clock's rounding), not a contradiction
        cases.append(prores_case(maxFrames=30, stage=stage_log(30), batch=batch_log(30, verified=30, elapsed=1.6)))
        proc, got = evidence_cases(cases)
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        for (fmt, elapsed), g in zip([(f, e) for f in ("prores", "cdng-lossless") for e in (0.0, 0.1, 60.0)], got):
            with self.subTest(fmt=fmt, elapsed=elapsed):
                if elapsed == 60.0:
                    if fmt == "prores":   # (r3, adversary A2 on c2da7e24: the shipped dual-ISO criterion reads the typed UNKNOWN)
                        assert_clean_but_dual_iso_unknown(self, g)
                    else:
                        self.assertEqual(g["outcome"], "PASS", g)
                    self.assertFalse(any("EXPORT_STAGE_CONTAINMENT_MISMATCH" in p for p in g["problems"]), g)
                else:
                    self.assertEqual(g["outcome"], "INVALID", g)
                    self.assertTrue(any("EXPORT_STAGE_CONTAINMENT_MISMATCH" in p and "batch_wall_per_frame" in p for p in g["problems"]), g)
        near = got[-1]
        self.assertEqual(near["outcome"], "PASS", near)
        self.assertGreaterEqual(near["stages"]["untimedPerFrameMs"], 0.0, "a residual the logging precision made slightly negative is 0, never a negative stage")

    def test_r11_cdng_disjoint_producer_stages_and_llrawproc_children_are_held_together_inside_their_parents(self) -> None:
        """EXPORT-VENUE-LEG-1 r11 (fable r9 B2 / (b)): the CDNG reader held each producer stage below producer_frame but never their SUM: 40 + 30 + 30 + 40 ms of disjoint stages inside a
        41 ms producer_frame read PASS. The producer stages (the disjoint partition of producer_frame) and the llrawproc_* children (the partition of llrawproc) are each held together."""
        def profile(set_rows: dict) -> str:
            doc = json.loads(cdng_profile(30, dual_iso_ms=0.0))
            for r in doc["frames"]:
                for k in CDNG_STAGES:
                    if k not in ("writer_queue_wait_ms", "writer_completion_lag_ms", "disk_write_ms"):
                        r[k] = 0.0
                r.update(set_rows)
            return json.dumps(doc)
        producer_sum = profile({"raw_read_ms": 40.0, "raw_decode_ms": 30.0, "dng_pack_ms": 30.0, "payload_clone_ms": 40.0, "producer_frame_ms": 41.0})
        children_sum = profile({"llrawproc_dark_frame_ms": 40.0, "llrawproc_vertical_stripes_ms": 30.0, "llrawproc_focus_pixels_ms": 30.0, "llrawproc_ms": 41.0, "producer_frame_ms": 200.0})
        control = profile({"raw_read_ms": 10.0, "raw_decode_ms": 10.0, "dng_pack_ms": 10.0, "payload_clone_ms": 10.0, "llrawproc_dark_frame_ms": 5.0, "llrawproc_vertical_stripes_ms": 5.0,
                           "llrawproc_ms": 10.0, "producer_frame_ms": 60.0})
        cases = [cdng_case(dualIsoExpected=False, profile=p, criteria=[]) for p in (producer_sum, children_sum, control)]
        proc, got = evidence_cases(cases)
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        # (EXPORT-CDNG-STAGE-CONTAINMENT-1: gating again, as r11 shipped it; r18 had made it advisory)
        for i, inside in ((0, "producer_frame"), (1, "llrawproc")):
            with self.subTest(case=i):
                assert_containment_gates(self, got[i], "the disjoint stages", f"inside {inside} mean")
        self.assertEqual(got[2]["outcome"], "PASS", got[2])
        self.assertEqual(got[2]["containmentAdvisory"], [], got[2])

    def test_r11_adversary_a1_nested_render_stages_are_held_inside_debayered_frame_when_raw_uint16_is_absent(self) -> None:
        """adversary r11 A1: raw_uint16 is a stage the app may not publish, which skipped both child pairs and their sum group: raw_uint16_disk_read and raw_uint16_decompress at 900 ms each
        inside a 41 ms debayered_frame read PASS with 16x shares. The nested stages are held inside debayered_frame whether or not raw_uint16 is there."""
        def log(disk: float, decomp: float, n: int = 480) -> str:
            return "".join(f"[mlv-stage-timing] frame={i} stage={s} ms={ms:.3f}\n" for i in range(n)
                           for s, ms in (("processed16_total", 56.0), ("debayered_frame", 41.0), ("processing", 15.0), ("raw_uint16_disk_read", disk), ("raw_uint16_decompress", decomp)))
        criteria = leg("m16-1243-export-prores")["criteria"]["acceptance"]["cpu"]

        def case(disk: float, decomp: float) -> dict:
            return prores_case(maxFrames=480, dualIsoExpected=True, stage=with_pipe_stages(log(disk, decomp), 480), batch=batch_log(480, verified=480, elapsed=60.0), criteria=criteria)
        proc, got = evidence_cases([case(900.0, 900.0), case(3.0, 5.0), case(30.0, 30.0)])
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        self.assertEqual(got[0]["outcome"], "INVALID", got[0])
        self.assertTrue(any("EXPORT_STAGE_CONTAINMENT_MISMATCH" in p for p in got[0]["problems"]), got[0])
        assert_clean_but_dual_iso_unknown(self, got[1])   # control: small nested stages (r3: clean, the shipped dual-ISO criterion UNKNOWN)
        self.assertEqual(got[2]["outcome"], "INVALID", got[2])   # 30 + 30 ms together do not fit a 41 ms parent beside... each fits, the SUM (60) does not
        self.assertTrue(any("the disjoint stages" in p for p in got[2]["problems"]), got[2])

    def test_r11_adversary_a2_the_llrawproc_remainder_and_its_lock_times_are_not_added_twice(self) -> None:
        """adversary r11 A2: dng.c computes llrawproc_other as the llrawproc total less its seven timed children, so it RETAINS the lock times published beside it. A consistent profile
        (producer 120, llrawproc 100 = dual_iso 30 + other 70, shared_lock 10 inside the 70) read INVALID because the groups added the lock to the remainder."""
        def profile(producer: float) -> str:
            doc = json.loads(cdng_profile(30, dual_iso_ms=0.0))
            for r in doc["frames"]:
                for k in CDNG_STAGES:
                    if k not in ("writer_queue_wait_ms", "writer_completion_lag_ms", "disk_write_ms"):
                        r[k] = 0.0
                r.update({"producer_frame_ms": producer, "llrawproc_ms": 100.0, "llrawproc_dual_iso_ms": 30.0, "llrawproc_other_ms": 70.0, "llrawproc_shared_lock_ms": 10.0})
            return json.dumps(doc)
        cases = [cdng_case(dualIsoExpected=True, profile=profile(p), criteria=[]) for p in (120.0, 102.0)]
        proc, got = evidence_cases(cases)
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        for i in (0, 1):
            with self.subTest(case=i):
                self.assertFalse(any("EXPORT_STAGE_CONTAINMENT_MISMATCH" in p for p in got[i]["problems"]), got[i])
                self.assertEqual(got[i]["outcome"], "PASS", got[i])

    def test_r13_adversary_a1_disjoint_render_work_is_held_inside_the_nearest_published_ancestor(self) -> None:
        """adversary r13 A1: with raw_uint16 unpublished, llrawproc 30 + disk_read 25 + decompress 10 (65 ms of disjoint work) inside a 40 ms debayered_frame read PASS, because the sum
        groups needed raw_uint16 beside llrawproc. The leaves are held together inside the nearest ancestor that IS published; a run that omits debayered_frame too is held inside the denominator."""
        def log(rows: tuple) -> str:
            return "".join(f"[mlv-stage-timing] frame={i} stage={s} ms={ms:.3f}\n" for i in range(480) for s, ms in rows)
        criteria = leg("m16-1243-export-prores")["criteria"]["acceptance"]["cpu"]

        def case(rows: tuple) -> dict:
            return prores_case(maxFrames=480, dualIsoExpected=True, stage=with_pipe_stages(log(rows), 480), batch=batch_log(480, verified=480, elapsed=60.0), criteria=criteria)
        no_raw = (("processed16_total", 56.0), ("debayered_frame", 40.0), ("processing", 16.0), ("raw_uint16_disk_read", 25.0), ("raw_uint16_decompress", 10.0), ("llrawproc", 30.0))
        no_debayer = (("processed16_total", 56.0), ("processing", 16.0), ("raw_uint16", 40.0), ("llrawproc", 30.0))
        ok = (("processed16_total", 56.0), ("debayered_frame", 40.0), ("processing", 16.0), ("raw_uint16_disk_read", 5.0), ("raw_uint16_decompress", 5.0), ("llrawproc", 10.0))
        proc, got = evidence_cases([case(no_raw), case(no_debayer), case(ok)])
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        for i in (0, 1):
            with self.subTest(case=i):
                self.assertEqual(got[i]["outcome"], "INVALID", got[i])
                self.assertTrue(any("EXPORT_STAGE_CONTAINMENT_MISMATCH" in p and "the disjoint stages" in p for p in got[i]["problems"]), got[i])
        assert_clean_but_dual_iso_unknown(self, got[2])

    def test_r13_adversary_a2_cdng_disjoint_producer_work_is_held_inside_producer_frame_without_the_llrawproc_total(self) -> None:
        """adversary r13 A2: llrawproc_ms is an optional total. Without it raw_read 20 + dark_frame 30 + dual_iso 30 (80 ms of disjoint work) inside a 50 ms producer_frame read PASS,
        because the producer partition counts the total once and so had one member short of two. The partition with the total replaced by its own children is held too."""
        def profile(set_rows: dict) -> str:
            doc = json.loads(cdng_profile(30, dual_iso_ms=0.0))
            for r in doc["frames"]:
                for k in CDNG_STAGES:
                    if k not in ("writer_queue_wait_ms", "writer_completion_lag_ms", "disk_write_ms"):
                        r[k] = 0.0
                r.pop("llrawproc_ms", None)
                r.update(set_rows)
            return json.dumps(doc)
        over = profile({"producer_frame_ms": 50.0, "raw_read_ms": 20.0, "llrawproc_dark_frame_ms": 30.0, "llrawproc_dual_iso_ms": 30.0})
        control = profile({"producer_frame_ms": 50.0, "raw_read_ms": 10.0, "llrawproc_dark_frame_ms": 10.0, "llrawproc_dual_iso_ms": 10.0})
        proc, got = evidence_cases([cdng_case(dualIsoExpected=True, profile=p, criteria=[]) for p in (over, control)])
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        assert_containment_gates(self, got[0], "the disjoint stages", "inside producer_frame mean")   # (EXPORT-CDNG-STAGE-CONTAINMENT-1: gating again)
        self.assertEqual(got[1]["outcome"], "PASS", got[1])
        self.assertEqual(got[1]["containmentAdvisory"], [], got[1])

    def test_r13_pass13_a1_dual_iso_and_the_lock_times_outside_its_window_are_held_inside_llrawproc(self) -> None:
        """adversary r13 pass 13 A1: llrawproc_other retains the lock times, so dual_iso 30 + publish_lock 90 (disjoint windows, llrawproc.c:6210-6219 vs :6292) inside a 100 ms llrawproc total
        read PASS beside a too-small llrawproc_other (70). The disjoint frontier is held inside llrawproc and, with the producer's other members, inside producer_frame. Same for the refine lock."""
        def profile(set_rows: dict, drop_total: bool = False) -> str:
            doc = json.loads(cdng_profile(30, dual_iso_ms=0.0))
            for r in doc["frames"]:
                for k in CDNG_STAGES:
                    if k not in ("writer_queue_wait_ms", "writer_completion_lag_ms", "disk_write_ms"):
                        r[k] = 0.0
                if drop_total:
                    r.pop("llrawproc_ms", None)
                r.update(set_rows)
            return json.dumps(doc)
        base = {"producer_frame_ms": 120.0, "llrawproc_ms": 100.0, "llrawproc_dual_iso_ms": 30.0, "llrawproc_other_ms": 70.0}
        publish = profile({**base, "llrawproc_publish_lock_ms": 90.0})
        refine = profile({**base, "llrawproc_dualiso_refine_lock_ms": 90.0})
        no_total = profile({"producer_frame_ms": 100.0, "llrawproc_dual_iso_ms": 30.0, "llrawproc_publish_lock_ms": 90.0}, drop_total=True)
        # (r17, adversary pass17 A1: shared_lock accumulates the refine and publish times, llrawproc.c:6131 / :6293, so a valid control publishes it at least their sum)
        control = profile({**base, "llrawproc_publish_lock_ms": 10.0, "llrawproc_dualiso_refine_lock_ms": 10.0, "llrawproc_shared_lock_ms": 20.0})
        proc, got = evidence_cases([cdng_case(dualIsoExpected=True, profile=p, criteria=[]) for p in (publish, refine, no_total, control)])
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        for i in (0, 1, 2):
            with self.subTest(case=i):
                assert_containment_gates(self, got[i], "the disjoint stages")   # (EXPORT-CDNG-STAGE-CONTAINMENT-1: gating again)
        self.assertEqual(got[3]["outcome"], "PASS", got[3])
        self.assertEqual(got[3]["containmentAdvisory"], [], got[3])

    def test_r16_pass15_a1_every_disjoint_llrawproc_child_and_the_outside_lock_times_are_held_together(self) -> None:
        """adversary r15 A1 (= pass14 A1): the held frontier was only dual_iso + the two locks, so a timed child beside them was unjudged: dark_frame 80 + dual_iso 1 + publish_lock 80 (161 ms of
        disjoint work: llrawproc.c times the seven children in disjoint windows and takes the refine lock (:6063-6130) and the publish lock (:6288-6292) outside every one of them) inside a 100 ms
        llrawproc read PASS. The seven timed children plus the two locks are held together inside llrawproc and, with the producer's other members, inside producer_frame; llrawproc_ms may be absent."""
        children = ("llrawproc_dark_frame_ms", "llrawproc_vertical_stripes_ms", "llrawproc_focus_pixels_ms", "llrawproc_bad_pixels_ms", "llrawproc_pattern_noise_ms", "llrawproc_chroma_smooth_ms")

        def profile(set_rows: dict, drop_total: bool = False) -> str:
            doc = json.loads(cdng_profile(30, dual_iso_ms=0.0))
            for r in doc["frames"]:
                for k in CDNG_STAGES:
                    if k not in ("writer_queue_wait_ms", "writer_completion_lag_ms", "disk_write_ms"):
                        r[k] = 0.0
                if drop_total:
                    r.pop("llrawproc_ms", None)
                r.update(set_rows)
            return json.dumps(doc)
        profiles = []
        for child in children:
            profiles.append(profile({"producer_frame_ms": 100.0, "llrawproc_ms": 100.0, child: 80.0, "llrawproc_dual_iso_ms": 1.0, "llrawproc_other_ms": 19.0, "llrawproc_publish_lock_ms": 80.0}))
            profiles.append(profile({"producer_frame_ms": 100.0, child: 80.0, "llrawproc_dual_iso_ms": 1.0, "llrawproc_other_ms": 19.0, "llrawproc_publish_lock_ms": 80.0}, drop_total=True))
        refine = profile({"producer_frame_ms": 100.0, "llrawproc_ms": 100.0, "llrawproc_dark_frame_ms": 80.0, "llrawproc_dual_iso_ms": 1.0, "llrawproc_other_ms": 19.0, "llrawproc_dualiso_refine_lock_ms": 80.0})
        control = profile({"producer_frame_ms": 120.0, "llrawproc_ms": 100.0, "llrawproc_dark_frame_ms": 20.0, "llrawproc_dual_iso_ms": 1.0, "llrawproc_other_ms": 79.0,
                           "llrawproc_publish_lock_ms": 10.0, "llrawproc_dualiso_refine_lock_ms": 10.0, "llrawproc_shared_lock_ms": 20.0})   # (r17: pass17 A1, see the r13 control; EXPORT-CDNG-TOTAL-CONTAINMENT-1: other = total 100 - the 21 ms of timed children, as dng.c:579-604 writes it)
        proc, got = evidence_cases([cdng_case(dualIsoExpected=True, profile=p, criteria=[]) for p in profiles + [refine, control]])
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        for i in range(len(profiles) + 1):
            with self.subTest(case=i):
                assert_containment_gates(self, got[i], "the disjoint stages")   # (EXPORT-CDNG-STAGE-CONTAINMENT-1: gating again)
        self.assertEqual(got[-1]["outcome"], "PASS", got[-1])
        self.assertEqual(got[-1]["containmentAdvisory"], [], got[-1])

    def test_r17_pass16_a1_disjoint_work_with_the_shared_lock_is_held_inside_its_parent(self) -> None:
        """adversary pass16 A1 (EXPORT-VENUE-LEG-1-OPEN-16-1): shared_lock (llrawproc.c :5142-5288, :5302-5376, :6731-6815 and the refine / publish adds) never meets dual_iso, chroma_smooth,
        vertical_stripes or pattern_noise, yet no group held them together: dual_iso 80 + shared_lock 80 + other 20 inside a 100 ms llrawproc read PASS (also with llrawproc_ms absent),
        raw_read 80 + dual_iso 1 + shared_lock 80 inside a 100 ms producer_frame read PASS, chroma_smooth 60 + shared_lock 60 inside a 100 ms llrawproc read PASS."""
        def profile(set_rows: dict, drop_total: bool = False) -> str:
            doc = json.loads(cdng_profile(30, dual_iso_ms=0.0))
            for r in doc["frames"]:
                for k in CDNG_STAGES:
                    if k not in ("writer_queue_wait_ms", "writer_completion_lag_ms", "disk_write_ms"):
                        r[k] = 0.0
                if drop_total:
                    r.pop("llrawproc_ms", None)
                r.update(set_rows)
            return json.dumps(doc)
        bad = [
            profile({"producer_frame_ms": 100.0, "llrawproc_ms": 100.0, "llrawproc_dual_iso_ms": 80.0, "llrawproc_shared_lock_ms": 80.0, "llrawproc_other_ms": 20.0}),
            profile({"producer_frame_ms": 100.0, "llrawproc_dual_iso_ms": 80.0, "llrawproc_shared_lock_ms": 80.0, "llrawproc_other_ms": 20.0}, drop_total=True),
            profile({"producer_frame_ms": 100.0, "raw_read_ms": 80.0, "llrawproc_dual_iso_ms": 1.0, "llrawproc_shared_lock_ms": 80.0}, drop_total=True),
            profile({"producer_frame_ms": 100.0, "llrawproc_ms": 100.0, "llrawproc_chroma_smooth_ms": 60.0, "llrawproc_shared_lock_ms": 60.0, "llrawproc_other_ms": 40.0}),
            # (the same class through the two other members the table derives: vertical_stripes and pattern_noise never meet shared_lock either)
            profile({"producer_frame_ms": 100.0, "llrawproc_ms": 100.0, "llrawproc_vertical_stripes_ms": 30.0, "llrawproc_pattern_noise_ms": 30.0, "llrawproc_dual_iso_ms": 10.0,
                     "llrawproc_shared_lock_ms": 50.0, "llrawproc_other_ms": 30.0}),
        ]
        controls = [
            # a real shape: shared_lock overlaps dark_frame / focus_pixels / bad_pixels (the first lock window holds them), and retains the refine and publish times
            profile({"producer_frame_ms": 110.0, "llrawproc_ms": 100.0, "llrawproc_dark_frame_ms": 40.0, "llrawproc_bad_pixels_ms": 20.0, "llrawproc_dual_iso_ms": 30.0,
                     "llrawproc_shared_lock_ms": 65.0, "llrawproc_dualiso_refine_lock_ms": 3.0, "llrawproc_publish_lock_ms": 2.0, "llrawproc_other_ms": 10.0}),
            profile({"producer_frame_ms": 100.0, "llrawproc_ms": 100.0, "llrawproc_dual_iso_ms": 50.0, "llrawproc_shared_lock_ms": 50.0, "llrawproc_other_ms": 50.0}),
            profile({"producer_frame_ms": 100.0, "raw_read_ms": 40.0, "llrawproc_dual_iso_ms": 30.0, "llrawproc_shared_lock_ms": 30.0}, drop_total=True),
        ]
        proc, got = evidence_cases([cdng_case(dualIsoExpected=True, profile=p, criteria=[]) for p in bad + controls])
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        for i in range(len(bad)):
            with self.subTest(case=i):
                assert_containment_gates(self, got[i], "the disjoint stages")   # (EXPORT-CDNG-STAGE-CONTAINMENT-1: gating again)
        for i in range(len(bad), len(bad) + len(controls)):
            with self.subTest(control=i):
                self.assertEqual(got[i]["outcome"], "PASS", got[i])
                self.assertEqual(got[i]["containmentAdvisory"], [], got[i])

    def test_r17_pass17_a1_the_lock_times_shared_lock_accumulates_are_inside_it(self) -> None:
        """adversary pass17 A1: llrawproc.c adds the refine and publish lock times to shared_lock (:6131, :6293, :7058), so each, and their disjoint sum, is inside it. refine 10 + publish 10
        beside a 0 ms shared_lock (the old r13 control) read PASS. The table's contains column derives the pairs and the group."""
        def profile(set_rows: dict) -> str:
            doc = json.loads(cdng_profile(30, dual_iso_ms=0.0))
            for r in doc["frames"]:
                for k in CDNG_STAGES:
                    if k not in ("writer_queue_wait_ms", "writer_completion_lag_ms", "disk_write_ms"):
                        r[k] = 0.0
                r.update(set_rows)
            return json.dumps(doc)
        base = {"producer_frame_ms": 120.0, "llrawproc_ms": 100.0, "llrawproc_dual_iso_ms": 30.0, "llrawproc_other_ms": 70.0}
        bad = [profile({**base, "llrawproc_dualiso_refine_lock_ms": 10.0, "llrawproc_publish_lock_ms": 10.0, "llrawproc_shared_lock_ms": 0.0}),   # the adversary's input
               profile({**base, "llrawproc_dualiso_refine_lock_ms": 30.0, "llrawproc_shared_lock_ms": 10.0}),                                     # one member above it
               profile({**base, "llrawproc_dualiso_refine_lock_ms": 10.0, "llrawproc_publish_lock_ms": 10.0, "llrawproc_shared_lock_ms": 15.0})]  # each below, the sum above
        control = profile({**base, "llrawproc_dualiso_refine_lock_ms": 10.0, "llrawproc_publish_lock_ms": 10.0, "llrawproc_shared_lock_ms": 25.0})
        # (adversary pass18 A1: llrawproc_other = total - the seven timed children, and the two lock times lie outside every child window, so they are inside it too)
        other_base = {"producer_frame_ms": 120.0, "llrawproc_ms": 100.0, "llrawproc_dual_iso_ms": 80.0, "llrawproc_shared_lock_ms": 20.0,
                      "llrawproc_dualiso_refine_lock_ms": 10.0, "llrawproc_publish_lock_ms": 10.0}
        bad += [profile({**other_base, "llrawproc_other_ms": 0.0}), profile({**other_base, "llrawproc_other_ms": 10.0})]   # the pass-18 input, both remainder values
        proc, got = evidence_cases([cdng_case(dualIsoExpected=True, profile=p, criteria=[]) for p in bad + [control]])
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        for i in range(len(bad)):
            with self.subTest(case=i):
                container = "llrawproc_shared_lock" if i < 3 else "llrawproc_other"
                # (EXPORT-CDNG-STAGE-CONTAINMENT-1: gating again; a group line and a contained-pair line both name "inside <container>")
                assert_containment_gates(self, got[i], f"inside {container}")
        self.assertEqual(got[-1]["outcome"], "PASS", got[-1])
        self.assertEqual(got[-1]["containmentAdvisory"], [], got[-1])

    def test_r17_every_disjoint_group_is_derived_from_the_stage_window_table(self) -> None:
        """CDNG-STAGE-WINDOW-TABLE-1: the groups the reader holds are every maximal pairwise-disjoint set of each parent's descendants in ExportCdngStageWindowTable, recomputed here from the
        table alone (no shared code), so a sixth member cannot be hand-missed; and the table names every CDNG producer stage plus the llrawproc total, so a new timer cannot be left out of it."""
        proc, got = run_pwsh_json(f"Import-Module '{DV / 'DualVenueRunner.psm1'}' -Force\n"
                                  "& (Get-Module DualVenueRunner) { [ordered]@{ table = @($script:ExportCdngStageWindowTable); stages = @($script:ExportCdngProducerStages); "
                                  "groups = @(foreach ($g in $script:ExportCdngSumGroups) { [ordered]@{ members = @($g[0]); parent = [string]$g[1] } }); "
                                  "pairs = @(foreach ($p in $script:ExportCdngContainedPairs) { , @($p) }) } } | ConvertTo-Json -Compress -Depth 6")
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        rows = {r["name"]: r for r in got["table"]}
        self.assertEqual(set(rows), set(got["stages"]) | {"llrawproc"})
        rng = re.compile(r"^([^:#]+):(\d+)-(\d+)$")

        def meet(a: list, b: list) -> bool:
            for x in a:
                for y in b:
                    if x == y:
                        return True
                    mx, my = rng.match(x), rng.match(y)
                    if mx and my and mx.group(1) == my.group(1) and int(mx.group(2)) <= int(my.group(3)) and int(my.group(2)) <= int(mx.group(3)):
                        return True
            return False

        def lines(w: list) -> set:
            out = set()
            for x in w:
                m = rng.match(x)
                out |= {(m.group(1), n) for n in range(int(m.group(2)), int(m.group(3)) + 1)} if m else {x}
            return out

        def sib_overlap(x: str, y: str) -> bool:
            for rem, sib in ((rows[x], rows[y]), (rows[y], rows[x])):
                if rem.get("remainderOf"):
                    if sib["name"] in rem["remainderOf"]:
                        return False
                    covered = set().union(*(lines(rows[s]["windows"] or []) for s in rem["remainderOf"]))
                    return bool(lines(sib["windows"] or []) - covered)
            return meet(rows[x]["windows"] or [], rows[y]["windows"] or [])

        def chain(n: str) -> list:
            out = [n]
            while out[-1] in rows:
                out.append(rows[out[-1]]["parent"])
            return out

        @functools.lru_cache(maxsize=None)
        def overlap(x: str, y: str) -> bool:
            cx, cy = chain(x), chain(y)
            if y in cx or x in cy:
                return True
            for u in cx:
                for v in cy:
                    if u in rows and v in rows and rows[u]["parent"] == rows[v]["parent"]:
                        return sib_overlap(u, v)
            return True

        expected = set()
        containers = {n: list(r["contains"]) for n, r in rows.items() if r.get("contains")}   # (pass17 A1: a row that accumulates others contains them)
        for n, r in rows.items():   # (pass18 A1: a remainder contains every sibling that accrues on no line of the rows it is the remainder of)
            if r.get("remainderOf"):
                covered = [w for s in r["remainderOf"] for w in (rows[s]["windows"] or [])]
                inside = [m for m, s in rows.items() if s["parent"] == r["parent"] and m != n and m not in r["remainderOf"] and s["windows"] and not meet(s["windows"], covered)]
                containers[n] = containers.get(n, []) + [m for m in inside if m not in containers.get(n, [])]
        for parent in {r["parent"] for r in rows.values()} | set(containers):
            desc = list(containers[parent]) if parent in containers else [n for n in rows if parent in chain(n)[1:]]
            nbr = {v: {w for w in desc if w != v and not overlap(v, w)} for v in desc}
            best: list[set] = []

            def bk(r: set, p: set, x: set) -> None:   # Bron-Kerbosch with a pivot over the disjointness graph
                if not p and not x:
                    best.append(r)
                    return
                pivot = max(p | x, key=lambda u: len(p & nbr[u]))
                for v in list(p - nbr[pivot]):
                    bk(r | {v}, p & nbr[v], x & nbr[v])
                    p = p - {v}
                    x = x | {v}
            bk(set(), set(desc), set())
            for c in best:
                self.assertFalse(any(v not in c and c <= nbr[v] for v in desc), (parent, sorted(c)))   # maximal
                if len(c) >= 2:
                    expected.add((frozenset(c), parent))
        derived = {(frozenset(g["members"]), g["parent"]) for g in got["groups"]}
        self.assertEqual(derived, expected)
        self.assertEqual({tuple(p) for p in got["pairs"]}, {(m, n) for n, ms in containers.items() for m in ms})
        self.assertIn((frozenset({"llrawproc_dualiso_refine_lock", "llrawproc_publish_lock"}), "llrawproc_shared_lock"), derived)
        self.assertIn((frozenset({"llrawproc_dualiso_refine_lock", "llrawproc_publish_lock"}), "llrawproc_other"), derived)
        # (the pass16 A1 member is in a derived group, and so is every earlier round's)
        # (EXPORT-CDNG-STAGE-CONTAINMENT-1: pre_dualiso_fix has no export window, so it meets no row and joins every maximal group; r17 key3 B1's pair is held)
        self.assertIn((frozenset({"llrawproc_vertical_stripes", "llrawproc_pattern_noise", "llrawproc_dual_iso", "llrawproc_chroma_smooth", "llrawproc_shared_lock",
                                  "llrawproc_pre_dualiso_fix"}), "llrawproc"), derived)
        self.assertTrue(all("llrawproc_pre_dualiso_fix" in g["members"] for g in got["groups"] if g["parent"] in ("llrawproc", "producer_frame") and "llrawproc" not in g["members"]),
                        got["groups"])   # (a group holding the llrawproc TOTAL holds none of its children)

    def test_the_export_threshold_is_a_number_in_range_in_the_shape(self) -> None:
        """adversary r2 pass 2 A6: generatorArgs.cpuQuiescenceThresholdPercent is refused by the shape unless it is a number in (0, 100]; an object / bool / string
        passed the shape and threw at the generator's double cast after a lease was spent."""
        base = leg(EXPORT_LEGS[0])
        values = [{}, True, "20", [20], -1, 0, 100.5, None]
        cases = []
        for v in values:
            s = json.loads(json.dumps(base))
            s["generatorArgs"]["cpuQuiescenceThresholdPercent"] = v
            cases.append({"name": repr(v), "spec": s})
        for v in (0.05, 20, 100):
            s = json.loads(json.dumps(base))
            s["generatorArgs"]["cpuQuiescenceThresholdPercent"] = v
            cases.append({"name": "ok-" + repr(v), "spec": s})
        with tempfile.TemporaryDirectory() as d:
            path = Path(d) / "c.json"
            path.write_text(json.dumps(cases), encoding="utf-8")
            proc, got = run_pwsh_json("$cases = Get-Content -Raw -LiteralPath $env:C -Encoding utf8 | ConvertFrom-Json\n"
                                      "@($cases | ForEach-Object { [ordered]@{ name = $_.name; r = (Get-DvLegSpecShapeRefusal -Spec $_.spec) } }) | ConvertTo-Json -Compress -AsArray", C=str(path))
        self.assertIsNotNone(got, proc.stdout + proc.stderr)
        for case, row_ in zip(cases, got):
            with self.subTest(case=case["name"]):
                if case["name"].startswith("ok-"):
                    self.assertIsNone(row_["r"], row_)
                else:
                    self.assertIsNotNone(row_["r"], row_)


@requires_windows_pwsh
class ExportRenderPipeTimingTests(unittest.TestCase):
    """EXPORT-RENDER-PIPE-TIMING-1: the rendered (ProRes) export emits llrawproc_dual_iso and export_pipe_write (export_scale when scaled) per frame and export_pipe_drain and
    export_verify once per clip, under MLVAPP_STAGE_TIMING only. The judge reads them: a ProRes leg gains dualIsoClassAgrees (mirroring the CDNG profile's
    llrawproc_dual_iso_ms rule) and renderPipeTimed, and untimedPerFrameMs no longer counts the pipe, drain and verify. A log from an older build keeps its old reading."""

    SHIPPED = [{"metric": "framesExported", "op": "eq", "value": 30}, {"metric": "exportFramesFailed", "op": "eq", "value": 0},
               {"metric": "stageFramesSeen", "op": "eq", "value": 30}] + [dict(c) for c in PIPE_CRITERIA]

    def case(self, stage: str, **over) -> dict:
        c = prores_case(dualIsoExpected=True, stage=stage, criteria=self.SHIPPED)
        c.update(over)
        return c

    def test_r1_a_log_without_the_new_stages_is_never_pass_under_the_new_criteria(self) -> None:
        proc, got = evidence_cases([self.case(stage_log(30)), self.case(stage_log(30), dualIsoExpected=False)])
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        for g in got:
            self.assertNotEqual(g["outcome"], "PASS", g)
            m = g["metrics"]
            self.assertIsNone(m["dualIsoClassAgrees"], g)
            self.assertIsNone(m["renderPipeTimed"], g)
            self.assertIn("a build before EXPORT-RENDER-PIPE-TIMING-1", m["dualIsoClassAgreesCouldNotCheck"])
            self.assertIn("a build before EXPORT-RENDER-PIPE-TIMING-1", m["renderPipeTimedCouldNotCheck"])
            self.assertEqual(g["problems"], [], "an older build's log raises no new problem: the criteria, not the reader, refuse it")

    def test_r2_a_log_with_the_new_stages_passes_and_untimed_is_the_batch_wall_less_the_timed_work(self) -> None:
        proc, got = evidence_cases([self.case(piped_stage_log(30))])
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        g = got[0]
        # (r3, adversary A2 on c2da7e24: the log is clean and every other shipped criterion is met, but a dual-ISO time above 0 is an attempt, so the class is the typed
        # UNKNOWN and the shipped dual-ISO criterion FAILs: KNOWN GAP until EXPORT-RENDER-DUALISO-APPLIED-SIGNAL-1)
        assert_clean_but_dual_iso_unknown(self, g)
        m, st = g["metrics"], g["stages"]
        self.assertIsNone(m["dualIsoClassAgrees"])
        self.assertIsNone(m["dualIsoActiveFrames"])
        self.assertIs(m["renderPipeTimed"], True)
        self.assertTrue(m["dualIsoClassAgreesCouldNotCheck"].startswith(DUALISO_UNKNOWN), m)
        self.assertNotIn("renderPipeTimedCouldNotCheck", m)
        # batch wall 20 s / 30 frames, less processed16_total 56 + export_pipe_write 10 + (drain 100 + verify 200) / 30 frames
        self.assertAlmostEqual(st["untimedPerFrameMs"], 20000.0 / 30.0 - (56.0 + 10.0 + 300.0 / 30.0), places=3)
        self.assertAlmostEqual(st["untimedPerFrameMs"], 590.666667, places=3)
        # (the card's list said "probe"; the decode / ffprobe / ffmpeg-dump probes run inside the timed export_verify block, BatchRunner.cpp verify section, so what stays
        # untimed is the work before the first frame and the publish)
        for name in ("clip open", "receipt apply", "ffmpeg start", "publish"):
            self.assertIn(name, st["untimed"])
        self.assertIn("export_verify", st["untimed"])
        self.assertAlmostEqual(st["rows"]["llrawproc_dual_iso"]["meanMs"], 30.0)
        self.assertAlmostEqual(st["rows"]["export_pipe_write"]["meanMs"], 10.0)
        self.assertAlmostEqual(st["clipRows"]["export_pipe_drain"]["meanMs"], 100.0)
        self.assertAlmostEqual(st["clipRows"]["export_verify"]["meanMs"], 200.0)
        self.assertEqual(st["largestStage"], "debayered_frame", "largestStage stays a share of processed16_total's top-level children")
        self.assertIsNone(st["rows"]["export_pipe_write"]["share"], "the pipe write is not inside processed16_total, so it is no share of it")
        # scaled: export_scale per frame is counted too
        proc, got = evidence_cases([self.case(piped_stage_log(30, scale_ms=6.0), batch=batch_log(30, verified=30, scaled=True))])
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        assert_clean_but_dual_iso_unknown(self, got[0])
        self.assertAlmostEqual(got[0]["stages"]["untimedPerFrameMs"], 20000.0 / 30.0 - (56.0 + 6.0 + 10.0 + 10.0), places=3)

    def test_r3_no_dual_iso_on_a_dual_iso_leg_is_a_clip_class_mismatch(self) -> None:
        proc, got = evidence_cases([self.case(piped_stage_log(30, dual_iso_ms=0.0)), self.case(piped_stage_log(30), dualIsoExpected=False),
                                    self.case(piped_stage_log(30, dual_iso_ms=0.0), dualIsoExpected=False)])
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        for g in got[:2]:
            self.assertEqual(g["outcome"], "INVALID", g)
            self.assertIn("CLIP_CLASS_MISMATCH", g["detail"])
            self.assertTrue(g["classMismatch"])
            self.assertIs(g["metrics"]["dualIsoClassAgrees"], False)
        self.assertEqual(got[0]["metrics"]["dualIsoActiveFrames"], 0)
        # (r5, sol r4 B8 forced companion: 0.000 on every frame is a ROUNDED figure, so on a no-dual-ISO leg it cannot show that no attempt ran: the typed UNKNOWN, never
        # agreement, and no class mismatch either)
        self.assertIsNone(got[2]["metrics"]["dualIsoClassAgrees"], got[2])
        self.assertFalse(got[2]["classMismatch"], got[2])
        self.assertIn(DUALISO_UNKNOWN, got[2]["metrics"]["dualIsoClassAgreesCouldNotCheck"], got[2])
        self.assertEqual(got[2]["problems"], [], got[2])

    def test_r4_a_dual_iso_figure_longer_than_its_llrawproc_is_a_containment_problem(self) -> None:
        proc, got = evidence_cases([self.case(piped_stage_log(30, dual_iso_ms=35.0, llrawproc_ms=20.0)), self.case(piped_stage_log(30, dual_iso_ms=20.0, llrawproc_ms=20.0))])
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        self.assertEqual(got[0]["outcome"], "INVALID", got[0])
        self.assertTrue(any("EXPORT_STAGE_CONTAINMENT_MISMATCH" in p and "llrawproc_dual_iso" in p for p in got[0]["problems"]), got[0])
        assert_clean_but_dual_iso_unknown(self, got[1])

    def test_r5_a_clip_stage_recorded_twice_or_on_another_frame_is_typed(self) -> None:
        moved = piped_stage_log(30).replace("frame=29 stage=export_verify", "frame=3 stage=export_verify")
        proc, got = evidence_cases([self.case(piped_stage_log(30, drain_count=2)), self.case(piped_stage_log(30, verify_count=3)), self.case(moved, criteria=[])])
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        for g, stage in ((got[0], "export_pipe_drain"), (got[1], "export_verify")):
            self.assertEqual(g["outcome"], "INVALID", g)
            self.assertTrue(any(p.startswith("EXPORT_RECORD_INVALID") and stage in p and "exactly once" in p for p in g["problems"]), g)
        self.assertEqual(got[2]["outcome"], "INVALID", got[2])
        self.assertTrue(any(p.startswith("EXPORT_STAGE_WINDOW_MISMATCH") and "export_verify" in p for p in got[2]["problems"]), got[2])

    def test_r6_a_per_frame_pipe_stage_on_a_subset_of_frames_is_a_window_mismatch(self) -> None:
        cases = [self.case(piped_stage_log(30, pipe_frames=range(15))), self.case(piped_stage_log(30, pipe_frames=range(15)), criteria=[]),
                 self.case(piped_stage_log(30, scale_ms=4.0).replace("frame=7 stage=export_scale ms=4.000\n", ""), batch=batch_log(30, verified=30, scaled=True), criteria=[])]
        proc, got = evidence_cases(cases)
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        for g in got:
            self.assertEqual(g["outcome"], "INVALID", g)
            self.assertTrue(any(p.startswith("EXPORT_STAGE_WINDOW_MISMATCH") for p in g["problems"]), g)
        self.assertIs(got[1]["metrics"]["renderPipeTimed"], False)

    def test_r6b_a_pipe_timed_on_every_frame_without_its_drain_or_verify_is_not_render_pipe_timed(self) -> None:
        proc, got = evidence_cases([self.case(piped_stage_log(30, drain_count=0)), self.case(piped_stage_log(30, verify_count=0))])
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        for g in got:
            self.assertIs(g["metrics"]["renderPipeTimed"], False, g)
            self.assertNotEqual(g["outcome"], "PASS", g)

    def test_r6c_the_pipe_and_clip_stages_are_held_inside_the_batch_wall(self) -> None:
        # 30 frames, a 2.0 s wall = 66.7 ms per frame; processed16_total 56 fits alone, 56 + a 40 ms pipe write does not
        proc, got = evidence_cases([self.case(piped_stage_log(30, pipe_ms=40.0, drain_ms=1.0, verify_ms=1.0), batch=batch_log(30, verified=30, elapsed=2.0), criteria=[]),
                                    self.case(piped_stage_log(30, pipe_ms=1.0, drain_ms=1.0, verify_ms=900.0), batch=batch_log(30, verified=30, elapsed=2.0), criteria=[]),
                                    self.case(piped_stage_log(30, pipe_ms=1.0, drain_ms=1.0, verify_ms=1.0), batch=batch_log(30, verified=30, elapsed=2.0), criteria=[])])
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        for g in got[:2]:
            self.assertEqual(g["outcome"], "INVALID", g)
            self.assertTrue(any("EXPORT_STAGE_CONTAINMENT_MISMATCH" in p and "batch_wall_per_frame" in p for p in g["problems"]), g)
        self.assertEqual(got[2]["outcome"], "PASS", got[2])

    def test_r7_back_compat_todays_log_and_criteria_read_exactly_as_before(self) -> None:
        proc, got = evidence_cases([prores_case(), prores_case(dualIsoExpected=True), prores_case(criteria=[])])
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        for g in got:
            self.assertEqual(g["outcome"], "PASS", g)
            self.assertEqual(g["problems"], [], g)
            self.assertFalse(g["classMismatch"], g)
            st = g["stages"]
            self.assertAlmostEqual(st["untimedPerFrameMs"], 20000.0 / 30.0 - 56.0, places=3)
            self.assertEqual(st["largestStage"], "debayered_frame")
            self.assertIsNone(g["metrics"]["dualIsoActiveFrames"])

    def test_adversary_r1_a1_the_dual_iso_leaf_stands_in_for_an_unpublished_llrawproc_in_every_sum_group(self) -> None:
        """adversary r1 A1 (00a7cf09): with llrawproc unpublished, llrawproc_dual_iso joined no disjoint group, so raw_uint16 30 + dual-ISO 30 (60 ms of disjoint work) inside a
        40 ms debayered_frame read PASS. The dual-ISO leaf takes llrawproc's place in every group that holds llrawproc (inside debayered_frame and, without it, the denominator)."""
        def log(rows: tuple) -> str:
            per = "".join(f"[mlv-stage-timing] frame={i} stage={s} ms={ms:.3f}\n" for i in range(480) for s, ms in rows)
            return per + "[mlv-stage-timing] frame=479 stage=export_pipe_drain ms=100.000\n[mlv-stage-timing] frame=479 stage=export_verify ms=200.000\n"
        finding = (("raw_uint16", 30.0), ("llrawproc_dual_iso", 30.0), ("debayered_frame", 40.0), ("processing", 15.0), ("processed16_total", 56.0), ("export_pipe_write", 10.0))
        no_debayer = (("raw_uint16", 30.0), ("llrawproc_dual_iso", 30.0), ("processing", 15.0), ("processed16_total", 56.0), ("export_pipe_write", 10.0))
        control = (("raw_uint16", 9.0), ("llrawproc_dual_iso", 30.0), ("debayered_frame", 40.0), ("processing", 15.0), ("processed16_total", 56.0), ("export_pipe_write", 10.0))
        shipped = leg("m16-1243-export-prores")["criteria"]["acceptance"]["cpu"]
        cases = [prores_case(maxFrames=480, dualIsoExpected=True, stage=log(rows), batch=batch_log(480, verified=480, elapsed=60.0), criteria=shipped) for rows in (finding, no_debayer, control)]
        proc, got = evidence_cases(cases)
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        for g in got[:2]:
            self.assertEqual(g["outcome"], "INVALID", g)
            self.assertTrue(any("EXPORT_STAGE_CONTAINMENT_MISMATCH" in p and "the disjoint stages" in p and "llrawproc_dual_iso" in p for p in g["problems"]), g)
        assert_clean_but_dual_iso_unknown(self, got[2])

    @staticmethod
    def rows_log(rows: tuple, frames: int = 480) -> str:
        per = "".join(f"[mlv-stage-timing] frame={i} stage={s} ms={ms:.3f}\n" for i in range(frames) for s, ms in rows)
        return per + f"[mlv-stage-timing] frame={frames - 1} stage=export_pipe_drain ms=100.000\n[mlv-stage-timing] frame={frames - 1} stage=export_verify ms=200.000\n"

    def big(self, stage: str, frames: int = 480, **over) -> dict:
        c = prores_case(maxFrames=frames, dualIsoExpected=True, stage=stage, batch=batch_log(frames, verified=frames, elapsed=60.0),
                        criteria=leg("m16-1243-export-prores")["criteria"]["acceptance"]["cpu"])
        c.update(over)
        return c

    def test_adversary_r1f2_a1_the_dual_iso_twin_group_is_not_judged_when_llrawproc_is_published(self) -> None:
        """adversary A1 on 33f7a05a: the derived twin (raw_uint16 + llrawproc_dual_iso inside debayered_frame) fired beside a published llrawproc, where the dual-ISO figure is
        INSIDE llrawproc and the real group already holds it: raw 23 + llrawproc 20 + dual-ISO 20.001 inside a 40 ms debayered_frame read INVALID. The twin stands in only for an
        llrawproc the run did not publish."""
        rows = (("raw_uint16", 23.0), ("llrawproc", 20.0), ("llrawproc_dual_iso", 20.001), ("debayered_frame", 40.0), ("processing", 15.0), ("processed16_total", 56.0),
                ("export_pipe_write", 10.0))
        proc, got = evidence_cases([self.big(self.rows_log(rows))])
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        assert_clean_but_dual_iso_unknown(self, got[0])

    def test_adversary_r1f2_a3_the_render_start_scaled_flag_decides_whether_export_scale_is_owed(self) -> None:
        """adversary A3 on 33f7a05a: the reader never read RENDER_START, so a scaled plan with no export_scale (its residual 6 ms high) and an unscaled plan carrying export_scale
        (6 ms subtracted for work it declared none of) both read PASS. A build of this card declares scaled= and times export_scale on every frame exactly when it is true."""
        def batch(scaled: bool, src: str, out: str) -> str:
            # (r5, sol r4 B3 forced companion: the verified dimensions are the declared output's, as the producer's RENDER_VERIFIED prints outWidth x outHeight)
            return batch_log(480, verified=480, elapsed=60.0, scaled=None).replace(" dimensions=1x1 ", f" dimensions={out} ").replace(
                "[BATCH] RENDER_VERIFIED", f"[BATCH] RENDER_START view-0 codec=prores container=mov source={src} output={out} scaled={'true' if scaled else 'false'} fps=24 "
                                           "frames=480 cutIn=1 cutOut=480 out=view-0.mov\n[BATCH] RENDER_VERIFIED", 1)
        scaled_log = piped_stage_log(480, scale_ms=6.0)
        no_scale = "".join(l + "\n" for l in scaled_log.splitlines() if "stage=export_scale " not in l)
        cases = [self.big(no_scale, batch=batch(True, "1920x1080", "1920x1440")), self.big(scaled_log, batch=batch(False, "1920x1080", "1920x1080")),
                 self.big(scaled_log, batch=batch(True, "1920x1080", "1920x1440")), self.big(no_scale, batch=batch(False, "1920x1080", "1920x1080")),
                 self.big(scaled_log, batch=batch_log(480, verified=480, elapsed=60.0, scaled=None))]
        proc, got = evidence_cases(cases)
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        for g in got[:2]:
            self.assertEqual(g["outcome"], "INVALID", g)
            self.assertTrue(any("export_scale" in p and "scaled=" in p for p in g["problems"]), g)
        for g in got[2:4]:
            assert_clean_but_dual_iso_unknown(self, g)
        self.assertAlmostEqual(got[2]["stages"]["untimedPerFrameMs"], 125.0 - (56.0 + 6.0 + 10.0 + 300.0 / 480.0), places=3)
        self.assertEqual(got[4]["outcome"], "INVALID", got[4])
        self.assertTrue(any("RENDER_START" in p for p in got[4]["problems"]), got[4])

    def test_adversary_r1f2_a4_a_per_frame_stage_recorded_twice_on_one_frame_is_invalid(self) -> None:
        """adversary A4 on 33f7a05a: per-frame records were SUMMED, so every export_pipe_write (or export_scale) repeated once doubled the subtracted work and still read PASS, and a
        dual-ISO 0.000 row beside a 30.000 row on one frame read as an active frame. The producer notes each once per frame (llrawproc_dual_iso once per llrawproc record)."""
        base = piped_stage_log(480)
        dup_pipe = "".join(l + "\n" + (l + "\n" if "stage=export_pipe_write " in l else "") for l in base.splitlines())
        scaled = piped_stage_log(480, scale_ms=6.0)
        dup_scale = "".join(l + "\n" + (l + "\n" if "stage=export_scale " in l else "") for l in scaled.splitlines())
        zero = piped_stage_log(480, dual_iso_ms=0.0)
        dup_dual = "".join(l + "\n" + (l.replace("ms=0.000", "ms=30.000") + "\n" if "stage=llrawproc_dual_iso " in l else "") for l in zero.splitlines())
        sb = batch_log(480, verified=480, elapsed=60.0, scaled=True)
        proc, got = evidence_cases([self.big(dup_pipe), self.big(dup_scale, batch=sb), self.big(dup_dual), self.big(base)])
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        for g, stage in zip(got[:3], ("export_pipe_write", "export_scale", "llrawproc_dual_iso")):
            self.assertEqual(g["outcome"], "INVALID", g)
            self.assertTrue(any(p.startswith("EXPORT_RECORD_INVALID") and stage in p and "per frame" in p for p in g["problems"]), (stage, g))
        assert_clean_but_dual_iso_unknown(self, got[3])

    def test_adversary_r1f2_a5_a_log_with_some_of_this_cards_stages_is_an_incomplete_capture_not_an_older_build_or_a_fail(self) -> None:
        """adversary A5 on 33f7a05a: a log that carries this card's pipe stages but no dual-ISO row kept the older-build reason, and one missing its drain (or verify) read a
        product FAIL with no problem. Any of this card's stages is proof the build emits them all, so a missing one is an incomplete capture: INVALID, naming it."""
        proc, got = evidence_cases([self.big(piped_stage_log(480, dual_iso=False)), self.big(piped_stage_log(480, drain_count=0)), self.big(piped_stage_log(480, verify_count=0)),
                                    self.big(piped_stage_log(480).replace("stage=export_pipe_write", "stage=other_stage")),
                                    self.big(stage_log(480) + "".join(f"[mlv-stage-timing] frame={i} stage=llrawproc_dual_iso ms=5.000\n" for i in range(480)))])
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        for g, stage in zip(got, ("llrawproc_dual_iso", "export_pipe_drain", "export_verify", "export_pipe_write", "export_pipe_write")):
            self.assertEqual(g["outcome"], "INVALID", g)
            self.assertTrue(any(p.startswith("EXPORT_PROFILE_ABSENT") and stage in p and "incomplete" in p for p in g["problems"]), (stage, g))
            self.assertNotIn("a build before EXPORT-RENDER-PIPE-TIMING-1", json.dumps(g["metrics"]), g)
        self.assertIs(got[1]["metrics"]["renderPipeTimed"], False)

    def test_adversary_r1f2_a7_distinguish_a_frame_whose_raw_read_failed_carries_no_llrawproc_either_and_is_invalid(self) -> None:
        """adversary A7 on 33f7a05a (DISTINGUISH): a raw-read failure returns before llrawproc runs, so that frame carries neither llrawproc nor llrawproc_dual_iso while
        processed16_total is still timed. The base judge already holds llrawproc to processed16_total's frames, so the run is EXPORT_STAGE_WINDOW_MISMATCH: INVALID, never a
        PASS with a dual-ISO class read from 479 of 480 frames."""
        log = "".join(l + "\n" for l in piped_stage_log(480).splitlines() if not (l.startswith("[mlv-stage-timing] frame=17 stage=llrawproc")))
        proc, got = evidence_cases([self.big(log)])
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        self.assertEqual(got[0]["outcome"], "INVALID", got[0])
        self.assertTrue(any(p.startswith("EXPORT_STAGE_WINDOW_MISMATCH") and "llrawproc" in p for p in got[0]["problems"]), got[0])
        self.assertIsNone(got[0]["metrics"]["dualIsoClassAgrees"], got[0])

    # --- r2: adversary pass 3 on a6f48506 (A1-A6, advisory A8). The control is the adversary's own: 480 frames, cutIn=1 cutOut=480, the shipped acceptance criteria.
    CTL_START = ("[BATCH] RENDER_START view-0 codec=prores container=mov source=1920x1080 output=1920x1080 scaled=false fps=24 frames=480 cutIn=1 cutOut=480 "
                 "out=view-0.mov")

    @classmethod
    def ctl_batch(cls, start: str | None = None, verified_clip: str = "view-0", order: tuple = ("start", "verified", "done")) -> str:
        # (r6, sol r5 B3 forced companion: RENDER_VERIFIED carries the producer's required fields through dimensions=, which is the declared output's)
        start = cls.CTL_START if start is None else start
        out = re.search(r" output=(\S+)", start)
        lines = {"start": start, "verified": verified_line(480, out.group(1) if out else "1920x1080", clip=verified_clip),
                 "done": "[BATCH] DONE view-0 exported=480 skipped=0 elapsed=60.0"}
        return "\n".join(lines[k] for k in order) + "\n"

    def ctl(self, stage: str | None = None, **over) -> dict:
        c = self.big(piped_stage_log(480) if stage is None else stage, batch=self.ctl_batch())
        c.update(over)
        return c

    @staticmethod
    def head_sha() -> str:
        import subprocess
        return subprocess.run(["git", "-C", str(ROOT), "rev-parse", "HEAD"], capture_output=True, text=True, check=True).stdout.strip()

    def test_adversary_r2_a1_the_legacy_shape_reads_zero_or_one_new_stage_under_strict_mode_and_stop(self) -> None:
        """adversary A1 on a6f48506 (blocker): -LegacyRenderShape read .Count on a bare filter result, which under the module's Set-StrictMode -Version Latest throws
        PropertyNotFoundStrict for zero or one matching stage. Called directly with ErrorActionPreference Stop, both must return: zero new stages -> the base shape (no
        renderPipeTimed), one new stage -> this card's shape (and the incomplete capture typed)."""
        one = stage_log(30) + "".join(f"[mlv-stage-timing] frame={i} stage=export_pipe_write ms=1.000\n" for i in range(30))
        with tempfile.TemporaryDirectory() as d:
            path = Path(d) / "cases.json"
            path.write_text(json.dumps([prores_case(dualIsoExpected=True, stage=stage_log(30)), prores_case(dualIsoExpected=True, stage=one)]), encoding="utf-8")
            proc, got = run_pwsh_json("$ErrorActionPreference = 'Stop'\n$cases = Get-Content -Raw -LiteralPath $env:DVE_CASES -Encoding utf8 | ConvertFrom-Json\n"
                                      f"@($cases | ForEach-Object {{ $c = $_; try {{ $e = {EVIDENCE_CALL} -LegacyRenderShape; "
                                      "[ordered]@{ threw = $null; metrics = $e.metrics; problems = @($e.problems) } } catch { [ordered]@{ threw = [string]$_.FullyQualifiedErrorId } } }) "
                                      "| ConvertTo-Json -Compress -Depth 8 -AsArray", DVE_CASES=str(path))
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        for g in got:
            self.assertIsNone(g["threw"], g)
        self.assertNotIn("renderPipeTimed", got[0]["metrics"], "zero new stages: the base reader's shape")
        self.assertEqual(got[0]["problems"], [], got[0])
        self.assertIn("renderPipeTimed", got[1]["metrics"], "one new stage: this card's shape, never the base one")
        self.assertTrue(any(p.startswith("EXPORT_PROFILE_ABSENT") and "incomplete" in p for p in got[1]["problems"]), got[1])

    def test_adversary_r2_a2_render_start_is_read_whole_for_dones_clip(self) -> None:
        """adversary A2 on a6f48506: the first scaled= token of any RENDER_START line was the declaration, so a conflicting second scaled=, a line cut short after scaled= and
        another clip's line all read PASS. The line is read whole, in the producer's field order, for the clip DONE names."""
        conflict = self.CTL_START.replace("output=1920x1080 scaled=false", "output=1920x1440 scaled=false scaled=true")
        foreign = self.CTL_START.replace("RENDER_START view-0", "RENDER_START view-1")
        cut = self.CTL_START.split(" fps=")[0]
        doubled = self.CTL_START.replace(" out=view-0.mov", " cutIn=1 out=view-0.mov")
        cases = [self.ctl(batch=self.ctl_batch(s)) for s in (conflict, foreign, cut, doubled)] + [self.ctl()]
        proc, got = evidence_cases(cases)
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        for g in got[:4]:
            self.assertEqual(g["outcome"], "INVALID", g)
            self.assertTrue(any("RENDER_START" in p for p in g["problems"]), g)
        self.assertTrue(any("view-1" in p and "DONE" in p for p in got[1]["problems"]), got[1])
        assert_clean_but_dual_iso_unknown(self, got[4])

    @staticmethod
    def shift(log: str, by: int) -> str:
        return re.sub(r"frame=(\d+)", lambda m: f"frame={int(m.group(1)) + by}", log)

    def test_adversary_r2_a3_the_frame_window_is_the_declared_cut_not_the_log(self) -> None:
        """adversary A3 on a6f48506: the window came from the stage log itself, so frames 1..480 under cutIn=1 cutOut=480 read PASS (the producer's loop, BatchRunner.cpp:541,
        times frames cutIn-1 .. cutOut-1 only), and a one-frame cut timed on frame 999999999999 read no problem. The control: a cut that starts at 5 is timed on 4..483."""
        rows = (("raw_uint16", 9.0), ("llrawproc", 31.0), ("llrawproc_dual_iso", 30.0), ("debayered_frame", 40.0), ("processing", 15.0), ("processed16_total", 56.0), ("export_pipe_write", 10.0))
        one = "".join(f"[mlv-stage-timing] frame=999999999999 stage={s} ms={ms:.3f}\n" for s, ms in rows)
        one += "[mlv-stage-timing] frame=999999999999 stage=export_pipe_drain ms=1.000\n[mlv-stage-timing] frame=999999999999 stage=export_verify ms=1.000\n"
        one_batch = ("[BATCH] RENDER_START view-0 codec=prores container=mov source=1x1 output=1x1 scaled=false fps=24 frames=1 cutIn=1 cutOut=1 out=view-0.mov\n"
                     f"{verified_line(1, '1x1')}\n[BATCH] DONE view-0 exported=1 skipped=0 elapsed=1.0\n")
        at5 =self.CTL_START.replace("cutIn=1 cutOut=480", "cutIn=5 cutOut=484")
        cases = [self.ctl(self.shift(piped_stage_log(480), 1)), prores_case(maxFrames=1, dualIsoExpected=True, stage=one, batch=one_batch, criteria=[]),
                 self.ctl(self.shift(piped_stage_log(480), 4), batch=self.ctl_batch(at5)), self.ctl(piped_stage_log(480), batch=self.ctl_batch(at5))]
        proc, got = evidence_cases(cases)
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        for g in (got[0], got[1], got[3]):
            self.assertEqual(g["outcome"], "INVALID", g)
            self.assertTrue(any(p.startswith("EXPORT_STAGE_WINDOW_MISMATCH") and "cutIn" in p for p in g["problems"]), g)
        assert_clean_but_dual_iso_unknown(self, got[2])

    def test_adversary_r2_a4_each_dual_iso_record_pairs_with_the_llrawproc_run_it_follows(self) -> None:
        """adversary A4 on a6f48506: per-frame sums lost the pairing, so llrawproc 0 / dual-ISO 30 then llrawproc 31 / dual-ISO 0 on every frame summed to 31 / 30 and read all
        480 frames active. Each dual-ISO record is the one right after an llrawproc record of its frame, inside that run. Controls: the producer's order, and a figure inside the slack."""
        base = piped_stage_log(480)
        def swap(line: str) -> str:
            if " stage=llrawproc ms=" in line:
                f = line.split("frame=")[1].split(" ")[0]
                return (f"[mlv-stage-timing] frame={f} stage=llrawproc ms=0.000\n[mlv-stage-timing] frame={f} stage=llrawproc_dual_iso ms=30.000\n"
                        f"[mlv-stage-timing] frame={f} stage=llrawproc ms=31.000\n[mlv-stage-timing] frame={f} stage=llrawproc_dual_iso ms=0.000\n")
            return "" if " stage=llrawproc_dual_iso " in line else line + "\n"
        finding = "".join(swap(l) for l in base.splitlines())
        lines = base.splitlines()
        moved = [l for l in lines if " stage=llrawproc_dual_iso " not in l]
        moved = "\n".join(moved[:-2] + [l for l in lines if " stage=llrawproc_dual_iso " in l] + moved[-2:]) + "\n"
        proc, got = evidence_cases([self.ctl(finding), self.ctl(moved), self.ctl(), self.ctl(piped_stage_log(480, dual_iso_ms=31.0, llrawproc_ms=30.0))])
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        for g in got[:2]:
            self.assertEqual(g["outcome"], "INVALID", g)
            self.assertTrue(any(p.startswith("EXPORT_RECORD_INVALID") and "llrawproc_dual_iso" in p and "follow" in p for p in g["problems"]), g)
        for g in got[2:]:
            assert_clean_but_dual_iso_unknown(self, g)

    def test_adversary_r2_a5_clip_records_and_batch_lines_keep_the_producers_order(self) -> None:
        """adversary A5 on a6f48506: export_verify moved to the first line, and RENDER_START moved below DONE, both read PASS; the fixture batch_log() itself wrote
        RENDER_VERIFIED before RENDER_START. The drain and verify follow every per-frame record (verify after the drain), and RENDER_START, RENDER_VERIFIED and DONE keep their order."""
        lines = piped_stage_log(480).splitlines()
        verify_first = "\n".join([lines[-1]] + lines[:-1]) + "\n"
        verify_before_drain = "\n".join(lines[:-2] + [lines[-1], lines[-2]]) + "\n"
        drain_mid = "\n".join(lines[:100] + [lines[-2]] + lines[100:-2] + [lines[-1]]) + "\n"
        cases = [self.ctl(verify_first), self.ctl(verify_before_drain), self.ctl(drain_mid), self.ctl(batch=self.ctl_batch(order=("verified", "done", "start"))),
                 self.ctl(batch=self.ctl_batch(order=("verified", "start", "done")))]
        proc, got = evidence_cases(cases)
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        for g in got[:3]:
            self.assertEqual(g["outcome"], "INVALID", g)
            self.assertTrue(any(p.startswith("EXPORT_RECORD_INVALID") and ("export_verify" in p or "export_pipe_drain" in p) for p in g["problems"]), g)
        for g in got[3:]:
            self.assertEqual(g["outcome"], "INVALID", g)
            self.assertTrue(any("RENDER_START" in p and ("DONE" in p or "order" in p) for p in g["problems"]), g)
        text = batch_log(30, verified=30)
        self.assertLess(text.index("RENDER_START"), text.index("RENDER_VERIFIED"))
        self.assertLess(text.index("RENDER_VERIFIED"), text.index("[BATCH] DONE"))

    def test_adversary_r2_a6_a_log_without_the_new_stages_from_a_build_that_emits_them_is_an_incomplete_capture(self) -> None:
        """adversary A6 on a6f48506: with ExpectedBuildId this head and none of the new stages, the reader presumed an older build and the shipped criteria read FAIL with no
        problem. A build whose own src/debug/StageTiming.h defines this card's stages times them all, so that log is an incomplete capture: INVALID, typed, with no older-build
        reason. Removing only export_verify stays INVALID too."""
        head = self.head_sha()
        old = stage_log(480)
        only_verify_gone = "".join(l + "\n" for l in piped_stage_log(480).splitlines() if " stage=export_verify " not in l)
        proc, got = evidence_cases([self.ctl(old, buildId=head), self.ctl(only_verify_gone, buildId=head), self.ctl(buildId=head)])
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        for g in got[:2]:
            self.assertEqual(g["outcome"], "INVALID", g)
            self.assertTrue(any(p.startswith("EXPORT_PROFILE_ABSENT") and "incomplete" in p for p in g["problems"]), g)
            self.assertNotIn("a build before EXPORT-RENDER-PIPE-TIMING-1", json.dumps(g["metrics"]), g)
        self.assertTrue(any(head in p for p in got[0]["problems"]), got[0])
        assert_clean_but_dual_iso_unknown(self, got[2])

    def test_adversary_r2_a6_distinguish_a_build_this_repo_cannot_name_keeps_the_r1_reading_and_an_older_build_cannot_carry_the_stages(self) -> None:
        """A6, the distinguished half: a build id that is no commit of this repo (the fixtures' 'e' * 40, or a venue build from another tree) cannot be classed, so a log without
        the new stages keeps the r1 reading (null metrics, refused by the criteria, never PASS). And the base commit 2b796198, which defines none of this card's stages, beside a
        log carrying them is EXPORT_PROFILE_FOREIGN."""
        proc, got = evidence_cases([self.ctl(stage_log(480), buildId=BUILD_ID)])
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        self.assertNotEqual(got[0]["outcome"], "PASS", got[0])
        self.assertIsNone(got[0]["metrics"]["renderPipeTimed"], got[0])
        import subprocess
        base = "2b79619832444c0a63a8573d04f6cd02a4a113dc"
        if subprocess.run(["git", "-C", str(ROOT), "cat-file", "-t", base], capture_output=True, text=True).stdout.strip() != "commit":
            self.skipTest("the base commit is not in this clone (a shallow checkout)")
        proc, got = evidence_cases([self.ctl(buildId=base), self.ctl(stage_log(480), buildId=base)])
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        self.assertEqual(got[0]["outcome"], "INVALID", got[0])
        self.assertTrue(any(p.startswith("EXPORT_PROFILE_FOREIGN") and base in p for p in got[0]["problems"]), got[0])
        self.assertNotEqual(got[1]["outcome"], "PASS", got[1])
        self.assertEqual(got[1]["problems"], [], "an older build's log raises no new problem")

    def test_adversary_r2_a8_render_verified_is_of_the_clip_done_names(self) -> None:
        """advisory A8 on a6f48506 (base defect, fixed in scope): RENDER_VERIFIED view-1 beside DONE view-0 read PASS."""
        proc, got = evidence_cases([self.ctl(batch=self.ctl_batch(verified_clip="view-1"))])
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        self.assertEqual(got[0]["outcome"], "INVALID", got[0])
        self.assertTrue(any(p.startswith("EXPORT_OUTPUT_MISMATCH") and "view-1" in p for p in got[0]["problems"]), got[0])

    # --- r2 fix 1: adversary pass 4 on 2bd239b8 (A1-A6, advisory A9)
    def test_adversary_r2f1_a1_an_unknown_stage_record_after_the_verify_is_out_of_order_too(self) -> None:
        """pass 4 A1: a record of a stage the reader does not table (raw_uint16_copy) after export_verify did not move the last per-frame line, so the order check passed."""
        proc, got = evidence_cases([self.ctl(piped_stage_log(480) + "[mlv-stage-timing] frame=479 stage=raw_uint16_copy ms=0.001\n")])
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        self.assertEqual(got[0]["outcome"], "INVALID", got[0])
        self.assertTrue(any(p.startswith("EXPORT_RECORD_INVALID") and "before the last per-frame record" in p for p in got[0]["problems"]), got[0])

    def test_adversary_r2f1_a2_each_frame_renders_then_scales_then_writes_in_frame_order(self) -> None:
        """pass 4 A2: frame 0's pipe write before its processed16_total, all frame blocks reversed, and export_scale after export_pipe_write all read PASS. The producer
        completes processed16_total, then the optional scale, then the pipe write, frame by frame in rising order (BatchRunner.cpp:541-567)."""
        base = piped_stage_log(480)
        early = base.replace("[mlv-stage-timing] frame=0 stage=export_pipe_write ms=10.000\n", "").replace(
            "[mlv-stage-timing] frame=0 stage=processed16_total ms=56.000\n", "[mlv-stage-timing] frame=0 stage=export_pipe_write ms=10.000\n[mlv-stage-timing] frame=0 stage=processed16_total ms=56.000\n")
        lines = base.splitlines()
        per, clip = lines[:-2], lines[-2:]
        blocks = [per[i:i + 9] for i in range(0, len(per), 9)]
        reversed_log = "\n".join([l for b in reversed(blocks) for l in b] + clip) + "\n"
        scaled = piped_stage_log(480, scale_ms=6.0)
        swapped = re.sub(r"(\[mlv-stage-timing\] frame=(\d+) stage=export_scale ms=6\.000)\n(\[mlv-stage-timing\] frame=\2 stage=export_pipe_write ms=10\.000)\n", r"\3\n\1\n", scaled)
        sb = self.ctl_batch(self.CTL_START.replace("output=1920x1080 scaled=false", "output=1920x1440 scaled=true"))
        proc, got = evidence_cases([self.ctl(early), self.ctl(reversed_log), self.ctl(swapped, batch=sb), self.ctl(scaled, batch=sb)])
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        self.assertEqual(len(blocks), 480)
        for g in got[:3]:
            self.assertEqual(g["outcome"], "INVALID", g)
            self.assertTrue(any(p.startswith("EXPORT_RECORD_INVALID") and "export_pipe_write" in p and "order" in p for p in g["problems"]), g)
        assert_clean_but_dual_iso_unknown(self, got[3])

    def test_adversary_r2f1_a3_render_start_dimensions_and_cut_fit_the_producer(self) -> None:
        """pass 4 A3: output 1920x1440 beside source 1920x1080 with scaled=false read PASS with no scale owed (an unscaled plan's output IS its source), and a cut past the
        producer's uint32 range (cutIn=4294967296) read PASS. A scaled plan may keep its size (a resize to the source dimensions), so that direction stays open."""
        grown = self.CTL_START.replace("output=1920x1080", "output=1920x1440")
        huge = self.CTL_START.replace("cutIn=1 cutOut=480", "cutIn=4294967296 cutOut=4294967775")
        same_scaled = self.CTL_START.replace("scaled=false", "scaled=true")
        cases = [self.ctl(batch=self.ctl_batch(grown)), self.ctl(self.shift(piped_stage_log(480), 4294967295), batch=self.ctl_batch(huge)),
                 self.ctl(piped_stage_log(480, scale_ms=6.0), batch=self.ctl_batch(same_scaled))]
        proc, got = evidence_cases(cases)
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        for g in got[:2]:
            self.assertEqual(g["outcome"], "INVALID", g)
            self.assertTrue(any("RENDER_START" in p for p in g["problems"]), g)
        assert_clean_but_dual_iso_unknown(self, got[2])

    def test_adversary_r2f1_a4_a9_a_build_id_in_capitals_is_the_same_build_and_derive_in_any_case_derives(self) -> None:
        """pass 4 A4 (and advisory A9): the uppercase spelling of the base commit read 'unknown' (PASS) where the lowercase read EXPORT_PROFILE_FOREIGN (INVALID); and
        -RenderPipeBuildClass DERIVE skipped the lookup. One build is one class, however its id is spelled."""
        import subprocess
        base = "2b79619832444c0a63a8573d04f6cd02a4a113dc"
        if subprocess.run(["git", "-C", str(ROOT), "cat-file", "-t", base], capture_output=True, text=True).stdout.strip() != "commit":
            self.skipTest("the base commit is not in this clone (a shallow checkout)")
        proc, got = evidence_cases([self.ctl(buildId=base.upper()), self.ctl(buildId=self.head_sha().upper(), stage=stage_log(480))])
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        self.assertTrue(any(p.startswith("EXPORT_PROFILE_FOREIGN") for p in got[0]["problems"]), got[0])
        self.assertTrue(any(p.startswith("EXPORT_PROFILE_ABSENT") and "incomplete" in p for p in got[1]["problems"]), got[1])
        with tempfile.TemporaryDirectory() as d:
            path = Path(d) / "cases.json"
            path.write_text(json.dumps([self.ctl(buildId=base)]), encoding="utf-8")
            proc, got = run_pwsh_json("$cases = Get-Content -Raw -LiteralPath $env:DVE_CASES -Encoding utf8 | ConvertFrom-Json\n"
                                      f"@($cases | ForEach-Object {{ $c = $_; $e = {EVIDENCE_CALL} -RenderPipeBuildClass DERIVE; [ordered]@{{ problems = @($e.problems) }} }}) "
                                      "| ConvertTo-Json -Compress -Depth 8 -AsArray", DVE_CASES=str(path))
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        self.assertTrue(any(p.startswith("EXPORT_PROFILE_FOREIGN") for p in got[0]["problems"]), got[0])

    def test_adversary_r2f1_a5_a_lookup_that_fails_is_never_cached_and_never_reads_older(self) -> None:
        """pass 4 A5: a failed lookup was cached (unknown, or older when the header read failed), so one session kept that answer after the object became readable. Only a
        header that was read decides a class; a seam that fails the header read once reads unknown, and the next call (seam restored) reads the real class."""
        head = self.head_sha()
        script = ("$m = Get-Module DualVenueRunner\n"
                  # (r2 fix 2: the seam is git not answering -- a header path the tree lacks now reads 'older', which is what that tree says)
                  "$first = & $m { param($id) $saved = $script:DvGitExecutable; $script:DvGitExecutable = 'C:\\no-such-dir\\git-missing.exe'; try { Get-DvRenderPipeBuildClass -BuildId $id } finally { $script:DvGitExecutable = $saved } } $env:DVE_HEAD\n"
                  "$second = & $m { param($id) Get-DvRenderPipeBuildClass -BuildId $id } $env:DVE_HEAD\n"
                  "$unknown1 = & $m { Get-DvRenderPipeBuildClass -BuildId ('0' * 40) }\n"
                  "[ordered]@{ first = $first; second = $second; unknown = $unknown1 } | ConvertTo-Json -Compress")
        proc, got = run_pwsh_json(script, DVE_HEAD=head)
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        self.assertEqual(got["first"], "unknown", "an unreadable header is no evidence of an older build")
        self.assertEqual(got["second"], "emits", "and the failed read was not cached")
        self.assertEqual(got["unknown"], "unknown")

    # --- r4: adversary pass 8 on 7c66c004 (A4, A6; A1, A2, A3, A5 stay OPEN in the PR body)
    @staticmethod
    def header_commit(repo: Path, header: str) -> str:
        import subprocess
        def git(*args: str) -> str:
            return subprocess.run(["git", "-C", str(repo), *args], capture_output=True, text=True, check=True, stdin=subprocess.DEVNULL).stdout.strip()
        if not (repo / ".git").exists():
            repo.mkdir(parents=True, exist_ok=True)
            git("init", "-q"); git("config", "user.email", "unit@example.invalid"); git("config", "user.name", "unit"); git("config", "core.autocrlf", "false")
        (repo / "src" / "debug").mkdir(parents=True, exist_ok=True)
        (repo / "src" / "debug" / "StageTiming.h").write_bytes(header.encode())
        git("add", "src"); git("commit", "-q", "-m", "header")
        return git("rev-parse", "HEAD")

    def test_adversary_r4_a6_the_marker_is_a_define_directive_not_a_substring(self) -> None:
        """pass 8 A6: the build class searched the header for the literal `#define MLV_STAGE_EXPORT_PIPE_WRITE`, so legal preprocessor spacing read 'older' and a header that
        names the define only in a comment read 'emits'. A directive defines it, whatever its blanks; a comment does not."""
        # (r4 fix 2: the include guard is #ifndef H then #define H; a bare #ifndef H is a condition the model cannot decide, pinned 'unknown' by the pass 9 A5 test)
        cases = {"spaced": ('#ifndef H\n#define H\n#  define MLV_STAGE_EXPORT_PIPE_WRITE "export_pipe_write"\n#endif\n', "emits"),
                 "hash_gap": ('# define MLV_STAGE_EXPORT_PIPE_WRITE "export_pipe_write"\n', "emits"),
                 "plain": ('#define MLV_STAGE_EXPORT_PIPE_WRITE   "export_pipe_write"\n', "emits"),
                 "block_comment": ("/* #define MLV_STAGE_EXPORT_PIPE_WRITE */\n#define MLV_STAGE_DECODE \"decode\"\n", "older"),
                 "multiline_comment": ("/*\n#define MLV_STAGE_EXPORT_PIPE_WRITE \"x\"\n*/\n", "older"),
                 "line_comment": ("// #define MLV_STAGE_EXPORT_PIPE_WRITE\n", "older"),
                 "longer_name": ("#define MLV_STAGE_EXPORT_PIPE_WRITE_OLD \"x\"\n", "older")}
        with tempfile.TemporaryDirectory() as d:
            repo = Path(d) / "repo"
            ids = {name: self.header_commit(repo, text) for name, (text, _) in cases.items()}
            lines = "".join(f"$o['{name}'] = & $m {{ param($r, $id) Get-DvRenderPipeBuildClass -BuildId $id -RepoRoot $r }} '{repo}' '{sha}'\n" for name, sha in ids.items())
            proc, got = run_pwsh_json("$m = Get-Module DualVenueRunner\n$o = [ordered]@{}\n" + lines + "$o | ConvertTo-Json -Compress")
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        self.assertEqual(got, {name: want for name, (_, want) in cases.items()})

    def test_adversary_r4_pass9_a5_the_define_is_read_in_translation_order(self) -> None:
        """pass 9 A5 (on 724d72ff): a define spliced across lines with a backslash read 'older', and one inside `#if 0` or followed by `#undef` read 'emits'. Splices are joined
        before comments go, a literal #if 0 / #else chain and the include guard are followed, the last live #define / #undef decides, and a define under a condition the
        model cannot decide (#ifdef) is 'unknown'."""
        cases = {"spliced": ('#define MLV_STAGE_EXPORT_PIPE_\\\nWRITE "export_pipe_write"\n', "emits"),
                 "if_zero": ('#if 0\n#define MLV_STAGE_EXPORT_PIPE_WRITE "x"\n#endif\n', "older"),
                 "undef_after": ('#define MLV_STAGE_EXPORT_PIPE_WRITE "x"\n#undef MLV_STAGE_EXPORT_PIPE_WRITE\n', "older"),
                 "if_zero_else": ('#if 0\n#else\n#define MLV_STAGE_EXPORT_PIPE_WRITE "x"\n#endif\n', "emits"),
                 "if_one_else": ('#if 1\n#else\n#define MLV_STAGE_EXPORT_PIPE_WRITE "x"\n#endif\n', "older"),
                 "guarded": ('#ifndef G_H\n#define G_H\n#if defined(_WIN32)\n#  define X 1\n#endif\n#define MLV_STAGE_EXPORT_PIPE_WRITE "x"\n#endif\n', "emits"),
                 "ifdef": ('#ifdef FOO\n#define MLV_STAGE_EXPORT_PIPE_WRITE "x"\n#endif\n', "unknown"),
                 "unbalanced": ('#if 1\n#define MLV_STAGE_EXPORT_PIPE_WRITE "x"\n', "unknown")}
        with tempfile.TemporaryDirectory() as d:
            repo = Path(d) / "repo"
            ids = {name: self.header_commit(repo, text) for name, (text, _) in cases.items()}
            lines = "".join(f"$o['{name}'] = & $m {{ param($r, $id) Get-DvRenderPipeBuildClass -BuildId $id -RepoRoot $r }} '{repo}' '{sha}'\n" for name, sha in ids.items())
            proc, got = run_pwsh_json("$m = Get-Module DualVenueRunner\n$o = [ordered]@{}\n" + lines + "$o | ConvertTo-Json -Compress")
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        self.assertEqual(got, {name: want for name, (_, want) in cases.items()})

    def test_adversary_r4_a4_every_git_the_reader_runs_has_lazy_fetch_off(self) -> None:
        """pass 8 A4: in a partial clone the header read made git fetch the missing blob from the promisor remote and write it into the object store. Every Invoke-DvGit
        child runs with GIT_NO_LAZY_FETCH=1, also when the caller's environment sets it to 0 (a shell alias prints the value the child saw)."""
        with tempfile.TemporaryDirectory() as d:
            repo = Path(d) / "repo"
            self.header_commit(repo, "#define MLV_STAGE_DECODE \"decode\"\n")
            proc, got = run_pwsh_json("$m = Get-Module DualVenueRunner\n"
                                      f"$r = & $m {{ param($root) Invoke-DvGit -RepoRoot $root -GitArgs @('-c', 'alias.dvlazy=!printf \"%s\" \"$GIT_NO_LAZY_FETCH\"', 'dvlazy') }} '{repo}'\n"
                                      "[ordered]@{ exit = $r.exitCode; seen = [Text.Encoding]::ASCII.GetString($r.bytes) } | ConvertTo-Json -Compress",
                                      GIT_NO_LAZY_FETCH="0")
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        self.assertEqual(got, {"exit": 0, "seen": "1"})

    def test_adversary_r2f1_a6_a_clip_name_that_only_looks_like_dones_is_another_clip(self) -> None:
        """pass 4 A6: view-0 followed by U+200B in RENDER_START or RENDER_VERIFIED compared equal to DONE's view-0 under the culture-aware -cne. Names compare ordinally."""
        zw = "view-0\u200b"
        cases = [self.ctl(batch=self.ctl_batch(self.CTL_START.replace("RENDER_START view-0", f"RENDER_START {zw}"))), self.ctl(batch=self.ctl_batch(verified_clip=zw))]
        proc, got = evidence_cases(cases)
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        for g in got:
            self.assertEqual(g["outcome"], "INVALID", g)
            self.assertTrue(any(p.startswith("EXPORT_OUTPUT_MISMATCH") and "DONE" in p for p in g["problems"]), g)

    # --- r2 fix 2: adversary pass 5 on c2da7e24 (A1, A4, A5, A6; A2 and A3 stay open for r3)
    def test_adversary_r2f2_a1_each_frame_is_one_block_rendered_then_written(self) -> None:
        """pass 5 A1: processing moved between frame 0's total and its write, frame 1's disk read before frame 0's write, an untabled record of frame 0 after its write, and an
        untabled record of frame 9999 after the first record all read PASS. Each frame is one block: its render (processed16_total last), its scale, its write."""
        lines = piped_stage_log(480).splitlines()
        def idx(s: str) -> int:
            return lines.index(s)
        p0, w0 = idx("[mlv-stage-timing] frame=0 stage=processed16_total ms=56.000"), idx("[mlv-stage-timing] frame=0 stage=export_pipe_write ms=10.000")
        proc0 = "[mlv-stage-timing] frame=0 stage=processing ms=15.000"
        v1 = [l for l in lines if l != proc0]
        v1.insert(v1.index("[mlv-stage-timing] frame=0 stage=export_pipe_write ms=10.000"), proc0)
        d1 = "[mlv-stage-timing] frame=1 stage=raw_uint16_disk_read ms=3.000"
        v2 = [l for l in lines if l != d1]
        v2.insert(v2.index("[mlv-stage-timing] frame=0 stage=export_pipe_write ms=10.000"), d1)
        v3 = lines[:w0 + 1] + ["[mlv-stage-timing] frame=0 stage=raw_uint16_copy ms=0.001"] + lines[w0 + 1:]
        v4 = lines[:1] + ["[mlv-stage-timing] frame=9999 stage=raw_uint16_copy ms=0.001"] + lines[1:]
        self.assertLess(p0, w0)
        proc, got = evidence_cases([self.ctl("\n".join(v) + "\n") for v in (v1, v2, v3, v4)])
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        for g in got:
            self.assertEqual(g["outcome"], "INVALID", g)
            self.assertTrue(any(p.startswith("EXPORT_RECORD_INVALID") and "frame loop's order" in p for p in g["problems"]), g)

    def test_adversary_r2f2_a4_a_build_id_with_a_newline_or_a_tree_without_the_header_is_classed(self) -> None:
        """pass 5 A4: the base id with a trailing LF matched the '$' anchor and failed the lookup (unknown, PASS); and a commit whose tree has no src/debug/StageTiming.h read
        unknown (PASS) beside a log carrying this card's stages. The first is a malformed id (EXPORT_PROFILE_FOREIGN), the second a build before stage timing (older, FOREIGN)."""
        import subprocess
        added = subprocess.run(["git", "-C", str(ROOT), "log", "--diff-filter=A", "--format=%H", "--", "src/debug/StageTiming.h"], capture_output=True, text=True).stdout.split()
        cases = [self.ctl(buildId="2b79619832444c0a63a8573d04f6cd02a4a113dc\n")]
        before = None
        if added:
            r = subprocess.run(["git", "-C", str(ROOT), "rev-parse", f"{added[-1]}^"], capture_output=True, text=True)
            before = r.stdout.strip() if r.returncode == 0 else None
        if before:
            cases.append(self.ctl(buildId=before))
        proc, got = evidence_cases(cases)
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        for g in got:
            self.assertEqual(g["outcome"], "INVALID", g)
            self.assertTrue(any(p.startswith("EXPORT_PROFILE_FOREIGN") for p in g["problems"]), g)
        if not before:
            self.skipTest("the commit before src/debug/StageTiming.h existed is not in this clone")

    def test_adversary_r2f2_a5_the_ceiling_and_the_clip_sum_are_held_on_the_exact_record_figures(self) -> None:
        """pass 5 A5: verify=86400000.000000001 rounded onto the ceiling as a double (no problem), and a verify figure 9.6e-6 ms past the wall limit was admitted because
        the clip sum went through a double. Both are read exactly from the record text. Control: the same wall with verify a full increment under the limit."""
        def log(drain: str, verify: str) -> str:
            rows = (("raw_uint16", 9.0), ("llrawproc", 31.0), ("llrawproc_dual_iso", 30.0), ("debayered_frame", 40.0), ("processing", 15.0), ("processed16_total", 56.0), ("export_pipe_write", 10.0))
            per = "".join(f"[mlv-stage-timing] frame={i} stage={s} ms={ms:.3f}\n" for i in range(24) for s, ms in rows)
            return per + f"[mlv-stage-timing] frame=23 stage=export_pipe_drain ms={drain}\n[mlv-stage-timing] frame=23 stage=export_verify ms={verify}\n"
        def batch(elapsed: str) -> str:
            return ("[BATCH] RENDER_START view-0 codec=prores container=mov source=1x1 output=1x1 scaled=false fps=24 frames=24 cutIn=1 cutOut=24 out=view-0.mov\n"
                    f"{verified_line(24, '1x1')}\n[BATCH] DONE view-0 exported=24 skipped=0 elapsed={elapsed}\n")
        mk = lambda d, v, e: prores_case(maxFrames=24, dualIsoExpected=True, stage=log(d, v), batch=batch(e), criteria=[])
        # (r5, sol r4 B4 forced companion: the wall limit is built from the largest wall elapsed=3600.0 rounds from, 3600.05 s, so the verify figure 9.6e-6 ms past it is
        # 52.5 ms higher: 0.05 s over 24 frames is 2.083 ms per frame, times the 1.05 tolerance 2.1875 ms, times 24 frames)
        proc, got = evidence_cases([mk("0.000", "86400000.000000001", "86400.0"), mk("778440.000", "3000052.500009601", "3600.0"), mk("778440.000", "3000052.499", "3600.0")])
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        self.assertEqual(got[0]["outcome"], "INVALID", got[0])
        self.assertTrue(any(p.startswith("EXPORT_RECORD_INVALID") and "ceiling" in p for p in got[0]["problems"]), got[0])
        self.assertEqual(got[1]["outcome"], "INVALID", got[1])
        self.assertTrue(any("EXPORT_STAGE_CONTAINMENT_MISMATCH" in p for p in got[1]["problems"]), got[1])
        self.assertEqual(got[2]["outcome"], "PASS", got[2])

    def test_adversary_r2f2_a6_the_reader_writes_no_git_trace_file(self) -> None:
        """pass 5 A6: the reader now runs git, and Invoke-DvGit passed GIT_TRACE through, so an inherited GIT_TRACE=<path> made a read-only reader append to that file."""
        with tempfile.TemporaryDirectory() as d:
            trace = Path(d) / "trace.txt"
            path = Path(d) / "cases.json"
            path.write_text(json.dumps([self.ctl(buildId=self.head_sha())]), encoding="utf-8")
            proc, got = run_pwsh_json("$cases = Get-Content -Raw -LiteralPath $env:DVE_CASES -Encoding utf8 | ConvertFrom-Json\n"
                                      f"@($cases | ForEach-Object {{ $c = $_; $e = {EVIDENCE_CALL}; [ordered]@{{ problems = @($e.problems) }} }}) "
                                      "| ConvertTo-Json -Compress -Depth 8 -AsArray", DVE_CASES=str(path), GIT_TRACE=str(trace), GIT_TRACE2=str(trace))
            self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
            self.assertEqual(got[0]["problems"], [], got[0])
            self.assertFalse(trace.exists(), "the reader wrote a git trace file")

    # --- r3: adversary pass 5 on c2da7e24, A3 and A2 (A1, A4, A5 and A6 were fixed in 7882ec07)
    def test_adversary_r3_a3_render_start_is_the_prores_producers_own_declaration(self) -> None:
        """pass 5 A3: `RENDER_START ... codec=h264 container=mp4 source=0x0 output=0x0 ... fps=NaN` read PASS: the reader captured the codec, container and fps and dropped them.
        A ProRes export's declaration is the rendered producer's: BatchRunner.cpp:471-478 prints plan.outputVerificationPlan.expectedCodec / expectedContainer, which
        BatchRenderedVideoPlan.cpp:4026-4030 sets from batchRenderedVideoMediaProbeCodecName / ContainerName, i.e. BatchRenderedVideoPlan.h:1184 `return "prores";` and
        :1196 `return "mov";`; source and output are getMlvWidth / getMlvHeight and a frame plan BatchRenderedVideoPlan.cpp:4502 refuses unless both are above 0; and fps is
        batchRenderedVideoFfmpegFrameRateArgument (BatchRenderedVideoPlan.cpp:4521-4526, QLocale English toString of the clip's rate), a finite positive decimal."""
        s = self.CTL_START
        whole = s.replace("codec=prores container=mov source=1920x1080 output=1920x1080 scaled=false fps=24", "codec=h264 container=mp4 source=0x0 output=0x0 scaled=false fps=NaN")
        self.assertNotEqual(whole, s)
        bad = [whole, s.replace("codec=prores", "codec=h264"), s.replace("codec=prores", "codec=PRORES"), s.replace("container=mov", "container=mp4"),
               s.replace("source=1920x1080 output=1920x1080", "source=0x0 output=0x0"), s.replace("source=1920x1080 output=1920x1080", "source=1920x0 output=1920x0"),
               s.replace("source=1920x1080 output=1920x1080 scaled=false", "source=0x1080 output=1920x1080 scaled=true"),
               s.replace("output=1920x1080 scaled=false", "output=1920x0 scaled=true"),
               s.replace("fps=24", "fps=NaN"), s.replace("fps=24", "fps=inf"), s.replace("fps=24", "fps=0"), s.replace("fps=24", "fps=0.000"), s.replace("fps=24", "fps=-24"),
               s.replace("fps=24", "fps=1e+300"), s.replace("fps=24", "fps=24,0")]
        good = [s, s.replace("fps=24", "fps=23.976"), s.replace("fps=24", "fps=29.97")]
        scaled_logs = {i for i, b in enumerate(bad) if "scaled=true" in b}
        cases = [self.ctl(piped_stage_log(480, scale_ms=6.0) if i in scaled_logs else None, batch=self.ctl_batch(b)) for i, b in enumerate(bad)]
        cases += [self.ctl(batch=self.ctl_batch(g)) for g in good]
        proc, got = evidence_cases(cases)
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        for b, g in zip(bad, got[:len(bad)]):
            with self.subTest(start=b):
                self.assertEqual(g["outcome"], "INVALID", g)
                self.assertTrue(any(p.startswith("EXPORT_PROFILE_FOREIGN") and "RENDER_START" in p for p in g["problems"]), g)
        for g in got[len(bad):]:
            assert_clean_but_dual_iso_unknown(self, g)

    def test_adversary_r3_a2_a_dual_iso_time_above_zero_is_an_attempt_never_proof_it_applied(self) -> None:
        """pass 5 A2: a receipt with dualIsoInterpolation 2 makes the CPU reconstruction refuse (dualiso.c:7484-7487) after llrawproc.c:6019 has started its timer, so the
        failed attempt is timed above 0 ms and every frame read as dual-ISO: the leg PASSed with no frame reconstructed. The rendered path carries no producer signal that
        the reconstruction APPLIED (successor EXPORT-RENDER-DUALISO-APPLIED-SIGNAL-1), so a time above 0 is typed UNKNOWN: never an active frame, never dualIsoClassAgrees
        true, never PASS on that criterion. A time of exactly 0 on every frame still proves no reconstruction ran (the class mismatch on a dual-ISO leg stands), and a timed
        attempt on a no-dual-ISO leg stays the class mismatch it was (no reconstruction was owed, and one was tried)."""
        attempted = [self.ctl(), self.case(piped_stage_log(30)), self.case(piped_stage_log(30, dual_iso_ms=0.001)),
                     self.case(piped_stage_log(30).replace("frame=0 stage=llrawproc_dual_iso ms=30.000", "frame=0 stage=llrawproc_dual_iso ms=0.000"))]
        proc, got = evidence_cases(attempted + [self.case(piped_stage_log(30), dualIsoExpected=False), self.case(piped_stage_log(30, dual_iso_ms=0.0))])
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        for g in got[:len(attempted)]:
            m = g["metrics"]
            self.assertNotEqual(g["outcome"], "PASS", g)
            self.assertIsNone(m["dualIsoActiveFrames"], g)
            self.assertIsNone(m["dualIsoClassAgrees"], g)
            for k in ("dualIsoActiveFramesCouldNotCheck", "dualIsoClassAgreesCouldNotCheck"):
                self.assertTrue(m[k].startswith(f"{DUALISO_UNKNOWN}:"), g)
                self.assertIn(DUALISO_SUCCESSOR, m[k])
        for g in got[:3]:
            assert_clean_but_dual_iso_unknown(self, g)
        # (one frame at 0 among timed attempts: the class is not readable either way, and the window and schema stay clean)
        self.assertEqual(got[3]["problems"], [], got[3])
        nodual = got[len(attempted)]
        self.assertEqual(nodual["outcome"], "INVALID", nodual)
        self.assertTrue(nodual["classMismatch"], nodual)
        self.assertIn("CLIP_CLASS_MISMATCH", nodual["detail"])
        self.assertIn("attempted", nodual["detail"], "a time above 0 is an attempt, never a reconstruction that ran")
        self.assertIsNone(nodual["metrics"]["dualIsoActiveFrames"], nodual)
        zero = got[len(attempted) + 1]
        self.assertEqual(zero["outcome"], "INVALID", zero)
        self.assertIs(zero["metrics"]["dualIsoClassAgrees"], False, zero)
        self.assertEqual(zero["metrics"]["dualIsoActiveFrames"], 0, zero)

    # --- r3 fix 1: adversary pass 6 on 070ccd05 (A1, A2)
    def test_adversary_r3f1_a1_a_global_trace2_target_or_a_redirect_variable_makes_the_reader_write_nothing(self) -> None:
        """pass 6 A1: Invoke-DvGit removed every GIT_TRACE* variable, which also removed the caller's GIT_TRACE2_EVENT=0 and let a trace2.eventTarget in the global git
        config (GIT_CONFIG_GLOBAL) name a file git appends to; and Git for Windows' GIT_REDIRECT_STDOUT / GIT_REDIRECT_STDERR sent git's output to a file the caller names.
        git reads the trace2 environment before that config, so every trace target is forced off, and the redirect variables are dropped."""
        with tempfile.TemporaryDirectory() as d:
            event, normal, redirect_out, redirect_err = (Path(d) / n for n in ("event.txt", "normal.txt", "redirect-out.txt", "redirect-err.txt"))
            cfg = Path(d) / "trace.gitconfig"
            cfg.write_text(f"[trace2]\n\teventTarget = {event.as_posix()}\n\tnormalTarget = {normal.as_posix()}\n\tperfTarget = {normal.as_posix()}\n", encoding="utf-8")
            path = Path(d) / "cases.json"
            path.write_text(json.dumps([self.ctl(buildId=self.head_sha())]), encoding="utf-8")
            proc, got = run_pwsh_json("$cases = Get-Content -Raw -LiteralPath $env:DVE_CASES -Encoding utf8 | ConvertFrom-Json\n"
                                      f"@($cases | ForEach-Object {{ $c = $_; $e = {EVIDENCE_CALL}; [ordered]@{{ problems = @($e.problems) }} }}) "
                                      "| ConvertTo-Json -Compress -Depth 8 -AsArray", DVE_CASES=str(path), GIT_CONFIG_GLOBAL=str(cfg), GIT_TRACE2_EVENT="0",
                                      GIT_REDIRECT_STDOUT=str(redirect_out), GIT_REDIRECT_STDERR=str(redirect_err))
            self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
            self.assertEqual(got[0]["problems"], [], got[0])
            for f in (event, normal, redirect_out, redirect_err):
                self.assertFalse(f.exists(), f"the reader's git wrote {f.name}")

    def test_adversary_r3f1_a2_render_start_admits_the_producers_exponent_form_of_a_frame_rate(self) -> None:
        """pass 6 A2: the producer formats the rate with QLocale::toString(double), the general format, which writes a rate under 1e-4 (or from 1e6) with an exponent:
        sourceFpsNom 1 / sourceFpsDenom 100000 declares fps=1e-05, and r3 refused it as EXPORT_PROFILE_FOREIGN. A finite positive rate in that form is the producer's;
        a non-finite, zero, negative or malformed one stays refused."""
        s = self.CTL_START
        good = [s.replace("fps=24", f) for f in ("fps=1e-05", "fps=1.5e-05", "fps=4.29497e+09", "fps=24")]
        bad = [s.replace("fps=24", f) for f in ("fps=0e+00", "fps=-1e-05", "fps=1e-05e+01", "fps=1E-05", "fps=e-05", "fps=1e5", "fps=nan", "fps=1e+300")]
        proc, got = evidence_cases([self.ctl(batch=self.ctl_batch(x)) for x in good + bad])
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        for x, g in zip(good, got[:len(good)]):
            with self.subTest(start=x):
                assert_clean_but_dual_iso_unknown(self, g)
        for x, g in zip(bad, got[len(good):]):
            with self.subTest(start=x):
                self.assertEqual(g["outcome"], "INVALID", g)
                self.assertTrue(any(p.startswith("EXPORT_PROFILE_FOREIGN") and "fps=" in p for p in g["problems"]), g)

    def test_r8_both_prores_leg_specs_gate_both_new_criteria(self) -> None:
        for name in ("m16-1243-export-prores", "m16-1456-export-prores"):
            spec = leg(name)
            for role in ("acceptance", "supplementary"):
                with self.subTest(leg=name, role=role):
                    crit = spec["criteria"][role]["cpu"]
                    for want in PIPE_CRITERIA:
                        self.assertIn(want, crit)
            self.assertIs(spec["export"]["dualIsoExpected"], True, name)
            self.assertNotIn("forceLookAssist", json.dumps(spec), name)

    # --- r5: sol r4 on 54abfe1a, B2 B3 B4 B8 B9 (each from sol's literal row; hub ruling HUB-TICK 20261124T0042Z)
    def test_r5_sol_b2_a_second_render_total_or_a_frame_never_written_is_invalid(self) -> None:
        """sol r4 B2: a second processed16_total of 20 ms on frame 0, between its export_scale and its export_pipe_write, was summed into the timed work (76 ms, untimed
        20 ms lower) with no problem; and a record of frame 1 after a one-frame cut's write, before the drain, opened a frame that nothing closed. Both are INVALID.
        Controls: the producer's own logs."""
        scaled = self.ctl_batch(self.CTL_START.replace("scaled=false", "scaled=true"))
        base = piped_stage_log(480, scale_ms=6.0)
        dup = base.replace("[mlv-stage-timing] frame=0 stage=export_scale ms=6.000\n",
                           "[mlv-stage-timing] frame=0 stage=export_scale ms=6.000\n[mlv-stage-timing] frame=0 stage=processed16_total ms=20.000\n", 1)
        self.assertNotEqual(dup, base)
        one = piped_stage_log(1)
        extra = one.replace("[mlv-stage-timing] frame=0 stage=export_pipe_drain", "[mlv-stage-timing] frame=1 stage=raw_uint16_copy ms=0.001\n[mlv-stage-timing] frame=0 stage=export_pipe_drain", 1)
        self.assertNotEqual(extra, one)
        one_batch = ("[BATCH] RENDER_START view-0 codec=prores container=mov source=1x1 output=1x1 scaled=false fps=24 frames=1 cutIn=1 cutOut=1 out=view-0.mov\n"
                     f"{verified_line(1, '1x1')}\n[BATCH] DONE view-0 exported=1 skipped=0 elapsed=1.0\n")
        mk1 =lambda s: prores_case(maxFrames=1, dualIsoExpected=True, stage=s, batch=one_batch, criteria=[])
        proc, got = evidence_cases([self.ctl(dup, batch=scaled), mk1(extra), self.ctl(base, batch=scaled), mk1(one)])
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        self.assertEqual(got[0]["outcome"], "INVALID", got[0])
        self.assertTrue(any(p.startswith("EXPORT_RECORD_INVALID") and "processed16_total" in p and "twice" in p for p in got[0]["problems"]), got[0])
        self.assertEqual(got[1]["outcome"], "INVALID", got[1])
        self.assertTrue(any(p.startswith("EXPORT_RECORD_INVALID") and "frame 1" in p and "never written" in p for p in got[1]["problems"]), got[1])
        assert_clean_but_dual_iso_unknown(self, got[2])
        self.assertEqual(got[3]["problems"], [], got[3])

    def test_r5_sol_b3_the_declaration_names_this_exports_mov_and_its_verified_dimensions(self) -> None:
        """sol r4 B3: out=foreign.mov beside a manifest that lists view-0.mov, and RENDER_START output=1920x1440 beside RENDER_VERIFIED dimensions=1920x1080, each read no
        problem. Both are EXPORT_OUTPUT_MISMATCH. Controls: an absolute out= path whose leaf is the manifest's file, and the verified dimensions equal to the declared output."""
        # (EXPORT-RENDER-PIPE-TIMING-2 r2 forced companion: the producer's whole trailer, container_probe= .. dar=, which the one line grammar requires)
        verified = ("[BATCH] RENDER_VERIFIED view-0 decoded_frames=480 decoded_duration=20.000 decoded_frame_bytes=1 dimensions={d} bytes=9"
                    " container_probe=C:/venue/ffmpeg/bin/ffprobe.exe probe_source=ffprobe-json codec=prores container=mov sar=1:1 dar=4:3")
        done = "[BATCH] DONE view-0 exported=480 skipped=0 elapsed=60.0"
        def batch(start: str, dims: str) -> str:
            return "\n".join((start, verified.format(d=dims), done)) + "\n"
        start = self.CTL_START
        foreign = start.replace("out=view-0.mov", "out=foreign.mov")
        absolute = start.replace("out=view-0.mov", "out=C:/venue/work/out/view-0.mov")
        wide = start.replace("output=1920x1080 scaled=false", "output=1920x1440 scaled=true")
        scaled_log = piped_stage_log(480, scale_ms=6.0)
        proc, got = evidence_cases([self.ctl(batch=batch(foreign, "1920x1080")), self.ctl(scaled_log, batch=batch(wide, "1920x1080")),
                                    self.ctl(scaled_log, batch=batch(wide, "1920x1440 dimensions=1920x1080")),
                                    self.ctl(batch=batch(absolute, "1920x1080")), self.ctl(scaled_log, batch=batch(wide, "1920x1440"))])
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        for g, what in zip(got[:3], ("foreign.mov", "dimensions=1920x1080", "dimensions=")):
            self.assertEqual(g["outcome"], "INVALID", g)
            self.assertTrue(any(p.startswith("EXPORT_OUTPUT_MISMATCH") and what in p for p in g["problems"]), g)
        for g in got[3:]:
            assert_clean_but_dual_iso_unknown(self, g)

    @staticmethod
    def small_log(frames: int, p16: str = "11.000", drain: str = "25.000", verify: str = "30.000", children: tuple = (("raw_uint16", 2.0), ("llrawproc", 3.0), ("llrawproc_dual_iso", 2.5), ("debayered_frame", 8.0), ("processing", 3.0)), pipe: str = "1.000") -> str:
        per = "".join("".join(f"[mlv-stage-timing] frame={i} stage={s} ms={ms:.3f}\n" for s, ms in children) + f"[mlv-stage-timing] frame={i} stage=processed16_total ms={p16}\n"
                      f"[mlv-stage-timing] frame={i} stage=export_pipe_write ms={pipe}\n" for i in range(frames))
        return per + f"[mlv-stage-timing] frame={frames - 1} stage=export_pipe_drain ms={drain}\n[mlv-stage-timing] frame={frames - 1} stage=export_verify ms={verify}\n"

    @staticmethod
    def small_batch(frames: int, elapsed: str) -> str:
        return (f"[BATCH] RENDER_START view-0 codec=prores container=mov source=1x1 output=1x1 scaled=false fps=24 frames={frames} cutIn=1 cutOut={frames} out=view-0.mov\n"
                f"{verified_line(frames, '1x1')}\n[BATCH] DONE view-0 exported={frames} skipped=0 elapsed={elapsed}\n")

    def test_r5_sol_b4_the_wall_is_the_largest_one_the_printed_elapsed_rounds_from(self) -> None:
        """sol r4 B4 (rounding): 24 frames and 343 ms of timed work inside a 348 ms wall, which DONE prints as elapsed=0.3 (BatchRunner.cpp rounds to tenths), read INVALID.
        The wall gate holds the work inside the largest wall the figure rounds from (0.35 s). Controls: the same work at elapsed=0.348 reads clean, and elapsed=0.2 (a wall
        of at most 0.25 s, shorter than the work) stays INVALID."""
        log = self.small_log(24)
        mk = lambda e: prores_case(maxFrames=24, dualIsoExpected=True, stage=log, batch=self.small_batch(24, e), criteria=[])
        proc, got = evidence_cases([mk("0.3"), mk("0.348"), mk("0.2")])
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        self.assertEqual(got[0]["problems"], [], got[0])
        self.assertEqual(got[1]["problems"], [], got[1])
        self.assertEqual(got[2]["outcome"], "INVALID", got[2])
        self.assertTrue(any("EXPORT_STAGE_CONTAINMENT_MISMATCH" in p and "batch_wall_per_frame" in p for p in got[2]["problems"]), got[2])

    def test_r5_sol_b4_the_wall_limit_is_held_on_the_exact_record_figures_at_the_decimal_bound(self) -> None:
        """sol r4 B4 (decimal bound): 24 render totals one digit past the wall limit, with every pipe time 0.000, read PASS: the totals went through a double, which keeps about
        15 digits, so 3500001.000000401 read as 3500001.0000004. sol's row is at elapsed=80000.0, whose limit r5 builds from the 80000.05 s wall that figure rounds from; the
        same bound is held here at a 9-decimal elapsed, where half its last place is 5e-10 s: the first 9-decimal total past the exact limit is INVALID, the last one at or
        under it is clean."""
        from decimal import Decimal, ROUND_CEILING, ROUND_FLOOR
        elapsed = "80000.000000000"
        wall = (Decimal(elapsed) + Decimal("0.0000000005")) * 1000 / 24
        limit = wall * Decimal("1.05") + Decimal("1.0") + Decimal("0.0000004")
        over = limit.quantize(Decimal("0.000000001"), rounding=ROUND_CEILING)
        if over == limit:
            over += Decimal("0.000000001")
        at = limit.quantize(Decimal("0.000000001"), rounding=ROUND_FLOOR)
        # the bite: at 15 significant digits (what [decimal][double] keeps) the over-limit total is not past the limit
        self.assertLessEqual(Decimal(format(float(over), ".15g")), limit, "this row no longer exercises the double's lost digits")
        mk = lambda t: prores_case(maxFrames=24, dualIsoExpected=True, stage=self.small_log(24, p16=str(t), drain="0.000", verify="0.000", pipe="0.000"),
                                   batch=self.small_batch(24, elapsed), criteria=[])
        proc, got = evidence_cases([mk(over), mk(at)])
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        self.assertEqual(got[0]["outcome"], "INVALID", (str(over), str(limit), got[0]))
        self.assertTrue(any("EXPORT_STAGE_CONTAINMENT_MISMATCH" in p and "batch_wall_per_frame" in p for p in got[0]["problems"]), got[0])
        self.assertEqual(got[1]["problems"], [], (str(at), got[1]))

    def test_r5_sol_b8_a_rounded_zero_dual_iso_figure_is_no_proof_that_no_attempt_ran(self) -> None:
        """sol r4 B8: StageTiming.h prints %.3f, so an attempt of 0.0004 ms prints 0.000; with dualIsoExpected=false a log of 0.000 on every frame read agreement (PASS).
        It is the typed UNKNOWN. Control: on a dual-ISO leg the same log is still the class mismatch (0 ms on every frame: nothing was reconstructed)."""
        log = piped_stage_log(480, dual_iso_ms=0.0)
        proc, got = evidence_cases([self.ctl(log, dualIsoExpected=False), self.ctl(log)])
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        self.assertEqual(got[0]["problems"], [], got[0])
        self.assertFalse(got[0]["classMismatch"], got[0])
        self.assertIsNone(got[0]["metrics"]["dualIsoClassAgrees"], got[0])
        self.assertNotEqual(got[0]["outcome"], "PASS", got[0])
        self.assertIn(DUALISO_UNKNOWN, got[0]["metrics"]["dualIsoClassAgreesCouldNotCheck"], got[0])
        self.assertTrue(got[1]["classMismatch"], got[1])
        self.assertEqual(got[1]["outcome"], "INVALID", got[1])

    def test_r5_sol_b9_a_frame_rate_outside_a_uint32_ratio_is_foreign(self) -> None:
        """sol r4 B9: fps=1e+20 read no problem, but the producer's rate is the clip's uint32 numerator over its uint32 denominator, printed to six significant digits.
        Controls: both ends of that range as QLocale prints them."""
        s = self.CTL_START
        good = [s.replace("fps=24", f) for f in ("fps=4.29497e+09", "fps=2.32831e-10")]
        bad = [s.replace("fps=24", f) for f in ("fps=1e+20", "fps=4.29498e+09", "fps=2.3283e-10")]
        proc, got = evidence_cases([self.ctl(batch=self.ctl_batch(x)) for x in good + bad])
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        for x, g in zip(good, got[:len(good)]):
            with self.subTest(start=x):
                assert_clean_but_dual_iso_unknown(self, g)
        for x, g in zip(bad, got[len(good):]):
            with self.subTest(start=x):
                self.assertEqual(g["outcome"], "INVALID", g)
                self.assertTrue(any(p.startswith("EXPORT_PROFILE_FOREIGN") and "fps=" in p for p in g["problems"]), g)

    # --- r6: sol r5 on b02a6634, B3 and B8 only (each from sol's literal row; hub ruling HUB-TICK 20261124T0412Z)
    @staticmethod
    def producer_verified(frames: int, dims: str | None, probe: str = "C:/venue/ffmpeg/bin/ffprobe.exe", clip: str = "view-0") -> str:
        """The rendered runner's RENDER_VERIFIED line in its exact field order (BatchRunner.cpp:803): dims=None leaves the dimensions= field out."""
        d = "" if dims is None else f" dimensions={dims}"
        return (f"[BATCH] RENDER_VERIFIED {clip} decoded_frames={frames} decoded_duration=20.000 decoded_frame_bytes=1{d} bytes=9 container_probe={probe} "
                "probe_source=ffprobe-json codec=prores container=mov sar=1:1 dar=4:3")

    def test_r6_sol_b3_the_verified_dimensions_are_the_producers_required_field_read_by_token_position(self) -> None:
        """sol r5 B3: (a) a complete emitting ProRes capture declaring output=1920x1440 whose RENDER_VERIFIED line carries no dimensions= read PASS under empty criteria (the
        geometry check ran only when some ' dimensions=' substring was found); (b) a valid dimensions=1920x1440 beside container_probe=C:/test/kit dimensions=archive/ffprobe.exe
        (a field-like token inside the probe path, which BatchRunner.cpp:803-810 prints verbatim) read INVALID. The producer writes dimensions= as the fifth field after the
        tag, so the reader takes it from that token position: missing (or not at that position) is EXPORT_OUTPUT_MISMATCH, and later text never counts as the field."""
        wide = self.CTL_START.replace("output=1920x1080 scaled=false", "output=1920x1440 scaled=true")
        done = "[BATCH] DONE view-0 exported=480 skipped=0 elapsed=60.0"
        def batch(verified: str) -> str:
            return "\n".join((wide, verified, done)) + "\n"
        scaled_log = piped_stage_log(480, scale_ms=6.0)
        moved = self.producer_verified(480, None).replace(" bytes=9 ", " bytes=9 dimensions=1920x1440 ")
        bad = [self.producer_verified(480, None), self.producer_verified(480, ""), moved]
        good = [self.producer_verified(480, "1920x1440", probe="C:/test/kit dimensions=archive/ffprobe.exe"), self.producer_verified(480, "1920x1440")]
        proc, got = evidence_cases([self.ctl(scaled_log, batch=batch(v), criteria=[]) for v in bad] + [self.ctl(scaled_log, batch=batch(v)) for v in good])
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        for v, g in zip(bad, got[:len(bad)]):
            with self.subTest(verified=v):
                self.assertEqual(g["outcome"], "INVALID", g)
                self.assertTrue(any(p.startswith("EXPORT_OUTPUT_MISMATCH") and "RENDER_VERIFIED" in p and "dimensions=" in p for p in g["problems"]), g)
        for v, g in zip(good, got[len(bad):]):
            with self.subTest(verified=v):
                assert_clean_but_dual_iso_unknown(self, g)

    def test_r6_sol_b8_a_rounded_zero_on_a_dual_iso_leg_keeps_the_mismatch_and_claims_no_unattempted_frame(self) -> None:
        """sol r5 B8: a rejected attempt of 0.0004 ms writes llrawproc_dual_iso ms=0.000 (StageTiming.h:223 %.3f) on a dualIsoExpected=true leg, and the verdict detail said
        none of the timed frames ATTEMPTED dual-ISO, which the rounded timer cannot show. The mismatch outcome stays (no reconstruction is that short); the detail reports
        the observed rounded figure and makes no claim about attempts."""
        log = piped_stage_log(480, dual_iso_ms=0.0)
        proc, got = evidence_cases([self.ctl(log)])
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        g = got[0]
        self.assertEqual(g["outcome"], "INVALID", g)
        self.assertTrue(g["classMismatch"], g)
        self.assertIs(g["metrics"]["dualIsoClassAgrees"], False, g)
        self.assertEqual(g["metrics"]["dualIsoActiveFrames"], 0, g)
        self.assertTrue(g["detail"].startswith("CLIP_CLASS_MISMATCH: "), g)
        self.assertIn("0.000 ms on every one of 480 timed frame(s)", g["detail"])
        self.assertIn("rounded", g["detail"])
        self.assertIsNone(re.search(r"none of .*attempted|no (?:dual-ISO )?attempt ran|did not attempt", g["detail"]), g["detail"])

    # --- r7: sol r6 on b8445c52, the one blocker only (a top-level RENDER_VERIFIED field named twice; hub ruling HUB-TICK 20261124T0602Z)
    R7_START = ("[BATCH] RENDER_START view-0 codec=prores container=mov source=1920x1080 output=1920x1440 scaled=true fps=24 frames=1 cutIn=1 cutOut=1 "
                "out=view-0.mov")
    R7_DONE = "[BATCH] DONE view-0 exported=1 skipped=0 elapsed=1.0"
    R7_HEAD = "[BATCH] RENDER_VERIFIED view-0 decoded_frames=1 decoded_duration=0.042 decoded_frame_bytes=1"

    @classmethod
    def r7_rows(cls) -> tuple:
        """(bad, good) RENDER_VERIFIED lines for one complete one-frame emitting ProRes capture declaring output=1920x1440. bad: a field the rendered runner writes once
        (BatchRunner.cpp:803, every field before container_probe=) named twice at top level, sol r6's literal row first. good: the producer's own line, and one whose
        verbatim probe path holds field-like text (r6 B3: never the field)."""
        h = cls.R7_HEAD
        bad = [f"{h} dimensions=1920x1440 bytes=9 dimensions=1280x720 container_probe=C:/kit/ffprobe.exe",   # sol r6's literal row
               f"{h} dimensions=1920x1440 bytes=9 dimensions=1920x1440 container_probe=C:/kit/ffprobe.exe",  # the predecessor (b02a6634) rejected any second dimensions=
               f"{h} dimensions=1920x1440 bytes=9 dimensions=1280x720",                                      # no probe field at all: the whole line is top level
               f"{h} dimensions=1920x1440 bytes=9 decoded_frames=30 container_probe=C:/kit/ffprobe.exe",
               f"{h} dimensions=1920x1440 bytes=9 bytes=0 container_probe=C:/kit/ffprobe.exe",
               f"{h} dimensions=1920x1440 bytes=9 decoded_duration=9.000 container_probe=C:/kit/ffprobe.exe",
               f"{h} dimensions=1920x1440 bytes=9 decoded_frame_bytes=7 container_probe=C:/kit/ffprobe.exe",
               f"{h} dimensions=1920x1440 dimensions=1280x720 bytes=9 container_probe=C:/kit/ffprobe.exe"]   # r6 row: before bytes=, already INVALID
        tail = " probe_source=ffprobe-json codec=prores container=mov sar=1:1 dar=4:3"
        # (EXPORT-RENDER-PIPE-TIMING-3 r1 forced companion, rule G2: a probe path component that reads as a field of the line in its shape is that field named again,
        # so the r6 B3 field-like-path control is INVALID now; a component not of the field's shape stays the clean control)
        bad.append(f"{h} dimensions=1920x1440 bytes=9 container_probe=C:/kit dimensions=1280x720 decoded_frames=30 bytes=0/ffprobe.exe{tail}")
        good = [f"{h} dimensions=1920x1440 bytes=9 container_probe=C:/kit/ffprobe.exe{tail}",
                f"{h} dimensions=1920x1440 bytes=9 container_probe=C:/kit dimensions=archive/ffprobe.exe{tail}"]
        return bad, good

    def r7_case(self, verified: str, start: str | None = None, done: str | None = None) -> dict:
        batch = "\n".join((self.R7_START if start is None else start, verified, self.R7_DONE if done is None else done)) + "\n"
        return prores_case(maxFrames=1, dualIsoExpected=True, stage=piped_stage_log(1, scale_ms=6.0), batch=batch, criteria=[])

    def test_r7_sol_b1_a_top_level_render_verified_field_named_twice_is_invalid(self) -> None:
        """sol r6 B1: a complete one-frame emitting ProRes capture declaring output=1920x1440 whose RENDER_VERIFIED carries `dimensions=1920x1440 bytes=9
        dimensions=1280x720 container_probe=C:/kit/ffprobe.exe` read PASS under empty criteria (renderPipeTimed=true, problems=[]): the r6 token reader stopped at bytes=,
        and the predecessor's whole-line count had rejected the second value. The class: every field the rendered runner writes once before container_probe= (whose value
        is a verbatim path) named twice at top level is EXPORT_OUTPUT_MISMATCH, whatever field it is. Controls: the producer's own line, and field-like text inside the
        probe path (r6 B3), stay clean."""
        bad, good = self.r7_rows()
        proc, got = evidence_cases([self.r7_case(v) for v in bad + good])
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        for v, g in zip(bad, got[:len(bad)]):
            with self.subTest(verified=v):
                self.assertEqual(g["outcome"], "INVALID", g)
                self.assertTrue(any(p.startswith("EXPORT_OUTPUT_MISMATCH") and "RENDER_VERIFIED" in p for p in g["problems"]), g)
        for v, g in zip(good, got[len(bad):]):
            with self.subTest(verified=v):
                self.assertEqual(g["problems"], [], g)
                self.assertFalse(g["classMismatch"], g)
                self.assertIs(g["metrics"]["renderPipeTimed"], True, g)
                self.assertEqual(g["outcome"], "PASS", g)

    def test_r7_sol_b1_sweep_render_start_and_done_already_refuse_a_contradictory_repeat(self) -> None:
        """r7 sibling sweep (no fix owed): RENDER_START counts each key once before out= (Get-DvRenderStartDeclaration), and DONE is anchored at both ends, so a repeated
        exported= moves into DONE's clip name, which is then not the clip RENDER_START and RENDER_VERIFIED name. Both read INVALID before and after r7."""
        # (EXPORT-RENDER-PIPE-TIMING-2 r2 forced companion: the ok line carries the producer's whole trailer, so each row fails on the line it names and nothing else)
        ok = f"{self.R7_HEAD} dimensions=1920x1440 bytes=9 container_probe=C:/kit/ffprobe.exe{self.T2_TRAILER}"
        start2 = self.R7_START.replace(" out=view-0.mov", " output=1280x720 out=view-0.mov")
        done2 = "[BATCH] DONE view-0 exported=30 skipped=0 elapsed=1.0 exported=1 skipped=0 elapsed=1.0"
        proc, got = evidence_cases([self.r7_case(ok, start=start2), self.r7_case(ok, done=done2), self.r7_case(ok)])
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        for g in got[:2]:
            self.assertEqual(g["outcome"], "INVALID", g)
        self.assertTrue(any(p.startswith("EXPORT_PROFILE_ABSENT") and "RENDER_START" in p for p in got[0]["problems"]), got[0])
        self.assertTrue(any(p.startswith("EXPORT_OUTPUT_MISMATCH") and "DONE" in p for p in got[1]["problems"]), got[1])
        self.assertEqual((got[2]["problems"], got[2]["outcome"]), ([], "PASS"), got[2])

    # --- EXPORT-RENDER-PIPE-TIMING-2 r2: ONE line grammar for RENDER_START / RENDER_VERIFIED / DONE (fable / opus key3 / sol r7 on 18c52966: a field after the
    # verbatim probe path, or a clip spelled like a key, defeated the marker search). Each row is one complete one-frame emitting ProRes capture under empty criteria.
    T2_TRAILER = " probe_source=ffprobe-json codec=prores container=mov sar=1:1 dar=4:3"

    @staticmethod
    def t2_start(c: str = "view-0") -> str:
        return (f"[BATCH] RENDER_START {c} codec=prores container=mov source=1920x1080 output=1920x1440 scaled=true fps=24 frames=1 cutIn=1 cutOut=1 "
                "out=view-0.mov")

    @staticmethod
    def t2_head(c: str = "view-0") -> str:
        return f"[BATCH] RENDER_VERIFIED {c} decoded_frames=1 decoded_duration=0.042 decoded_frame_bytes=1"

    @classmethod
    def t2_verified(cls, c: str = "view-0", probe: str = "C:/kit/ffprobe.exe") -> str:
        return f"{cls.t2_head(c)} dimensions=1920x1440 bytes=9 container_probe={probe}{cls.T2_TRAILER}"

    @staticmethod
    def t2_done(c: str = "view-0") -> str:
        return f"[BATCH] DONE {c} exported=1 skipped=0 elapsed=1.0"

    @classmethod
    def t2_rows(cls) -> list:
        """(label, start, verified lines, done, joiner, expect) where expect is 'PASS' or (code, kind, key or None)."""
        S, H, V, D, TR = cls.t2_start, cls.t2_head, cls.t2_verified, cls.t2_done, cls.T2_TRAILER
        V0, S0, D0 = V(), S(), D()
        RV, RS, DN = "RENDER_VERIFIED", "RENDER_START", "DONE"
        OM, PA, BU = "EXPORT_OUTPUT_MISMATCH", "EXPORT_PROFILE_ABSENT", "EXPORT_BATCH_LOG_UNREADABLE"
        cp = "container_probe=x"
        k1 = f"{H(cp)} dimensions=1920x1440 bytes=9 dimensions=1280x720 container_probe=C:/kit/ffprobe.exe"
        k4 = f"{cls.R7_HEAD} dimensions=1920x1440 bytes=9 dimensions=1280x720 container_probe=C:/kit/ffprobe.exe"
        def row(label, expect, v=None, c="view-0", s=None, d=None, extra=(), joiner="\n"):
            return (label, S(c) if s is None else s, [V(c) if v is None else v, *extra], D(c) if d is None else d, joiner, expect)
        return [
            row("K1", (OM, RV, "dimensions="), v=k1, c=cp),
            row("K1t", (OM, RV, "dimensions="), v=k1 + TR, c=cp),
            row("K2", (OM, RV, "dimensions="), v=V0 + " dimensions=1280x720"),
            row("K3a", (OM, RV, "decoded_frames="), v=V0 + " decoded_frames=30"),
            row("K3b", (OM, RV, "codec="), v=V0 + " codec=h264"),
            row("K4", (OM, RV, "dimensions="), v=k4),
            row("K4t", (OM, RV, "dimensions="), v=k4 + TR),
            row("BY-L", (OM, RV, "bytes="), v=f"{H()} dimensions=1920x1440 bytes=0 bytes=9 container_probe=C:/kit/ffprobe.exe{TR}"),
            row("BY-T", (OM, RV, "bytes="), v=V0 + " bytes=0"),
            row("BY-C+", "PASS", c="bytes=0"),
            row("BY-C-", (OM, RV, "bytes="), v=V("bytes=0") + " bytes=0", c="bytes=0"),
            row("DF-L", (OM, RV, "decoded_frames="),
                v=f"[BATCH] RENDER_VERIFIED view-0 decoded_frames=1 decoded_frames=1 decoded_duration=0.042 decoded_frame_bytes=1 dimensions=1920x1440 bytes=9 "
                  f"container_probe=C:/kit/ffprobe.exe{TR}"),
            row("DF-C+", "PASS", c="decoded_frames=1"),
            row("DF-C-", (OM, RV, "decoded_frames="), v=V("decoded_frames=1") + " decoded_frames=30", c="decoded_frames=1"),
            row("CO-LV", (OM, RV, "codec="), v=V0.replace(" codec=prores ", " codec=h264 codec=prores ")),
            row("CO-LS", (PA, RS, "codec="), s=S0.replace("codec=prores container=mov", "codec=prores codec=h264 container=mov")),
            row("CO-C+", "PASS", c="codec=h264"),
            row("CO-C-", (OM, RV, "codec="), v=V("codec=h264") + " codec=h264", c="codec=h264"),
            row("DI-L", (OM, RV, "dimensions="), v=f"{H()} dimensions=1280x720 dimensions=1920x1440 bytes=9 container_probe=C:/kit/ffprobe.exe{TR}"),
            row("DI-C+", "PASS", c="dimensions=1280x720"),
            row("DI-C-", (OM, RV, "dimensions="), v=V("dimensions=1280x720") + " dimensions=1280x720", c="dimensions=1280x720"),
            row("CT-LV", (OM, RV, "container="), v=V0.replace(" container=mov sar=", " container=mp4 container=mov sar=")),
            row("CT-LS", (PA, RS, "container="), s=S0.replace("container=mov source=", "container=mov container=mp4 source=")),
            row("CT-T", (OM, RV, "container="), v=V0 + " container=mp4"),
            row("CT-C+", "PASS", c="container=mp4"),
            row("CT-C-", (OM, RV, "container="), v=V("container=mp4") + " container=mp4", c="container=mp4"),
            row("CP-T", (OM, RV, "container_probe="), v=V0 + " container_probe=D:/x/ffprobe.exe"),
            row("CP-C+", "PASS", c=cp),
            row("F1", (OM, RV, None), v=f"{H()} dimensions=1920x1440 bytes=9 x\tdimensions=1280x720 container_probe=C:/kit/ffprobe.exe{TR}"),
            row("F2", (OM, RV, "container_probe="), v=f"{H()} dimensions=1920x1440 bytes=9 DIMENSIONS=1280x720 container_probe=C:/kit/ffprobe.exe{TR}"),
            row("F3", (OM, RV, "bytes="), v=f"{H()} dimensions=1920x1440 bytes=9;dimensions=1280x720 container_probe=C:/kit/ffprobe.exe{TR}"),
            row("F4", (OM, RV, "container_probe="), v=f"{H()} dimensions=1920x1440 bytes=9 extra=1 container_probe=C:/kit/ffprobe.exe{TR}"),
            row("F5", (OM, RV, None), extra=("[BATCH] RENDER_VERIFIED garbage",)),
            row("F6", (OM, RV, None), v=V0.replace(" probe_source=", "\u2028probe_source=")),
            row("F7", "PASS", c="my clip"),
            row("F8", "PASS", joiner="\r\n"),
            # (EXPORT-RENDER-PIPE-TIMING-3 r1, rule G2, sol r4 B3 / key3 r4 H2: reversal of the r2 design. A space-delimited component of the verbatim probe path that reads
            # as a field of its line in that field's shape is that field named again, so the line is refused fail-closed; field-like text NOT of the field's shape stays clean)
            row("F9", (OM, RV, "container_probe="), v=V(probe="C:/kit dimensions=1280x720 decoded_frames=30 bytes=0/ffprobe.exe")),
            row("F10", (OM, RV, "container_probe="), v=V(probe="C:/a probe_source=none codec=h264 container=mp4 sar=2:1 dar=1:1")),
            # (TIMING-3 r1 forced companion, rule G2: the field named again inside the out= slot is refused by RENDER_START's own grammar code, before the leaf binding)
            row("F11", (PA, RS, "out="), s=S0 + " codec=h264"),
            row("F12", (BU, DN, "exported="), d=D0 + " exported=1"),
            # (r4, sol r3 B4 forced companion: the repeated triplet is now refused by DONE's own grammar, before the clip is bound to RENDER_VERIFIED's)
            # (TIMING-3 r1, rule G1: DONE's clip is positional, never field-parsed, and is BOUND to the ProRes witness: RENDER_VERIFIED's ordinal prefix refuses it)
            row("F13", (OM, RV, "view-0 exported=30 skipped=0 elapsed=1.0"), d="[BATCH] DONE view-0 exported=30 skipped=0 elapsed=1.0 exported=1 skipped=0 elapsed=1.0"),
            row("F14", (PA, RS, "out="), s=S0.replace(" out=", " output=1280x720 out=")),
        ]

    @staticmethod
    def t2_case(start: str, verified: list, done: str, joiner: str = "\n") -> dict:
        batch = joiner.join([start, *verified, done]) + joiner
        return prores_case(maxFrames=1, dualIsoExpected=True, stage=piped_stage_log(1, scale_ms=6.0), batch=batch, criteria=[])

    def test_t2_r2_one_line_grammar_binds_every_field_at_its_position(self) -> None:
        """EXPORT-RENDER-PIPE-TIMING-2 r2: the reader takes RENDER_START, RENDER_VERIFIED and DONE apart by ONE positional grammar (BatchRunner.cpp:471, :803, :821),
        so a field named again after its position (after the verbatim probe path too), an unknown or case-changed key, a tab-joined or ;-joined token, a control or
        line-separator character, or a second line of the kind is INVALID with the kind's code, and a clip spelled like a key (a legal completeBaseName) or holding a
        space, CRLF framing and field-like text inside the probe path are clean."""
        rows = self.t2_rows()
        proc, got = evidence_cases([self.t2_case(s, v, d, j) for _, s, v, d, j, _ in rows])
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        for (label, _, _, _, _, expect), g in zip(rows, got):
            with self.subTest(row=label):
                if expect == "PASS":
                    self.assertEqual(g["problems"], [], g)
                    self.assertIs(g["metrics"]["renderPipeTimed"], True, g)
                    self.assertEqual(g["outcome"], "PASS", g)
                else:
                    code, kind, key = expect
                    self.assertEqual(g["outcome"], "INVALID", g)
                    self.assertTrue(any(p.startswith(code) and kind in p and (key is None or key in p) for p in g["problems"]), g)

    def test_t2_r2_a_grammar_message_names_the_kind_the_expected_key_and_the_token_found(self) -> None:
        """The grammar's message is the design's: kind, field number, expected key and the token found; and a verification that fails the grammar adds no second
        (dimensions binding) problem."""
        k4 = f"{self.R7_HEAD} dimensions=1920x1440 bytes=9 dimensions=1280x720 container_probe=C:/kit/ffprobe.exe{self.T2_TRAILER}"
        proc, got = evidence_cases([self.t2_case(self.t2_start(), [k4], self.t2_done())])
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        self.assertEqual(got[0]["problems"], ["EXPORT_OUTPUT_MISMATCH: RENDER_VERIFIED is not in the rendered runner's form (BatchRunner.cpp:803): at field 6 it expects "
                                              "container_probe= and finds 'dimensions=1280x720'"], got[0])

    def test_t2_r3_each_unicode_line_separator_in_a_batch_line_is_refused(self) -> None:
        """EXPORT-RENDER-PIPE-TIMING-2 r3 (CI red on 61c6d229: the forbidden-character class carried U+2028 and U+2029 as literal characters, so the module was not
        ASCII): U+2028, U+2029 and U+0085, each written here as an escape, inside a RENDER_VERIFIED line are refused as on 61c6d229 (the escape change must not weaken it)."""
        chars = {"U+2028": "\u2028", "U+2029": "\u2029", "U+0085": "\u0085"}
        v0 = self.t2_verified()
        proc, got = evidence_cases([self.t2_case(self.t2_start(), [v0.replace(" probe_source=", f"{ch}probe_source=")], self.t2_done()) for ch in chars.values()])
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        for (name, _), g in zip(chars.items(), got):
            with self.subTest(char=name):
                self.assertEqual(g["outcome"], "INVALID", g)
                self.assertTrue(any(p.startswith("EXPORT_OUTPUT_MISMATCH") and "RENDER_VERIFIED" in p for p in g["problems"]), g)

    # --- EXPORT-RENDER-PIPE-TIMING-2 r4 (sol r3 on 5aa6629a, B1-B4): each row is a malformed line the r2 grammar still read as valid evidence.
    # The producer's no-probe trailer (BatchRunner.cpp:810-819): container_probe=unavailable, then probe_source=none and four 'unchecked' facts.
    T4_NO_PROBE = " probe_source=none codec=unchecked container=unchecked sar=unchecked dar=unchecked"

    @classmethod
    def t4_no_probe(cls, between: str = "", trailer: str | None = None, probe: str = "unavailable") -> str:
        return f"{cls.t2_head()} dimensions=1920x1440 bytes=9 container_probe={probe}{between}{cls.T4_NO_PROBE if trailer is None else trailer}"

    def test_t2_r4_b1_a_field_between_the_no_probe_sentinel_and_its_trailer_is_invalid(self) -> None:
        """sol r3 B1 (repro verbatim): on an otherwise clean emitting one-frame export, dimensions=1280x720 after container_probe=unavailable and before
        probe_source=none read PASS, renderPipeTimed=true, problems=[]; a repeated probe_source and an extra separator at that boundary passed too. 'unavailable' is the
        producer's fixed sentinel and is printed only with probe_source=none and four 'unchecked' facts, so the sentinel binds its trailer both ways. Controls: the
        producer's own no-probe line stays clean. (TIMING-3 r1: F9 / F10 above are no longer controls: by rule G2 a probe path component that reads as a
        field of the line in its shape is that field named again, INVALID; `container_probe=C:/kit dimensions=archive/ffprobe.exe` is the clean control now.)"""
        rows = [("NP-OK", self.t4_no_probe(), "PASS"),
                ("B1", self.t4_no_probe(" dimensions=1280x720"), "INVALID"),
                ("B1-PS-REPEAT", self.t4_no_probe(" probe_source=none"), "INVALID"),
                ("B1-PS-CONFLICT", self.t4_no_probe(" probe_source=ffprobe-json"), "INVALID"),
                ("B1-SEPARATOR", self.t4_no_probe(" "), "INVALID"),
                ("B1-FACTS", self.t4_no_probe(trailer=self.T2_TRAILER.replace("ffprobe-json", "none")), "INVALID"),
                ("B1-SENTINEL-PARSED", self.t4_no_probe(trailer=self.T2_TRAILER), "INVALID"),
                ("B1-PATH-NONE", self.t4_no_probe(probe="C:/kit/ffprobe.exe"), "INVALID")]
        proc, got = evidence_cases([self.t2_case(self.t2_start(), [v], self.t2_done()) for _, v, _ in rows])
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        for (label, _, expect), g in zip(rows, got):
            with self.subTest(row=label):
                if expect == "PASS":
                    self.assertEqual((g["problems"], g["outcome"]), ([], "PASS"), g)
                    self.assertIs(g["metrics"]["renderPipeTimed"], True, g)
                else:
                    self.assertEqual(g["outcome"], "INVALID", g)
                    self.assertTrue(any(p.startswith("EXPORT_OUTPUT_MISMATCH") and "RENDER_VERIFIED" in p and "container_probe=" in p for p in g["problems"]), g)

    def test_t2_r4_b4_a_second_done_count_triplet_is_invalid_on_cdng(self) -> None:
        """sol r3 B4 (repro verbatim): a valid 30-frame CDNG fixture with `DONE view-0 exported=29 skipped=1 elapsed=40.0 exported=30 skipped=0 elapsed=20.0` read PASS:
        the first triplet was absorbed into the clip, and CDNG has no RENDER_START to bind the clip as ProRes does. A DONE field named again just before the peeled
        trailer is a repeat (any route). Sibling rows: a repeated elapsed= alone, a repeated skipped= alone, and the ProRes route. Controls: the clean fixture, and a
        one-token clip spelled like a DONE key (a legal completeBaseName; the clip is required, so it is no repeat)."""
        two = "[BATCH] Start\n[BATCH] DONE view-0 exported=29 skipped=1 elapsed=40.0 exported=30 skipped=0 elapsed=20.0\n"
        rows = [("CDNG-OK", cdng_case(), "PASS", None),
                ("B4", cdng_case(batch=two), "INVALID", "elapsed="),
                ("B4-ELAPSED", cdng_case(batch="[BATCH] DONE view-0 elapsed=40.0 exported=30 skipped=0 elapsed=20.0\n"), "INVALID", "elapsed="),
                ("B4-SKIPPED", cdng_case(batch="[BATCH] DONE view-0 skipped=1 exported=30 skipped=0 elapsed=20.0\n"), "INVALID", "skipped="),
                # (TIMING-3 r1, rule G1: the ProRes route refuses it by its witness, RENDER_START / RENDER_VERIFIED's ordinal prefix, naming DONE's clip text)
                ("B4-PRORES", self.t2_case(self.t2_start(), [self.t2_verified()], "[BATCH] DONE view-0 exported=1 skipped=0 elapsed=1.0 exported=1 skipped=0 elapsed=1.0"),
                 "INVALID-PRORES", "view-0 exported=1 skipped=0 elapsed=1.0"),
                # (r4 adversary pass 2 A1 on 2d8e9bf2, input verbatim: an extra separator before the second triplet left an empty last token and bypassed the check)
                ("A1-SEPARATOR", cdng_case(batch="[BATCH] DONE owner-clip exported=29 skipped=1 elapsed=40.0  exported=30 skipped=0 elapsed=20.0\n"), "INVALID", "elapsed="),
                # (r4 adversary pass 3 A1 on 68f078d6, input shape verbatim on the 30-frame fixture: a triplet buried in the clip, followed by more clip text)
                ("A1P3-BURIED", cdng_case(batch="[BATCH] DONE view-0 exported=29 skipped=1 elapsed=40.0 x exported=30 skipped=0 elapsed=20.0\n"), "INVALID", "elapsed="),
                ("A1P3-LEADING", cdng_case(batch="[BATCH] DONE exported=29 x exported=30 skipped=0 elapsed=20.0\n"), "INVALID", "exported="),
                ("CDNG-CLIP-SPACE", cdng_case(batch="[BATCH] DONE my clip exported=30 skipped=0 elapsed=20.0\n", manifest=output_manifest(30, clip="my clip")), "PASS", None),
                ("CDNG-CLIP-KEY", cdng_case(batch="[BATCH] DONE elapsed=1.0 exported=30 skipped=0 elapsed=20.0\n", manifest=output_manifest(30, clip="elapsed=1.0")), "PASS", None)]
        proc, got = evidence_cases([c for _, c, _, _ in rows])
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        for (label, _, expect, key), g in zip(rows, got):
            with self.subTest(row=label):
                if expect == "PASS":
                    self.assertEqual((g["problems"], g["outcome"]), ([], "PASS"), g)
                elif expect == "INVALID-PRORES":
                    self.assertEqual(g["outcome"], "INVALID", g)
                    self.assertTrue(any(p.startswith("EXPORT_OUTPUT_MISMATCH") and ("RENDER_START" in p or "RENDER_VERIFIED" in p) and key in p for p in g["problems"]), g)
                else:
                    self.assertEqual(g["outcome"], "INVALID", g)
                    self.assertTrue(any(p.startswith("EXPORT_BATCH_LOG_UNREADABLE") and "DONE" in p and key in p for p in g["problems"]), g)

    def test_t2_r4_b3_a_present_render_start_is_read_by_the_grammar_on_an_older_or_unknown_build(self) -> None:
        """sol r3 B3 (repro verbatim): with the older build 2b796198 and otherwise valid older-format evidence, output=1280x720 inserted just before out= on a line
        already carrying output=1x1 read PASS with no problem, and so did `RENDER_START:`: the declaration was read only when the build emits this card's stages. A
        PRESENT RENDER_START is now read by the one grammar and the declaration's own checks on every ProRes route; an absent one on an older build adds nothing (a
        receipt from before RENDER_START re-derives the same). The same holds for a build this repo cannot name ('unknown')."""
        import subprocess
        base = "2b79619832444c0a63a8573d04f6cd02a4a113dc"
        if subprocess.run(["git", "-C", str(ROOT), "cat-file", "-t", base], capture_output=True, text=True).stdout.strip() != "commit":
            self.skipTest("the base commit is not in this clone (a shallow checkout)")
        old = stage_log(480)
        dup = self.CTL_START.replace(" out=", " output=1280x720 out=")
        colon = self.CTL_START.replace("RENDER_START view-0 ", "RENDER_START: view-0 ")
        no_start = self.ctl_batch().split("\n", 1)[1]
        rows = []
        for build in (base, BUILD_ID):
            rows += [(f"{build[:8]}-OK", self.ctl(old, buildId=build), "PASS"),
                     (f"{build[:8]}-NO-START", self.ctl(old, buildId=build, batch=no_start), "PASS"),
                     (f"{build[:8]}-B3-DUP-OUTPUT", self.ctl(old, buildId=build, batch=self.ctl_batch(start=dup)), "INVALID"),
                     (f"{build[:8]}-B3-COLON", self.ctl(old, buildId=build, batch=self.ctl_batch(start=colon)), "INVALID")]
            # (r4 adversary pass 2 A4 on 2d8e9bf2: a present declaration on the older route binds as on the emitting one: the producer's order, the manifest's .mov, the
            # verified dimensions and the timed window; scaled= alone stays with the emitting route, since an older build times no export_scale)
            done = "[BATCH] DONE view-0 exported=480 skipped=0 elapsed=60.0"
            rows += [(f"{build[:8]}-A4-ORDER", self.ctl(old, buildId=build, batch=self.ctl_batch(order=("done", "verified", "start"))), "INVALID"),
                     (f"{build[:8]}-A4-OUT", self.ctl(old, buildId=build, batch=self.ctl_batch(start=self.CTL_START.replace("out=view-0.mov", "out=other.mov"))), "INVALID"),
                     (f"{build[:8]}-A4-DIMS", self.ctl(old, buildId=build, batch=f"{self.CTL_START}\n{verified_line(480, '1920x1440')}\n{done}\n"), "INVALID"),
                     (f"{build[:8]}-A4-WINDOW", self.ctl(old, buildId=build, batch=self.ctl_batch(start=self.CTL_START.replace("cutIn=1 cutOut=480", "cutIn=101 cutOut=580"))), "INVALID")]
        proc, got = evidence_cases([c for _, c, _ in rows])
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        for (label, _, expect), g in zip(rows, got):
            with self.subTest(row=label):
                if expect == "PASS":
                    self.assertEqual(g["problems"], [], "an older build's valid (or absent) declaration raises no problem")
                else:
                    self.assertEqual(g["outcome"], "INVALID", g)
                    self.assertTrue(any("RENDER_START" in p and p.split(":")[0] in ("EXPORT_PROFILE_ABSENT", "EXPORT_OUTPUT_MISMATCH", "EXPORT_STAGE_WINDOW_MISMATCH") for p in g["problems"]), g)

    # --- EXPORT-RENDER-PIPE-TIMING-3 r1 (sol r4 on 14a9b47b, B1-B3, H-ISO; key3 r4 H1 / H2): rule G. G1 DONE's clip is positional, never field-parsed, and bound to a
    # witness per format (ProRes: RENDER_START / RENDER_VERIFIED's ordinal prefix; CDNG: each DNG leaf the manifest names is <clip>_<frame>.dng). G2 every field key
    # at most once per line: a space-delimited token of a verbatim path slot (out= / container_probe=) that reads as a field of its line in its shape is that field
    # named again. G3 the no-probe sentinel rule is unchanged.
    T3_CLIP = "take elapsed=1.0"

    @classmethod
    def t3_prores(cls, clip: str = "view-0", start: str | None = None, verified: str | None = None, done: str | None = None, leaf: str | None = None) -> dict:
        s = cls.t2_start(clip).replace("out=view-0.mov", f"out={clip}.mov") if start is None else start
        c = cls.t2_case(s, [cls.t2_verified(clip) if verified is None else verified], cls.t2_done(clip) if done is None else done)
        c["manifest"] = output_manifest(1, "mov", clip=clip if leaf is None else leaf[:-4])
        return c

    def t3_check(self, rows: list, prelude: str = "", **env: str) -> None:
        """rows: (label, case, expect) where expect is 'PASS' or (code prefix, [needles...]). prelude / env go to evidence_cases (TIMING-3 r2)."""
        proc, got = evidence_cases([c for _, c, _ in rows], prelude, **env)
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        # (TIMING-3 r2, sol r1 hardening: a result list short of its rows would let zip leave a fixture unasserted)
        self.assertEqual(len(got), len(rows), proc.stdout[-3000:] + proc.stderr[-3000:])
        for (label, _, expect), g in zip(rows, got):
            with self.subTest(row=label):
                if expect == "PASS":
                    self.assertEqual((g["problems"], g["outcome"]), ([], "PASS"), g)
                else:
                    code, needles = expect
                    self.assertEqual(g["outcome"], "INVALID", g)
                    self.assertTrue(any(p.startswith(code) and all(n in p for n in needles) for p in g["problems"]), g)

    def test_t3_r1_b1_a_clip_holding_field_text_is_the_clip_bound_to_its_witness(self) -> None:
        """sol r4 B1 (repro verbatim): the batch runner writes the clip as completeBaseName (BatchRunner.cpp:324), so `take elapsed=1.0.MLV` writes DONE take
        elapsed=1.0 exported=30 skipped=0 elapsed=20.0; the r4 clip-token scan read it INVALID. The clip is positional and bound (G1). CDNG-WITNESS: a DONE of
        another clip than the manifest's leaves is refused by the CDNG witness (CdngSequenceExport.cpp:269-280). key3 r4 H1 rows are closed by the class."""
        BU = "EXPORT_BATCH_LOG_UNREADABLE"
        c = self.T3_CLIP
        done = lambda clip: f"[BATCH] DONE {clip} exported=30 skipped=0 elapsed=20.0\n"
        self.t3_check([
            ("B1-PRORES", self.t3_prores(c), "PASS"),
            ("B1-CDNG", cdng_case(batch=done(c), manifest=output_manifest(30, clip=c)), "PASS"),
            ("CDNG-WITNESS", cdng_case(batch=done("view-0"), manifest=output_manifest(30, clip="other-clip")),
             (BU, ["DONE names the clip 'view-0'", "'other-clip_000000.dng'", "CdngSequenceExport.cpp:269-280"])),
            ("CDNG-WITNESS-DATED", cdng_case(batch=done("view-0"), manifest=json.dumps({**json.loads(output_manifest(30)), "first": {"name": "view-0_1_2026-11-24_0001_C0000_000000.dng", "bytes": 1000, "sha256": "1" * 64}, "last": {"name": "view-0_1_2026-11-24_0001_C0000_000029.dng", "bytes": 1000, "sha256": "2" * 64}})),
             # (TIMING-3 r2, F1, design-ordered reversal: r1 read this PASS, but the batch route writes only <clip>_<frame6>.dng (BatchRunner.cpp:1393 CODEC_CNDG_DEFAULT),
             # so these are the standard leaves of the clip view-0_1_2026-11-24_0001_C0000, not view-0's)
             (BU, ["DONE names the clip 'view-0'", "'view-0_1_2026-11-24_0001_C0000_000000.dng'"])),
            ("CDNG-WITNESS-PREFIX", cdng_case(batch=done("view"), manifest=output_manifest(30, clip="view-0")), (BU, ["DONE names the clip 'view'"])),
            ("KEY3-H1-DOUBLE-SPACE", cdng_case(batch="[BATCH] DONE  exported=29 exported=30 skipped=0 elapsed=20.0\n"), (BU, ["DONE"])),
            ("KEY3-H1-SHAPE", cdng_case(batch="[BATCH] DONE view-0 exported=29x exported=30 skipped=0 elapsed=20.0\n"), (BU, ["DONE", "view-0 exported=29x"])),
            ("CTL-TAKE-ONE", cdng_case(batch=done("take one"), manifest=output_manifest(30, clip="take one")), "PASS"),
            ("CTL-ONE-TOKEN", cdng_case(batch=done("elapsed=1.0"), manifest=output_manifest(30, clip="elapsed=1.0")), "PASS"),
            ("CTL-PRORES-TAKE-ONE", self.t3_prores("take one"), "PASS"),
            ("CTL-R3-B4", cdng_case(batch="[BATCH] DONE view-0 exported=29 skipped=1 elapsed=40.0 exported=30 skipped=0 elapsed=20.0\n"), (BU, ["DONE", "elapsed="])),
        ])

    # --- EXPORT-RENDER-PIPE-TIMING-3 r2 (sol r1 on ce790369, blocker; key3 r1 row 2): the CDNG witness binds only the leaf the batch route writes. The headless route
    # passes CODEC_CNDG_DEFAULT (BatchRunner.cpp:1393), so CdngSequenceExport.cpp:269-271 names every frame <clip>_<frame6>.dng; the dated form (:275-280) is never
    # written on it. Accepting the dated form let a standard leaf of clip view-0_1_2024-01-02_0001_C0000 certify DONE view-0, and a pair of one standard and one dated
    # endpoint pass (F1). F2: the endpoint pair binds by its stem (the leaf less its trailing _<frame>.dng), which must be DONE's clip for both, so a re-widened leaf
    # table still refuses both. Fixtures: sol's 480-frame shape under the shipped acceptance and supplementary criteria.
    T3R2_DATED = "view-0_1_2024-01-02_0001_C0000"
    # (elapsed=60.0 as sol's repro: 480 frames in 20 s is 41.7 ms a frame, under the fixture's 63 ms producer_frame, a containment mismatch of its own)
    T3R2_DONE480 = "[BATCH] Start\n[BATCH] DONE view-0 exported=480 skipped=0 elapsed=60.0\n"
    T3R2_WIDENED = r"\A(?:1_[0-9]{2,5}-[0-9]{2,5}-[0-9]{2,5}_0001_C0000_)?[0-9]{6,10}\.dng\z"   # r1's table, the form F1 removes

    @staticmethod
    def cdng_endpoints(count: int, first: str, last: str) -> str:
        m = json.loads(output_manifest(count))
        m["first"] = {"name": first, "bytes": 1000, "sha256": "1" * 64}
        m["last"] = {"name": last, "bytes": 1000, "sha256": "2" * 64}
        return json.dumps(m)

    def t3r2_rows(self) -> list:
        BU, dd = "EXPORT_BATCH_LOG_UNREADABLE", self.T3R2_DATED
        spec = leg("m16-1243-export-cdng-lossless")
        rows = []
        for role in ("acceptance", "supplementary"):
            crit = spec["criteria"][role]["cpu"]
            case = lambda first, last: cdng_case(maxFrames=480, profile=cdng_profile(480), batch=self.T3R2_DONE480, manifest=self.cdng_endpoints(480, first, last), criteria=crit)
            rows += [(f"{role}-CTL-480-OK", case("view-0_000000.dng", "view-0_000479.dng"), "PASS"),
                     (f"{role}-SOL-B-CROSS-CLIP", case(f"{dd}_000000.dng", f"{dd}_000479.dng"), (BU, ["DONE names the clip 'view-0'", f"'{dd}_000"])),
                     (f"{role}-SOL-B-MIXED", case("view-0_000000.dng", f"{dd}_000479.dng"), (BU, ["DONE names the clip 'view-0'", f"'{dd}_000479.dng'"]))]
        a = "a_1_2026-11-24_0001_C0000"
        done30 = lambda clip: f"[BATCH] DONE {clip} exported=30 skipped=0 elapsed=20.0\n"
        rows += [("KEY3-R1-ROW2", cdng_case(batch=done30("a"), manifest=self.cdng_endpoints(30, f"{a}_000000.dng", f"{a}_000029.dng")), (BU, ["DONE names the clip 'a'", f"'{a}_0000"])),
                 # (control: the same leaves ARE the standard leaves of the clip literally named a_1_2026-11-24_0001_C0000)
                 ("CTL-KEY3-R1-ROW2-OWN-CLIP", cdng_case(batch=done30(a), manifest=self.cdng_endpoints(30, f"{a}_000000.dng", f"{a}_000029.dng")), "PASS"),
                 ("CTL-B1-CDNG", cdng_case(batch=done30(self.T3_CLIP), manifest=output_manifest(30, clip=self.T3_CLIP)), "PASS")]
        return rows

    def test_t3_r2_sol_r1_the_cdng_witness_binds_only_the_leaf_the_batch_route_writes(self) -> None:
        """sol r1 blocker (repro verbatim in shape) and key3 r1 row 2: a foreign clip's standard leaves read as view-0's dated leaves, and a mixed endpoint pair, both
        read PASS under the shipped criteria. INVALID with the witness message (F1). Controls: the clean 480-frame run, the clip literally named by the dated stem,
        sol r4 B1's `take elapsed=1.0`."""
        self.t3_check(self.t3r2_rows())

    def test_t3_r2_f2_the_endpoint_pair_binds_by_its_stem_even_under_a_widened_leaf_table(self) -> None:
        """F2 (defence in depth): with $script:ExportCdngFrameLeaf re-widened to r1's dated alternation, the cross-clip and the mixed pair are still the witness
        problem, because each endpoint's stem (the leaf less its trailing _<frame>.dng) must be DONE's clip. The message names both leaves."""
        BU, dd = "EXPORT_BATCH_LOG_UNREADABLE", self.T3R2_DATED
        rows = []
        for label, case, expect in self.t3r2_rows():
            if "CROSS-CLIP" in label:
                expect = (BU, ["DONE names the clip 'view-0'", f"'{dd}_000000.dng'", f"'{dd}_000479.dng'"])
            elif "MIXED" in label:
                expect = (BU, ["DONE names the clip 'view-0'", "'view-0_000000.dng'", f"'{dd}_000479.dng'"])
            elif label == "KEY3-R1-ROW2":
                expect = (BU, ["DONE names the clip 'a'", "'a_1_2026-11-24_0001_C0000_000000.dng'", "'a_1_2026-11-24_0001_C0000_000029.dng'"])
            rows.append((label, case, expect))
        self.t3_check(rows, "& (Get-Module DualVenueRunner) { $script:ExportCdngFrameLeaf = $env:DVE_LEAF }\n", DVE_LEAF=self.T3R2_WIDENED)

    # --- EXPORT-PIPE-EVIDENCE-READER-HARDENING-1 r1 (sol r2 on f31c1b88, B1 blocker and H1). The headless route passes CODEC_CNDG_DEFAULT (BatchRunner.cpp:1393) and
    # CdngSequenceExport.cpp:269-271 prints getMlvFrameNumber, a uint32 (macros.h:35, mlv_object.h:52), with QString::arg's field width 6 and fill '0'. So the suffix is
    # exactly six digits (0 .. 999999, zero-padded) or seven to ten digits with no leading zero, at most 4294967295. Anything else is a name the writer cannot print.
    T3H_BAD = (("SOL-R2-B1-OVERPAD", "view-0_0000000.dng", "view-0_0000479.dng"), ("SOL-R2-B1-OVERFLOW", "view-0_4294967296.dng", "view-0_9999999999.dng"))
    T3H_PIN = (("PIN-UINT32-MAX", "view-0_4294967294.dng", "view-0_4294967295.dng"), ("PIN-SIX", "view-0_000000.dng", "view-0_000479.dng"),
               ("PIN-SEVEN", "view-0_999999.dng", "view-0_1000000.dng"))

    def t3h_case(self, first: str, last: str, crit) -> dict:
        return cdng_case(maxFrames=480, profile=cdng_profile(480), batch=self.T3R2_DONE480, manifest=self.cdng_endpoints(480, first, last), criteria=crit)

    def t3h_rows(self, pins: bool = True) -> list:
        BU = "EXPORT_BATCH_LOG_UNREADABLE"
        spec = leg("m16-1243-export-cdng-lossless")
        rows = []
        for role in ("acceptance", "supplementary"):
            crit = spec["criteria"][role]["cpu"]
            rows += [(f"{role}-{label}", self.t3h_case(first, last, crit), (BU, ["DONE names the clip 'view-0'", f"'{first}'", f"'{last}'"])) for label, first, last in self.T3H_BAD]
            if pins:
                rows += [(f"{role}-{label}", self.t3h_case(first, last, crit), "PASS") for label, first, last in self.T3H_PIN]
        return rows

    def test_reader_hardening_1_r1_sol_r2_b1_a_frame_suffix_the_writer_cannot_print_is_invalid(self) -> None:
        """sol r2 B1 (repro verbatim): with DONE view-0 exported=480 and otherwise valid evidence, view-0_0000000.dng / view-0_0000479.dng (overpadded) and
        view-0_4294967296.dng / view-0_9999999999.dng (past UINT32_MAX) read PASS under both shipped criterion sets. INVALID now, by the witness. PIN: the uint32 top,
        the six-digit form and the first seven-digit number stay PASS."""
        self.t3_check(self.t3h_rows())

    def test_reader_hardening_1_r1_sol_r2_b1_the_stem_check_refuses_them_under_a_widened_leaf_table(self) -> None:
        """B1 defence in depth: with $script:ExportCdngFrameLeaf re-widened to r1's table, the stem check (independent of the table) holds the same writer number."""
        self.t3_check(self.t3h_rows(pins=False), "& (Get-Module DualVenueRunner) { $script:ExportCdngFrameLeaf = $env:DVE_LEAF }\n", DVE_LEAF=self.T3R2_WIDENED)

    def test_reader_hardening_1_r1_sol_r2_h1_the_mixed_pair_diagnostic_names_both_endpoints(self) -> None:
        """sol r2 H1 (repro verbatim): first view-0_000000.dng, last view-0_1_2024-01-02_0001_C0000_000479.dng, DONE view-0: INVALID, and the shipped problem names
        BOTH leaves (it named only the offending one). Both endpoint orders."""
        BU, dd = "EXPORT_BATCH_LOG_UNREADABLE", self.T3R2_DATED
        crit = leg("m16-1243-export-cdng-lossless")["criteria"]["acceptance"]["cpu"]
        a, b = "view-0_000000.dng", f"{dd}_000479.dng"
        self.t3_check([(label, self.t3h_case(x, y, crit), (BU, ["DONE names the clip 'view-0'", f"'{x}'", f"'{y}'"])) for label, x, y in (("SOL-R2-H1", a, b), ("SOL-R2-H1-REVERSED", b, a))])

    def test_t3_r1_b2_b3_a_verbatim_path_slot_holding_a_field_named_again_is_invalid(self) -> None:
        """sol r4 B2 / B3 (repro verbatim) and key3 r4 H2: `out=C:/a.mov out=D:/out/view-0.mov` read PASS (the manifest binds the last leaf), and so did
        `container_probe=C:/kit/ffprobe.exe container_probe=D:/alt/ffprobe.exe`, a `dimensions=1280x720` or a `codec=h264` before probe_source=, and a repeated
        probe_source=ffprobe-json. G2: every field key at most once per line. Controls: `out=C:/my exports/view-0.mov` and `container_probe=C:/kit
        dimensions=archive/ffprobe.exe` (field-like text not of the field's shape)."""
        OM, PA = "EXPORT_OUTPUT_MISMATCH", "EXPORT_PROFILE_ABSENT"
        V = self.t2_verified
        two_out = self.t2_start().replace("out=view-0.mov", "out=C:/a.mov out=D:/out/view-0.mov")
        rows = [
            ("B2-EMITTING", self.t3_prores(start=two_out), (PA, ["RENDER_START", "out=", "'out=D:/out/view-0.mov'"])),
            ("B3-PROBE", self.t3_prores(verified=V(probe="C:/kit/ffprobe.exe container_probe=D:/alt/ffprobe.exe")), (OM, ["RENDER_VERIFIED", "container_probe="])),
            ("B3-DIMENSIONS", self.t3_prores(verified=V(probe="C:/kit/ffprobe.exe dimensions=1280x720")), (OM, ["RENDER_VERIFIED", "container_probe=", "dimensions="])),
            ("B3-CODEC", self.t3_prores(verified=V(probe="C:/kit/ffprobe.exe codec=h264")), (OM, ["RENDER_VERIFIED", "container_probe=", "codec="])),
            ("KEY3-H2-PROBE-SOURCE", self.t3_prores(verified=self.t2_head() + " dimensions=1920x1440 bytes=9 container_probe=C:/kit/ffprobe.exe probe_source=ffprobe-json"
                                                   " probe_source=ffprobe-json codec=prores container=mov sar=1:1 dar=4:3"),
             (OM, ["RENDER_VERIFIED", "container_probe=", "probe_source="])),
            ("CTL-OUT-SPACE", self.t3_prores(start=self.t2_start().replace("out=view-0.mov", "out=C:/my exports/view-0.mov")), "PASS"),
            ("CTL-PROBE-DIR", self.t3_prores(verified=V(probe="C:/kit dimensions=archive/ffprobe.exe")), "PASS"),
            ("CTL-NO-PROBE", self.t3_prores(verified=self.t4_no_probe()), "PASS"),
        ]
        import subprocess
        base = "2b79619832444c0a63a8573d04f6cd02a4a113dc"
        if subprocess.run(["git", "-C", str(ROOT), "cat-file", "-t", base], capture_output=True, text=True).stdout.strip() == "commit":
            rows.append(("B2-OLDER", self.ctl(stage_log(480), buildId=base, batch=self.ctl_batch(start=self.CTL_START.replace("out=view-0.mov", "out=C:/a.mov out=D:/out/view-0.mov"))),
                         (PA, ["RENDER_START", "out="])))
        self.t3_check(rows)

    def test_t3_r1_h_iso_a_line_separator_inside_a_value_is_refused_by_the_character_rule(self) -> None:
        """sol r4 hardening EXPORT-BATCH-LINE-FORBIDDEN-CLASS-ISOLATING-ROW-1 (PIN): U+2028, U+2029 and U+0085, written as escapes, placed INSIDE the probe path, the
        out= path and the clip (not on a boundary the positional grammar refuses on its own) are refused by the control-character rule, which names itself."""
        rows = []
        for name, ch in (("U+2028", "\u2028"), ("U+2029", "\u2029"), ("U+0085", "\u0085")):
            rows += [(f"{name}-PROBE", self.t3_prores(verified=self.t2_verified(probe=f"C:/kit{ch}/ffprobe.exe")), ("EXPORT_OUTPUT_MISMATCH", ["control or line-separator character"])),
                     (f"{name}-OUT", self.t3_prores(start=self.t2_start().replace("out=view-0.mov", f"out=C:/out{ch}/view-0.mov")), ("EXPORT_PROFILE_ABSENT", ["control or line-separator character"])),
                     (f"{name}-CLIP", self.t3_prores(clip=f"view{ch}-0"), ("EXPORT_BATCH_LOG_UNREADABLE", ["control or line-separator character"]))]
        self.t3_check(rows)


EXPORT_STUB_GENERATOR = r"""
param($SourceCommit,$BuildManifestSha256,$ClipId,$OutFile,$RepoRoot,$Venue,$Backend,$CpuQuiescenceThresholdPercent,$VenueTablePath,$PlaySeconds,$Format,$MaxFrames,$ReceiptPath,$DualIsoExpected,$ExpectReceiptSha256)
$cfg = Get-Content -LiteralPath $env:DVE_STUB -Raw | ConvertFrom-Json
Add-Content -LiteralPath $cfg.genLog -Value (($PSBoundParameters.Keys | Sort-Object | ForEach-Object { $_ + '=' + $PSBoundParameters[$_] }) -join ';')
Set-Content -LiteralPath $OutFile -Value "# stub export job"
[pscustomobject]@{ outFile = $OutFile; recommendedJobTimeoutSec = 900; clipContentSha256 = $cfg.clipContentSha256; playSeconds = $PlaySeconds; fixtureRehearsal = $false; legType = 'export' }
"""


# --- EXPORT-CDNG-STAGE-CONTAINMENT-1: the CDNG disjoint-stage containment check gates again, on a window table that holds only what CDNG export runs -------------
SRC = ROOT / "src"
LLRAWPROC_C = SRC / "mlv" / "llrawproc" / "llrawproc.c"
DNG_C = SRC / "dng" / "dng.c"
# the llrawproc timers dng.c publishes (dng.c:571-601) -> the table row each one is
LLRP_TIMERS = ("dark_frame", "vertical_stripes", "focus_pixels", "bad_pixels", "pattern_noise", "pre_dualiso_fix", "dual_iso", "chroma_smooth", "shared_lock",
               "dualiso_refine_lock", "publish_lock")
LLRP_LOCAL_ACCUMULATORS = ("dark_frame", "vertical_stripes", "focus_pixels", "bad_pixels", "pattern_noise", "dual_iso", "chroma_smooth")   # (copied to the globals at the worker's end)


def cdng_zero_profile(set_rows: dict, drop_total: bool = False) -> str:
    """A CDNG profile with every producer and llrawproc stage 0 except set_rows (the writer stages stay at 1 ms)."""
    doc = json.loads(cdng_profile(30, dual_iso_ms=0.0))
    for r in doc["frames"]:
        for k in CDNG_STAGES:
            if k not in ("writer_queue_wait_ms", "writer_completion_lag_ms", "disk_write_ms"):
                r[k] = 0.0
        if drop_total:
            r.pop("llrawproc_ms", None)
        r.update(set_rows)
    return json.dumps(doc)


def assert_containment_gates(tc: unittest.TestCase, row: dict, *needles: str) -> None:
    """EXPORT-CDNG-STAGE-CONTAINMENT-1: a CDNG disjoint-stage containment finding GATES: it is an EXPORT_STAGE_CONTAINMENT_MISMATCH problem and the outcome is INVALID."""
    tc.assertTrue(any(p.startswith("EXPORT_STAGE_CONTAINMENT_MISMATCH: ") and all(n in p for n in needles) for p in row["problems"]), row)
    tc.assertEqual(row["outcome"], "INVALID", row)


def _c_strip(text: str) -> str:
    """C text with comments, string and char literals blanked (newlines kept, so offsets and line numbers are unchanged)."""
    out, i, n = [], 0, len(text)
    while i < n:
        c = text[i]
        if text.startswith("/*", i):
            j = text.find("*/", i + 2)
            j = n if j < 0 else j + 2
            out.append(re.sub(r"[^\n]", " ", text[i:j]))
            i = j
        elif text.startswith("//", i):
            j = text.find("\n", i)
            j = n if j < 0 else j
            out.append(" " * (j - i))
            i = j
        elif c in "\"'":
            j = i + 1
            while j < n and text[j] != c:
                j += 2 if text[j] == "\\" else 1
            out.append(c + re.sub(r"[^\n]", " ", text[i + 1:j]) + c)
            i = j + 1
        else:
            out.append(c)
            i += 1
    return "".join(out)


def _c_splice(text: str) -> str:
    """C text with every backslash-newline spliced (translation phase 2), the line count kept: a spliced logical line is followed by as many empty lines as it absorbed."""
    # (adversary pass 2 A2: the ??/ trigraph is a backslash, and a backslash followed only by blanks before the newline splices too, as GCC reads it)
    lines, out, i = text.replace("??/", "\\").split("\n"), [], 0
    while i < len(lines):
        cur, extra = lines[i], 0
        while cur.rstrip(" \t\r").endswith("\\") and i + 1 < len(lines):
            i += 1
            cur, extra = cur.rstrip(" \t\r")[:-1] + lines[i], extra + 1
        out.append(cur)
        out.extend([""] * extra)
        i += 1
    return "\n".join(out)


def _match_close(s: str, i: int, open_c: str, close_c: str) -> int:
    """The index just past the bracket that closes s[i] (s[i] == open_c)."""
    depth = 0
    while i < len(s):
        depth += (s[i] == open_c) - (s[i] == close_c)
        i += 1
        if depth == 0:
            return i
    raise AssertionError(f"unbalanced {open_c}{close_c}")


def _c_functions(s: str) -> dict:
    """name -> [(params text, body start offset, body end offset)] for every function DEFINITION (a column-0 declarator whose parameter list is followed by '{')."""
    funcs: dict = {}
    for m in re.finditer(r"^[A-Za-z_][\w \t*]*?\b([A-Za-z_]\w*)[ \t]*\(", s, re.M):
        if m.group(1) in ("if", "while", "for", "switch", "return", "sizeof"):
            continue
        close = _match_close(s, m.end() - 1, "(", ")")
        j = close
        while j < len(s) and s[j] in " \t\r\n":
            j += 1
        if j < len(s) and s[j] == "{":
            funcs.setdefault(m.group(1), []).append((s[m.end():close - 1], j, _match_close(s, j, "{", "}")))
    return funcs


def derive_export_timer_windows(dng_text: str, llr_text: str) -> dict:
    """Re-derive, from the C sources alone, which llrawproc timer accrual sites CDNG export can reach.

    The root is dng.c's one llrawproc entry call (apply_llrawproc_locked, dng.c:103). Reachability is the call graph over llrawproc.c's function definitions from that
    entry; integer literals the entry passes bind the callee's parameters, and an `if (<param>)` block whose parameter is bound to 0 is dead (dng.c -> applyLLRawProcObject ->
    applyLLRawProcObjectWorker(..., NULL, 0), llrawproc.c:6664-6667, so the stop_before_dual_iso block at :5714-5725 never runs on export). An accrual site is a write of a timer
    global (or of the worker's local accumulator) from `(<now or end> - <start>)`; its window is <start's last assignment line>..<the accrual line>. A write of one timer from
    another (`g_shared += g_refine`) is a CONTAINS relation. Returns the reachable live function line spans, the windows per row, the contains relations, the call lines
    per function, and any accrual write the derivation could not read (each one is a failure: a site the guard cannot see is not a site it vouches for)."""
    dng = _c_strip(_c_splice(dng_text))
    llr = _c_strip(_c_splice(llr_text))
    uw = llr   # (adversary r1 A2: `(g_x) = v` is `g_x = v`; a parenthesized identifier that is no argument list is unwrapped IN PLACE, so offsets and lines are unchanged)
    while True:
        nxt = re.sub(r"(?<![\w)\]])\(\s*[A-Za-z_]\w*\s*\)", lambda m: " " + m.group(0)[1:-1] + " ", uw)
        if nxt == uw:
            break
        uw = nxt
    line_of = lambda s, off: s.count("\n", 0, off) + 1   # noqa: E731
    entries = sorted(set(re.findall(r"\b(applyLLRawProcObject\w*)\s*\(", dng)))
    funcs = _c_functions(llr)
    reach: dict = {}   # name -> bound params
    todo = [(e, {}) for e in entries]
    dead_spans: list = []
    live_spans: dict = {}
    calls: dict = {}   # callee -> [call line]
    while todo:
        name, bound = todo.pop()
        if name in reach or name not in funcs:
            continue
        reach[name] = bound
        for params, b0, b1 in funcs[name]:
            body = llr[b0:b1]
            # (adversary pass 2 A5: a literal binds a parameter only while the body never writes it or takes its address)
            eff = {p: v for p, v in bound.items()
                   if not re.search(rf"(?<![\w.>])(?:&\s*{p}(?!\w)|{p}\s*(?:[-+*/%&|^]?=(?!=)|<<=|>>=|\+\+|--)|(?:\+\+|--)\s*{p}(?!\w))", uw[b0:b1])}
            dead = []
            for m in re.finditer(r"\bif\s*\(\s*(!?)\s*([A-Za-z_]\w*)\s*\)\s*\{", body):
                if m.group(2) in eff and (eff[m.group(2)] == 0) != (m.group(1) == "!"):
                    k = b0 + m.end() - 1
                    dead.append((k, _match_close(llr, k, "{", "}")))
            dead_spans += [(line_of(llr, a), line_of(llr, z - 1)) for a, z in dead]
            live_spans.setdefault(name, []).append((line_of(llr, b0), line_of(llr, b1 - 1)))
            for m in re.finditer(r"\b([A-Za-z_]\w*)\s*\(", body):
                callee, off = m.group(1), b0 + m.start()
                if callee not in funcs or any(a <= off < z for a, z in dead):
                    continue
                calls.setdefault(callee, []).append(line_of(llr, off))
                cb = {}
                args_end = _match_close(llr, b0 + m.end() - 1, "(", ")")
                args = [a.strip() for a in llr[b0 + m.end():args_end - 1].split(",")]
                pnames = [re.findall(r"([A-Za-z_]\w*)\s*$", p.strip())[0] if re.findall(r"([A-Za-z_]\w*)\s*$", p.strip()) else "" for p in funcs[callee][0][0].split(",")]
                for pn, a in zip(pnames, args):
                    if re.fullmatch(r"\d+", a):
                        cb[pn] = int(a)
                todo.append((callee, cb))
    def live(ln: int) -> bool:
        return any(a <= ln <= z for spans in live_spans.values() for a, z in spans) and not any(a <= ln <= z for a, z in dead_spans)

    windows: dict = {}
    contains: dict = {}
    unread: list = []
    targets = {f"g_llrawproc_last_{t}_ms": f"llrawproc_{t}" for t in LLRP_TIMERS}
    targets.update({f"{t}_ms": f"llrawproc_{t}" for t in LLRP_LOCAL_ACCUMULATORS})
    alt = "|".join(sorted(map(re.escape, targets), key=len, reverse=True))
    uw_lines = uw.split("\n")
    # adversary r1 A1/A2 (pass 2): FAIL CLOSED over whole statements. Every occurrence of a timer name in live code (or on any #define line) must be accounted for: the lvalue of
    # a `<timer> = ...;` / `<timer> += ...;` statement (which may span lines), or the whole right-hand side of one (a copy, or one timer accumulating another). Any other
    # occurrence -- &timer, a macro or call argument, ++ / -- / -= / *=, a subscript, a pointer write -- is a write this derivation cannot read, and is reported.
    write_re = re.compile(r"(?<![\w.>])(" + alt + r")\s*(\+=|=)(?!=)([^;{}]*);")
    handled: set = set()
    for m in write_re.finditer(uw):
        ln, end_ln = line_of(uw, m.start(1)), line_of(uw, m.end() - 1)
        if not (live(ln) and live(end_ln)):
            continue
        handled.add(m.start(1))
        row, rhs = targets[m.group(1)], " ".join(m.group(3).split())
        if re.fullmatch(r"0(\.0*)?", rhs):
            continue   # a reset
        if rhs in targets:
            handled.add(m.start(3) + m.group(3).index(rhs))
            if targets[rhs] != row:
                contains.setdefault(row, set()).add(targets[rhs])   # (one timer accumulating another); else the copy of the worker's local accumulator into its global
            continue
        d = re.fullmatch(r"\(\s*(?:mlv_stage_timing_now\s*\(\s*\)|[A-Za-z_]\w*)\s*-\s*([A-Za-z_]\w*)\s*\)\s*\*\s*1000\.0", rhs)
        if not d:
            unread.append(f"llrawproc.c:{ln}: {' '.join(m.group(0).split())}")
            continue
        starts = [s for s in re.finditer(rf"(?<![\w.>]){re.escape(d.group(1))}\s*=(?!=)", uw[:m.start(1)]) if live(line_of(uw, s.start()))]
        if not starts:
            unread.append(f"llrawproc.c:{ln}: no assignment of {d.group(1)} before the accrual")
            continue
        windows.setdefault(row, set()).add((line_of(uw, starts[-1].start()), end_ln))
    is_directive = lambda ln: uw_lines[ln - 1].lstrip().startswith("#")   # noqa: E731
    for m in re.finditer(r"(?<![\w.>])(" + alt + r")(?!\w)", uw):
        ln = line_of(uw, m.start())
        if m.start() not in handled and live(ln) and not is_directive(ln):
            unread.append(f"llrawproc.c:{ln}: {m.group(1)} is used in a way this derivation cannot read: {uw_lines[ln - 1].strip()}")
    # (a macro whose body names a timer -- the LLRP_LAST_RUN_TIMING X-macro, :7434 -- or names such a macro, writes the timers wherever it is EXPANDED: an expansion in
    # export-reachable code is a write this derivation cannot read)
    defs = [(m.group(1), m.group(2)) for m in re.finditer(r"^[ \t]*#[ \t]*define[ \t]+([A-Za-z_]\w*)(.*)$", uw, re.M)]
    tainted = {n for n, body in defs if re.search(r"(?<![\w.>])(" + alt + r")(?!\w)", body)}
    grew = True
    while grew:
        grew = False
        for n, body in defs:
            if n not in tainted and any(re.search(rf"(?<!\w){re.escape(t)}(?!\w)", body) for t in tainted):
                tainted.add(n)
                grew = True
    for n in sorted(tainted):
        for m in re.finditer(rf"(?<!\w){re.escape(n)}(?!\w)", uw):
            ln = line_of(uw, m.start())
            if live(ln) and not is_directive(ln):
                unread.append(f"llrawproc.c:{ln}: the macro {n}, which names a timer, is expanded in export-reachable code")
    return {"entries": entries, "reachable": sorted(reach), "live": live, "windows": windows, "contains": contains, "calls": calls, "unread": unread,
            "funcLines": {n: [(line_of(llr, b0), line_of(llr, b1 - 1)) for _p, b0, b1 in v] for n, v in funcs.items()}}


def table_vs_export_problems(table: list, derived: dict) -> list:
    """Every way the module's ExportCdngStageWindowTable differs from the export-reachable derivation (an empty list when it equals it)."""
    rng = re.compile(r"^llrawproc\.c:(\d+)-(\d+)$")
    problems = []
    rows = {r["name"]: r for r in table}
    for name, r in rows.items():
        wins = [w for w in (r.get("windows") or []) if w.startswith("llrawproc.c")]
        spans = []
        for w in wins:
            m = rng.match(w)
            if not m:
                problems.append(f"{name}: unreadable window {w}")
                continue
            a, z = int(m.group(1)), int(m.group(2))
            spans.append((a, z))
            if not all(derived["live"](ln) for ln in (a, z)):
                problems.append(f"{name}: window {w} is not in code CDNG export reaches")
        own = set(derived["windows"].get(name, ()))
        for inner in derived["contains"].get(name, ()):   # (a timer that accumulates another one accrues in that one's windows too: shared_lock += refine / publish)
            own |= set(derived["windows"].get(inner, ()))
        for w, (a, z) in zip(wins, spans):
            held = [(sa, sz) for sa, sz in own if sa <= z and a <= sz]
            if held:
                # (adversary r1 A1, pass 2 A3: the window's lines are EXACTLY the union of the accrual windows it holds -- no wider, and no untimed gap between two of them,
                # so dual_iso widened to the whole worker, or to :5560-6219 across the refine lock, is refused)
                covered = set().union(*(range(sa, sz + 1) for sa, sz in held))
                if covered != set(range(a, z + 1)):
                    problems.append(f"{name}: window {w} is not the union of the export-reachable accrual windows it holds {sorted(held)}")
                continue
            # (a callee's lines count when every one of its live call sites is inside the row's other windows: the table's header rule)
            owners = [f for f in derived["reachable"] if f != "applyLLRawProcObjectWorker" and any(fa <= a and z <= fz for fa, fz in derived["funcLines"].get(f, []))]
            others = [s for s in spans if s != (a, z)]
            if owners and all(derived["calls"].get(f) and all(any(oa <= c <= oz for oa, oz in others) for c in derived["calls"][f]) for f in owners):
                continue
            problems.append(f"{name}: window {w} holds no accrual site CDNG export reaches")
        for sa, sz in sorted(derived["windows"].get(name, ())):
            if not any(a <= sa and sz <= z for a, z in spans):
                problems.append(f"{name}: the export-reachable accrual window llrawproc.c:{sa}-{sz} is not in the row")
        missing = derived["contains"].get(name, set()) - set(r.get("contains") or [])
        if missing:
            problems.append(f"{name}: accumulates {sorted(missing)} but its contains column does not name them")
        extra = set(r.get("contains") or []) - derived["contains"].get(name, set())
        if extra:
            problems.append(f"{name}: its contains column names {sorted(extra)}, which it does not accumulate")
    for name in derived["windows"]:
        if name not in rows:
            problems.append(f"{name}: an export-reachable timer with no table row")
    # (adversary pass 2 A4: the rest of the table's structure is compared too: one row per name; every published llrawproc timer (dng.c:571-601) is a row whose parent is
    # llrawproc and whose windows are llrawproc.c line ranges only; llrawproc_other is the remainder of exactly the seven timed children (dng.c:579-604) and has no window)
    names = [r["name"] for r in table]
    problems += [f"{n}: duplicated row" for n in sorted({n for n in names if names.count(n) > 1})]
    expected = {f"llrawproc_{t}" for t in LLRP_TIMERS} | {"llrawproc_other"}
    problems += [f"{n}: a published llrawproc timer with no table row" for n in sorted(expected - set(rows))]
    for name, r in rows.items():
        if not name.startswith("llrawproc_"):
            continue
        if name not in expected:
            problems.append(f"{name}: not a timer dng.c publishes")
        if r.get("parent") != "llrawproc":
            problems.append(f"{name}: parent {r.get('parent')!r}, not llrawproc")
        problems += [f"{name}: window {w} is not an llrawproc.c line range" for w in (r.get("windows") or []) if not rng.match(w)]
        if name == "llrawproc_other" and (set(r.get("remainderOf") or []) != {f"llrawproc_{t}" for t in LLRP_LOCAL_ACCUMULATORS} or r.get("windows")):
            problems.append(f"{name}: not the windowless remainder of the seven timed children")
        elif name != "llrawproc_other" and r.get("remainderOf"):
            problems.append(f"{name}: carries a remainderOf column")
    return problems


def cdng_total_profile(build_id: str = BUILD_ID, zero: bool = False, set_rows: dict | None = None, per_frame: dict | None = None, drop: tuple = (), drop_llrawproc: bool = False) -> str:
    """EXPORT-CDNG-TOTAL-CONTAINMENT-1: a 30-frame CDNG profile. zero: every producer and llrawproc stage 0 first (the boundary cases). set_rows: fields set on every frame.
    per_frame: frame position -> fields set on that frame only. drop: fields removed from every frame. drop_llrawproc: no llrawproc stage at all (the required dual-ISO field stays, at 0)."""
    doc = json.loads(cdng_profile(30, dual_iso_ms=0.0 if zero else 30.0, build_id=build_id))
    for r in doc["frames"]:
        if zero:
            for k in CDNG_STAGES:
                if k not in ("writer_queue_wait_ms", "writer_completion_lag_ms", "disk_write_ms"):
                    r[k] = 0.0
        if drop_llrawproc:
            for k in [k for k in r if k.startswith("llrawproc") and k != "llrawproc_dual_iso_ms"]:
                del r[k]
            r["llrawproc_dual_iso_ms"] = 0.0
        r.update(set_rows or {})
        for k in drop:
            r.pop(k, None)
    for i, fields in (per_frame or {}).items():
        doc["frames"][i].update(fields)
    return json.dumps(doc)


CONTAINMENT = "EXPORT_STAGE_CONTAINMENT_MISMATCH"
SUM_MISMATCH = "EXPORT_STAGE_SUM_MISMATCH"
RECORD_INVALID = "EXPORT_RECORD_INVALID"
SUM_UNDERIVABLE = "EXPORT_STAGE_SUM_UNDERIVABLE"
# (name, cdng_total_profile arguments, the typed reason, text the problem must name). Dot I5 (#838 ask 6967301971): ONLY llrawproc_ms changes (40 -> 900) beside producer frames of 62 / 63 / 64 ms.
TOTAL_CONTAINMENT_BAD = (
    ("dot_i5_only_the_total_changes_40_to_900", dict(set_rows={"llrawproc_ms": 900.0}), CONTAINMENT, "llrawproc"),
    # a single frame's total past its producer frame (130 ms in 63 ms) that the 30-frame mean (43 ms) hides; its other_ms is its remainder, so only the aggregate-parent pair can see it
    ("one_frame_total_past_its_producer_frame_the_mean_hides", dict(per_frame={7: {"llrawproc_ms": 130.0, "llrawproc_other_ms": 94.0}}), CONTAINMENT, "frame_index 7"),
    # a total inside producer_frame (60 of 63 ms) that the llrawproc children (7 timed 36 + other 4 = 40 ms) do not hold
    ("total_inside_producer_frame_but_past_its_children", dict(set_rows={"llrawproc_ms": 60.0}), SUM_MISMATCH, "llrawproc_ms"),
    # the children's own sum past the bracket that contains them on ONE frame (110 ms of children inside a 40 ms total): nesting is violated on that frame, whatever the mean says
    ("one_frame_children_past_the_total_the_mean_hides", dict(per_frame={7: {"llrawproc_dual_iso_ms": 100.0}}), SUM_MISMATCH, "frame_index 7"),
    # tolerance is 5 % + 1 ms: against a 100 ms parent (or 100 ms of children) 106.0 is the last honest figure
    ("pair_just_above_tolerance", dict(zero=True, set_rows={"producer_frame_ms": 100.0, "llrawproc_ms": 106.5, "llrawproc_dual_iso_ms": 100.0, "llrawproc_other_ms": 6.5}), CONTAINMENT, "llrawproc_ms"),
    ("sum_just_above_tolerance", dict(zero=True, set_rows={"producer_frame_ms": 120.0, "llrawproc_ms": 106.5, "llrawproc_dual_iso_ms": 100.0}), SUM_MISMATCH, "llrawproc_ms"),
    # r2 (opus H3 / fable H4): the tenth-rule boundary (4 of 30 refused, 3 of 30 a control) and a whole frame's worker total BELOW its children (the second disjunct of the identity)
    ("bracket_past_its_children_on_four_of_thirty_frames", dict(per_frame={i: {"llrawproc_ms": 60.0} for i in range(4)}), SUM_MISMATCH, "llrawproc_ms"),
    ("worker_total_below_its_children_on_one_frame", dict(per_frame={7: {"llrawproc_total_ms": 10.0}}), SUM_MISMATCH, "llrawproc_total_ms"),
    # r2 fix 1 A4 (adversary pass on 62dff0fa): the worker is the call the llrawproc_ms bracket wraps (dng.c:2619), so a worker total past the bracket (and past producer_frame_ms when the bracket is
    # absent) is outside the work that contains it, whether the remainder is omitted (36 ms of present children cannot refute 900), or all eight figures are present and agree with the worker (41 / 44)
    ("a4_worker_total_past_the_bracket_other_omitted", dict(drop=("llrawproc_other_ms",), per_frame={7: {"llrawproc_total_ms": 900.0}}), CONTAINMENT, "frame_index 7"),
    ("a4_worker_total_past_the_bracket_agreeing_with_its_children", dict(per_frame={7: {"llrawproc_other_ms": 5.0, "llrawproc_total_ms": 44.0}}), CONTAINMENT, "frame_index 7"),
    ("a4_worker_total_past_producer_frame_bracket_absent", dict(drop=("llrawproc_other_ms", "llrawproc_ms"), per_frame={7: {"llrawproc_total_ms": 900.0}}), CONTAINMENT, "frame_index 7"),
    # a systematic gap, not a hiccup: the bracket 20 ms past its children on 5 of 30 frames (more than a tenth of them)
    ("bracket_past_its_children_on_a_sixth_of_the_frames", dict(per_frame={i: {"llrawproc_ms": 60.0} for i in range(5)}), SUM_MISMATCH, "llrawproc_ms"),
    # adversary A4 (pre-existing, in scope): the worker's own total (llrawproc_total_ms, dng.c:588) is the exact identity other = max(0, total - timed children), so a total of 900 ms
    # beside 40 ms of children is a forged field whatever llrawproc_ms says
    ("worker_total_past_its_children_on_one_frame", dict(per_frame={7: {"llrawproc_total_ms": 900.0}}), SUM_MISMATCH, "llrawproc_total_ms"),
    # EXPORT-CDNG-TOTAL-CONTAINMENT-1 r2 B1 (sol r1 INV-4): a PRESENT worker total that is not a conforming timing is a typed record problem, never "absent" (each read PASS on 29b664c2)
    ("worker_total_is_a_string", dict(per_frame={7: {"llrawproc_total_ms": "900"}}), RECORD_INVALID, "llrawproc_total_ms"),
    ("worker_total_is_null", dict(per_frame={7: {"llrawproc_total_ms": None}}), RECORD_INVALID, "llrawproc_total_ms"),
    ("worker_total_is_an_array", dict(per_frame={7: {"llrawproc_total_ms": [900]}}), RECORD_INVALID, "llrawproc_total_ms"),
    ("worker_total_is_past_the_ceiling", dict(per_frame={7: {"llrawproc_total_ms": 86400001}}), RECORD_INVALID, "llrawproc_total_ms"),
    ("worker_total_is_negative", dict(per_frame={7: {"llrawproc_total_ms": -1.0}}), RECORD_INVALID, "llrawproc_total_ms"),
    ("worker_total_is_a_boolean", dict(per_frame={7: {"llrawproc_total_ms": True}}), RECORD_INVALID, "llrawproc_total_ms"),
    # B2 (sol r1 INV-2): llrawproc_other_ms omitted throughout, so the sum is not derivable, but the children that ARE present (36 ms + a 100 ms dual-ISO on frame 7 = 106 ms) are a lower bound
    # that a 40 ms bracket (and a 40 ms worker total) cannot hold
    ("other_omitted_one_frame_children_lower_bound_past_the_total", dict(drop=("llrawproc_other_ms",), per_frame={7: {"llrawproc_dual_iso_ms": 100.0}}), SUM_MISMATCH, "frame_index 7"),
    ("other_omitted_children_lower_bound_past_the_worker_total", dict(drop=("llrawproc_other_ms", "llrawproc_ms"), per_frame={7: {"llrawproc_dual_iso_ms": 100.0, "llrawproc_total_ms": 40.0}}),
     SUM_MISMATCH, "llrawproc_total_ms"),
    ("other_omitted_worker_total_below_the_present_children", dict(drop=("llrawproc_other_ms",), per_frame={7: {"llrawproc_total_ms": 10.0}}), SUM_MISMATCH, "llrawproc_total_ms"),
    # a second child omitted too: the lower bound is still of what is present
    ("two_children_omitted_the_rest_past_the_total", dict(drop=("llrawproc_other_ms", "llrawproc_dark_frame_ms"), per_frame={7: {"llrawproc_dual_iso_ms": 100.0}}), SUM_MISMATCH, "frame_index 7"),
    # EXPORT-CDNG-TOTAL-CONTAINMENT-2 R1 (opus r1 H2 / fable r1 H1, the typed absence rule): dng.c writes the seven timed children and llrawproc_other_ms beside EVERY llrawproc_ms bracket
    # (export_profile_note_llrawproc_breakdown after each EXPORT_PROFILE_LLRAWPROC stage end; export_profile_stage_set sets the mask bit at 0 too), so on a frame that carries llrawproc_ms an
    # ABSENT sum member is no stage the app skipped: "the bracket is longer than its children" cannot be judged, and is never taken as passed. Each row read PASS on a2469c5c.
    ("other_absent_the_sum_cannot_be_derived", dict(drop=("llrawproc_other_ms",)), SUM_UNDERIVABLE, "llrawproc_other_ms"),
    # (the bracket 3x the seven children (108 ms beside 36) on EVERY frame, inside a 200 ms producer frame, with the remainder omitted: the systematic gap the tenth rule exists to refuse)
    ("other_absent_every_frame_bracket_three_times_its_children", dict(drop=("llrawproc_other_ms",), set_rows={"llrawproc_ms": 108.0, "producer_frame_ms": 200.0}), SUM_UNDERIVABLE,
     "llrawproc_other_ms"),
    # (a timed child omitted instead: 35 ms of children + 4 ms other beside a 78 ms bracket on every frame)
    ("one_timed_child_absent_every_frame_bracket_twice_its_children", dict(drop=("llrawproc_chroma_smooth_ms",), set_rows={"llrawproc_ms": 78.0, "producer_frame_ms": 200.0}), SUM_UNDERIVABLE,
     "llrawproc_chroma_smooth_ms"),
)
TOTAL_CONTAINMENT_CONTROLS = (
    ("normal", dict(), {}),
    # (no llrawproc_ms on any frame: outside the typed absence rule, whose basis is the bracket)
    ("total_absent_children_present", dict(drop=("llrawproc_ms",)), {}),
    ("one_frame_total_inside_both_parents", dict(per_frame={7: {"llrawproc_ms": 60.0, "llrawproc_other_ms": 24.0}}), {}),
    # a bracket longer than its children on ONE frame (60 ms beside 40 ms of children) is bracket entry/exit time the worker's clock does not see: a systematic-gap rule (more than a tenth
    # of the frames), which one frame does not meet. r2 (opus H3 / fable H4 boundary): 3 of 30 frames is exactly a tenth and is accepted; 4 of 30 is refused (bad case below)
    ("one_frame_bracket_longer_than_its_children_is_under_a_tenth_of_the_frames", dict(per_frame={7: {"llrawproc_ms": 60.0}}), {}),
    ("three_of_thirty_frames_bracket_longer_than_its_children_is_exactly_a_tenth", dict(per_frame={i: {"llrawproc_ms": 60.0} for i in range(3)}), {}),
    # adversary A1: ONE scheduler pause outside the worker clock (100 ms in the bracket and the producer, none in the children) must not void correct evidence: the mean moves by 3.3 ms
    ("one_scheduler_pause_outside_the_worker_clock", dict(per_frame={7: {"llrawproc_ms": 140.0, "producer_frame_ms": 163.0}}), {}),
    # adversary A2: equality at 5 % + 1 ms is accepted when the figures are decimals the binary product lands a hair under (40.00046 * 1.05 + 1 = 43.000482999999996 < 43.000483)
    ("pair_at_tolerance_with_decimal_figures", dict(zero=True, set_rows={"producer_frame_ms": 40.00046, "llrawproc_ms": 43.000483, "llrawproc_dual_iso_ms": 43.000483}), {}),
    ("sum_at_tolerance_with_decimal_figures", dict(zero=True, set_rows={"producer_frame_ms": 120.0, "llrawproc_ms": 32.50021, "llrawproc_dual_iso_ms": 30.0002}), {}),
    ("worker_total_agrees_with_its_children", dict(set_rows={"llrawproc_total_ms": 40.0}), {}),
    # r2 fix 1 A4 control: the worker total at the bracket's own tolerance (43 ms inside a 40 ms bracket, children 36 + other 7 = 43) is inside it
    ("worker_total_at_the_bracket_tolerance", dict(per_frame={7: {"llrawproc_other_ms": 7.0, "llrawproc_total_ms": 43.0}}), {}),
    # r2 fix 1 A2 (adversary pass on 62dff0fa): a figure exactly at the decimal limit is accepted at HIGH MAGNITUDE too, where a binary double product is several ulps (3.7e-9 ms at 2e7) past the
    # decimal: 20000000.00038 * 1.05 + 1 = 21000001.000399 on every frame, and the mean of 30 such figures. The batch elapsed is long enough that the wall is not what is held.
    ("every_frame_at_the_decimal_limit_at_high_magnitude",
     dict(zero=True, set_rows={"producer_frame_ms": 20000000.00038, "llrawproc_ms": 21000001.000399, "llrawproc_dual_iso_ms": 21000001.000399}),
     dict(batch=batch_log(30, elapsed=1000000.0))),
    # r2 fix 1 A3: the wall gate has the same published-precision slack as every pair: 29 frames at the wall's limit (3.3333 ms/frame * 1.05 + 1 = 4.5) and one 9 nanoseconds over it is a mean 0.3 ns past the limit
    # (below the 6-decimal precision the figures are written at), which the means rounded to that precision accepted and an unrounded comparison refused
    ("wall_gate_mean_a_sub_precision_hair_past_the_limit",
     dict(zero=True, set_rows={"producer_frame_ms": 4.5, "llrawproc_ms": 1.0, "llrawproc_dual_iso_ms": 1.0}, per_frame={0: {"producer_frame_ms": 4.500009}}),
     dict(batch=batch_log(30, elapsed=0.1))),
    # r2 B2 controls: the lower bound only judges what is PRESENT: children inside the bracket and the worker total with the remainder omitted stay valid
    # (EXPORT-CDNG-TOTAL-CONTAINMENT-2 R1 forced companion: these two omitted llrawproc_other_ms BESIDE llrawproc_ms, which the typed absence rule now refuses, so their fixtures carry the
    # member (other 4 ms = the 40 ms worker total less 36 ms of children; other 0 at zero=True); the lower bound alone is kept by the control after them, with no bracket on any frame)
    ("other_carried_worker_total_agrees_with_the_children", dict(set_rows={"llrawproc_total_ms": 40.0}), {}),
    ("other_carried_children_just_inside_the_tolerance", dict(zero=True, set_rows={"producer_frame_ms": 120.0, "llrawproc_ms": 106.0, "llrawproc_dual_iso_ms": 100.0}), {}),
    ("bracket_and_other_absent_worker_total_holds_the_present_children", dict(drop=("llrawproc_other_ms", "llrawproc_ms"), set_rows={"llrawproc_total_ms": 40.0}), {}),
    # r2 B3 (sol r1 INV-5): 29 frames at the documented 5 % + 1 ms tolerance (producer 40, bracket 43, children 43) and one frame a hair inside it: the means (40.0000093, 43.0000098) sit AT the
    # tolerance; rounded to 6 places before the gate (40.000009 -> 43.00000945 < 43.00001) they read INVALID on 29b664c2
    ("every_frame_at_the_tolerance_the_rounded_means_must_not_reject",
     dict(zero=True, set_rows={"producer_frame_ms": 40.0, "llrawproc_ms": 43.0, "llrawproc_dual_iso_ms": 43.0},
          per_frame={0: {"producer_frame_ms": 40.00028, "llrawproc_ms": 43.000294, "llrawproc_dual_iso_ms": 43.000294}}), {}),
    ("pair_at_tolerance", dict(zero=True, set_rows={"producer_frame_ms": 100.0, "llrawproc_ms": 106.0, "llrawproc_dual_iso_ms": 100.0, "llrawproc_other_ms": 6.0}), {}),
    ("sum_at_tolerance", dict(zero=True, set_rows={"producer_frame_ms": 120.0, "llrawproc_ms": 106.0, "llrawproc_dual_iso_ms": 100.0}), {}),
    # a clip with no llrawproc stage at all (permitted absence: the app ran none of it) stays valid
    ("no_llrawproc_stage_at_all", dict(drop_llrawproc=True), dict(dualIsoExpected=False, criteria=[{"metric": "framesExported", "op": "eq", "value": 30},
                                                                                                    {"metric": "exportFramesFailed", "op": "eq", "value": 0},
                                                                                                    {"metric": "profileFramesSucceeded", "op": "eq", "value": 30}])),
)


@requires_windows_pwsh
class CdngTotalContainmentTests(unittest.TestCase):
    """EXPORT-CDNG-TOTAL-CONTAINMENT-1 (Dot I5-EXPORT-CDNG-TOTAL-CONTAINMENT on #838, ask 6967301971): the llrawproc TOTAL is held inside producer_frame on every frame and
    agrees with the llrawproc children it is the sum of, under empty and shipped criteria. The writer and the receipt re-derivation read the same reader (ExportRunnerTests)."""

    def test_the_total_is_held_inside_producer_frame_and_agrees_with_its_children_under_empty_and_shipped_criteria(self) -> None:
        cases = []
        for _name, kw, _code, _needle in TOTAL_CONTAINMENT_BAD:
            cases.append(cdng_case(profile=cdng_total_profile(**kw), criteria=[]))
            cases.append(cdng_case(profile=cdng_total_profile(**kw)))
        for _name, kw, over in TOTAL_CONTAINMENT_CONTROLS:
            cases.append(cdng_case(profile=cdng_total_profile(**kw), **over))
        proc, got = evidence_cases(cases)
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        for n, (name, _kw, code, needle) in enumerate(TOTAL_CONTAINMENT_BAD):
            for which, row in (("empty criteria", got[2 * n]), ("shipped criteria", got[2 * n + 1])):
                with self.subTest(case=name, criteria=which):
                    self.assertEqual(row["outcome"], "INVALID", row)
                    self.assertTrue(any(p.startswith(code + ": ") and needle in p for p in row["problems"]), row)
        for n, (name, _kw, _over) in enumerate(TOTAL_CONTAINMENT_CONTROLS):
            row = got[2 * len(TOTAL_CONTAINMENT_BAD) + n]
            with self.subTest(control=name):
                self.assertEqual((row["problems"], row["outcome"]), ([], "PASS"), row)

    def test_a_timing_that_is_a_json_object_with_a_getType_key_is_a_typed_record_problem_not_a_throw(self) -> None:
        """r2 fix 1 A1 (adversary pass on 62dff0fa): a JSON OBJECT {"GetType": null} where a timing belongs made the schema's own diagnostic (`$Value.GetType().Name`) throw, so the writer recorded
        RUNNER_ERROR and a direct receipt re-derivation threw. A present value of any shape, on the worker total or on any other timing field, is typed EXPORT_RECORD_INVALID. Kept apart from the
        table test: a throw loses every case of its run."""
        hostile = {"GetType": None}
        fields = ("llrawproc_total_ms", "raw_read_ms", "producer_frame_ms", "llrawproc_ms")
        proc, got = evidence_cases([cdng_case(profile=cdng_total_profile(per_frame={7: {f: hostile}}), criteria=[]) for f in fields]
                                   + [cdng_case(profile=cdng_total_profile(per_frame={7: {"llrawproc_total_ms": {"GetType": "x"}}}), criteria=[])])
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        # (a case that throws inside the ForEach-Object yields no row, so every case must have one: a short list is the throw)
        self.assertEqual(len(got), len(fields) + 1, (len(got), proc.stderr[-3000:]))
        # (under the harness's default preference the failed method call is a non-terminating error and the reason prints "is a , not a JSON number"; under Stop, as the writer runs, it throws)
        self.assertNotIn("Method invocation failed", proc.stderr + proc.stdout)
        for f, row in zip(fields + ("llrawproc_total_ms",), got):
            with self.subTest(field=f):
                self.assertFalse(any("is a , not" in p for p in row["problems"]), row)
                self.assertEqual(row["outcome"], "INVALID", row)
                self.assertTrue(any(p.startswith("EXPORT_RECORD_INVALID: ") and f in p for p in row["problems"]), row)

    def test_r2_r3a_a_duplicate_member_or_a_timing_outside_the_writers_number_form_is_typed_under_empty_and_shipped_criteria(self) -> None:
        """EXPORT-CDNG-TOTAL-CONTAINMENT-2 R2 (adversary A5) and R3a (adversary A6), the reader both the writer and the receipt re-derivation use. R2: ConvertFrom-Json keeps only the
        LAST of two members of one name, so frame 7's `"llrawproc_total_ms":"900","llrawproc_total_ms":40` read the 40 and PASSED (the string the record schema refuses was never seen),
        and a manifest naming count twice read its last. The strict reader (ConvertFrom-DvStrictJsonBytes) refuses both, typed in the document's own code family. R3a: dng.c prints every
        frame timing with %.6f, so a timing in another number form is no record the writer wrote: -1e-400 parsed to -0 and passed the sign check. Each row read PASS on a2469c5c."""
        dup_profile = cdng_total_profile(per_frame={7: {"llrawproc_total_ms": 40.0}}).replace('"llrawproc_total_ms": 40.0', '"llrawproc_total_ms": "900", "llrawproc_total_ms": 40', 1)
        dup_manifest = output_manifest(30).replace('"count": 30', '"count": 999, "count": 30', 1)
        # (a clip that ran no llrawproc stage, dualIsoExpected=false, the shipped control no_llrawproc_stage_at_all, with frame 7's worker total written as -1e-400)
        neg_zero = cdng_total_profile(drop_llrawproc=True, per_frame={7: {"llrawproc_total_ms": 12345.0}}).replace('"llrawproc_total_ms": 12345.0', '"llrawproc_total_ms": -1e-400', 1)
        self.assertEqual((dup_profile.count('"llrawproc_total_ms"'), dup_manifest.count('"count"'), neg_zero.count("-1e-400")), (2, 2, 1))
        bad = (("r2_profile_names_a_member_twice", dict(profile=dup_profile), RECORD_INVALID, "export-profile.json names a member twice in one object"),
               ("r2_manifest_names_a_member_twice", dict(manifest=dup_manifest), "EXPORT_OUTPUT_MISMATCH", "output-manifest.json names a member twice in one object"),
               ("r3a_a_timing_that_parses_to_negative_zero", dict(profile=neg_zero, dualIsoExpected=False), RECORD_INVALID, "llrawproc_total_ms is not in the writer's number form"))
        # (controls: the writer's own form, the shipped fixture, and an exponent on a member that is no frame timing, which the form rule does not read)
        exp_outside = cdng_total_profile().replace('"frame_count": 30', '"frame_count": 30, "build_ms": 1e-3', 1)
        controls = (("normal", cdng_case(profile=cdng_total_profile())), ("integer_timings_in_writer_form", cdng_case(profile=cdng_total_profile().replace('"raw_read_ms": 4.0', '"raw_read_ms": 4'))),
                    ("an_exponent_outside_the_frame_records", cdng_case(profile=exp_outside)))
        cases = []
        for _n, over, _code, _needle in bad:
            cases.append(cdng_case(criteria=[], **over))
            cases.append(cdng_case(**over))
        proc, got = evidence_cases(cases + [c for _n, c in controls])
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        self.assertEqual(len(got), len(cases) + len(controls), (len(got), proc.stderr[-3000:]))
        for n, (name, _over, code, needle) in enumerate(bad):
            for which, row in (("empty criteria", got[2 * n]), ("shipped criteria", got[2 * n + 1])):
                with self.subTest(case=name, criteria=which):
                    self.assertEqual(row["outcome"], "INVALID", row)
                    self.assertTrue(any(p.startswith(code + ": ") and needle in p for p in row["problems"]), row["problems"])
        for (name, _c), row in zip(controls, got[len(cases):]):
            with self.subTest(control=name):
                self.assertEqual((row["problems"], row["outcome"]), ([], "PASS"), row["problems"])

    def test_r3b_a_stage_log_figure_past_the_ceiling_by_less_than_a_double_holds_is_typed(self) -> None:
        """EXPORT-CDNG-TOTAL-CONTAINMENT-2 R3b (adversary A6): Get-DvExportTimingProblem compared the stage log's EXACT [decimal] figure after a [double] cast, and 86400000.000000001
        rounds onto the 24 h ceiling as a double. The literal record (one line on frame 7) and the same figure as the SUM of two conforming records of one stage on one frame (each
        inside the ceiling; the reader adds a frame's repeated records) are each a timing past the ceiling. processed16_total is the outermost per-frame stage, so nothing else contains it,
        and the batch wall (1000000 s) holds it."""
        def log(frame7_total: list[str]) -> str:
            out = []
            for i in range(30):
                for name, ms in (("raw_uint16_disk_read", 3.0), ("raw_uint16_decompress", 5.0), ("raw_uint16", 9.0), ("llrawproc", 20.0),
                                 ("debayered_frame", 40.0), ("processing", 15.0), ("processed16_total", 56.0)):
                    if i == 7 and name == "processed16_total":
                        out += [f"[mlv-stage-timing] frame=7 stage=processed16_total ms={t}" for t in frame7_total]
                    else:
                        out.append(f"[mlv-stage-timing] frame={i} stage={name} ms={ms:.6f}")
            return "\n".join(out) + "\n"
        wide = batch_log(30, verified=30, elapsed=1000000.0)
        literal = log(["86400000.000000001"])
        summed = log(["86399999.000000001", "1.000000000"])     # exactly 86400000.000000001; as doubles 86399999.0 + 1.0 = the ceiling
        control = log(["86399999.000000001", "0.999999999"])    # exactly the ceiling, 86400000.000000000
        proc, got = evidence_cases([prores_case(stage=s, batch=wide, criteria=[]) for s in (literal, summed, control)])
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        self.assertEqual(len(got), 3, (len(got), proc.stderr[-3000:]))
        # (the literal record was already held on its own [decimal] in Test-DvExportStageLogRecords on a2469c5c; the SUM of a frame's records went through the [double] cast and read PASS)
        for name, row in (("literal_record", got[0]), ("sum_of_two_records", got[1])):
            with self.subTest(case=name):
                self.assertEqual(row["outcome"], "INVALID", row["problems"])
                self.assertTrue(any(p.startswith(RECORD_INVALID + ": ") and "ceiling" in p for p in row["problems"]), row["problems"])
        with self.subTest(control="sum_exactly_at_the_ceiling"):
            self.assertEqual((got[2]["problems"], got[2]["outcome"]), ([], "PASS"), got[2]["problems"])
        # the function's own contract: a [decimal] is judged as the decimal it is (a value past the ceiling or below 0 by less than a double holds), never after a [double] cast
        proc, got = run_pwsh_json("$m = Get-Module DualVenueRunner\n"
                                  "@(& $m { foreach ($t in '86400000.000000001', '86400000.000000000', '-0.0000000000000000000000000001', '0') { [string](Get-DvExportTimingProblem ([decimal]::Parse($t, [Globalization.CultureInfo]::InvariantCulture))) } }) "
                                  "| ConvertTo-Json -Compress -AsArray")
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        self.assertIn("ceiling", got[0])
        self.assertEqual(got[1], "")
        self.assertIn("negative", got[2])
        self.assertEqual(got[3], "")

    def test_r5_a_profile_timing_past_the_ceiling_by_less_than_a_double_holds_is_typed_against_an_exact_oracle(self) -> None:
        """EXPORT-CDNG-TOTAL-CONTAINMENT-2 r5 (adversary A3 on 29866a79): ConvertFrom-Json reads a profile's *_ms member as a [double], and 86400000.000000001 rounds onto the 24 h
        ceiling, so Test-DvExportCdngProfileRecords admitted it (the reader then read PASS). Differential: generated writer-form figures around the ceiling (and far from it), each in
        producer_frame_ms and in raw_read_ms, against fractions.Fraction of the same text. A figure past the ceiling EXACTLY is EXPORT_RECORD_INVALID naming that member's ceiling;
        one at or under it is not (Grok CoS #920 G2)."""
        from fractions import Fraction
        import random
        rng = random.Random(20261217)
        ceiling = Fraction(86400000)
        texts = ["86400000.000000001", "86400000.000000000", "86400000", "86400000.5", "86399999.999999999", "86400001", "0", "1", "999999999999.999999999"]
        for _ in range(40):
            whole = rng.choice([86399999, 86400000, 86400000, 86400001, rng.randrange(0, 10 ** 12)])
            digits = rng.randrange(0, 10)
            frac = "" if digits == 0 else "." + "".join(rng.choice("0123456789") for _ in range(digits))
            texts.append(f"{whole}{frac}")
        texts.extend(["86400000." + "0" * k + "1" for k in range(0, 9)])
        cases = []
        # r10 (adversary r10 A2): raw_read_decode_unpack_ms and frame_total_ms are timings the writer prints (src/dng/dng.c) that the schema table does not list; the raw walk
        # found them past the ceiling and the report dropped them, so the reader read PASS
        for t in texts:
            for member in ("producer_frame_ms", "raw_read_ms", "raw_read_decode_unpack_ms", "frame_total_ms"):
                other = {"producer_frame_ms": "1.000000", "raw_read_ms": "1.000000"}
                other[member] = t
                extra = "".join(f',"{k}":{v}' for k, v in other.items() if k not in ("producer_frame_ms", "raw_read_ms"))
                cases.append({"text": t, "member": member, "profile": '{"schema":"mlvapp.export_stage_profile.v1","build_id":"e","frame_count":1,"frames":[{"clip":"view-0",'
                              f'"frame_index":0,"success":true,"producer_frame_ms":{other["producer_frame_ms"]},"raw_read_ms":{other["raw_read_ms"]}{extra},"llrawproc_dual_iso_ms":0}}]}}'})
        with tempfile.TemporaryDirectory() as d:
            path = Path(d) / "cases.json"
            path.write_text(json.dumps(cases), encoding="utf-8")
            proc, got = run_pwsh_json("$cases = Get-Content -Raw -LiteralPath $env:A3_CASES -Encoding utf8 | ConvertFrom-Json\n$m = Get-Module DualVenueRunner\n"
                                      "@(foreach ($c in $cases) { $t = [string]$c.profile; $p = $t | ConvertFrom-Json -NoEnumerate\n"
                                      "  $r = & $m { param($p, $t) Test-DvExportCdngProfileRecords -Profile $p -ProfileText $t } $p $t\n"
                                      "  ,@($r.problems | ForEach-Object { [string]$_ }) }) | ConvertTo-Json -Compress -Depth 4 -AsArray", A3_CASES=str(path))
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        self.assertEqual(len(got), len(cases), proc.stderr[-3000:])
        past_seen = 0
        for case, problems in zip(cases, got):
            past = Fraction(case["text"]) > ceiling
            past_seen += past
            named = [p for p in (problems or []) if p.startswith(RECORD_INVALID + ": ") and f"{case['member']} is past the" in p and "ceiling" in p]
            with self.subTest(text=case["text"], member=case["member"]):
                self.assertEqual(bool(named), past, problems)
        self.assertGreater(past_seen, 10)
        self.assertLess(past_seen, len(cases) - 10)

    def test_r10_pass3_a1_a_soft_hyphen_twin_of_a_schema_timing_is_checked_as_its_own_member(self) -> None:
        """adversary r10 pass 3 A1 (on d97a16ff): the raw-text form and ceiling reports skipped a member when `$schemaFields -contains $name`, a LINGUISTIC compare, so
        "raw<U+00AD>_read_ms" (a soft hyphen) matched raw_read_ms although it is another member whose own value nothing checked: 86400001, -1 and 1e309 there read PASS.
        For every schema timing name, its soft-hyphen twin carrying each of those texts is EXPORT_RECORD_INVALID naming the twin; the plain names at 1.000000 are not."""
        proc, got = run_pwsh_json(
            "$m = Get-Module DualVenueRunner\n"
            "$names = & $m { @(@($script:ExportCdngTimingFields) + @($script:ExportCdngSchemaOnlyTimingFields)) }\n"
            "@(foreach ($n in $names) { foreach ($v in '86400001', '-1', '1e309', '1.000000') {\n"
            "  $twin = $n.Substring(0, 3) + [char]0x00AD + $n.Substring(3)\n"
            "  $t = '{\"schema\":\"mlvapp.export_stage_profile.v1\",\"build_id\":\"e\",\"frame_count\":1,\"frames\":[{\"clip\":\"view-0\",\"frame_index\":0,\"success\":true,' +\n"
            "       '\"producer_frame_ms\":1.000000,\"raw_read_ms\":1.000000,\"llrawproc_dual_iso_ms\":0,\"' + $twin + '\":' + $v + '}]}'\n"
            "  $p = $t | ConvertFrom-Json -NoEnumerate\n"
            "  $r = & $m { param($p, $t) Test-DvExportCdngProfileRecords -Profile $p -ProfileText $t } $p $t\n"
            "  [ordered]@{ name = $n; value = $v; named = @($r.problems | Where-Object { ([string]$_).Contains(\": $twin \") }).Count } } }) | ConvertTo-Json -Compress -Depth 3 -AsArray")
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        self.assertGreater(len({c["name"] for c in got}), 20, got)
        for case in got:
            with self.subTest(name=case["name"], value=case["value"]):
                self.assertEqual(case["named"] > 0, case["value"] != "1.000000", case)

    # r11 (adversary r10 pass 4 A5): the raw texts the writer never prints (an exponent, a sign, an upper-case E) and one in the writer's form whose EXACT value is past
    # the 24 h ceiling while its [double] is on it; each parses to a number ConvertFrom-Json reads as an ordinary timing
    R11_REFUSED_RAW_TEXTS = ("6e1", "60E0", "0.6e2", "-0", "4e1", "86400000.000000001")
    R11_REFUSED_RAW_MEMBERS = ("llrawproc_ms", "producer_frame_ms", "llrawproc_other_ms", "llrawproc_dual_iso_ms", "raw_read_ms", "llrawproc_total_ms")

    @staticmethod
    def r11_member_text(profile: str, member: str, text: str) -> str:
        out, n = re.subn(rf'"{member}": [0-9.eE+-]+', f'"{member}": {text}', profile)
        assert n > 0, member
        return out

    def test_r11_adv_a5_a_timing_refused_for_its_raw_text_is_judged_exactly_as_a_refused_value_never_measured(self) -> None:
        """adversary r10 pass 4 A5 (on 016453a6): a timing the raw-text walk refuses (llrawproc_ms 6e1) was EXPORT_RECORD_INVALID and STILL fed the measurement as 60 ms,
        which added EXPORT_STAGE_SUM_MISMATCH and published a stage row from it. Differential against an exact oracle, over every (member, raw text) pair generated
        above: the SAME member holding a JSON string, which the record schema refuses for its value, is the reference. The two must derive the same metrics, the same
        stage table and the same problems apart from the EXPORT_RECORD_INVALID wording, and the raw form must be refused naming the member."""
        base = cdng_total_profile(set_rows={"llrawproc_total_ms": 40.0})
        cases, keys = [], []
        for member in self.R11_REFUSED_RAW_MEMBERS:
            for text in self.R11_REFUSED_RAW_TEXTS:
                cases.append(cdng_case(profile=self.r11_member_text(base, member, text), criteria=[]))
                cases.append(cdng_case(profile=self.r11_member_text(base, member, json.dumps(text)), criteria=[]))
                keys.append((member, text))
        # control: the writer's own form of 60 ms in llrawproc_ms IS a measurement, and it is past its 40 ms of children on every frame
        cases.append(cdng_case(profile=self.r11_member_text(base, "llrawproc_ms", "60.000000"), criteria=[]))
        proc, got = evidence_cases(cases)
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        self.assertEqual(len(got), 2 * len(keys) + 1)
        self.assertTrue(any(p.startswith(SUM_MISMATCH) for p in got[-1]["problems"]), got[-1]["problems"])
        for k, (member, text) in enumerate(keys):
            raw, oracle = got[2 * k], got[2 * k + 1]
            with self.subTest(member=member, text=text):
                self.assertTrue(any(p.startswith(RECORD_INVALID) and f": {member} " in p for p in raw["problems"]), raw["problems"])
                self.assertEqual([p for p in raw["problems"] if not p.startswith(RECORD_INVALID)], [p for p in oracle["problems"] if not p.startswith(RECORD_INVALID)])
                self.assertEqual(raw["stages"], oracle["stages"])
                self.assertEqual(raw["metrics"], oracle["metrics"])
                self.assertEqual(raw["outcome"], "INVALID")

    def test_r11_adv_a2_a_prores_leg_publishing_an_export_profile_is_held_to_the_strict_reader(self) -> None:
        """adversary r10 pass 4 A2 (on 016453a6): the strict refusal of export-profile.json ran only on the CDNG route, so a ProRes leg that published
        {"frames":[],"frames":[]} kept PASS. Every published JSON document is held to the strict reader whatever the format; a well-formed one changes nothing."""
        cases = [prores_case(), prores_case(profile='{"frames":[],"frames":[]}'), prores_case(profile='{"frames":[]}'),
                 prores_case(profile='{"memo":"\\uD800"}'), prores_case(profile='{"frames":[],}')]
        proc, got = evidence_cases(cases)
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        control, twice, plain, lone, comma = got
        self.assertEqual(control["outcome"], "PASS", control["detail"])
        self.assertEqual((plain["outcome"], plain["problems"], plain["metrics"]), (control["outcome"], control["problems"], control["metrics"]))
        for label, g, why in (("twice", twice, "names a member twice"), ("lone", lone, "holds a string that is not Unicode text"), ("comma", comma, "is not strict JSON")):
            with self.subTest(case=label):
                self.assertEqual(g["outcome"], "INVALID", g["detail"])
                self.assertTrue(any(p.startswith(f"{RECORD_INVALID}: export-profile.json {why}") for p in g["problems"]), g["problems"])

    def test_r11_adv_a3_the_strict_reader_decodes_every_string_and_member_name(self) -> None:
        """adversary r10 pass 4 A3 (on 016453a6): ConvertFrom-DvStrictJsonBytes walked member names and containers but never decoded a string VALUE, so a lone
        surrogate escape passed and ConvertFrom-Json read it as U+FFFD. Every string value and every member name, at any depth, is now decoded; a surrogate PAIR
        (one real character) is still read. On the CDNG route the profile and the manifest each refuse it with their own typed reason."""
        docs = ['{"a":"\\uD800"}', '{"\\uD800":1}', '{"a":[{"b":"x\\uDC00"}]}', '{"a":"\\uD83D\\uDE00"}', '{"a":"plain"}']
        proc, got = run_pwsh_json(
            "$m = Get-Module DualVenueRunner\n"
            "$docs = $env:DVE_DOCS | ConvertFrom-Json\n"
            "@(foreach ($d in $docs) { $null -ne (& $m { param($t) ConvertFrom-DvStrictJsonBytes ([Text.UTF8Encoding]::new($false).GetBytes($t)) } $d) }) | ConvertTo-Json -Compress -AsArray",
            DVE_DOCS=json.dumps(docs))
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        self.assertEqual(got, [False, False, False, True, True])
        lone = '{"memo":"\\uD800",'
        proc, got = evidence_cases([cdng_case(criteria=[]), cdng_case(profile=lone + cdng_profile(30)[1:], criteria=[]),
                                    cdng_case(manifest=lone + output_manifest(30)[1:], criteria=[])])
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        control, prof, man = got
        self.assertEqual(control["outcome"], "PASS", control["detail"])
        self.assertTrue(any(p.startswith(f"{RECORD_INVALID}: export-profile.json holds a string that is not Unicode text") for p in prof["problems"]), prof["problems"])
        self.assertTrue(any(p.startswith("EXPORT_OUTPUT_MISMATCH: output-manifest.json holds a string that is not Unicode text") for p in man["problems"]), man["problems"])

    def test_r11_pass5_a6_an_accumulated_stage_timing_past_the_ceiling_is_no_sample(self) -> None:
        """adversary r11 pass 5 A6 (on d4b37fbb): two conforming processed16_total records of one ProRes frame that sum past the exact ceiling were refused as a timing
        and STILL published as a sample (meanMs from 86400000 ms), and fed the untimed residual. The refused sum contributes no measurement; the control is unchanged."""
        # (frame 0's own processed16_total record is replaced by the two: as a [double] their sum rounds ONTO the ceiling, so only the exact sum is past it)
        base, n = re.subn(r"^\[mlv-stage-timing\] frame=0 stage=processed16_total ms=[0-9.]+\n", "", stage_log(30), flags=re.M)
        self.assertEqual(n, 1)
        over = base + "[mlv-stage-timing] frame=0 stage=processed16_total ms=86400000.000\n[mlv-stage-timing] frame=0 stage=processed16_total ms=0.000000001\n"
        proc, got = evidence_cases([prores_case(criteria=[]), prores_case(stage=over, criteria=[])])
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        control, bad = got
        self.assertTrue(any(p.startswith(RECORD_INVALID) and "processed16_total frame 0" in p for p in bad["problems"]), bad["problems"])
        means = [float(v) for v in re.findall(r'"(?:meanMs|medianMs|untimedPerFrameMs|denominatorMeanMs)":\s*(-?[0-9.eE+]+)', json.dumps(bad["stages"]))]
        self.assertTrue(means, bad["stages"])
        self.assertLess(max(means), 1000000.0, bad["stages"])
        self.assertNotIn(86400000.0, means)

    def test_r11_pass5_a5_a_relative_seek_dir_is_listed_where_powershell_found_it(self) -> None:
        """adversary r11 pass 5 A5 (on d4b37fbb): Get-DvDirectoryEntries handed a RELATIVE path to .NET, which resolves it against the PROCESS directory, while the
        Test-Path before it resolved it against PowerShell's location: another directory was listed (or a false unreadable thrown). It now lists PowerShell's."""
        with tempfile.TemporaryDirectory() as d:
            seek = Path(d) / "seek-rel"
            seek.mkdir()
            (seek / "stray.png").write_bytes(b"x")
            proc, got = run_pwsh_json(
                "$m = Get-Module DualVenueRunner\n"
                "Set-Location -LiteralPath $env:DVE_PARENT\n"
                "$v = & $m { Get-DvPairedSeekVerdict -SeekDir 'seek-rel' -Files @() -StillCount 1 }\n"
                "[ordered]@{ mismatches = @($v.frameMismatches) } | ConvertTo-Json -Compress -Depth 4", DVE_PARENT=d)
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        self.assertTrue(any("'stray.png' is in paired-seek" in x for x in got["mismatches"]), got)

    def test_r15_the_runner_names_no_engine_session_root_or_type_so_its_splices_stay_provable(self) -> None:
        """r15 (fast-suites batch 20261218T171950Z on e92e8e99, test_attr3_spliced_body_scan SplicedBodyScanOnRealSourcesTests 4 failed): the r11 pass 5 A5
        fix read $ExecutionContext.SessionState in Get-DvDirectoryEntries. DualVenueRunner.psm1 is a splice source, and the attr3 scan
        (attr3_publish_write_scan.ps1 Test-TreeNamesSessionCarrier) reads ANY session root variable or engine type in the file as able to reach every
        computed member (.$Backend), so its extractor calls became unproven-binding and no spliced body was enumerated. This is the fast pin of that
        whole-file rule, by the PowerShell parser (a comment naming one is not a reference): no session root variable and no session engine type."""
        proc, got = run_pwsh_json(
            "$tokens = $null; $errs = $null\n"
            "$ast = [System.Management.Automation.Language.Parser]::ParseFile($env:DVE_RUNNER, [ref]$tokens, [ref]$errs)\n"
            "$roots = @('PSCmdlet', 'ExecutionContext', 'Host', 'MyInvocation', 'this')\n"
            "$typePattern = '(?i)(^|\\.)(runspace|runspacefactory|powershell|SessionState|SessionStateProxy|psvariable|PSVariableIntrinsics|EngineIntrinsics|psmoduleinfo|commandinfo|functioninfo|scriptblock|pshost|PSCmdlet)$'\n"
            "$hits = @($ast.FindAll({ param($x)\n"
            "  ($x -is [System.Management.Automation.Language.VariableExpressionAst] -and $roots -icontains ($x.VariablePath.UserPath -replace '^(?i)(global|script|local|private):', '')) -or\n"
            "  (($x -is [System.Management.Automation.Language.TypeExpressionAst] -or $x -is [System.Management.Automation.Language.TypeConstraintAst]) -and $x.TypeName.FullName -match $typePattern) }, $true) |\n"
            "  ForEach-Object { '{0}: {1}' -f $_.Extent.StartLineNumber, $_.Extent.Text })\n"
            "[ordered]@{ parseErrors = @($errs).Count; hits = $hits } | ConvertTo-Json -Compress -Depth 3", DVE_RUNNER=str(DV / "DualVenueRunner.psm1"))
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        self.assertEqual(got["parseErrors"], 0, got)
        self.assertEqual(got["hits"] or [], [], "DualVenueRunner.psm1 names an engine-session root or type; the attr3 splice scan then proves no extractor call")

    def test_r15_a_listing_from_a_non_filesystem_location_is_unreadable_and_an_absolute_one_still_lists(self) -> None:
        """r15: Get-DvDirectoryEntries resolves a relative path against PowerShell's FileSystem location (Get-Location, as Test-DvLocalReceiptRoot does), never
        the engine session. From a location on another provider (Env:) a RELATIVE path names no directory: it is an IOException, the class the receipt guard
        types EVIDENCE_UNREADABLE, never a provider error or a listing of the process directory. An ABSOLUTE path is listed from any location (control)."""
        with tempfile.TemporaryDirectory() as d:
            seek = Path(d) / "seek-rel"
            seek.mkdir()
            (seek / "stray.png").write_bytes(b"x")
            proc, got = run_pwsh_json(
                "$m = Get-Module DualVenueRunner\n"
                "Set-Location -LiteralPath $env:DVE_PARENT\n"
                "Set-Location Env:\n"
                "$rel = & $m { try { $null = @(Get-DvDirectoryEntries -Path 'seek-rel'); 'listed' } catch { $_.Exception.GetType().FullName } }\n"
                "$abs = & $m { param($p) @(Get-DvDirectoryEntries -Path $p | ForEach-Object { $_.Name }) } (Join-Path $env:DVE_PARENT 'seek-rel')\n"
                "[ordered]@{ relative = $rel; absolute = @($abs) } | ConvertTo-Json -Compress -Depth 3", DVE_PARENT=d)
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        # (r16, adversary A1: a spelling that is not fully qualified is resolved by PowerShell itself, which finds no 'seek-rel' item under Env:, so it is the
        # not-found member of the IOException class, DirectoryNotFoundException; the r15 rule -- typed unreadable, never a provider error -- is unchanged)
        self.assertEqual(got["relative"], "System.IO.DirectoryNotFoundException", got)
        self.assertEqual(got["absolute"], ["stray.png"], got)

    def test_r16_a1_every_spelling_powershell_resolves_to_the_seek_dir_is_listed_there(self) -> None:
        """adversary r16 A1 (on bad2e850, introduced in r11/r15): Get-DvDirectoryEntries resolved a path that is not fully qualified by .NET rules against the
        location's ProviderPath, while Get-DvPairedSeekVerdict's Test-Path before it resolved it the PowerShell way. A provider-qualified spelling
        (FileSystem::C:\\..., Microsoft.PowerShell.Core\\FileSystem::C:\\...) became <location>\\FileSystem::C:\\... and threw; a drive-relative one (C:seek) from
        another provider's location threw; a PS-drive spelling (dvq:\\seek) and a drive-rooted one (\\seek, from dvq:\\) named another directory. Each now lists
        the directory PowerShell found, so the stray still is a paired-seek mismatch. Controls: the absolute and the FileSystem-relative spellings still list."""
        with tempfile.TemporaryDirectory() as d:
            seek = Path(d) / "seek-rel"
            seek.mkdir()
            (seek / "stray.png").write_bytes(b"x")
            proc, got = run_pwsh_json(
                "$m = Get-Module DualVenueRunner\n"
                "$p = $env:DVE_PARENT\n"
                "$null = New-PSDrive -Name dvq -PSProvider FileSystem -Root $p -Scope Global\n"
                "$probe = { param([string]$s) & $m { param($x) try { $v = Get-DvPairedSeekVerdict -SeekDir $x -Files @() -StillCount 1\n"
                "  $(if (@($v.frameMismatches | Where-Object { ([string]$_).Contains(\"'stray.png' is in paired-seek\") }).Count -eq 1) { 'listed' } else { 'unlisted' }) }\n"
                "  catch { 'threw ' + $_.Exception.GetType().FullName } } $s }\n"
                "$out = [ordered]@{}\n"
                "Set-Location -LiteralPath $p\n"
                "$out['absolute'] = & $probe (Join-Path $p 'seek-rel')\n"
                "$out['relative'] = & $probe 'seek-rel'\n"
                "$out['provider-qualified'] = & $probe ('FileSystem::' + (Join-Path $p 'seek-rel'))\n"
                "$out['module-provider-qualified'] = & $probe ('Microsoft.PowerShell.Core\\FileSystem::' + (Join-Path $p 'seek-rel'))\n"
                "$out['ps-drive'] = & $probe 'dvq:\\seek-rel'\n"
                "Set-Location Env:\n"
                "$out['drive-relative-from-env'] = & $probe ($p.Substring(0, 2) + 'seek-rel')\n"
                "Set-Location -LiteralPath 'dvq:\\'\n"
                "$out['drive-rooted-from-ps-drive'] = & $probe '\\seek-rel'\n"
                "Set-Location -LiteralPath $p\n"
                "Remove-PSDrive -Name dvq -Scope Global\n"
                "$out | ConvertTo-Json -Compress", DVE_PARENT=d)
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        self.assertEqual(got, {k: "listed" for k in ("absolute", "relative", "provider-qualified", "module-provider-qualified", "ps-drive",
                                                       "drive-relative-from-env", "drive-rooted-from-ps-drive")}, got)

    def test_r16_a1_a_powershell_spelling_that_names_no_directory_is_a_typed_unreadable_never_a_provider_error(self) -> None:
        """adversary r16 A1, the refusal side: a spelling PowerShell resolves to nothing is a DirectoryNotFoundException, and one that names a FILE or a
        non-FileSystem item (an Env: variable) is an IOException; both are the class Test-DvReceiptValid's guard types EVIDENCE_UNREADABLE, never a provider error."""
        with tempfile.TemporaryDirectory() as d:
            (Path(d) / "a-file.txt").write_bytes(b"x")
            proc, got = run_pwsh_json(
                "$m = Get-Module DualVenueRunner\n"
                "$p = $env:DVE_PARENT\n"
                "$env:DVE_R16_VAR = 'x'\n"
                "$probe = { param([string]$s) & $m { param($x) try { $null = @(Get-DvDirectoryEntries -Path $x); 'listed' } catch { $_.Exception.GetType().FullName } } $s }\n"
                "$out = [ordered]@{}\n"
                "Set-Location -LiteralPath $p\n"
                "$out['missing-provider-qualified'] = & $probe ('FileSystem::' + (Join-Path $p 'no-such-dir'))\n"
                "$out['file-provider-qualified'] = & $probe ('FileSystem::' + (Join-Path $p 'a-file.txt'))\n"
                "$out['file-relative'] = & $probe 'a-file.txt'\n"
                "$out['env-item'] = & $probe 'Env:\\DVE_R16_VAR'\n"
                "$out | ConvertTo-Json -Compress", DVE_PARENT=d)
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        self.assertEqual(got, {"missing-provider-qualified": "System.IO.DirectoryNotFoundException", "file-provider-qualified": "System.IO.IOException",
                               "file-relative": "System.IO.IOException", "env-item": "System.IO.IOException"}, got)

    def test_r5_each_job_failure_is_its_own_reason_never_one_joined_string(self) -> None:
        """EXPORT-CDNG-TOTAL-CONTAINMENT-2 r5 (class sweep of the blanket filter fix): Get-DvProp returns a list WHOLE, so @(Get-DvProp $Playback 'jobFailures') was one element, the
        list itself, and two job failures became one reason 'a b'. Each failure is its own reason; an empty list adds none."""
        proc, got = run_pwsh_json("$m = Get-Module DualVenueRunner\n"
                                  "& $m { foreach ($f in @(@('first failure', 'second failure'), @())) { ,@(@(Get-DvPlaybackProblems -Playback @{ jobFailures = $f } -ExpectedClipId 'CLIP') | "
                                  "Where-Object { ([string]$_).Contains('own oracle reported') } | ForEach-Object { [string]$_ }) } } | ConvertTo-Json -Compress -Depth 3 -AsArray")
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        self.assertEqual(len(got), 2, got)
        self.assertEqual(sorted(got[0]), ["the job's own oracle reported: first failure", "the job's own oracle reported: second failure"], got)
        self.assertEqual(got[1] or [], [], got)

    def test_the_rendered_path_gates_read_unrounded_means_so_a_log_at_the_tolerance_is_not_rejected(self) -> None:
        """r2 B3 (sol r1 INV-5), the rendered sibling of the CDNG case: 29 frames of processed16_total 40 / debayered_frame 43 (processing 0) and one frame a hair inside the 5 % + 1 ms
        tolerance. The means (40.0000093, 43.0000098) are AT the tolerance; rounded to 6 places before the gate they read EXPORT_STAGE_CONTAINMENT_MISMATCH. One frame genuinely past it is
        still refused."""
        def log(first_p16: float, first_deb: float, rest_deb: float = 43.0) -> str:
            out = []
            for i in range(30):
                p16, deb = (first_p16, first_deb) if i == 0 else (40.0, rest_deb)
                for name, ms in (("raw_uint16_disk_read", 3.0), ("raw_uint16_decompress", 5.0), ("raw_uint16", 9.0), ("llrawproc", 20.0), ("debayered_frame", deb), ("processing", 0.0), ("processed16_total", p16)):
                    out.append(f"[mlv-stage-timing] frame={i} stage={name} ms={ms:.6f}")
            return "\n".join(out) + "\n"
        proc, got = evidence_cases([prores_case(stage=log(40.00028, 43.000294)), prores_case(stage=log(40.0, 43.5, rest_deb=43.5))])
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        self.assertEqual((got[0]["problems"], got[0]["outcome"]), ([], "PASS"), got[0])
        # (control: every frame past the tolerance, a mean of 43.5 beside 40, is still refused)
        self.assertEqual(got[1]["outcome"], "INVALID", got[1])
        self.assertTrue(any("EXPORT_STAGE_CONTAINMENT_MISMATCH" in p for p in got[1]["problems"]), got[1])


    def test_a_mean_a_full_emitted_increment_over_the_exact_limit_is_refused_and_one_at_the_limit_is_not(self) -> None:
        """r3 B1 (sol r2 INV-4, literal inputs): the comparator rounded BOTH sides to the writers' 6 decimals before comparing, so a mean over the limit by one full emitted increment
        (1e-6 ms; 128 frames of elapsed=12.3 -> limit 101.8984375, producer timings split 101.898438 / 101.898439 -> mean 101.8984385, both round to 101.898438) read PASS at every gate that uses
        it. The same literal input at each: the CDNG and ProRes wall gates, the CDNG mean-pair gate, the disjoint-mean gate and the per-frame sum. Each has a control exactly AT its limit.
        (EXPORT-RENDER-PIPE-TIMING-1 r5, sol r4 B4 forced companion: the wall gates now hold the work inside the largest wall the printed elapsed rounds from, the figure plus
        half its last place; elapsed=12.3 is a wall of up to 12.35 s. The wall rows print the same 12.3 s to nine places, 12.300000000, whose half place, 5e-10 s, moves
        the limit by 4.1e-9 ms, under a tenth of the one-increment overrun this test holds.)"""
        def wall(lo: float, hi: float) -> dict:
            doc = json.loads(cdng_profile(128))
            for i, r in enumerate(doc["frames"]):
                r["producer_frame_ms"] = lo if i < 64 else hi
            return cdng_case(maxFrames=128, profile=json.dumps(doc), batch=batch_log(128, elapsed=12.3).replace("elapsed=12.3", "elapsed=12.300000000"), manifest=output_manifest(128), criteria=[])

        def prores_wall(lo: float, hi: float) -> dict:
            out = []
            for i in range(128):
                p16 = lo if i < 64 else hi
                for name, ms in (("raw_uint16_disk_read", 0.0), ("raw_uint16_decompress", 0.0), ("raw_uint16", 0.0), ("llrawproc", 0.0), ("debayered_frame", p16), ("processing", 0.0), ("processed16_total", p16)):
                    out.append(f"[mlv-stage-timing] frame={i} stage={name} ms={ms:.6f}")
            return prores_case(maxFrames=128, stage="\n".join(out) + "\n", batch=batch_log(128, verified=128, elapsed=12.3).replace("elapsed=12.3", "elapsed=12.300000000"), criteria=[])

        def pair(lo: float, hi: float) -> dict:   # producer 40.000030, raw_read split lo / hi (limit 43.0000315)
            return cdng_case(dualIsoExpected=False, criteria=[], profile=cdng_total_profile(zero=True, set_rows={"producer_frame_ms": 40.00003}, per_frame={i: {"raw_read_ms": lo if i % 2 == 0 else hi} for i in range(30)}))

        def disjoint(lo: float, hi: float) -> dict:   # producer 40.000030, raw_read 20, compress split lo / hi (sum limit 43.0000315)
            return cdng_case(dualIsoExpected=False, criteria=[], profile=cdng_total_profile(zero=True, set_rows={"producer_frame_ms": 40.00003, "raw_read_ms": 20.0},
                                                                                           per_frame={i: {"dng_compress_encode_ms": lo if i % 2 == 0 else hi} for i in range(30)}))

        def frame_sum(bracket: float, children: float) -> dict:   # bracket 60.00001 beside children 64.000011: over the exact limit 64.0000105 by 5e-7
            return cdng_case(criteria=[], profile=cdng_total_profile(zero=True, set_rows={"producer_frame_ms": 100.0, "llrawproc_ms": bracket, "llrawproc_dual_iso_ms": children}))

        bad = (("cdng_wall_gate", wall(101.898438, 101.898439), CONTAINMENT, "producer_frame"),
               ("prores_wall_gate", prores_wall(101.898438, 101.898439), CONTAINMENT, "processed16_total"),
               ("cdng_mean_pair_gate", pair(43.000032, 43.000033), CONTAINMENT, "raw_read"),
               ("cdng_disjoint_mean_gate", disjoint(23.000032, 23.000033), CONTAINMENT, "disjoint stages"),
               ("per_frame_sum_over_by_half_an_increment", frame_sum(60.00001, 64.000011), SUM_MISMATCH, "llrawproc_ms"))
        controls = (("cdng_wall_gate_at_the_limit", wall(101.898437, 101.898438)),
                    ("prores_wall_gate_at_the_limit", prores_wall(101.898437, 101.898438)),
                    ("cdng_mean_pair_gate_at_the_limit", pair(43.000031, 43.000032)),
                    ("cdng_disjoint_mean_gate_at_the_limit", disjoint(23.000031, 23.000032)),
                    ("per_frame_sum_at_the_limit", frame_sum(60.00002, 64.000021)))
        proc, got = evidence_cases([c for _n, c, _code, _needle in bad] + [c for _n, c in controls])
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        self.assertEqual(len(got), len(bad) + len(controls), (len(got), proc.stderr[-3000:]))
        for (name, _c, code, needle), row in zip(bad, got):
            with self.subTest(case=name):
                self.assertEqual(row["outcome"], "INVALID", row)
                self.assertTrue(any(p.startswith(code + ": ") and needle in p for p in row["problems"]), row)
        for (name, _c), row in zip(controls, got[len(bad):]):
            with self.subTest(control=name):
                self.assertEqual((row["problems"], row["outcome"]), ([], "PASS"), row)

    def test_the_wall_gate_limit_is_built_from_the_exact_done_elapsed_never_the_rounded_published_figure(self) -> None:
        """r4 B1 (opus r3, DEFECT_CLASS rounded-gate-input, literal inputs): the DONE regex accepts up to 9 decimals of elapsed, but the wall limit was built from wallSeconds, which is
        rounded to 6 decimals for publication. elapsed=12.2999996 rounds to 12.3, so the limit moved from the exact 101.89843421875 (+ the 4e-7 epsilon) to 101.8984375 and a mean of 101.8984375
        read PASS at both wall gates (CDNG producer_frame, ProRes processed16_total). The same input at each, a one-frame run (elapsed=0.0999996, mean 105.9999), and controls at the exact limit."""
        def exact(text: str) -> str:
            return batch_log(128, elapsed=12.3).replace("elapsed=12.3", f"elapsed={text}")

        def cdng_wall(lo: float, hi: float, elapsed: str = "12.2999996") -> dict:
            doc = json.loads(cdng_profile(128))
            for i, r in enumerate(doc["frames"]):
                r["producer_frame_ms"] = lo if i < 64 else hi
            return cdng_case(maxFrames=128, profile=json.dumps(doc), batch=exact(elapsed), manifest=output_manifest(128), criteria=[])

        def prores_wall(lo: float, hi: float, elapsed: str = "12.2999996") -> dict:
            out = []
            for i in range(128):
                p16 = lo if i < 64 else hi
                for name, ms in (("raw_uint16_disk_read", 0.0), ("raw_uint16_decompress", 0.0), ("raw_uint16", 0.0), ("llrawproc", 0.0), ("debayered_frame", p16), ("processing", 0.0), ("processed16_total", p16)):
                    out.append(f"[mlv-stage-timing] frame={i} stage={name} ms={ms:.6f}")
            return prores_case(maxFrames=128, stage="\n".join(out) + "\n", batch=batch_log(128, verified=128, elapsed=12.3).replace("elapsed=12.3", f"elapsed={elapsed}"), criteria=[])

        def one_frame() -> dict:   # exact limit 99.9996 * 1.05 + 1 = 105.99958 (+ 4e-7); the rounded elapsed 0.1 gives 106.0
            doc = json.loads(cdng_profile(1))
            doc["frames"][0]["producer_frame_ms"] = 105.9999
            return cdng_case(maxFrames=1, profile=json.dumps(doc), batch=batch_log(1, elapsed=0.1).replace("elapsed=0.1", "elapsed=0.0999996"), manifest=output_manifest(1), criteria=[])

        bad = (("cdng_wall_gate_3_increments_over", cdng_wall(101.898437, 101.898438), "producer_frame"),
               ("prores_wall_gate_3_increments_over", prores_wall(101.898437, 101.898438), "processed16_total"),
               ("cdng_one_frame_elapsed_0_0999996", one_frame(), "producer_frame"))
        controls = (("cdng_wall_gate_at_the_exact_limit", cdng_wall(101.898434, 101.898435)),
                    ("prores_wall_gate_at_the_exact_limit", prores_wall(101.898434, 101.898435)),
                    ("cdng_wall_gate_nine_decimals_that_round_to_itself", cdng_wall(101.898437, 101.898438, elapsed="12.300000000")))
        proc, got = evidence_cases([c for _n, c, _needle in bad] + [c for _n, c in controls])
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        self.assertEqual(len(got), len(bad) + len(controls), (len(got), proc.stderr[-3000:]))
        for (name, _c, needle), row in zip(bad, got):
            with self.subTest(case=name):
                self.assertEqual(row["outcome"], "INVALID", row)
                self.assertTrue(any(p.startswith(CONTAINMENT + ": ") and needle in p for p in row["problems"]), row)
        for (name, _c), row in zip(controls, got[len(bad):]):
            with self.subTest(control=name):
                self.assertEqual((row["problems"], row["outcome"]), ([], "PASS"), row)


@requires_windows_pwsh
class CdngStageContainmentGateTests(unittest.TestCase):
    """EXPORT-CDNG-STAGE-CONTAINMENT-1 (split from EXPORT-VENUE-LEG-1 / #838 by the hub STOP RULE of 2026-11-18T17:26:25Z): the six members #838 found one round at a time, each
    built from its round's repro, now GATE (INVALID EXPORT_STAGE_CONTAINMENT_MISMATCH) on CDNG-profile legs, and the window table is the code path CDNG export runs."""

    def run_cases(self, profiles: list, dual_iso: bool = True) -> list:
        proc, got = evidence_cases([cdng_case(dualIsoExpected=dual_iso, profile=p, criteria=[]) for p in profiles])
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        return got

    def assert_controls_pass(self, rows: list) -> None:
        for i, row in enumerate(rows):
            with self.subTest(control=i):
                self.assertFalse(any("EXPORT_STAGE_CONTAINMENT" in p for p in row["problems"]), row)
                self.assertEqual(row["outcome"], "PASS", row)

    def test_member_r11_disjoint_producer_stages_and_llrawproc_children_gate_inside_their_parents(self) -> None:
        """r11 (fable r9 B2): 40 + 30 + 30 + 40 ms of disjoint producer stages inside a 41 ms producer_frame, and dark 40 + stripes 30 + focus 30 inside a 41 ms llrawproc."""
        got = self.run_cases([cdng_zero_profile({"raw_read_ms": 40.0, "raw_decode_ms": 30.0, "dng_pack_ms": 30.0, "payload_clone_ms": 40.0, "producer_frame_ms": 41.0}),
                              cdng_zero_profile({"llrawproc_dark_frame_ms": 40.0, "llrawproc_vertical_stripes_ms": 30.0, "llrawproc_focus_pixels_ms": 30.0, "llrawproc_ms": 41.0,
                                                 "producer_frame_ms": 200.0}),
                              cdng_zero_profile({"raw_read_ms": 10.0, "raw_decode_ms": 10.0, "dng_pack_ms": 10.0, "payload_clone_ms": 10.0, "llrawproc_dark_frame_ms": 5.0,
                                                 "llrawproc_vertical_stripes_ms": 5.0, "llrawproc_ms": 10.0, "producer_frame_ms": 60.0})], dual_iso=False)
        assert_containment_gates(self, got[0], "the disjoint stages", "inside producer_frame mean")
        assert_containment_gates(self, got[1], "the disjoint stages", "inside llrawproc mean")
        self.assert_controls_pass(got[2:])

    def test_member_r13_disjoint_producer_work_gates_inside_producer_frame_without_the_llrawproc_total(self) -> None:
        """r13 (adversary r13 A2): llrawproc_ms absent; raw_read 20 + dark_frame 30 + dual_iso 30 inside a 50 ms producer_frame."""
        got = self.run_cases([cdng_zero_profile({"producer_frame_ms": 50.0, "raw_read_ms": 20.0, "llrawproc_dark_frame_ms": 30.0, "llrawproc_dual_iso_ms": 30.0}, drop_total=True),
                              cdng_zero_profile({"producer_frame_ms": 50.0, "raw_read_ms": 10.0, "llrawproc_dark_frame_ms": 10.0, "llrawproc_dual_iso_ms": 10.0}, drop_total=True)])
        assert_containment_gates(self, got[0], "the disjoint stages", "inside producer_frame mean")
        self.assert_controls_pass(got[1:])

    def test_member_r13_2_dual_iso_and_the_lock_times_gate_inside_llrawproc(self) -> None:
        """r13-2 (adversary r13 pass 13 A1): dual_iso 30 + publish_lock 90 (or refine_lock 90) inside a 100 ms llrawproc beside a 70 ms llrawproc_other; and with llrawproc_ms absent."""
        base = {"producer_frame_ms": 120.0, "llrawproc_ms": 100.0, "llrawproc_dual_iso_ms": 30.0, "llrawproc_other_ms": 70.0}
        got = self.run_cases([cdng_zero_profile({**base, "llrawproc_publish_lock_ms": 90.0, "llrawproc_shared_lock_ms": 90.0}),
                              cdng_zero_profile({**base, "llrawproc_dualiso_refine_lock_ms": 90.0, "llrawproc_shared_lock_ms": 90.0}),
                              cdng_zero_profile({"producer_frame_ms": 100.0, "llrawproc_dual_iso_ms": 30.0, "llrawproc_publish_lock_ms": 90.0, "llrawproc_shared_lock_ms": 90.0}, drop_total=True),
                              cdng_zero_profile({**base, "llrawproc_publish_lock_ms": 10.0, "llrawproc_dualiso_refine_lock_ms": 10.0, "llrawproc_shared_lock_ms": 20.0})])
        for i in range(3):
            with self.subTest(case=i):
                assert_containment_gates(self, got[i], "the disjoint stages")
        self.assert_controls_pass(got[3:])

    def test_member_r15_every_timed_child_and_the_outside_lock_times_gate_together(self) -> None:
        """r15 (adversary pass14/15 A1): dark_frame 80 + dual_iso 1 + publish_lock 80 inside a 100 ms llrawproc (each timed child in turn), also with llrawproc_ms absent."""
        children = ("llrawproc_dark_frame_ms", "llrawproc_vertical_stripes_ms", "llrawproc_focus_pixels_ms", "llrawproc_bad_pixels_ms", "llrawproc_pattern_noise_ms", "llrawproc_chroma_smooth_ms")
        bad = []
        for child in children:
            row = {"producer_frame_ms": 100.0, child: 80.0, "llrawproc_dual_iso_ms": 1.0, "llrawproc_other_ms": 19.0, "llrawproc_publish_lock_ms": 80.0, "llrawproc_shared_lock_ms": 80.0}
            bad += [cdng_zero_profile({**row, "llrawproc_ms": 100.0}), cdng_zero_profile(row, drop_total=True)]
        got = self.run_cases(bad + [cdng_zero_profile({"producer_frame_ms": 120.0, "llrawproc_ms": 100.0, "llrawproc_dark_frame_ms": 20.0, "llrawproc_dual_iso_ms": 1.0,
                                                       "llrawproc_other_ms": 79.0, "llrawproc_publish_lock_ms": 10.0, "llrawproc_dualiso_refine_lock_ms": 10.0,
                                                       "llrawproc_shared_lock_ms": 20.0})])
        for i in range(len(bad)):
            with self.subTest(case=i):
                assert_containment_gates(self, got[i], "the disjoint stages")
        self.assert_controls_pass(got[len(bad):])

    def test_member_r16_disjoint_work_with_the_shared_lock_gates_inside_its_parent(self) -> None:
        """r16 (adversary pass16 A1): dual_iso 80 + shared_lock 80 + other 20 inside a 100 ms llrawproc (also with llrawproc_ms absent); raw_read 80 + dual_iso 1 + shared_lock 80
        inside a 100 ms producer_frame; chroma_smooth 60 + shared_lock 60 inside a 100 ms llrawproc."""
        got = self.run_cases([
            cdng_zero_profile({"producer_frame_ms": 100.0, "llrawproc_ms": 100.0, "llrawproc_dual_iso_ms": 80.0, "llrawproc_shared_lock_ms": 80.0, "llrawproc_other_ms": 20.0}),
            cdng_zero_profile({"producer_frame_ms": 100.0, "llrawproc_dual_iso_ms": 80.0, "llrawproc_shared_lock_ms": 80.0, "llrawproc_other_ms": 20.0}, drop_total=True),
            cdng_zero_profile({"producer_frame_ms": 100.0, "raw_read_ms": 80.0, "llrawproc_dual_iso_ms": 1.0, "llrawproc_shared_lock_ms": 80.0}, drop_total=True),
            cdng_zero_profile({"producer_frame_ms": 100.0, "llrawproc_ms": 100.0, "llrawproc_chroma_smooth_ms": 60.0, "llrawproc_shared_lock_ms": 60.0, "llrawproc_other_ms": 40.0}),
            # controls: shared_lock overlaps dark_frame / bad_pixels (its first lock window holds them) and retains the refine and publish times
            cdng_zero_profile({"producer_frame_ms": 110.0, "llrawproc_ms": 100.0, "llrawproc_dark_frame_ms": 40.0, "llrawproc_bad_pixels_ms": 20.0, "llrawproc_dual_iso_ms": 30.0,
                               "llrawproc_shared_lock_ms": 65.0, "llrawproc_dualiso_refine_lock_ms": 3.0, "llrawproc_publish_lock_ms": 2.0, "llrawproc_other_ms": 10.0}),
            cdng_zero_profile({"producer_frame_ms": 100.0, "llrawproc_ms": 100.0, "llrawproc_dual_iso_ms": 50.0, "llrawproc_shared_lock_ms": 50.0, "llrawproc_other_ms": 50.0})])
        for i in range(4):
            with self.subTest(case=i):
                assert_containment_gates(self, got[i], "the disjoint stages")
        self.assert_controls_pass(got[4:])

    def test_member_r17_pre_dualiso_fix_beside_dual_iso_gates_inside_llrawproc(self) -> None:
        """r17 (fable/opus key3 B1 on b35c279b): the open repro. CDNG profile, 30 frames, producer_frame 100, llrawproc 100, pre_dualiso_fix 80, dual_iso 80, other 20 read PASS with
        problems=[]: the table's pre_dualiso_fix row carried the scaled path's whole call (llrawproc.c:6606-7076), which export never runs, so it met dual_iso's scaled windows. On the
        export path (applyLLRawProcObjectWorker(..., NULL, 0)) pre_dualiso_fix accrues nowhere (its one main-path write, :5463, is the stop_before_dual_iso block), so its 80 ms is
        work outside every window, and 80 + 80 do not fit inside a 100 ms llrawproc."""
        got = self.run_cases([cdng_zero_profile({"producer_frame_ms": 100.0, "llrawproc_ms": 100.0, "llrawproc_pre_dualiso_fix_ms": 80.0, "llrawproc_dual_iso_ms": 80.0,
                                                 "llrawproc_other_ms": 20.0}),
                              cdng_zero_profile({"producer_frame_ms": 100.0, "llrawproc_pre_dualiso_fix_ms": 80.0, "llrawproc_dual_iso_ms": 80.0, "llrawproc_other_ms": 20.0},
                                                drop_total=True),
                              cdng_zero_profile({"producer_frame_ms": 100.0, "llrawproc_ms": 100.0, "llrawproc_dual_iso_ms": 80.0, "llrawproc_other_ms": 20.0})])
        for i in (0, 1):   # (the first group over its parent is named: with the producer's other members inside producer_frame, or inside llrawproc)
            with self.subTest(case=i):
                assert_containment_gates(self, got[i], "the disjoint stages", "llrawproc_pre_dualiso_fix", "llrawproc_dual_iso")
        self.assert_controls_pass(got[2:])

    def test_guard_the_window_table_equals_what_cdng_export_reaches_in_the_c_sources(self) -> None:
        """The Guard: re-derive, from dng.c and llrawproc.c alone (no module code), the llrawproc timer accrual sites CDNG export reaches by call-site reachability from dng.c's
        applyLLRawProcObject call, and assert the module's table equals it. It fails if a row carries a window export cannot reach (the r17 class), if a reachable accrual site
        is outside its row, or if a row's window holds no reachable site; and it is proven to bite on the base's pre_dualiso_fix row."""
        derived = derive_export_timer_windows(DNG_C.read_text(encoding="utf-8", errors="replace"), LLRAWPROC_C.read_text(encoding="utf-8", errors="replace"))
        self.assertEqual(derived["entries"], ["applyLLRawProcObject"], "dng.c must reach llrawproc only through applyLLRawProcObject")
        self.assertIn("applyLLRawProcObjectWorker", derived["reachable"])
        self.assertNotIn("llrawproc_apply_with_dims_internal", derived["reachable"], "the scaled path is playback-only")
        self.assertEqual(derived["unread"], [], "an accrual write the guard cannot read")
        self.assertNotIn("llrawproc_pre_dualiso_fix", derived["windows"], "pre_dualiso_fix accrues only in the stop_before_dual_iso block export never runs")
        proc, got = run_pwsh_json(f"Import-Module '{DV / 'DualVenueRunner.psm1'}' -Force\n"
                                  "& (Get-Module DualVenueRunner) { @($script:ExportCdngStageWindowTable) } | ConvertTo-Json -Compress -Depth 6 -AsArray")
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        self.assertEqual(table_vs_export_problems(got, derived), [])
        # (negative control: the base's pre_dualiso_fix row, and a scaled-path window on any row, are refused; adversary r1 A1: so is a row widened to the whole worker)
        for name, extra, replace in (("llrawproc_pre_dualiso_fix", ["llrawproc.c:5241-5690", "llrawproc.c:6833-7303"], False),
                                     ("llrawproc_dual_iso", ["llrawproc.c:7117-7181"], False), ("llrawproc_dual_iso", ["llrawproc.c:5241-6556"], True)):
            with self.subTest(mutant=name, extra=extra):
                mutant = json.loads(json.dumps(got))
                for r in mutant:
                    if r["name"] == name:
                        r["windows"] = extra if replace else list(dict.fromkeys(list(r.get("windows") or []) + extra))
                self.assertTrue(any(p.startswith(f"{name}: window") for p in table_vs_export_problems(mutant, derived)), name)
        # (adversary r1 A2: a timer write the derivation cannot read is reported, whatever its C spelling: a parenthesized lvalue, a backslash-newline inside the name, another operator)
        llr = LLRAWPROC_C.read_text(encoding="utf-8", errors="replace")
        anchor = "applyLLRawProcObjectWorker(video, raw_image_buff, raw_image_size, NULL, 0);"
        self.assertEqual(llr.count(anchor), 1)
        dng = DNG_C.read_text(encoding="utf-8", errors="replace")
        # (pass 2 A1/A2: a statement split across lines, a pointer or subscript write, a macro argument, a blank after the splice backslash, the ??/ trigraph splice)
        for spelling in ("(g_llrawproc_last_pre_dualiso_fix_ms) = 80.0;", "g_llrawproc_last_pre_dual\\\niso_fix_ms = 80.0;", "g_llrawproc_last_pre_dualiso_fix_ms -= 1.0;",
                         "++g_llrawproc_last_dual_iso_ms;", "g_llrawproc_last_pre_dualiso_fix_ms\n = 80.0;", "double *p = &g_llrawproc_last_pre_dualiso_fix_ms; *p = 80.0;",
                         "(&g_llrawproc_last_pre_dualiso_fix_ms)[0] = 80.0;", "SET_TIMER(g_llrawproc_last_pre_dualiso_fix_ms, 80.0);",
                         "g_llrawproc_last_pre_dual\\ \niso_fix_ms = 80.0;", "g_llrawproc_last_pre_dual??/\niso_fix_ms = 80.0;"):
            with self.subTest(spelling=spelling):
                mutated = derive_export_timer_windows(dng, llr.replace(anchor, anchor + " " + spelling))
                self.assertTrue(mutated["unread"] or "llrawproc_pre_dualiso_fix" in mutated["windows"], spelling)
        # (pass 2 A2: the worker's local accumulators too, by pointer and by a macro that names one; and an X-macro naming the timers expanded on the export path)
        local_anchor = "double chroma_smooth_ms = 0.0;"   # (its FIRST occurrence is the worker's declaration, llrawproc.c:5316; the second is the scaled path's)
        self.assertLess(llr.index(local_anchor), llr.index("void applyLLRawProcObject(mlvObject_t"))
        for spelling in ("double *q = &dark_frame_ms; *q = 80.0;", "SET_TIMER(dual_iso_ms, 80.0);"):
            with self.subTest(local=spelling):
                self.assertTrue(derive_export_timer_windows(dng, llr.replace(local_anchor, local_anchor + " " + spelling, 1))["unread"], spelling)
        with self.subTest(xmacro="LLRP_LAST_RUN_TIMING"):
            self.assertIn("LLRP_LAST_RUN_TIMING", llr)
            self.assertTrue(derive_export_timer_windows(dng, llr.replace(anchor, anchor + " LLRP_LAST_RUN_TIMING(SOMETHING)"))["unread"])
        # (pass 2 A5: a literal binds stop_before_dual_iso only while the body never writes it: reassigned before its if, the block is live and pre_dualiso_fix accrues)
        gate = "if (stop_before_dual_iso)"
        self.assertEqual(llr.count(gate), 1)
        mutated = derive_export_timer_windows(dng, llr.replace(gate, "stop_before_dual_iso = 1; " + gate))
        self.assertTrue(mutated["unread"] or "llrawproc_pre_dualiso_fix" in mutated["windows"])
        # (pass 2 A3/A4: a window across an untimed gap, a wrong parent, an extra contains entry, a token window, a removed or duplicated row are refused)
        def table_mutant(fn) -> list:
            t = json.loads(json.dumps(got))
            fn(t)
            return table_vs_export_problems(t, derived)

        def row(t: list, name: str) -> dict:
            return next(r for r in t if r["name"] == name)
        mutants = {
            "dual_iso across the refine lock": lambda t: row(t, "llrawproc_dual_iso").__setitem__("windows", ["llrawproc.c:5787-6446"]),
            "pre_dualiso_fix parent": lambda t: row(t, "llrawproc_pre_dualiso_fix").__setitem__("parent", "unmeasured"),
            "extra contains": lambda t: row(t, "llrawproc_dual_iso").__setitem__("contains", ["llrawproc_publish_lock"]),
            "token window": lambda t: row(t, "llrawproc_dual_iso").__setitem__("windows", row(t, "llrawproc_dual_iso")["windows"] + ["dng.c#raw_read"]),
            "removed pre row": lambda t: t.remove(row(t, "llrawproc_pre_dualiso_fix")),
            "duplicated row": lambda t: t.append(json.loads(json.dumps(row(t, "llrawproc_dual_iso")))),
            "other not the remainder": lambda t: row(t, "llrawproc_other").__setitem__("remainderOf", ["llrawproc_dual_iso"]),
        }
        for label, fn in mutants.items():
            with self.subTest(table=label):
                self.assertTrue(table_mutant(fn), label)


@requires_windows_pwsh
class ExportRunnerTests(RunnerHarness, unittest.TestCase):
    def setUp(self) -> None:
        self.make_harness()
        self.gen.write_text(EXPORT_STUB_GENERATOR, encoding="utf-8")

    def export_spec(self, name: str = EXPORT_LEGS[0], maxframes: int | None = None) -> Path:
        spec = leg(name)
        if maxframes is not None:
            spec["export"]["maxFrames"] = maxframes
            for role in ("acceptance", "supplementary"):
                for c in spec["criteria"][role]["cpu"]:
                    if c["metric"] in ("framesExported", "profileFramesSucceeded", "stageFramesSeen"):
                        c["value"] = maxframes
        path = self.tmp / f"{name}-{maxframes}.json"
        path.write_text(json.dumps(spec), encoding="utf-8")
        return path

    def write_export_artifacts(self, frames: int, profile: bool = True, venue: str = "bachelor", fmt: str = "cdng-lossless",
                               exported: int | None = None, result: str = "EXPORT_CAPTURED", observed_venue: str | None = None, stage: str | None = None,
                               source_commit: str | None = None, manifest: str | None = None, profile_text: str | None = None) -> None:
        a = self.artifacts
        if a.exists():
            shutil.rmtree(a)
        a.mkdir(parents=True)
        exported = frames if exported is None else exported
        summary = {"schema": "export-stage-job.v1", "result": result, "legType": "export", "format": fmt, "maxFrames": frames,
                   "dualIsoExpected": True, "clipId": "M16-1243", "backend": "cpu", "declaredVenue": venue, "venue": observed_venue or venue,
                   "sourceCommit": source_commit or self.sha, "buildManifestSha256": self.build_sha, "receiptSha256": leg(EXPORT_LEGS[0])["export"]["receiptSha256"],
                   "exportWallSeconds": 30.0, "appExitCode": 0, "timedOut": False, "fixtureRehearsal": False}
        (a / "summary.json").write_text(json.dumps(summary), encoding="utf-8")
        (a / "batch.log").write_text(batch_log(exported), encoding="utf-8")
        if fmt == "prores":
            (a / "batch.log").write_text(batch_log(exported, verified=exported), encoding="utf-8")
            # (EXPORT-RENDER-PIPE-TIMING-1: the committed ProRes legs gate dualIsoClassAgrees and renderPipeTimed, so the default log is a build of that card's)
            (a / "stage-timing.log").write_text(piped_stage_log(frames) if stage is None else stage, encoding="utf-8")
            (a / "output-manifest.json").write_text(output_manifest(1, "mov"), encoding="utf-8")
            return
        if profile:
            (a / "export-profile.json").write_text(cdng_profile(frames, build_id=source_commit or self.sha) if profile_text is None else profile_text, encoding="utf-8")
        (a / "output-manifest.json").write_text(output_manifest(exported) if manifest is None else manifest, encoding="utf-8")

    def validate(self, receipt: dict, spec: Path, dv: Path = DV, evidence_dir: str = "", metrics_as_hashtable: bool = False) -> dict:
        rp = self.tmp / "receipt-under-test.json"
        rp.write_text(json.dumps(receipt), encoding="utf-8")
        ev = f" -EvidenceDir '{evidence_dir}'" if evidence_dir else ""
        # (EXPORT-RENDER-PIPE-TIMING-1 r1 fix 2, adversary A2: the same metrics parsed -AsHashtable, as a caller that reads its receipt that way hands them over)
        ht = "$r.metrics = ($r.metrics | ConvertTo-Json -Depth 20 | ConvertFrom-Json -AsHashtable)\n" if metrics_as_hashtable else ""
        proc, got = run_pwsh_json(f"Import-Module '{dv / 'DualVenueRunner.psm1'}' -Force\n"
                                  f"$r = Get-Content -Raw '{rp}' | ConvertFrom-Json\n{ht}"
                                  f"$v = Test-DvReceiptValid -Receipt $r -AllowOfflineTestMode -OfflineLegSpecBytes ([IO.File]::ReadAllBytes('{spec}')){ev}\n"
                                  "[ordered]@{ valid = $v.valid; status = $v.status; reasons = @($v.reasons) } | ConvertTo-Json -Compress")
        self.assertIsNotNone(got, proc.stdout + proc.stderr)
        return got

    def test_r20_a2_the_leg_hands_the_generator_the_specs_committed_receipt_sha256(self) -> None:
        """r20 (adversary pass 24 A2 on 9b8c4753): the generator is told the receipt hash the spec commits, so the bytes it reads and embeds are checked against it."""
        spec = self.export_spec(maxframes=30)
        self.write_export_artifacts(30)
        proc, receipt, _ = self.run_leg("bachelor", spec, token=("EXPORT_CAPTURED", 0), extra=["-Backend", "cpu"])
        self.assertIsNotNone(receipt, proc.stdout[-3000:] + proc.stderr[-3000:])
        want = leg(EXPORT_LEGS[0])["export"]["receiptSha256"]
        self.assertIn(f"ExpectReceiptSha256={want}", self.gen_log.read_text(encoding="utf-8"))

    def test_a_json_null_summary_or_um_run_with_its_hash_updated_does_not_verify(self) -> None:
        """adversary r1 A2: a published document that parses to JSON null (its sha256 claim updated to match) is no evidence, never a PASS."""
        spec = self.export_spec(maxframes=30)
        self.write_export_artifacts(30)
        proc, receipt, _ = self.run_leg("bachelor", spec, token=("EXPORT_CAPTURED", 0), extra=["-Backend", "cpu"])
        self.assertIsNotNone(receipt, proc.stdout[-3000:] + proc.stderr[-3000:])
        self.assertEqual(self.validate(receipt, spec)["status"], "VERIFIED_OFFLINE_TEST")
        evdir = Path(receipt["evidence"]["localEvidenceDir"])
        null_sha = hashlib.sha256(b"null").hexdigest()
        for target in ("summary", "um-run"):
            with self.subTest(target=target):
                r = json.loads(json.dumps(receipt))
                work = self.tmp / f"ev-{target}"
                if work.exists():
                    shutil.rmtree(work)
                shutil.copytree(evdir, work)
                if target == "summary":
                    (work / "export" / "summary.json").write_bytes(b"null")
                    r["export"]["files"]["summary.json"] = null_sha
                    if r["evidence"].get("summaryJsonSha256"):
                        r["evidence"]["summaryJsonSha256"] = null_sha
                else:
                    (work / "um-run.json").write_bytes(b"null")
                    r["evidence"]["umRunJsonSha256"] = null_sha
                got = self.validate(r, spec, evidence_dir=str(work))
                self.assertFalse(got["valid"], got)
                self.assertIn(got["status"], ("INVALID", "INCOMPLETE"), got)

    def test_r19_b3_a_contradictory_manifest_total_is_invalid_at_write_and_in_the_receipt_rederivation(self) -> None:
        """EXPORT-VENUE-LEG-1 r19 (sol r18 B3): the writer (Invoke-VenueLeg.ps1) and the receipt re-derivation (Test-DvReceiptValid) share the reader, so both refuse a manifest
        whose totalBytes contradicts its endpoint records. Writer: count=30 totalBytes=1 beside two 1000-byte endpoints is INVALID, not PASS. Re-derivation: a PASS receipt whose
        hashed manifest is swapped for one with the SAME count and totalBytes (so the metrics still match) but endpoints that cannot fit inside that total does not verify."""
        spec = self.export_spec(maxframes=30)
        bad = json.dumps({"schema": "export-stage-output-manifest.v1", "kind": "dng", "count": 30, "totalBytes": 1,
                          "first": {"name": "view-0_000000.dng", "bytes": 1000, "sha256": "1" * 64}, "last": {"name": "view-0_000029.dng", "bytes": 1000, "sha256": "2" * 64}, "deleted": True})
        self.write_export_artifacts(30, manifest=bad)
        proc, receipt, _ = self.run_leg("bachelor", spec, token=("EXPORT_CAPTURED", 0), extra=["-Backend", "cpu"])
        self.assertIsNotNone(receipt, proc.stdout[-3000:] + proc.stderr[-3000:])
        self.assertEqual(receipt["outcome"], "INVALID", receipt["outcomeDetail"])
        self.assertIn("EXPORT_OUTPUT_MISMATCH", receipt["outcomeDetail"])
        # the re-derivation: a happy receipt, its manifest swapped (hash claim updated) for one whose endpoints (2 x 20000 bytes) cannot fit in the same 30000-byte total
        self.write_export_artifacts(30)
        proc, receipt, _ = self.run_leg("bachelor", spec, token=("EXPORT_CAPTURED", 0), extra=["-Backend", "cpu"])
        self.assertIsNotNone(receipt, proc.stdout[-3000:] + proc.stderr[-3000:])
        self.assertEqual(self.validate(receipt, spec)["status"], "VERIFIED_OFFLINE_TEST")
        evdir = Path(receipt["evidence"]["localEvidenceDir"])
        work = self.tmp / "ev-r19-b3"
        if work.exists():
            shutil.rmtree(work)
        shutil.copytree(evdir, work)
        doc = json.loads((work / "export" / "output-manifest.json").read_text(encoding="utf-8"))
        self.assertEqual((doc["count"], doc["totalBytes"]), (30, 30000), doc)
        doc["first"]["bytes"] = 20000
        doc["last"]["bytes"] = 20000
        forged = json.dumps(doc).encode("utf-8")
        (work / "export" / "output-manifest.json").write_bytes(forged)
        r = json.loads(json.dumps(receipt))
        r["export"]["files"]["output-manifest.json"] = hashlib.sha256(forged).hexdigest()
        got = self.validate(r, spec, evidence_dir=str(work))
        self.assertFalse(got["valid"], got)
        self.assertIn(got["status"], ("INVALID", "INCOMPLETE"), got)

    def test_r8_a3b_an_export_built_from_another_commit_than_the_requested_one_is_invalid_at_write(self) -> None:
        """adversary r8 pass 9 A3: the leg took ExpectedBuildId from the job's OWN summary.sourceCommit and never compared that to the requested SourceCommit, so a summary and
        profile that both named another commit passed. The writer binds the requested commit: the reader's expected build is the request, and the identity loop compares it."""
        spec = self.export_spec(maxframes=30)
        self.write_export_artifacts(30, source_commit="f" * 40)
        proc, receipt, _ = self.run_leg("bachelor", spec, token=("EXPORT_CAPTURED", 0), extra=["-Backend", "cpu"])
        self.assertIsNotNone(receipt, proc.stdout[-3000:] + proc.stderr[-3000:])
        self.assertEqual(receipt["outcome"], "INVALID", receipt["outcomeDetail"])
        self.assertTrue("sourceCommit" in receipt["outcomeDetail"] or "EXPORT_PROFILE_FOREIGN" in receipt["outcomeDetail"], receipt["outcomeDetail"])
        self.write_export_artifacts(30)
        proc, receipt, _ = self.run_leg("bachelor", spec, token=("EXPORT_CAPTURED", 0), extra=["-Backend", "cpu"])
        self.assertEqual(receipt["outcome"], "PASS", receipt["outcomeDetail"])

    def test_r8_a4_an_out_of_range_or_non_integer_um_run_exit_code_is_a_typed_invalid_not_a_throw(self) -> None:
        """adversary r7 pass A4: um-run.json exitCode 2147483648 (valid Int64) passed the null-only guard and the [int] narrowing threw before Test-DvReceiptValid returned.
        Out-of-range, string and array exit codes (hash claim updated to match) are typed INVALID, and a real exit code still verifies."""
        spec = self.export_spec(maxframes=30)
        self.write_export_artifacts(30)
        proc, receipt, _ = self.run_leg("bachelor", spec, token=("EXPORT_CAPTURED", 0), extra=["-Backend", "cpu"])
        self.assertIsNotNone(receipt, proc.stdout[-3000:] + proc.stderr[-3000:])
        self.assertEqual(self.validate(receipt, spec)["status"], "VERIFIED_OFFLINE_TEST")
        evdir = Path(receipt["evidence"]["localEvidenceDir"])
        for label, code in (("int32-max-plus-1", "2147483648"), ("int32-min-minus-1", "-2147483649"), ("int64-max", "9223372036854775807"), ("string", '"0"'), ("array", "[0]")):
            with self.subTest(exitCode=label):
                work = self.tmp / f"ev-exit-{label}"
                if work.exists():
                    shutil.rmtree(work)
                shutil.copytree(evdir, work)
                raw = ('{"schema":"mlv-app/dual-venue-um-run/v1","exitCode":' + code + ',"resultToken":"EXPORT_CAPTURED"}\n').encode("utf-8")
                (work / "um-run.json").write_bytes(raw)
                r = json.loads(json.dumps(receipt))
                r["evidence"]["umRunJsonSha256"] = hashlib.sha256(raw).hexdigest()
                got = self.validate(r, spec, evidence_dir=str(work))
                self.assertFalse(got["valid"], got)
                self.assertEqual(got["status"], "INVALID", got)
                self.assertTrue(any("EVIDENCE_UNPARSABLE: um-run.json" in x and "exitCode" in x for x in got["reasons"]), got)

    def r10_passing_export(self) -> tuple[dict, Path]:
        spec = self.export_spec(maxframes=30)
        self.write_export_artifacts(30)
        proc, receipt, _ = self.run_leg("bachelor", spec, token=("EXPORT_CAPTURED", 0), extra=["-Backend", "cpu"])
        self.assertIsNotNone(receipt, proc.stdout[-3000:] + proc.stderr[-3000:])
        self.assertEqual(receipt["outcome"], "PASS", receipt["outcomeDetail"])
        return receipt, spec

    def r10_um_run_seam(self, receipt: dict, spec: Path, label: str, when: str, action: str, eap: str = "Stop", dv: Path = DV) -> tuple[str, str, int]:
        """A fresh copy of the evidence; um-run.json is locked or removed at the seam point `when` (see VALIDATOR_SEAM_PROBE)."""
        from tools.repo_hygiene.test_dual_venue_paired_seek import validator_seam_row
        work = self.tmp / f"r10-{label}"
        if work.exists():
            shutil.rmtree(work)
        shutil.copytree(receipt["evidence"]["localEvidenceDir"], work / "ev")
        return validator_seam_row(work, receipt, spec, work / "ev", when, action, work / "ev" / "um-run.json", sha=receipt["evidence"]["umRunJsonSha256"],
                                  eap=eap, module=dv / "DualVenueRunner.psm1")

    def test_r10_b1_um_run_json_turning_unreadable_after_its_hash_is_never_typed_invalid_json(self) -> None:
        """fable r9 B1 / opus key3 INV-2 / sol r9 A2 note (catalogue row IO-01): Test-DvExportReceiptValid hashed um-run.json with one read and parsed a SECOND read
        inside a catch-all, so a file locked or removed between the two was INVALID 'EVIDENCE_UNPARSABLE: um-run.json is not valid JSON' (and the writer ended the
        leg INVALID, not UNRESOLVED). The file is now read ONCE: the hash and the parse are of the same bytes, so turning it unreadable after its hash changes
        nothing, and a read that fails is typed INCOMPLETE EVIDENCE_UNREADABLE (the after-exists rows)."""
        receipt, spec = self.r10_passing_export()
        expect = {("after-hash", "lock"): ("VERIFIED_OFFLINE_TEST", ""), ("after-hash", "remove"): ("VERIFIED_OFFLINE_TEST", ""),
                  ("after-exists", "lock"): ("INCOMPLETE", "EVIDENCE_UNREADABLE: um-run.json could not be read (IOException)"),
                  ("after-exists", "remove"): ("INCOMPLETE", "EVIDENCE_UNREADABLE: um-run.json could not be read (FileNotFoundException)")}
        for (when, action), want in expect.items():
            for eap in ("Stop", "Continue"):
                with self.subTest(when=when, action=action, eap=eap):
                    status, text, fired = self.r10_um_run_seam(receipt, spec, f"b1-{when}-{action}-{eap}", when, action, eap)
                    self.assertEqual(fired, 1, f"the seam never fired: {status} {text}")
                    self.assertNotIn("not valid JSON", text)
                    self.assertEqual((status, text), want)

    def test_r10_b1_mutant_a_parse_that_rereads_um_run_json_is_caught(self) -> None:
        """non-vacuity: the fixed reader with its parse reading the file again (the 6e4a18f1 shape) is INVALID 'not valid JSON' at the after-hash seam."""
        receipt, spec = self.r10_passing_export()
        mutant = self.mutated_runner([("DualVenueRunner.psm1", "try { $umRun = (ConvertTo-DvText $umBytes) |",
                                       "try { $umRun = (ConvertTo-DvText ([IO.File]::ReadAllBytes($umFile))) |")])
        status, text, fired = self.r10_um_run_seam(receipt, spec, "b1-mutant", "after-hash", "lock", dv=mutant)
        self.assertEqual((status, text, fired), ("INVALID", "EVIDENCE_UNPARSABLE: um-run.json is not valid JSON", 1))

    def test_r10_every_export_evidence_file_held_with_file_share_none_is_a_typed_incomplete_never_a_throw(self) -> None:
        """fable r9 hardening EVIDENCE-UNREADABLE-EXPORT-LEG-HOLD-TEST-1 / opus key3 H2: the r4 hold sweep ran on a paired look leg only. On an export receipt each
        evidence file held with FileShare.None for the whole call is INCOMPLETE EVIDENCE_UNREADABLE naming it, never INVALID and never a throw."""
        from tools.repo_hygiene.test_dual_venue_paired_seek import VALIDATOR_HOLD_PROBE
        receipt, spec = self.r10_passing_export()
        rp = self.tmp / "r10-hold-receipt.json"
        rp.write_text(json.dumps(receipt), encoding="utf-8")
        proc = run_pwsh(["-Command", VALIDATOR_HOLD_PROBE], env_extra={"DVE_MODULE": str(DV / "DualVenueRunner.psm1"), "DVE_RECEIPT_PATH": str(rp),
                                                                      "DVE_EVIDENCE_DIR": receipt["evidence"]["localEvidenceDir"], "DVE_SPEC_PATH": str(spec), "DVE_INJECT_FIRST": ""})
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        rows = {}
        for line in proc.stdout.splitlines():
            if line.startswith("ROW\t"):
                _, rel, status, text = (line.split("\t", 3) + [""])[:4]
                rows[rel] = (status, text)
        self.assertEqual(rows.pop("", ("absent", "")), ("VERIFIED_OFFLINE_TEST", ""), proc.stdout + proc.stderr)
        for rel, (status, text) in sorted(rows.items()):
            with self.subTest(held=rel):
                self.assertNotEqual(status, "THREW", text)
                if status != "VERIFIED_OFFLINE_TEST":
                    self.assertEqual((status, text), ("INCOMPLETE", f"EVIDENCE_UNREADABLE: {rel} could not be read (IOException)"))
        for required in ("um-run.json", "export\\summary.json", "export\\export-profile.json", "export\\batch.log", "export\\output-manifest.json"):
            self.assertEqual(rows.get(required), ("INCOMPLETE", f"EVIDENCE_UNREADABLE: {required} could not be read (IOException)"), sorted(rows))

    def test_r10_adv_a1_the_writer_reaches_its_own_module_when_the_session_holds_another_copy(self) -> None:
        """adversary r10 A1 (on d2649c63): the writer called the strict summary reader through & (Get-Module DualVenueRunner), which returns EVERY loaded module of that
        name; with another copy imported from another path, & on that array threw before the receipt was written. It now uses the module object its own import returned."""
        spec = self.export_spec(maxframes=30)
        self.write_export_artifacts(30)
        # (the session first imports the repository's own copy, then the mutant's line imports the copy beside it: two modules named DualVenueRunner)
        anchor = "$ErrorActionPreference = 'Stop'"
        mutant = self.mutated_runner([("Invoke-VenueLeg.ps1", anchor, anchor + f"; Import-Module '{DV / 'DualVenueRunner.psm1'}'")])
        proc, receipt, _ = self.run_leg("bachelor", spec, token=("EXPORT_CAPTURED", 0), extra=["-Backend", "cpu"], dv=mutant)
        self.assertIsNotNone(receipt, proc.stdout[-3000:] + proc.stderr[-3000:])
        self.assertEqual(receipt["outcome"], "PASS", receipt["outcomeDetail"])

    @staticmethod
    def r10_bytes_edit(path: Path, old: bytes, new: bytes) -> bytes:
        raw = path.read_bytes()
        assert raw.count(old) >= 1, (path, old)
        raw = raw.replace(old, new, 1)
        path.write_bytes(raw)
        return raw

    # adversary r10 A3: one lone byte that is not UTF-8 inside a string value of each published JSON document
    R10_NOT_UTF8 = {"summary.json": (b"{", b'{"memo": "\xff", '), "export-profile.json": (b'"raw_input_state": "x"', b'"raw_input_state": "\xff"'),
                    "output-manifest.json": (b"{", b'{"memo": "\xff", ')}

    def test_r10_adv_a3_a_json_document_whose_bytes_are_not_utf8_is_refused_at_write_and_at_verify(self) -> None:
        """adversary r10 A3 (on d2649c63): the writer and the validator decoded each JSON document with replacement, so a byte that is not UTF-8 reached the strict reader
        as U+FFFD (valid UTF-8 once re-encoded) and the receipt bound bytes no check had refused: PASS and VERIFIED. Both now refuse the hashed bytes, with one reason."""
        spec = self.export_spec(maxframes=30)
        for name, (old, new) in self.R10_NOT_UTF8.items():
            with self.subTest(at="write", file=name):
                self.write_export_artifacts(30)
                # (run_leg stamps the identity into summary.json through json.loads, which a byte that is not UTF-8 cannot pass: stamp first, then edit, then skip it)
                self.stamp_identity("bachelor", self.build_sha)
                self.r10_bytes_edit(self.artifacts / name, old, new)
                self.stamp_identity = lambda *_: None
                try:
                    proc, receipt, _ = self.run_leg("bachelor", spec, token=("EXPORT_CAPTURED", 0), extra=["-Backend", "cpu"])
                finally:
                    del self.stamp_identity
                self.assertIsNotNone(receipt, proc.stdout[-3000:] + proc.stderr[-3000:])
                self.assertEqual(receipt["outcome"], "INVALID", receipt["outcomeDetail"])
                self.assertIn(f"EVIDENCE_UNPARSABLE: export/{name} is not UTF-8 text, so it is not read", receipt["outcomeDetail"])
        self.write_export_artifacts(30)
        proc, receipt, _ = self.run_leg("bachelor", spec, token=("EXPORT_CAPTURED", 0), extra=["-Backend", "cpu"])
        self.assertEqual(receipt["outcome"], "PASS", receipt["outcomeDetail"])
        self.assertEqual(self.validate(receipt, spec)["status"], "VERIFIED_OFFLINE_TEST")
        for name, (old, new) in self.R10_NOT_UTF8.items():
            with self.subTest(at="verify", file=name):
                work = self.tmp / f"ev-r10-a3-{name}"
                if work.exists():
                    shutil.rmtree(work)
                shutil.copytree(receipt["evidence"]["localEvidenceDir"], work)
                raw = self.r10_bytes_edit(work / "export" / name, old, new)
                r = json.loads(json.dumps(receipt))
                r["export"]["files"][name] = hashlib.sha256(raw).hexdigest()
                if name == "summary.json" and r["evidence"].get("summaryJsonSha256"):
                    r["evidence"]["summaryJsonSha256"] = r["export"]["files"][name]
                got = self.validate(r, spec, evidence_dir=str(work))
                self.assertEqual(got["status"], "INVALID", got)
                self.assertIn(f"EVIDENCE_UNPARSABLE: export/{name} is not UTF-8 text, so it is not read", got["reasons"])

    def test_r10_adv_a4_members_named_twice_by_case_are_typed_as_the_strict_reader_types_them(self) -> None:
        """adversary r10 A4 (on d2649c63): ConvertFrom-Json throws on two members whose names differ only by case. The profile was then EXPORT_PROFILE_ABSENT 'does not parse'
        (it is a record naming a member twice: EXPORT_RECORD_INVALID), and the writer typed such a summary EVIDENCE_ABSENT while the validator typed the same bytes
        EVIDENCE_UNPARSABLE. The writer and the validator now give one reason for the summary, and the profile is the record refusal."""
        spec = self.export_spec(maxframes=30)
        self.write_export_artifacts(30)
        self.r10_bytes_edit(self.artifacts / "export-profile.json", b'"raw_input_state": "x"', b'"RAW_INPUT_STATE": "z", "raw_input_state": "x"')
        proc, receipt, _ = self.run_leg("bachelor", spec, token=("EXPORT_CAPTURED", 0), extra=["-Backend", "cpu"])
        self.assertIsNotNone(receipt, proc.stdout[-3000:] + proc.stderr[-3000:])
        self.assertEqual(receipt["outcome"], "INVALID", receipt["outcomeDetail"])
        problems = receipt["export"]["problems"]
        self.assertTrue(any(p.startswith("EXPORT_RECORD_INVALID: export-profile.json names a member twice") for p in problems), problems)
        self.assertFalse(any(p.startswith("EXPORT_PROFILE_ABSENT: export-profile.json does not parse") for p in problems), problems)
        self.write_export_artifacts(30)
        self.r10_bytes_edit(self.artifacts / "summary.json", b'"venue": "bachelor"', b'"venue": "ultra-magnus", "Venue": "bachelor"')
        proc, receipt, _ = self.run_leg("bachelor", spec, token=("EXPORT_CAPTURED", 0), extra=["-Backend", "cpu"])
        self.assertIsNotNone(receipt, proc.stdout[-3000:] + proc.stderr[-3000:])
        self.assertEqual(receipt["outcome"], "INVALID", receipt["outcomeDetail"])
        self.assertIn("EVIDENCE_UNPARSABLE: export/summary.json is not valid JSON", receipt["outcomeDetail"])
        self.assertNotIn("EVIDENCE_ABSENT", receipt["outcomeDetail"])
        # the validator, on a happy receipt whose summary is swapped for those bytes (hash claims updated), gives the same reason
        self.write_export_artifacts(30)
        proc, receipt, _ = self.run_leg("bachelor", spec, token=("EXPORT_CAPTURED", 0), extra=["-Backend", "cpu"])
        self.assertEqual(receipt["outcome"], "PASS", receipt["outcomeDetail"])
        work = self.tmp / "ev-r10-a4"
        if work.exists():
            shutil.rmtree(work)
        shutil.copytree(receipt["evidence"]["localEvidenceDir"], work)
        raw = self.r10_bytes_edit(work / "export" / "summary.json", b'"venue": "bachelor"', b'"venue": "ultra-magnus", "Venue": "bachelor"')
        r = json.loads(json.dumps(receipt))
        r["export"]["files"]["summary.json"] = hashlib.sha256(raw).hexdigest()
        if r["evidence"].get("summaryJsonSha256"):
            r["evidence"]["summaryJsonSha256"] = r["export"]["files"]["summary.json"]
        got = self.validate(r, spec, evidence_dir=str(work))
        self.assertEqual(got["status"], "INVALID", got)
        self.assertIn("EVIDENCE_UNPARSABLE: export/summary.json is not valid JSON", got["reasons"])

    def test_r11_adv_a1_a_document_refused_as_not_utf8_supplies_nothing_and_its_reason_is_kept_whatever_the_outcome(self) -> None:
        """adversary r10 pass 4 A1 (on 016453a6): a JSON document refused because its bytes are not UTF-8 was still READ from its replaced text. The writer took the
        profile's frame count and stage table from it, and when the export outcome was already INVALID (a manifest count mismatch) it dropped the UTF-8 reason. The
        validator read the replaced summary text too, adding EXPORT_SUMMARY_MISMATCH reasons from bytes it had refused. A refused document now supplies nothing, and
        its reason stays whatever the outcome is."""
        spec = self.export_spec(maxframes=30)
        reason = "EVIDENCE_UNPARSABLE: export/export-profile.json is not UTF-8 text, so it is not read"
        for label, count_edit in (("profile-only", None), ("profile-and-manifest-count", (b'"count": 30,', b'"count": 29,'))):
            with self.subTest(at="write", case=label):
                self.write_export_artifacts(30)
                self.r10_bytes_edit(self.artifacts / "export-profile.json", b'"raw_input_state": "x"', b'"raw_input_state": "\xff"')
                if count_edit:
                    self.r10_bytes_edit(self.artifacts / "output-manifest.json", *count_edit)
                proc, receipt, _ = self.run_leg("bachelor", spec, token=("EXPORT_CAPTURED", 0), extra=["-Backend", "cpu"])
                self.assertIsNotNone(receipt, proc.stdout[-3000:] + proc.stderr[-3000:])
                self.assertEqual(receipt["outcome"], "INVALID", receipt["outcomeDetail"])
                self.assertIn(reason, receipt["outcomeDetail"])
                self.assertIsNone(receipt["metrics"]["profileFramesSucceeded"], receipt["metrics"])
                self.assertIsNone(receipt["export"]["stages"], receipt["export"]["stages"])
        # the validator: a summary whose bytes are not UTF-8 AND whose replaced text names another venue gives the UTF-8 reason only (nothing is read from it)
        self.write_export_artifacts(30)
        proc, receipt, _ = self.run_leg("bachelor", spec, token=("EXPORT_CAPTURED", 0), extra=["-Backend", "cpu"])
        self.assertEqual(receipt["outcome"], "PASS", receipt["outcomeDetail"])
        work = self.tmp / "ev-r11-a1"
        if work.exists():
            shutil.rmtree(work)
        shutil.copytree(receipt["evidence"]["localEvidenceDir"], work)
        self.r10_bytes_edit(work / "export" / "summary.json", b'"venue": "bachelor"', b'"venue": "ultra-magnus"')
        raw = self.r10_bytes_edit(work / "export" / "summary.json", b"{", b'{"memo": "\xff", ')
        r = json.loads(json.dumps(receipt))
        r["export"]["files"]["summary.json"] = hashlib.sha256(raw).hexdigest()
        if r["evidence"].get("summaryJsonSha256"):
            r["evidence"]["summaryJsonSha256"] = r["export"]["files"]["summary.json"]
        got = self.validate(r, spec, evidence_dir=str(work))
        self.assertEqual(got["status"], "INVALID", got)
        self.assertIn("EVIDENCE_UNPARSABLE: export/summary.json is not UTF-8 text, so it is not read", got["reasons"])
        self.assertEqual([x for x in got["reasons"] if x.startswith("EXPORT_SUMMARY_MISMATCH") or x.startswith("EVIDENCE_ABSENT")], [], got["reasons"])

    def test_r11_adv_a3_a_summary_holding_a_lone_surrogate_escape_is_refused_at_write_and_at_verify(self) -> None:
        """adversary r10 pass 4 A3 (on 016453a6): "\\uD800" is valid UTF-8 ASCII, System.Text.Json parses it, and the strict walk never decoded a string value, so
        ConvertFrom-Json read it as U+FFFD and the summary bound PASS / VERIFIED_OFFLINE_TEST. Both now refuse it with one reason."""
        spec = self.export_spec(maxframes=30)
        lone = b'{"memo": "\\uD800", '
        why = "EVIDENCE_UNPARSABLE: export/summary.json holds a string that is not Unicode text (a lone UTF-16 surrogate escape)"
        self.write_export_artifacts(30)
        self.r10_bytes_edit(self.artifacts / "summary.json", b"{", lone)
        proc, receipt, _ = self.run_leg("bachelor", spec, token=("EXPORT_CAPTURED", 0), extra=["-Backend", "cpu"])
        self.assertIsNotNone(receipt, proc.stdout[-3000:] + proc.stderr[-3000:])
        self.assertEqual(receipt["outcome"], "INVALID", receipt["outcomeDetail"])
        self.assertIn(why, receipt["outcomeDetail"])
        self.write_export_artifacts(30)
        proc, receipt, _ = self.run_leg("bachelor", spec, token=("EXPORT_CAPTURED", 0), extra=["-Backend", "cpu"])
        self.assertEqual(receipt["outcome"], "PASS", receipt["outcomeDetail"])
        work = self.tmp / "ev-r11-a3"
        if work.exists():
            shutil.rmtree(work)
        shutil.copytree(receipt["evidence"]["localEvidenceDir"], work)
        raw = self.r10_bytes_edit(work / "export" / "summary.json", b"{", lone)
        r = json.loads(json.dumps(receipt))
        r["export"]["files"]["summary.json"] = hashlib.sha256(raw).hexdigest()
        if r["evidence"].get("summaryJsonSha256"):
            r["evidence"]["summaryJsonSha256"] = r["export"]["files"]["summary.json"]
        got = self.validate(r, spec, evidence_dir=str(work))
        self.assertEqual(got["status"], "INVALID", got)
        self.assertTrue(any(x.startswith(why) for x in got["reasons"]), got["reasons"])

    def test_r11_pass5_a3_a1_a_refused_published_document_makes_a_failure_terminal_invalid_at_write_and_at_verify(self) -> None:
        """adversary r11 pass 5 A3 (and A1, on d4b37fbb): Get-DvExportOutcome returns a failure terminal (EXPORT_EXIT_NONZERO) as FAIL before it reads a problem, so a
        published output-manifest.json the strict reader refuses ({"count":0,"count":0}), an EMPTY one (the reader's '' is 'absent') or one with two byte-order marks
        stayed a product FAIL. A published document that is refused makes the leg INVALID whatever the outcome, at write and at re-derivation."""
        spec = self.export_spec(maxframes=30)
        bad = {"twice": ('{"count":0,"count":0}'.encode(), "EXPORT_OUTPUT_MISMATCH: output-manifest.json names a member twice"),
               "empty": (b"", "EXPORT_OUTPUT_MISMATCH: output-manifest.json holds no JSON object"),
               "two-boms": (b"\xef\xbb\xbf\xef\xbb\xbf{}", "EXPORT_OUTPUT_MISMATCH: output-manifest.json begins with more than one byte-order mark")}
        for label, (raw, why) in bad.items():
            with self.subTest(at="write", case=label):
                self.write_export_artifacts(30, result="EXPORT_EXIT_NONZERO")
                (self.artifacts / "output-manifest.json").write_bytes(raw)
                proc, receipt, _ = self.run_leg("bachelor", spec, token=("EXPORT_EXIT_NONZERO", 46), extra=["-Backend", "cpu"])
                self.assertIsNotNone(receipt, proc.stdout[-3000:] + proc.stderr[-3000:])
                self.assertEqual(receipt["outcome"], "INVALID", receipt["outcomeDetail"])
                self.assertIn(why, receipt["outcomeDetail"])
        self.write_export_artifacts(30, result="EXPORT_EXIT_NONZERO")
        proc, good, _ = self.run_leg("bachelor", spec, token=("EXPORT_EXIT_NONZERO", 46), extra=["-Backend", "cpu"])
        self.assertIsNotNone(good, proc.stdout[-3000:] + proc.stderr[-3000:])
        self.assertEqual(good["outcome"], "FAIL", good["outcomeDetail"])
        self.assertEqual(self.validate(good, spec)["status"], "VERIFIED_OFFLINE_TEST")
        for label, (raw, why) in bad.items():
            with self.subTest(at="verify", case=label):
                work = self.tmp / f"ev-r11-p5-{label}"
                if work.exists():
                    shutil.rmtree(work)
                shutil.copytree(good["evidence"]["localEvidenceDir"], work)
                (work / "export" / "output-manifest.json").write_bytes(raw)
                r = json.loads(json.dumps(good))
                r["export"]["files"]["output-manifest.json"] = hashlib.sha256(raw).hexdigest()
                got = self.validate(r, spec, evidence_dir=str(work))
                self.assertEqual(got["status"], "INVALID", got)
                self.assertTrue(any(x.startswith(why) for x in got["reasons"]), got["reasons"])

    def test_r11_pass5_a2_two_byte_order_marks_are_refused_by_the_writer_as_the_validator_refuses_them(self) -> None:
        """adversary r11 pass 5 A2 (on d4b37fbb): the writer stripped EVERY leading U+FEFF (TrimStart) while the validator strips one, and the strict reader re-encoded a
        remaining mark and skipped it, so a profile or summary that starts with two byte-order marks read PASS at write. The writer now decodes as the validator does."""
        spec = self.export_spec(maxframes=30)
        for name, why in (("export-profile.json", "EXPORT_RECORD_INVALID: export-profile.json begins with more than one byte-order mark"),
                          ("summary.json", "EVIDENCE_UNPARSABLE: export/summary.json is not valid JSON")):
            with self.subTest(file=name):
                self.write_export_artifacts(30)
                p = self.artifacts / name
                p.write_bytes(b"\xef\xbb\xbf\xef\xbb\xbf" + p.read_bytes())
                # (the harness's identity stamp re-reads summary.json through Python's json, which refuses a BOM; an export leg reads no display.venue, so it is skipped)
                self.stamp_identity = lambda *_a, **_k: None
                try:
                    proc, receipt, _ = self.run_leg("bachelor", spec, token=("EXPORT_CAPTURED", 0), extra=["-Backend", "cpu"])
                finally:
                    del self.stamp_identity
                self.assertIsNotNone(receipt, proc.stdout[-3000:] + proc.stderr[-3000:])
                self.assertEqual(receipt["outcome"], "INVALID", receipt["outcomeDetail"])
                self.assertIn(why, receipt["outcomeDetail"])

    def test_r11_pass5_a4_every_kept_reason_is_appended_even_when_the_detail_echoes_its_text(self) -> None:
        """adversary r11 pass 5 A4 (on d4b37fbb): the writer appended the UTF-8 reasons only when the detail did not already CONTAIN the first one, and a profile member
        named after that reason (a legal *_ms name, echoed by its raw-form refusal) suppressed both genuine reasons. Each kept reason is now appended whenever the
        identity gate did not already name it."""
        spec = self.export_spec(maxframes=30)
        reasons = [f"EVIDENCE_UNPARSABLE: export/{n} is not UTF-8 text, so it is not read" for n in ("summary.json", "output-manifest.json")]
        self.write_export_artifacts(30)
        (self.artifacts / "summary.json").write_bytes(b"\xff")
        (self.artifacts / "output-manifest.json").write_bytes(b"\xff")
        p = self.artifacts / "export-profile.json"
        p.write_bytes(p.read_bytes().replace(b'"raw_input_state": "x"', b'"raw_input_state": "x", "' + reasons[0].encode() + b'_ms": 1e0', 1))
        # (the harness's identity stamp re-reads summary.json as UTF-8 text, which these bytes are not; an export leg reads no display.venue, so it is skipped)
        self.stamp_identity = lambda *_a, **_k: None
        try:
            proc, receipt, _ = self.run_leg("bachelor", spec, token=("EXPORT_CAPTURED", 0), extra=["-Backend", "cpu"])
        finally:
            del self.stamp_identity
        self.assertIsNotNone(receipt, proc.stdout[-3000:] + proc.stderr[-3000:])
        self.assertEqual(receipt["outcome"], "INVALID", receipt["outcomeDetail"])
        detail = receipt["outcomeDetail"]
        self.assertGreaterEqual(detail.count(reasons[0]), 2, detail)
        self.assertGreaterEqual(detail.count(reasons[1]), 1, detail)

    def test_a_summary_observed_on_another_venue_is_invalid_at_write_and_at_verify(self) -> None:
        """adversary r2 A4 (on c3768da1): summary.venue is the host the job MEASURED on (Get-AttrCudaMeasurementVenue); only summary.declaredVenue was compared, so
        a Bachelor receipt whose job ran on Ultra-Magnus wrote PASS and re-derived VERIFIED. Both identity loops now compare it."""
        spec = self.export_spec(maxframes=30)
        self.write_export_artifacts(30, observed_venue="ultra-magnus")
        proc, receipt, _ = self.run_leg("bachelor", spec, token=("EXPORT_CAPTURED", 0), extra=["-Backend", "cpu"])
        self.assertIsNotNone(receipt, proc.stdout[-3000:] + proc.stderr[-3000:])
        self.assertEqual(receipt["outcome"], "INVALID", receipt["outcomeDetail"])
        self.assertIn("EXPORT_SUMMARY_MISMATCH", receipt["outcomeDetail"])
        # the validator: a good receipt, then its hashed summary rewritten to name another observed venue with every sha256 claim updated to match
        self.write_export_artifacts(30)
        proc, receipt, _ = self.run_leg("bachelor", spec, token=("EXPORT_CAPTURED", 0), extra=["-Backend", "cpu"])
        self.assertEqual(receipt["outcome"], "PASS", receipt["outcomeDetail"])
        evdir = Path(receipt["evidence"]["localEvidenceDir"])
        work = self.tmp / "ev-venue-A4"
        shutil.copytree(evdir, work)
        summary = json.loads((work / "export" / "summary.json").read_text(encoding="utf-8"))
        summary["venue"] = "ultra-magnus"
        raw = json.dumps(summary).encode("utf-8")
        (work / "export" / "summary.json").write_bytes(raw)
        new_sha = hashlib.sha256(raw).hexdigest()
        r = json.loads(json.dumps(receipt))
        r["export"]["files"]["summary.json"] = new_sha
        if r["evidence"].get("summaryJsonSha256"):
            r["evidence"]["summaryJsonSha256"] = new_sha
        got = self.validate(r, spec, evidence_dir=str(work))
        self.assertEqual(got["status"], "INVALID", got)
        self.assertTrue(any("EXPORT_SUMMARY_MISMATCH" in x for x in got["reasons"]), got)

    def test_a_missing_evidence_dir_is_incomplete_not_an_exception(self) -> None:
        """adversary r1 A3: an evidence directory that is not there is a typed INCOMPLETE, never a StrictMode throw."""
        spec = self.export_spec(maxframes=30)
        self.write_export_artifacts(30)
        proc, receipt, _ = self.run_leg("bachelor", spec, token=("EXPORT_CAPTURED", 0), extra=["-Backend", "cpu"])
        self.assertIsNotNone(receipt, proc.stdout[-3000:] + proc.stderr[-3000:])
        got = self.validate(receipt, spec, evidence_dir=str(self.tmp / "missing-export-evidence-A3"))
        self.assertEqual(got["status"], "INCOMPLETE", got)
        self.assertTrue(any("EVIDENCE_ABSENT" in r for r in got["reasons"]), got)

    def test_the_runner_hands_the_export_generator_the_export_arguments(self) -> None:
        spec = self.export_spec(maxframes=30)
        self.write_export_artifacts(30)
        proc, receipt, submitted = self.run_leg("bachelor", spec, token=("EXPORT_CAPTURED", 0), extra=["-Backend", "cpu"])
        calls = self.generator_calls()
        self.assertTrue(calls, proc.stdout[-3000:] + proc.stderr[-3000:])
        fields = dict(kv.split("=", 1) for kv in calls[-1].split(";") if "=" in kv)
        self.assertEqual((fields.get("Format"), fields.get("MaxFrames"), fields.get("DualIsoExpected"), fields.get("Backend"), fields.get("CpuQuiescenceThresholdPercent")),
                         ("cdng-lossless", "30", "True", "cpu", "20"), calls[-1])
        self.assertTrue(fields.get("ReceiptPath", "").endswith(".marxml"), calls[-1])
        self.assertNotIn("ScaleFactor", fields)

    def test_a_happy_export_receipt_verifies_and_carries_the_metrics(self) -> None:
        spec = self.export_spec(maxframes=30)
        self.write_export_artifacts(30)
        proc, receipt, _ = self.run_leg("bachelor", spec, token=("EXPORT_CAPTURED", 0), extra=["-Backend", "cpu"])
        self.assertIsNotNone(receipt, proc.stdout[-3000:] + proc.stderr[-3000:])
        self.assertEqual(receipt["outcome"], "PASS", receipt["outcomeDetail"])
        self.assertEqual(receipt["verification"]["status"], "VERIFIED_OFFLINE_TEST")
        self.assertEqual(receipt["export"]["format"], "cdng-lossless")
        self.assertEqual(receipt["metrics"]["framesExported"], 30)
        self.assertEqual(self.validate(receipt, spec)["status"], "VERIFIED_OFFLINE_TEST")
        # a tampered published file no longer verifies
        ev = Path(receipt["evidence"]["localEvidenceDir"]) / "export" / "batch.log"
        ev.write_text(batch_log(29), encoding="utf-8")
        self.assertEqual(self.validate(receipt, spec)["status"], "INVALID")

    def test_no_failure_token_ends_pass(self) -> None:
        spec = self.export_spec(maxframes=30)
        for token, exit_code, want in (("EXPORT_TIMEOUT", 40, "FAIL"), ("EXPORT_NO_FRAMES", 41, "FAIL"), ("EXPORT_PROFILE_ABSENT", 43, "INVALID"),
                                       ("EXPORT_TOOLING_ABSENT", 45, "VENUE_TOOLING"), ("EXPORT_CAPTURED", 1, "INVALID")):
            with self.subTest(token=token):
                self.write_export_artifacts(30, profile=(token != "EXPORT_PROFILE_ABSENT"), exported=(0 if token == "EXPORT_NO_FRAMES" else None), result=token)
                proc, receipt, _ = self.run_leg("bachelor", spec, token=(token, exit_code), extra=["-Backend", "cpu"])
                self.assertIsNotNone(receipt, proc.stdout[-3000:] + proc.stderr[-3000:])
                self.assertNotEqual(receipt["outcome"], "PASS", receipt["outcomeDetail"])
                self.assertEqual(receipt["outcome"], want, receipt["outcomeDetail"])
                if want == "FAIL":
                    self.assertEqual(receipt["verification"]["status"], "VERIFIED_OFFLINE_TEST", receipt["outcomeDetail"])

    def test_r7_i2_the_receipt_validator_holds_every_nested_stage_to_processed16_totals_frames(self) -> None:
        """Dot I2-EXPORT-NESTED-STAGE-WINDOW through the WRITER (Invoke-VenueLeg) and the receipt VALIDATOR (Test-DvReceiptValid): a nested rendered stage on an unrelated
        window is an INVALID receipt at write time (never PASS), and a good receipt whose hashed stage log is rewritten to that window (every sha256 claim updated to
        match) does not verify. A matching-frame control verifies, and a permitted absent stage verifies."""
        spec = self.export_spec(EXPORT_LEGS[1], maxframes=30)
        everything = {s: range(30) for s in ("raw_uint16_disk_read", "raw_uint16_decompress", "raw_uint16", "llrawproc", "debayered_frame", "processing", "processed16_total")}

        def log(stage: str, frames) -> str:
            over = dict(everything)
            over[stage] = frames
            return ExportEvidenceTests.stage_lines(over)
        # a good receipt first
        self.write_export_artifacts(30, fmt="prores")
        proc, good, _ = self.run_leg("bachelor", spec, token=("EXPORT_CAPTURED", 0), extra=["-Backend", "cpu"])
        self.assertIsNotNone(good, proc.stdout[-3000:] + proc.stderr[-3000:])
        # (r3, adversary A2 on c2da7e24: a clean receipt on the shipped dual-ISO leg FAILs on dualIsoClassAgrees alone, the typed UNKNOWN, and still verifies)
        self.assertEqual(good["outcome"], "FAIL", good["outcomeDetail"])
        self.assertTrue(good["outcomeDetail"].startswith(f"EXPORT_CAPTURED: dualIsoClassAgrees: {DUALISO_UNKNOWN}:"), good["outcomeDetail"])
        self.assertNotIn("; ", good["outcomeDetail"])
        self.assertEqual(self.validate(good, spec)["status"], "VERIFIED_OFFLINE_TEST")
        for stage in ("raw_uint16", "raw_uint16_disk_read", "raw_uint16_decompress", "llrawproc"):
            for name, frames in (("singleton", [100]), ("disjoint", range(30, 60)), ("partial", range(15))):
                with self.subTest(stage=stage, scenario=name, via="writer"):
                    self.write_export_artifacts(30, fmt="prores", stage=log(stage, frames))
                    proc, receipt, _ = self.run_leg("bachelor", spec, token=("EXPORT_CAPTURED", 0), extra=["-Backend", "cpu"])
                    self.assertIsNotNone(receipt, proc.stdout[-3000:] + proc.stderr[-3000:])
                    self.assertEqual(receipt["outcome"], "INVALID", receipt["outcomeDetail"])
                    self.assertIn("EXPORT_STAGE_WINDOW_MISMATCH", receipt["outcomeDetail"])
        # the validator: the good receipt's hashed stage log rewritten, every claim updated to match
        evdir = Path(good["evidence"]["localEvidenceDir"])
        for stage, name, frames, want in (("llrawproc", "partial", range(15), "INVALID"), ("raw_uint16", "disjoint", range(30, 60), "INVALID"),
                                          ("llrawproc", "absent", [], "VERIFIED_OFFLINE_TEST"), ("llrawproc", "control", range(30), "VERIFIED_OFFLINE_TEST")):
            with self.subTest(stage=stage, scenario=name, via="validator"):
                work = self.tmp / f"ev-i2-{stage}-{name}"
                if work.exists():
                    shutil.rmtree(work)
                shutil.copytree(evdir, work)
                raw = log(stage, frames).encode("utf-8")
                (work / "export" / "stage-timing.log").write_bytes(raw)
                r = json.loads(json.dumps(good))
                r["export"]["files"]["stage-timing.log"] = hashlib.sha256(raw).hexdigest()
                got = self.validate(r, spec, evidence_dir=str(work))
                if want == "INVALID":
                    self.assertEqual(got["status"], "INVALID", got)
                else:
                    # an absent or matching nested stage changes the stage table, so the receipt's own table no longer equals the re-derived one: still never a PASS
                    # that verifies as the ORIGINAL receipt; the point here is that the reader itself raises no window problem
                    self.assertFalse(any("EXPORT_STAGE_WINDOW_MISMATCH" in x for x in got["reasons"]), got)

    def test_adversary_r1_a2_a_receipt_the_base_reader_wrote_still_rederives(self) -> None:
        """adversary r1 A2 (00a7cf09): a ProRes receipt written before EXPORT-RENDER-PIPE-TIMING-1 (old-format stage log, the base leg criteria) stores the BASE reader's metrics and
        stage table; the new reader added two metric fields, changed two reasons and the stage rows, so the unchanged evidence re-derived METRICS_NOT_FROM_EVIDENCE: INVALID. The
        oracle is the base reader's own output (2b796198, tools/repo_hygiene/fixtures/export_prores_base_2b796198_evidence.json) for the exact fixture published here. A receipt of
        this card's shape over the same evidence still verifies, and the base shape is never applied to a log that carries a new stage."""
        oracle = json.loads((ROOT / "tools" / "repo_hygiene" / "fixtures" / "export_prores_base_2b796198_evidence.json").read_text(encoding="utf-8"))
        spec_doc = leg(EXPORT_LEGS[1])
        spec_doc["export"]["maxFrames"] = 30
        for role in ("acceptance", "supplementary"):
            spec_doc["criteria"][role]["cpu"] = [dict(c, value=30) if c["metric"] in ("framesExported", "stageFramesSeen") else c
                                                 for c in spec_doc["criteria"][role]["cpu"] if c not in PIPE_CRITERIA]
        spec = self.tmp / "prores-base-criteria.json"
        spec.write_text(json.dumps(spec_doc), encoding="utf-8")
        self.write_export_artifacts(30, fmt="prores", stage=stage_log(30))
        proc, receipt, _ = self.run_leg("bachelor", spec, token=("EXPORT_CAPTURED", 0), extra=["-Backend", "cpu"])
        self.assertIsNotNone(receipt, proc.stdout[-3000:] + proc.stderr[-3000:])
        self.assertEqual(receipt["outcome"], "PASS", receipt["outcomeDetail"])
        self.assertEqual(self.validate(receipt, spec)["status"], "VERIFIED_OFFLINE_TEST", "this card's own receipt over old-format evidence")
        base = json.loads(json.dumps(receipt))
        base["metrics"] = oracle["metrics"]
        base["export"]["stages"] = oracle["stages"]
        got = self.validate(base, spec)
        self.assertEqual(got["status"], "VERIFIED_OFFLINE_TEST", got)
        # r1 fix 2 (adversary A2 on 33f7a05a): the same base-shaped metrics parsed -AsHashtable are the same receipt (the shape test read PSCustomObject only)
        got = self.validate(base, spec, metrics_as_hashtable=True)
        self.assertEqual(got["status"], "VERIFIED_OFFLINE_TEST", got)
        # the base shape is for old-format evidence only: the same base-shaped receipt over a log WITH the new stages is no re-derivation of it
        evdir = Path(receipt["evidence"]["localEvidenceDir"])
        work = self.tmp / "ev-a2-new-stages"
        if work.exists():
            shutil.rmtree(work)
        shutil.copytree(evdir, work)
        raw = piped_stage_log(30).encode("utf-8")
        (work / "export" / "stage-timing.log").write_bytes(raw)
        forged = json.loads(json.dumps(base))
        forged["export"]["files"]["stage-timing.log"] = hashlib.sha256(raw).hexdigest()
        got = self.validate(forged, spec, evidence_dir=str(work))
        self.assertEqual(got["status"], "INVALID", got)
        self.assertTrue(any("METRICS_NOT_FROM_EVIDENCE" in r for r in got["reasons"]), got)

    def test_scale_pool_hoist_r8_a_receipt_from_before_the_hoist_still_rederives(self) -> None:
        """BATCH-SCALE-POOL-HOIST-1 r8 (sol r7 blocker 1): the hoist added the start of a scaled clip's pool to the `untimed` text of the stage table, and a receipt is compared
        with the whole table, so every pipe-timed ProRes receipt written before it, scaled or not, re-derived METRICS_NOT_FROM_EVIDENCE: INVALID over unchanged evidence. The
        oracle is what the reader before the hoist (5aab98a01) wrote for the evidence published here: a change of any value in its metrics or stage table is red."""
        oracle = json.loads((ROOT / "tools" / "repo_hygiene" / "fixtures" / "export_prores_prehoist_5aab98a01_evidence.json").read_text(encoding="utf-8"))
        spec = self.export_spec(EXPORT_LEGS[1], maxframes=30)
        for name, scale_ms in (("unscaled", None), ("scaled", 6.0)):
            with self.subTest(export=name):
                self.write_export_artifacts(30, fmt="prores", stage=piped_stage_log(30, scale_ms=scale_ms))
                (self.artifacts / "batch.log").write_text(batch_log(30, verified=30, scaled=scale_ms is not None), encoding="utf-8")
                proc, receipt, _ = self.run_leg("bachelor", spec, token=("EXPORT_CAPTURED", 0), extra=["-Backend", "cpu"])
                self.assertIsNotNone(receipt, proc.stdout[-3000:] + proc.stderr[-3000:])
                self.assertEqual(receipt["export"]["stages"]["rows"]["export_scale"]["samples"], 0 if scale_ms is None else 30)
                old = json.loads(json.dumps(receipt))
                old["metrics"] = oracle[name]["metrics"]
                old["export"]["stages"] = oracle[name]["stages"]
                got = self.validate(old, spec)
                self.assertEqual(got["status"], "VERIFIED_OFFLINE_TEST", got)
                # control: the text is part of the comparison, so another one is still refused
                old["export"]["stages"]["untimed"] += " "
                got = self.validate(old, spec)
                self.assertEqual(got["status"], "INVALID", got)
                self.assertTrue(any("METRICS_NOT_FROM_EVIDENCE" in r for r in got["reasons"]), got)

    def test_i5_the_llrawproc_total_is_held_inside_producer_frame_and_its_children_at_write_and_in_the_receipt_rederivation(self) -> None:
        """Dot I5-EXPORT-CDNG-TOTAL-CONTAINMENT (#838 ask 6967301971) through the WRITER (Invoke-VenueLeg) and the receipt VALIDATOR (Test-DvReceiptValid), each mutating ONLY the
        llrawproc total (or one frame's): a typed INVALID at write time (never PASS), and a good receipt whose hashed export-profile.json is rewritten to that profile (every sha256
        claim updated to match) does not verify. A matching profile and a permitted absent total verify, written by the writer and re-derived by the validator."""
        spec = self.export_spec(maxframes=30)
        bad = [b for b in TOTAL_CONTAINMENT_BAD if b[0] in ("dot_i5_only_the_total_changes_40_to_900", "one_frame_total_past_its_producer_frame_the_mean_hides",
                                                             "total_inside_producer_frame_but_past_its_children", "one_frame_children_past_the_total_the_mean_hides",
                                                             "worker_total_is_a_string", "other_omitted_one_frame_children_lower_bound_past_the_total")]   # (r2 B1, B2: the same reader at write and re-derivation)
        self.assertEqual(len(bad), 6)
        controls = {"normal": cdng_total_profile(self.sha), "total_absent": cdng_total_profile(self.sha, drop=("llrawproc_ms",))}
        for name, text in controls.items():
            with self.subTest(control=name, via="writer"):
                self.write_export_artifacts(30, profile_text=text)
                proc, receipt, _ = self.run_leg("bachelor", spec, token=("EXPORT_CAPTURED", 0), extra=["-Backend", "cpu"])
                self.assertIsNotNone(receipt, proc.stdout[-3000:] + proc.stderr[-3000:])
                self.assertEqual(receipt["outcome"], "PASS", receipt["outcomeDetail"])
                self.assertEqual(self.validate(receipt, spec)["status"], "VERIFIED_OFFLINE_TEST")
        for name, kw, code, needle in bad:
            with self.subTest(case=name, via="writer"):
                self.write_export_artifacts(30, profile_text=cdng_total_profile(self.sha, **kw))
                proc, receipt, _ = self.run_leg("bachelor", spec, token=("EXPORT_CAPTURED", 0), extra=["-Backend", "cpu"])
                self.assertIsNotNone(receipt, proc.stdout[-3000:] + proc.stderr[-3000:])
                self.assertEqual(receipt["outcome"], "INVALID", receipt["outcomeDetail"])
                self.assertIn(code, receipt["outcomeDetail"])
        # the validator: a good receipt, its hashed profile rewritten, the claim updated to match
        self.write_export_artifacts(30)
        proc, good, _ = self.run_leg("bachelor", spec, token=("EXPORT_CAPTURED", 0), extra=["-Backend", "cpu"])
        self.assertIsNotNone(good, proc.stdout[-3000:] + proc.stderr[-3000:])
        self.assertEqual(good["outcome"], "PASS", good["outcomeDetail"])
        evdir = Path(good["evidence"]["localEvidenceDir"])
        for name, kw, code, needle in bad:
            with self.subTest(case=name, via="validator"):
                work = self.tmp / f"ev-i5-{name}"
                if work.exists():
                    shutil.rmtree(work)
                shutil.copytree(evdir, work)
                raw = cdng_total_profile(self.sha, **kw).encode("utf-8")
                (work / "export" / "export-profile.json").write_bytes(raw)
                r = json.loads(json.dumps(good))
                r["export"]["files"]["export-profile.json"] = hashlib.sha256(raw).hexdigest()
                got = self.validate(r, spec, evidence_dir=str(work))
                self.assertEqual(got["status"], "INVALID", got)
                self.assertTrue(any(code in x for x in got["reasons"]), got)

    def test_r1_an_absent_llrawproc_sum_member_beside_the_bracket_is_typed_at_write_and_in_the_receipt_rederivation(self) -> None:
        """EXPORT-CDNG-TOTAL-CONTAINMENT-2 R1 (opus r1 H2 / fable r1 H1): the typed absence rule through the WRITER (Invoke-VenueLeg, the leg's shipped criteria) and the receipt
        VALIDATOR (a good receipt whose hashed export-profile.json is rewritten, every claim updated to match): each R1 row is INVALID EXPORT_STAGE_SUM_UNDERIVABLE, never PASS.
        The bracket-absent control still writes PASS and verifies."""
        spec = self.export_spec(maxframes=30)
        bad = [b for b in TOTAL_CONTAINMENT_BAD if b[2] == SUM_UNDERIVABLE]
        self.assertEqual(len(bad), 3)
        self.write_export_artifacts(30, profile_text=cdng_total_profile(self.sha, drop=("llrawproc_ms", "llrawproc_other_ms")))
        proc, receipt, _ = self.run_leg("bachelor", spec, token=("EXPORT_CAPTURED", 0), extra=["-Backend", "cpu"])
        self.assertIsNotNone(receipt, proc.stdout[-3000:] + proc.stderr[-3000:])
        self.assertEqual(receipt["outcome"], "PASS", receipt["outcomeDetail"])
        self.assertEqual(self.validate(receipt, spec)["status"], "VERIFIED_OFFLINE_TEST")
        for name, kw, code, needle in bad:
            with self.subTest(case=name, via="writer"):
                self.write_export_artifacts(30, profile_text=cdng_total_profile(self.sha, **kw))
                proc, receipt, _ = self.run_leg("bachelor", spec, token=("EXPORT_CAPTURED", 0), extra=["-Backend", "cpu"])
                self.assertIsNotNone(receipt, proc.stdout[-3000:] + proc.stderr[-3000:])
                self.assertEqual(receipt["outcome"], "INVALID", receipt["outcomeDetail"])
                self.assertIn(code, receipt["outcomeDetail"])
                self.assertIn(needle, receipt["outcomeDetail"])
        self.write_export_artifacts(30)
        proc, good, _ = self.run_leg("bachelor", spec, token=("EXPORT_CAPTURED", 0), extra=["-Backend", "cpu"])
        self.assertIsNotNone(good, proc.stdout[-3000:] + proc.stderr[-3000:])
        self.assertEqual(good["outcome"], "PASS", good["outcomeDetail"])
        evdir = Path(good["evidence"]["localEvidenceDir"])
        for name, kw, code, needle in bad:
            with self.subTest(case=name, via="validator"):
                work = self.tmp / f"ev-r1-{name}"
                if work.exists():
                    shutil.rmtree(work)
                shutil.copytree(evdir, work)
                raw = cdng_total_profile(self.sha, **kw).encode("utf-8")
                (work / "export" / "export-profile.json").write_bytes(raw)
                r = json.loads(json.dumps(good))
                r["export"]["files"]["export-profile.json"] = hashlib.sha256(raw).hexdigest()
                got = self.validate(r, spec, evidence_dir=str(work))
                self.assertEqual(got["status"], "INVALID", got)
                self.assertTrue(any(code in x and needle in x for x in got["reasons"]), got)

    def test_r2_a_member_named_twice_in_a_published_export_document_is_typed_at_write_and_in_the_receipt_rederivation(self) -> None:
        """EXPORT-CDNG-TOTAL-CONTAINMENT-2 R2 (adversary A5): ConvertFrom-Json keeps only the LAST of two members of one name, so a summary.json naming venue twice, a manifest naming
        count twice or a profile frame naming llrawproc_total_ms twice read as the last one and PASSED. Writer (Invoke-VenueLeg, summary.json: EVIDENCE_UNPARSABLE; the profile
        and manifest through the shared reader) and validator (a good receipt whose hashed document is rewritten, every claim updated) each type it, never PASS / VERIFIED."""
        spec = self.export_spec(maxframes=30)
        summary_dup = ('"venue": "bachelor"', '"venue": "ultra-magnus", "venue": "bachelor"')
        dup_profile = cdng_total_profile(self.sha, per_frame={7: {"llrawproc_total_ms": 40.0}}).replace('"llrawproc_total_ms": 40.0', '"llrawproc_total_ms": "900", "llrawproc_total_ms": 40', 1)
        dup_manifest = output_manifest(30).replace('"count": 30', '"count": 999, "count": 30', 1)
        with self.subTest(document="summary.json", via="writer"):
            self.write_export_artifacts(30)
            s = (self.artifacts / "summary.json").read_text(encoding="utf-8")
            self.assertEqual(s.count(summary_dup[0]), 1)
            (self.artifacts / "summary.json").write_text(s.replace(*summary_dup), encoding="utf-8")
            # (the harness's identity stamp re-serializes summary.json through Python's json, which keeps only the last member too; an export leg reads no display.venue, so it is skipped here)
            self.stamp_identity = lambda *_a, **_k: None
            try:
                proc, receipt, _ = self.run_leg("bachelor", spec, token=("EXPORT_CAPTURED", 0), extra=["-Backend", "cpu"])
            finally:
                del self.stamp_identity
            self.assertIsNotNone(receipt, proc.stdout[-3000:] + proc.stderr[-3000:])
            self.assertIn(summary_dup[1], (Path(receipt["evidence"]["localEvidenceDir"]) / "export" / "summary.json").read_text(encoding="utf-8"))
            self.assertEqual(receipt["outcome"], "INVALID", receipt["outcomeDetail"])
            self.assertIn("EVIDENCE_UNPARSABLE: export/summary.json names a member twice in one object", receipt["outcomeDetail"])
        for doc, kw, code in (("export-profile.json", dict(profile_text=dup_profile), RECORD_INVALID), ("output-manifest.json", dict(manifest=dup_manifest), "EXPORT_OUTPUT_MISMATCH")):
            with self.subTest(document=doc, via="writer"):
                self.write_export_artifacts(30, **kw)
                proc, receipt, _ = self.run_leg("bachelor", spec, token=("EXPORT_CAPTURED", 0), extra=["-Backend", "cpu"])
                self.assertIsNotNone(receipt, proc.stdout[-3000:] + proc.stderr[-3000:])
                self.assertEqual(receipt["outcome"], "INVALID", receipt["outcomeDetail"])
                self.assertIn(f"{code}: {doc} names a member twice in one object", receipt["outcomeDetail"])
        self.write_export_artifacts(30)
        proc, good, _ = self.run_leg("bachelor", spec, token=("EXPORT_CAPTURED", 0), extra=["-Backend", "cpu"])
        self.assertIsNotNone(good, proc.stdout[-3000:] + proc.stderr[-3000:])
        self.assertEqual(good["outcome"], "PASS", good["outcomeDetail"])
        self.assertEqual(self.validate(good, spec)["status"], "VERIFIED_OFFLINE_TEST")
        evdir = Path(good["evidence"]["localEvidenceDir"])
        summary_text = (evdir / "export" / "summary.json").read_text(encoding="utf-8")
        for doc, text, code in (("summary.json", summary_text.replace(*summary_dup), "EVIDENCE_UNPARSABLE: export/summary.json names a member twice in one object"),
                                ("export-profile.json", dup_profile, "EXPORT_RECORD_INVALID: export-profile.json names a member twice in one object"),
                                ("output-manifest.json", dup_manifest, "EXPORT_OUTPUT_MISMATCH: output-manifest.json names a member twice in one object")):
            with self.subTest(document=doc, via="validator"):
                self.assertNotEqual(text, (evdir / "export" / doc).read_text(encoding="utf-8"))
                work = self.tmp / f"ev-r2-{doc}"
                if work.exists():
                    shutil.rmtree(work)
                shutil.copytree(evdir, work)
                raw = text.encode("utf-8")
                (work / "export" / doc).write_bytes(raw)
                r = json.loads(json.dumps(good))
                r["export"]["files"][doc] = hashlib.sha256(raw).hexdigest()
                if doc == "summary.json" and r["evidence"].get("summaryJsonSha256"):
                    r["evidence"]["summaryJsonSha256"] = hashlib.sha256(raw).hexdigest()
                got = self.validate(r, spec, evidence_dir=str(work))
                self.assertEqual(got["status"], "INVALID", got)
                self.assertTrue(any(code in x for x in got["reasons"]), got)

    def test_a_profile_missing_on_a_captured_run_is_invalid(self) -> None:
        spec = self.export_spec(maxframes=30)
        self.write_export_artifacts(30, profile=False)
        proc, receipt, _ = self.run_leg("bachelor", spec, token=("EXPORT_CAPTURED", 0), extra=["-Backend", "cpu"])
        self.assertIsNotNone(receipt, proc.stdout[-3000:] + proc.stderr[-3000:])
        self.assertEqual(receipt["outcome"], "INVALID", receipt["outcomeDetail"])
        self.assertIn("EXPORT_PROFILE_ABSENT", receipt["outcomeDetail"])

    def test_mutation_without_the_export_branch_the_happy_receipt_does_not_verify(self) -> None:
        spec = self.export_spec(maxframes=30)
        self.write_export_artifacts(30)
        proc, receipt, _ = self.run_leg("bachelor", spec, token=("EXPORT_CAPTURED", 0), extra=["-Backend", "cpu"])
        self.assertIsNotNone(receipt, proc.stdout[-3000:] + proc.stderr[-3000:])
        self.assertEqual(receipt["outcome"], "PASS", receipt["outcomeDetail"])
        mutated = self.mutated_runner([("DualVenueRunner.psm1", "if ($null -ne $exportCheck) { return $exportCheck }", "if ($false) { return $exportCheck }")])
        got = self.validate(receipt, spec, dv=mutated)
        self.assertFalse(got["valid"], got)

    def test_mutation_without_the_export_hash_recheck_an_edited_export_file_is_not_caught_by_the_hash(self) -> None:
        """r6 (hosted CI): the sha256 recheck line exists twice in DualVenueRunner.psm1, so the anchor test in test_dual_venue_evidence.py now names the capture-evidence
        copy and this one names the export-evidence copy ($Invalid, then "export/$name"). The unmutated validator names the hash mismatch of a tampered export/batch.log;
        with only the export copy disabled it no longer does, so the export loop's recheck is what produces that reason."""
        spec = self.export_spec(maxframes=30)
        self.write_export_artifacts(30)
        proc, receipt, _ = self.run_leg("bachelor", spec, token=("EXPORT_CAPTURED", 0), extra=["-Backend", "cpu"])
        self.assertIsNotNone(receipt, proc.stdout[-3000:] + proc.stderr[-3000:])
        self.assertEqual(receipt["outcome"], "PASS", receipt["outcomeDetail"])
        (Path(receipt["evidence"]["localEvidenceDir"]) / "export" / "batch.log").write_text(batch_log(29), encoding="utf-8")
        plain = self.validate(receipt, spec)
        self.assertEqual(plain["status"], "INVALID", plain)
        self.assertTrue(any("EVIDENCE_HASH_MISMATCH: export/batch.log" in x for x in plain["reasons"]), plain)
        anchor = 'if ((Get-DvSha256OfBytes $b) -cne $claim) { $Invalid.Add("EVIDENCE_HASH_MISMATCH: export/$name'
        mutated = self.mutated_runner([("DualVenueRunner.psm1", anchor, anchor.replace("if ((Get-DvSha256OfBytes $b) -cne $claim) {", "if ($false) {"))])
        got = self.validate(receipt, spec, dv=mutated)
        self.assertFalse(any("EVIDENCE_HASH_MISMATCH: export/batch.log" in x for x in got["reasons"]), got)


@requires_windows_pwsh
class ExportJobGeneratorTests(unittest.TestCase):
    def test_every_command_the_template_calls_is_embedded_and_nothing_is_copied(self) -> None:
        proc = run_pwsh(["-Command", f"$d = & '{EXPORT_JOB}' -DescribeTemplate; $d | ConvertTo-Json -Depth 4 -Compress"])
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        d = json.loads(proc.stdout)
        template = d["template"]
        called = set(re.findall(r"\b((?:[A-Z][a-z]+)+-(?:AttrCuda|GuiSmoke)[A-Za-z0-9]*)\b", template))
        embedded = set(d["embedded"])
        self.assertTrue(called, "the template calls the shared helpers")
        self.assertEqual(called - embedded - {"Test-GuiSmokeClipLength"}, set(), "a helper the job calls is not embedded")
        self.assertTrue(d["lengthGateEmbedded"], "the length gate file is embedded whole, as the smoke runner dot-sources it")
        src = EXPORT_JOB.read_text(encoding="utf-8")
        self.assertNotIn("function Resolve-AttrCudaOwnerClipParts", src, "the resolver is imported from the playback generator, never copied")
        self.assertIn("Resolve-AttrCudaOwnerClipParts", src)
        for token in ("EXPORT_CAPTURED", "EXPORT_EXIT_NONZERO", "EXPORT_TIMEOUT", "EXPORT_NO_FRAMES", "EXPORT_FRAMES_SHORT", "EXPORT_PROFILE_ABSENT",
                      "EXPORT_OUTPUT_MISMATCH", "EXPORT_TOOLING_ABSENT", "VENUE_NOT_QUIESCENT"):
            self.assertIn(token, template, token)
        for needle in ("MLVAPP_EXPORT_STAGE_PROFILER", "MLVAPP_EXPORT_STAGE_PROFILE_FILE", "MLVAPP_EXPORT_STAGE_PROFILE_BUILD_ID", "MLVAPP_STAGE_TIMING_FILE",
                       "--cdng-codec", "--rendered-codec", "--rendered-ffmpeg", "--max-frames", "QT_QPA_PLATFORM"):
            self.assertIn(needle, template, needle)
        self.assertNotIn("--rendered-resize", template)
        # the published set is the five records only: the job never copies an exported frame or .mov to the share
        self.assertIn("Remove-ExportOutput", template)
        self.assertNotRegex(template, r"Publish-AttrCudaFileCopy -Source \$outputs", "an exported output is never published")

    def test_the_embedding_closure_follows_a_two_word_verb_and_is_complete(self) -> None:
        """r2 (venue evidence, 12 of 12 export legs INVALID): the closure scan matched only one-word verbs, so ConvertTo-AttrCudaFileIdObject (called by the embedded
        Get-AttrCudaFileId) was never embedded and the venue job died at its first file-id read with 'ConvertTo-AttrCudaFileIdObject is not recognized' (agent exit 1,
        no summary.json, so no pre-load mean). Every AttrCuda function an embedded function calls, whatever its verb, is embedded or listed unresolved."""
        script = (f"$d = & '{EXPORT_JOB}' -DescribeTemplate\n"
                  f"Import-Module '{EXPORT_JOB.parent / 'AttrCudaArtifacts.psm1'}' -Force\n"
                  "$have = @($d.embedded) + @($d.unresolved)\n"
                  "$missing = [System.Collections.Generic.List[string]]::new()\n"
                  "foreach ($n in @($d.embedded)) {\n"
                  f"  $t = $null; foreach ($m in '{EXPORT_JOB.parent / 'AttrCudaArtifacts.psm1'}', '{EXPORT_JOB.parent / 'AttrCudaOwnerFootage.psm1'}') {{ try {{ $t = Get-AttrCudaEmbeddedFunctionSource -ModulePath $m -Name @($n); break }} catch {{ $t = $null }} }}\n"
                  "  if ($null -eq $t) { continue }\n"
                  "  foreach ($c in [regex]::Matches($t, '\\b((?:[A-Z][a-z]+)+-AttrCuda[A-Za-z0-9]*)\\b')) { if ($have -cnotcontains $c.Groups[1].Value) { $missing.Add(\"$n -> $($c.Groups[1].Value)\") } }\n"
                  "}\n"
                  "[ordered]@{ missing = @($missing); embedded = @($d.embedded) } | ConvertTo-Json -Compress")
        proc = run_pwsh(["-Command", script])
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        got = json.loads(proc.stdout)
        self.assertEqual(got["missing"], [], got["missing"])
        self.assertIn("ConvertTo-AttrCudaFileIdObject", got["embedded"], "Get-AttrCudaFileId's callee must ride with it")

    # EXPORT-RENDER-PIPE-TIMING-2 r4 (sol r3 B2): the job's classification block, run as the job runs it, over batch logs the central reader refuses
    T4_JOB_HARNESS = r"""
$ErrorActionPreference = 'Stop'
$d = & $env:DVE_JOB -DescribeTemplate
$t = [string]$d.template
$a = $t.IndexOf('$logText = '); $b = $t.IndexOf('$exitFor = @{')
if ($a -lt 0 -or $b -le $a) { throw 'the template no longer carries the classification block this test runs' }
$slice = $t.Substring($a, $b - $a)
$grammar = $(if ($null -ne $d.PSObject.Properties['batchLineGrammar']) { [string]$d.batchLineGrammar } else { '' })
function Write-JobTrace { param($m) }
function Get-AttrCudaFileSha256Blocks { param($Path, $TracePath, $Label) [pscustomobject]@{ sha256 = ('0' * 64) } }
. ([scriptblock]::Create($grammar))
$block = [scriptblock]::Create($slice)
$cases = Get-Content -Raw -LiteralPath $env:DVE_CASES -Encoding utf8 | ConvertFrom-Json
$out = @(foreach ($c in $cases) {
    $Work = [string]$c.work; $batchLog = Join-Path $Work 'batch.log'; $profilePath = Join-Path $Work 'export-profile.json'; $stageLog = Join-Path $Work 'stage-timing.log'
    $outDir = Join-Path $Work 'out'; $Trace = Join-Path $Work 'trace.txt'
    $Format = [string]$c.format; $MaxFrames = [int]$c.maxFrames; $timedOut = $false; $killConfirmed = $true; $appExitCode = 0
    $result = $null; $exported = $null
    try { . $block; [ordered]@{ result = $result; exported = $exported; grammar = $grammar.Length } } catch { [ordered]@{ result = 'THREW'; exported = $null; error = [string]$_; grammar = $grammar.Length } }
})
ConvertTo-Json -InputObject $out -Compress -Depth 4
"""

    def test_t2_r4_b2_the_bachelor_classifier_reads_the_batch_log_by_the_modules_one_grammar(self) -> None:
        """sol r3 B2 (repro verbatim): with a successful process, one .mov, one exported frame and a stage log, Bachelor given only `RENDER_VERIFIED view-0
        decoded_frames=1` classified EXPORT_CAPTURED (exit 0) where the central reader returned INVALID; a duplicate field after the trailer passed too, and a count of
        9223372036854775808 threw before the result was published. The emitted job now carries the module's own line grammar (ConvertFrom-DvBatchLogLine /
        ConvertFrom-DvBatchExportLog and their tables, extracted verbatim from DualVenueRunner.psm1, never re-typed) and classifies DONE and RENDER_VERIFIED by it, so a
        line the central reader refuses is EXPORT_OUTPUT_MISMATCH at the venue too, typed, never a throw. Sibling: sol B4's two DONE triplets on CDNG."""
        start, done, ok = self.t4_start(), "[BATCH] DONE view-0 exported=1 skipped=0 elapsed=1.0", self.t4_verified()
        cdng_two = "[BATCH] DONE view-0 exported=29 skipped=1 elapsed=40.0 exported=30 skipped=0 elapsed=20.0"
        rows = [("PRORES-OK", "prores", 1, [start, ok, done], "EXPORT_CAPTURED"),
                ("B2-TRUNCATED", "prores", 1, [start, "[BATCH] RENDER_VERIFIED view-0 decoded_frames=1", done], "EXPORT_OUTPUT_MISMATCH"),
                ("B2-AFTER-TRAILER", "prores", 1, [start, ok + " dimensions=1280x720", done], "EXPORT_OUTPUT_MISMATCH"),
                ("B2-OVERSIZED", "prores", 1, [start, ok.replace("decoded_frames=1 ", "decoded_frames=9223372036854775808 "), done], "EXPORT_OUTPUT_MISMATCH"),
                ("CDNG-OK", "cdng-lossless", 30, ["[BATCH] DONE view-0 exported=30 skipped=0 elapsed=20.0"], "EXPORT_CAPTURED"),
                ("B2-CDNG-TWO-TRIPLETS", "cdng-lossless", 30, [cdng_two], "EXPORT_CAPTURED_NOT")]
        with tempfile.TemporaryDirectory() as d:
            cases = []
            for i, (label, fmt, frames, lines, _) in enumerate(rows):
                work = Path(d) / f"w{i}"
                (work / "out").mkdir(parents=True)
                (work / "batch.log").write_text("[BATCH] Start\n" + "\n".join(lines) + "\n", encoding="utf-8", newline="")
                if fmt == "prores":
                    (work / "stage-timing.log").write_text(piped_stage_log(1), encoding="utf-8")
                    (work / "out" / "view-0.mov").write_bytes(b"\0" * 9)
                else:
                    (work / "export-profile.json").write_text(cdng_profile(frames), encoding="utf-8")
                    for k in range(frames):
                        (work / "out" / f"view-0_{k:06d}.dng").write_bytes(b"\0" * 4)
                cases.append({"work": str(work), "format": fmt, "maxFrames": frames})
            (Path(d) / "cases.json").write_text(json.dumps(cases), encoding="utf-8")
            harness = Path(d) / "harness.ps1"
            harness.write_text(self.T4_JOB_HARNESS, encoding="utf-8")
            proc = run_pwsh(["-File", str(harness)], env_extra={"DVE_JOB": str(EXPORT_JOB), "DVE_CASES": str(Path(d) / "cases.json")})
        self.assertEqual(proc.returncode, 0, proc.stdout[-3000:] + proc.stderr[-3000:])
        got = json.loads(proc.stdout)
        for (label, _, _, _, expect), g in zip(rows, got):
            with self.subTest(row=label):
                if expect == "EXPORT_CAPTURED_NOT":
                    self.assertEqual(g["result"], "EXPORT_OUTPUT_MISMATCH", g)
                else:
                    self.assertEqual(g["result"], expect, g)
        # the job's grammar is the module's, byte for byte (extracted, never re-typed), and the classifier keeps no regex of its own over the batch log
        module = (DV / "DualVenueRunner.psm1").read_text(encoding="utf-8")
        proc = run_pwsh(["-Command", f"$d = & '{EXPORT_JOB}' -DescribeTemplate; [ordered]@{{ grammar = [string]$d.batchLineGrammar; template = [string]$d.template }} | ConvertTo-Json -Compress"])
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        described = json.loads(proc.stdout)
        for name in ("ConvertFrom-DvBatchLogLine", "ConvertFrom-DvBatchExportLog"):
            m = re.search(rf"(?ms)^function {name} \{{.*?^\}}", module)
            self.assertIsNotNone(m, name)
            self.assertIn(m.group(0).replace("\r\n", "\n"), described["grammar"].replace("\r\n", "\n"), f"the job's {name} is not the module's")
        for var in ("$script:ExportBatchLineShapes = ", "$script:ExportBatchLineGrammar = ", "$script:ExportBatchLineForbidden = "):
            line = next(l for l in module.splitlines() if l.startswith(var))
            self.assertIn(line, described["grammar"], var)
        self.assertNotIn("[regex]::Matches($logText", described["template"], "the job classifies the batch log by the module's grammar alone")

    def run_job_slice(self, rows: list, stages: list | None = None) -> list:
        """rows: (label, fmt, frames, lines, leaves). Runs the emitted job's classification slice over each (T4 harness) and returns its result dicts.
        stages (READER-HARDENING-1 r1): an optional per-row ProRes stage-timing.log text; None keeps the default one-frame scaled log."""
        with tempfile.TemporaryDirectory() as d:
            cases = []
            for i, (label, fmt, frames, lines, leaves) in enumerate(rows):
                work = Path(d) / f"w{i}"
                (work / "out").mkdir(parents=True)
                (work / "batch.log").write_text("[BATCH] Start\n" + "\n".join(lines) + "\n", encoding="utf-8", newline="")
                if fmt == "prores":
                    stage = piped_stage_log(1, scale_ms=6.0) if stages is None or stages[i] is None else stages[i]
                    (work / "stage-timing.log").write_text(stage, encoding="utf-8")
                else:
                    (work / "export-profile.json").write_text(cdng_profile(frames), encoding="utf-8")
                for leaf in leaves:
                    (work / "out" / leaf).write_bytes(b"\0" * 9)
                cases.append({"work": str(work), "format": fmt, "maxFrames": frames})
            (Path(d) / "cases.json").write_text(json.dumps(cases), encoding="utf-8")
            harness = Path(d) / "harness.ps1"
            harness.write_text(self.T4_JOB_HARNESS, encoding="utf-8")
            proc = run_pwsh(["-File", str(harness)], env_extra={"DVE_JOB": str(EXPORT_JOB), "DVE_CASES": str(Path(d) / "cases.json")})
        self.assertEqual(proc.returncode, 0, proc.stdout[-3000:] + proc.stderr[-3000:])
        return json.loads(proc.stdout)

    @classmethod
    def t3_parity_rows(cls) -> list:
        """(label, fmt, frames, batch lines, output leaves, central outcome, job result) for EXPORT-RENDER-PIPE-TIMING-3 r1's one verdict (sol r4 B4)."""
        S, V = cls.t4_start(), cls.t4_verified()
        D = "[BATCH] DONE view-0 exported=1 skipped=0 elapsed=1.0"
        tk = "take elapsed=1.0"
        mov = ["view-0.mov"]
        dng = lambda clip: [f"{clip}_{k:06d}.dng" for k in range(30)]
        cd = lambda clip: f"[BATCH] DONE {clip} exported=30 skipped=0 elapsed=20.0"
        OM = "EXPORT_OUTPUT_MISMATCH"
        trailer = " probe_source=ffprobe-json codec=prores container=mov sar=1:1 dar=4:3"
        vhead = "[BATCH] RENDER_VERIFIED view-0 decoded_frames=1 decoded_duration=0.042 decoded_frame_bytes=1 dimensions=1920x1440 bytes=9 container_probe="
        return [
            ("PRORES-OK", "prores", 1, [S, V, D], mov, "PASS", "EXPORT_CAPTURED"),
            ("B1-BACHELOR", "prores", 1, [S.replace("RENDER_START view-0 ", f"RENDER_START {tk} ").replace("out=view-0.mov", f"out={tk}.mov"),
                                         V.replace("RENDER_VERIFIED view-0 ", f"RENDER_VERIFIED {tk} "), D.replace("DONE view-0 ", f"DONE {tk} ")], [f"{tk}.mov"], "PASS", "EXPORT_CAPTURED"),
            ("B2", "prores", 1, [S.replace("out=view-0.mov", "out=C:/a.mov out=D:/out/view-0.mov"), V, D], mov, "INVALID", OM),
            ("B3-PROBE", "prores", 1, [S, f"{vhead}C:/kit/ffprobe.exe container_probe=D:/alt/ffprobe.exe{trailer}", D], mov, "INVALID", OM),
            ("B3-DIMENSIONS", "prores", 1, [S, f"{vhead}C:/kit/ffprobe.exe dimensions=1280x720{trailer}", D], mov, "INVALID", OM),
            ("B3-CODEC", "prores", 1, [S, f"{vhead}C:/kit/ffprobe.exe codec=h264{trailer}", D], mov, "INVALID", OM),
            ("B4", "prores", 1, [S.replace("output=1920x1440", "output=1920x1440 output=1280x720"), V, D], mov, "INVALID", OM),
            ("B4-CODEC", "prores", 1, [S.replace("codec=prores", "codec=h264"), V, D], mov, "INVALID", OM),
            ("B4-OUT", "prores", 1, [S.replace("out=view-0.mov", "out=foreign.mov"), V, D], mov, "INVALID", OM),
            ("KEY3-H2", "prores", 1, [S, f"{vhead}C:/kit/ffprobe.exe probe_source=ffprobe-json probe_source=ffprobe-json codec=prores container=mov sar=1:1 dar=4:3", D], mov, "INVALID", OM),
            ("CDNG-OK", "cdng-lossless", 30, [cd("view-0")], dng("view-0"), "PASS", "EXPORT_CAPTURED"),
            ("B1-CDNG", "cdng-lossless", 30, [cd(tk)], dng(tk), "PASS", "EXPORT_CAPTURED"),
            ("CDNG-TWO-TRIPLETS", "cdng-lossless", 30, ["[BATCH] DONE view-0 exported=29 skipped=1 elapsed=40.0 exported=30 skipped=0 elapsed=20.0"], dng("view-0"), "INVALID", OM),
            ("CDNG-WITNESS", "cdng-lossless", 30, [cd("view-0")], dng("other-clip"), "INVALID", OM),
            ("KEY3-H1-DOUBLE-SPACE", "cdng-lossless", 30, ["[BATCH] DONE  exported=29 exported=30 skipped=0 elapsed=20.0"], dng("view-0"), "INVALID", OM),
            ("KEY3-H1-SHAPE", "cdng-lossless", 30, ["[BATCH] DONE view-0 exported=29x exported=30 skipped=0 elapsed=20.0"], dng("view-0"), "INVALID", OM),
        ]

    def test_t3_r1_b4_one_verdict_the_job_and_the_central_reader_agree_on_every_row(self) -> None:
        """sol r4 B4 (repro verbatim): with matching DONE / RENDER_VERIFIED counts, one .mov, a stage log and exit 0, a RENDER_START with adjacent
        output=1920x1440 output=1280x720 read INVALID centrally but EXPORT_CAPTURED (exit 0) at Bachelor: the job consumed only DONE and RENDER_VERIFIED. ONE verdict
        now: the job calls the module's Get-DvBatchExportBindingProblems (embedded verbatim) as the central reader does, so on every row (central outcome == PASS)
        == (job result == EXPORT_CAPTURED). Siblings: RENDER_START codec=h264 and out=foreign.mov, sol r4 B1-B3, the CDNG witness, key3 r4 H1 / H2."""
        rows = self.t3_parity_rows()
        got = self.run_job_slice([(l, f, n, ls, lv) for l, f, n, ls, lv, _, _ in rows])
        central_cases = []
        for _, fmt, n, lines, leaves, _, _ in rows:
            batch = "[BATCH] Start\n" + "\n".join(lines) + "\n"
            if fmt == "prores":
                central_cases.append(prores_case(maxFrames=1, dualIsoExpected=True, stage=piped_stage_log(1, scale_ms=6.0), batch=batch, criteria=[],
                                                 manifest=output_manifest(1, "mov", clip=leaves[0][:-4])))
            else:
                central_cases.append(cdng_case(batch=batch, manifest=output_manifest(30, clip=leaves[0][:-len("_000000.dng")])))
        proc, central = evidence_cases(central_cases)
        self.assertIsNotNone(central, proc.stdout[-3000:] + proc.stderr[-3000:])
        # (TIMING-3 r2, sol r1 hardening: every parity row gets both verdicts; a short list would let zip drop a row unasserted)
        self.assertEqual((len(got), len(central)), (len(rows), len(rows)), (got, central))
        for (label, _, _, _, _, want_central, want_job), g, c in zip(rows, got, central):
            with self.subTest(row=label):
                self.assertEqual(c["outcome"], want_central, c)
                self.assertEqual(g["result"], want_job, g)
                self.assertEqual(c["outcome"] == "PASS", g["result"] == "EXPORT_CAPTURED", (c, g))

    def test_t3_r1_adversary_a2_a3_on_23d3920a(self) -> None:
        """TIMING-3 r1 adversary pass 1 on 23d3920a (inputs verbatim in shape). A2: a RENDER_VERIFIED with a real probe and ONE trailer value set to its no-probe
        sentinel (codec=unchecked, container=unchecked, sar=unchecked or dar=unchecked) read PASS; the producer prints the six no-probe values together and only together
        (BatchRunner.cpp:810-819), so any one of them binds the rest. A3: the generator's ValidateSet admits `-Format CDNG-LOSSLESS` and the job's branches compare
        case-insensitively, but the binding verdict compared case-sensitively, so a DONE of another clip than the frames found read EXPORT_CAPTURED."""
        S, V = self.t4_start(), self.t4_verified()
        D = "[BATCH] DONE view-0 exported=1 skipped=0 elapsed=1.0"
        rows = [(f"A2-{k}", "prores", 1, [S, V.replace(f" {k}={v} ", f" {k}=unchecked ") if k != "dar" else V.replace(" dar=4:3", " dar=unchecked"), D], ["view-0.mov"])
                for k, v in (("codec", "prores"), ("container", "mov"), ("sar", "1:1"), ("dar", "4:3"))]
        rows.append(("A3-UPPER-CDNG", "CDNG-LOSSLESS", 30, ["[BATCH] DONE view-0 exported=30 skipped=0 elapsed=20.0"], [f"other-clip_{k:06d}.dng" for k in range(30)]))
        rows.append(("A3-UPPER-CDNG-OK", "CDNG-LOSSLESS", 30, ["[BATCH] DONE view-0 exported=30 skipped=0 elapsed=20.0"], [f"view-0_{k:06d}.dng" for k in range(30)]))
        got = self.run_job_slice(rows)
        self.assertEqual(len(got), len(rows), got)   # (TIMING-3 r2, sol r1 hardening: no row goes unasserted)
        for (label, *_), g in zip(rows, got):
            with self.subTest(row=label):
                self.assertEqual(g["result"], "EXPORT_CAPTURED" if label.endswith("-OK") else "EXPORT_OUTPUT_MISMATCH", g)
        central = [prores_case(maxFrames=1, dualIsoExpected=True, stage=piped_stage_log(1, scale_ms=6.0), batch="[BATCH] Start\n" + "\n".join(ls) + "\n", criteria=[])
                   for label, fmt, _, ls, _ in rows if fmt == "prores"]
        proc, got = evidence_cases(central)
        self.assertIsNotNone(got, proc.stdout[-3000:] + proc.stderr[-3000:])
        self.assertEqual(len(got), len(central), got)
        for g in got:
            self.assertEqual(g["outcome"], "INVALID", g)
            self.assertTrue(any(p.startswith("EXPORT_OUTPUT_MISMATCH") and "RENDER_VERIFIED" in p and "unchecked" in p for p in g["problems"]), g)

    def test_t3_r2_sol_r1_the_job_refuses_a_foreign_or_mixed_cdng_leaf_as_the_central_reader_does(self) -> None:
        """sol r1 blocker on the Bachelor caller (the job embeds Get-DvBatchExportBindingProblems and the leaf table): the frames found on disk are the standard leaves
        of another clip (view-0_1_2024-01-02_0001_C0000), or 479 of view-0's plus one dated leaf (sorted last), under DONE view-0 exported=480; and key3 r1 row 2 (DONE a
        with a_1_2026-11-24_0001_C0000_<frame>.dng). The job reads EXPORT_OUTPUT_MISMATCH, as the central reader reads INVALID on the same endpoints."""
        dd = "view-0_1_2024-01-02_0001_C0000"
        a = "a_1_2026-11-24_0001_C0000"
        d480 = ["[BATCH] DONE view-0 exported=480 skipped=0 elapsed=60.0"]   # (sol's elapsed; 20 s is under the profile's producer_frame total)
        rows = [("CTL-480-OK", "cdng-lossless", 480, d480, [f"view-0_{k:06d}.dng" for k in range(480)]),
                ("SOL-B-CROSS-CLIP", "cdng-lossless", 480, d480, [f"{dd}_{k:06d}.dng" for k in range(480)]),
                ("SOL-B-MIXED", "cdng-lossless", 480, d480, [f"view-0_{k:06d}.dng" for k in range(479)] + [f"{dd}_000479.dng"]),
                ("KEY3-R1-ROW2", "cdng-lossless", 30, ["[BATCH] DONE a exported=30 skipped=0 elapsed=20.0"], [f"{a}_{k:06d}.dng" for k in range(30)]),
                ("CTL-KEY3-R1-ROW2-OWN-CLIP-OK", "cdng-lossless", 30, [f"[BATCH] DONE {a} exported=30 skipped=0 elapsed=20.0"], [f"{a}_{k:06d}.dng" for k in range(30)])]
        got = self.run_job_slice(rows)
        self.assertEqual(len(got), len(rows), got)
        central = []
        for label, _, n, lines, leaves in rows:
            m = json.loads(output_manifest(n))
            m["first"], m["last"] = {"name": leaves[0], "bytes": 1000, "sha256": "1" * 64}, {"name": leaves[-1], "bytes": 1000, "sha256": "2" * 64}
            central.append(cdng_case(maxFrames=n, profile=cdng_profile(n), batch="[BATCH] Start\n" + "\n".join(lines) + "\n", manifest=json.dumps(m),
                                     criteria=[{"metric": "framesExported", "op": "eq", "value": n}]))
        proc, cgot = evidence_cases(central)
        self.assertIsNotNone(cgot, proc.stdout[-3000:] + proc.stderr[-3000:])
        self.assertEqual(len(cgot), len(rows), cgot)
        for (label, *_), g, c in zip(rows, got, cgot):
            with self.subTest(row=label):
                ok = label.endswith("-OK")
                self.assertEqual(g["result"], "EXPORT_CAPTURED" if ok else "EXPORT_OUTPUT_MISMATCH", g)
                self.assertEqual(c["outcome"], "PASS" if ok else "INVALID", c)
                if not ok:
                    self.assertTrue(any(p.startswith("EXPORT_BATCH_LOG_UNREADABLE") and "DONE names the clip" in p for p in c["problems"]), c)

    def test_reader_hardening_1_r1_sol_r2_b1_the_job_refuses_a_frame_number_the_writer_cannot_print(self) -> None:
        """sol r2 B1 on the Bachelor caller (the job embeds Get-DvBatchExportBindingProblems and $script:ExportCdngFrameLeaf): 480 frames found on disk named
        view-0_<7 digits>.dng (overpadded), or past UINT32_MAX ending view-0_9999999999.dng, under DONE view-0 exported=480. EXPORT_OUTPUT_MISMATCH at the job and
        INVALID centrally on the same endpoints. PIN: the 480 frames up to 4294967295 and the six-digit run read EXPORT_CAPTURED / PASS."""
        d480 = ["[BATCH] DONE view-0 exported=480 skipped=0 elapsed=60.0"]
        rows = [("SOL-R2-B1-OVERPAD", "cdng-lossless", 480, d480, [f"view-0_{k:07d}.dng" for k in range(480)]),
                ("SOL-R2-B1-OVERFLOW", "cdng-lossless", 480, d480, [f"view-0_{4294967296 + k}.dng" for k in range(479)] + ["view-0_9999999999.dng"]),
                ("PIN-UINT32-MAX-OK", "cdng-lossless", 480, d480, [f"view-0_{4294967295 - 479 + k}.dng" for k in range(480)]),
                ("PIN-SIX-OK", "cdng-lossless", 480, d480, [f"view-0_{k:06d}.dng" for k in range(480)])]
        got = self.run_job_slice(rows)
        self.assertEqual(len(got), len(rows), got)
        central = []
        for label, _, n, lines, leaves in rows:
            m = json.loads(output_manifest(n))
            m["first"], m["last"] = {"name": leaves[0], "bytes": 1000, "sha256": "1" * 64}, {"name": leaves[-1], "bytes": 1000, "sha256": "2" * 64}
            central.append(cdng_case(maxFrames=n, profile=cdng_profile(n), batch="[BATCH] Start\n" + "\n".join(lines) + "\n", manifest=json.dumps(m),
                                     criteria=[{"metric": "framesExported", "op": "eq", "value": n}]))
        proc, cgot = evidence_cases(central)
        self.assertIsNotNone(cgot, proc.stdout[-3000:] + proc.stderr[-3000:])
        self.assertEqual(len(cgot), len(rows), cgot)
        for (label, *_, leaves), g, c in zip(rows, got, cgot):
            with self.subTest(row=label):
                ok = label.endswith("-OK")
                self.assertEqual(g["result"], "EXPORT_CAPTURED" if ok else "EXPORT_OUTPUT_MISMATCH", g)
                self.assertEqual(c["outcome"], "PASS" if ok else "INVALID", c)
                if not ok:
                    self.assertTrue(any(p.startswith("EXPORT_BATCH_LOG_UNREADABLE") and f"'{leaves[0]}'" in p and f"'{leaves[-1]}'" in p for p in c["problems"]), c)

    def test_reader_hardening_1_r1_sol_r2_b2_pin_the_job_checks_the_shared_bindings_only(self) -> None:
        """sol r2 B2 (PIN, documents the gap; repro verbatim): a one-frame ProRes capture whose RENDER_START declares scaled=true, with matching verification and
        .mov, and a timing log complete but for export_scale, reads INVALID / EXPORT_PROFILE_ABSENT centrally and EXPORT_CAPTURED (exit 0) at the job; so does the
        cutIn=2 cutOut=2 declaration over timing on frame 0 (central EXPORT_STAGE_WINDOW_MISMATCH). The job holds the SHARED bindings only; the receipt stays INVALID
        by the central re-derivation (Invoke-VenueLeg.ps1). If the job ever checks these, this pin flips and docs/dual-venue-evidence.md is updated with it."""
        S, V = self.t4_start(), self.t4_verified()
        D = "[BATCH] DONE view-0 exported=1 skipped=0 elapsed=1.0"
        rows = [("SOL-R2-B2-NO-SCALE", [S, V, D], piped_stage_log(1), "EXPORT_PROFILE_ABSENT", "export_scale"),
                ("SOL-R2-B2-SHIFTED-WINDOW", [S.replace("cutIn=1 cutOut=1", "cutIn=2 cutOut=2"), V, D], piped_stage_log(1, scale_ms=6.0), "EXPORT_STAGE_WINDOW_MISMATCH", "cutIn=2 cutOut=2"),
                ("CTL-PRORES-OK", [S, V, D], piped_stage_log(1, scale_ms=6.0), None, None)]
        got = self.run_job_slice([(label, "prores", 1, lines, ["view-0.mov"]) for label, lines, *_ in rows], stages=[st for _, _, st, *_ in rows])
        proc, central = evidence_cases([prores_case(maxFrames=1, dualIsoExpected=True, stage=st, batch="[BATCH] Start\n" + "\n".join(lines) + "\n", criteria=[],
                                                    manifest=output_manifest(1, "mov")) for _, lines, st, *_ in rows])
        self.assertIsNotNone(central, proc.stdout[-3000:] + proc.stderr[-3000:])
        self.assertEqual((len(got), len(central)), (len(rows), len(rows)), (got, central))
        for (label, _, _, code, needle), g, c in zip(rows, got, central):
            with self.subTest(row=label):
                self.assertEqual(g["result"], "EXPORT_CAPTURED", g)
                if code is None:
                    self.assertEqual(c["outcome"], "PASS", c)
                else:
                    self.assertEqual(c["outcome"], "INVALID", c)
                    self.assertTrue(any(p.startswith(code) and needle in p for p in c["problems"]), c)

    @staticmethod
    def t4_start() -> str:
        return ("[BATCH] RENDER_START view-0 codec=prores container=mov source=1920x1080 output=1920x1440 scaled=true fps=24 frames=1 cutIn=1 cutOut=1 "
                "out=view-0.mov")

    @staticmethod
    def t4_verified() -> str:
        return ("[BATCH] RENDER_VERIFIED view-0 decoded_frames=1 decoded_duration=0.042 decoded_frame_bytes=1 dimensions=1920x1440 bytes=9 "
                "container_probe=C:/kit/ffprobe.exe probe_source=ffprobe-json codec=prores container=mov sar=1:1 dar=4:3")

    def test_the_app_never_inherits_the_venue_agents_mlvapp_environment(self) -> None:
        """adversary r2 A1 (on c3768da1): the export child inherited the agent's environment, so MLVAPP_GPU_EXPORT=1 on a CUDA venue made the 'cpu' leg a GPU
        export under a cpu label. Every inherited MLVAPP_* variable is removed from the child's environment BEFORE the job sets its own (the profiler pair, the
        stage-timing pair), and the names removed are published in the summary."""
        proc = run_pwsh(["-Command", f"$d = & '{EXPORT_JOB}' -DescribeTemplate; $d.template"])
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        template = proc.stdout
        scrub = template.find("$psi.Environment.Keys")
        first_set = template.find("$psi.Environment['MLVAPP_")
        self.assertGreater(scrub, 0, "no scrub of the inherited environment")
        self.assertGreater(first_set, scrub, "the scrub must precede the job's own MLVAPP_* settings")
        self.assertIn("-like 'MLVAPP_*'", template[scrub - 200:scrub + 300])
        self.assertIn("Environment.Remove", template[scrub:first_set])
        self.assertIn("mlvappEnvScrubbed", template)

    def test_the_quiescence_record_carries_the_names_the_leg_batch_reads(self) -> None:
        """r2: the leg batch reads cpuQuiescence.timeMeanPercent from summary.json (VenueChain.psm1 Get-VenueLegPreLoadMean, the playback job's name); an export
        summary that spells it cpuTimeMean reads UNKNOWN and every leg is QUIET_PRELOAD_UNKNOWN, never counted."""
        proc = run_pwsh(["-Command", f"$d = & '{EXPORT_JOB}' -DescribeTemplate; $d.template"])
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        template = proc.stdout
        for field in ("utilitySamples", "utilityMeanPercent", "timeSamples", "timeMeanPercent", "timeUnknown", "thresholdPercent", "pass"):
            self.assertTrue(re.search(rf"\b{field}\s*=", template), field)
        for old in ("cpuTimeMean = $avgTime", "cpuUtilityMean = $avgUtility", "cpuTimeSamples = $cpuTimeSamples", "cpuTimeUnknown = $cpuTimeUnknown",
                    "cpuThresholdPercent = $cpuThresholdPercent"):
            self.assertFalse(old in template, f"the export quiescence record must use the playback summary's field names, not {old}")

    def test_the_leg_batch_finds_the_export_summary_where_the_export_job_publishes_it(self) -> None:
        """r3 (venue proof 2026-11-17, receipt 638671c5): the export ran (480 frames) and its summary carried cpuQuiescence.timeMeanPercent=8.5, yet the leg read
        preLoadMean=UNKNOWN / QUIET_PRELOAD_UNKNOWN. A playback leg's summary.json is <evidence>\\<receiptId>\\summary.json; the export evidence is published under
        <evidence>\\<receiptId>\\export\\summary.json, and Get-VenueLegPreLoadMean looked only at the first. Both readers (the module's and the chain driver's
        own copy, which now delegates) read either layout; a malformed or field-less summary is still $null, never 0."""
        mod = DV / "VenueChain.psm1"
        with tempfile.TemporaryDirectory() as d:
            root = Path(d) / "receipts"
            ev = Path(d) / "evidence"
            cases = {"play-1": ("", 7.25), "exp-1": ("export", 8.5), "bad-1": ("export", None), "none-1": (None, None)}
            for rid, (sub, mean) in cases.items():
                receipt = root / CARD / "leg-x" / "bachelor" / f"{rid}.json"
                receipt.parent.mkdir(parents=True, exist_ok=True)
                receipt.write_text("{}", encoding="utf-8")
                if sub is None:
                    continue
                folder = ev / rid / sub if sub else ev / rid
                folder.mkdir(parents=True, exist_ok=True)
                body = {"cpuQuiescence": {"timeMeanPercent": mean}} if mean is not None else {"cpuQuiescence": {"cpuTimeMean": 3.0}}
                (folder / "summary.json").write_text(json.dumps(body), encoding="utf-8")
            script = (f"Import-Module '{mod}' -Force -DisableNameChecking; $r = [ordered]@{{}}; "
                      + "".join(f"$r['{rid}'] = Get-VenueLegPreLoadMean -ReceiptPath '{root / CARD / 'leg-x' / 'bachelor' / (rid + '.json')}'; " for rid in cases)
                      + "$r | ConvertTo-Json -Compress")
            proc = run_pwsh(["-Command", script])
            self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
            got = json.loads(proc.stdout)
        self.assertEqual(got["play-1"], 7.25, "the playback layout must keep working")
        self.assertEqual(got["exp-1"], 8.5, "the export layout (<evidence>\\<id>\\export\\summary.json) must be read")
        self.assertIsNone(got["bad-1"], "a summary without timeMeanPercent is UNKNOWN, never 0")
        self.assertIsNone(got["none-1"])

    def test_the_chain_driver_does_not_keep_its_own_copy_of_the_preload_reader(self) -> None:
        """r3: Invoke-VenueChain.ps1 carried a second copy of the same reader, with the same wrong path. It uses the module's one function.
        (BACHELOR-QUIET-PRELOAD-UNKNOWN-1 r2: that is now Get-VenueLegPreLoadSample, read once per leg; the chain's own wrapper is gone.)"""
        text = (DV / "Invoke-VenueChain.ps1").read_text(encoding="utf-8")
        self.assertNotIn("function Get-LegPreLoadMean", text)
        self.assertEqual(text.count("$preLoadSample = Get-VenueLegPreLoadSample -ReceiptPath $receipt -ExpectReceiptSha256 $receiptSha -ReadTimeoutSec 20.0 -CallDeadlineUtc $deadline"), 1)
        self.assertNotIn("evidence') ([IO.Path]::GetFileNameWithoutExtension", text, "a second copy of the summary path is how the two drifted")

    def test_the_time_budget_fits_the_shipped_legs_and_long_windows(self) -> None:
        """adversary r1 A1: the export's budget is identity read + the app's re-read + the export wait; the shipped M16-1243 legs (two parts, 3.4 GB,
        480 frames) and a 1000-frame window generate, and the job timeout holds every allowance."""
        m1243 = 2221399552 + 1174057472
        for frames in (480, 360, 1000, 4000):
            with self.subTest(frames=frames):
                proc = run_pwsh(["-Command", f"& '{EXPORT_JOB}' -DescribeTimeBudgetBytes {m1243} -MaxFrames {frames} | ConvertTo-Json -Compress"])
                self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
                b = json.loads(proc.stdout)
                self.assertGreaterEqual(b["exportTimeoutSec"], max(900, 4 * frames))
                self.assertGreaterEqual(b["jobTimeoutSec"], b["identityReadSec"] + b["exportTimeoutSec"])

    def test_r7_a4_a_window_whose_budget_passes_the_agent_cap_is_refused_typed_before_the_runner_sees_it(self) -> None:
        """adversary r6 A4 (and r5 A3): maxFrames=20000 on the 3.4 GB clip gave jobTimeoutSec 87144; the runner adds 120 and submits 87264, UmRunDrop refuses past 86400
        (UMRUN_JOB_TIMEOUT_INVALID) and the leg ended UNRESOLVED after a lease was spent. The generator now refuses a budget whose submitted timeout passes the cap, with
        a typed reason, and never lets an int cast of an out-of-range figure throw."""
        m1243 = 2221399552 + 1174057472
        for frames, bytes_, ok in ((4000, m1243, True), (19000, m1243, True), (20000, m1243, False), (100000, m1243, False), (480, 1099511627776, False)):
            with self.subTest(frames=frames, clipBytes=bytes_):
                proc = run_pwsh(["-Command", f"try {{ & '{EXPORT_JOB}' -DescribeTimeBudgetBytes {bytes_} -MaxFrames {frames} -ErrorAction Stop | ConvertTo-Json -Compress }} catch {{ 'REFUSED ' + $_.Exception.Message }}"])
                self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
                if ok:
                    b = json.loads(proc.stdout)
                    self.assertLessEqual(b["jobTimeoutSec"] + 120, 86400, b)
                else:
                    self.assertTrue(proc.stdout.startswith("REFUSED DUAL_VENUE_EXPORT_TIME_BUDGET_EXCEEDED"), proc.stdout + proc.stderr)

    def test_r8_a3_the_preflight_budget_mode_needs_no_receipt_build_or_output_and_stops_before_them(self) -> None:
        """adversary r7 A3: the lease batch asks the generator for the job budget BEFORE any lease, so -PreflightBudgetOnly takes only the clip, format and window. It must not
        ask for the receipt / build / out file (those are the leg's, written after the lease), and its return must come before anything reads them (git, the receipt)."""
        text = EXPORT_JOB.read_text(encoding="utf-8")
        self.assertIn("[switch]$PreflightBudgetOnly", text)
        gate = text.index("if ($PreflightBudgetOnly) {\n    if ($MaxFrames")
        self.assertLess(gate, text.index("& git -C $RepoRoot cat-file"), "the preflight returns before git is asked")
        self.assertLess(gate, text.index("$receiptBytes = [IO.File]::ReadAllBytes((Resolve-Path -LiteralPath $ReceiptPath"), "and before the receipt is read")
        self.assertLess(gate, text.index("$timeBudget = Get-ExportJobTimeBudget -ClipBytes $clipBytes"), "the generation below makes the SAME budget call")
        self.assertIn("Get-ExportJobTimeBudget -ClipBytes $preflightBytes -Frames $MaxFrames", text, "and the preflight asks that SAME function")
        proc = run_pwsh(["-File", str(EXPORT_JOB), "-PreflightBudgetOnly", "-ClipId", "M16-1243", "-Format", "prores", "-MaxFrames", "20000"])
        out = proc.stdout + proc.stderr
        for absent in ("DUAL_VENUE_EXPORT_ARG_MISSING", "DUAL_VENUE_EXPORT_RECEIPT_ABSENT"):
            self.assertNotIn(absent, out, "the preflight mode never asks for the leg's own arguments")

    def test_r8_a2_a_timeout_whose_kill_is_not_confirmed_is_its_own_typed_invalid_token(self) -> None:
        """adversary r7 pass A2: Kill($true) and Kill() errors were swallowed and the 30 s wait's result discarded, so an unkillable export tree published an ordinary
        EXPORT_TIMEOUT (a FAIL claim about the product) after reading and deleting output a live process still held. The job now types it EXPORT_KILL_UNCONFIRMED (exit 48),
        which the runner reads as INVALID, never PASS or FAIL."""
        text = EXPORT_JOB.read_text(encoding="utf-8")
        self.assertIn("$killConfirmed = $true", text)
        wait = text.index("if (-not $app.WaitForExit(30000)) { $killConfirmed = $false }")
        self.assertIn("catch { $killConfirmed = $false", text[text.index("try { $app.Kill($true) }"):wait])
        self.assertIn("if ($timedOut -and -not $killConfirmed) { 'EXPORT_KILL_UNCONFIRMED' }", text)
        self.assertIn("EXPORT_KILL_UNCONFIRMED = 48", text)
        self.assertIn("killConfirmed = $killConfirmed", text, "the summary records whether the tree was confirmed dead")
        # (pass 10 A3) a log or stage record a survivor holds is read and copied best effort, so no file access can cost the typed terminal
        self.assertIn("$logText = try { if (Test-Path -LiteralPath $batchLog -PathType Leaf) { [IO.File]::ReadAllText($batchLog) } else { '' } } catch {", text)
        self.assertIn("try { if (Test-Path -LiteralPath $batchLog -PathType Leaf) { [void](Publish-AttrCudaFileCopy -Source $batchLog", text)
        self.assertIn("try { if (Test-Path -LiteralPath $stageEvidence -PathType Leaf) { [void](Publish-AttrCudaFileCopy -Source $stageEvidence", text)
        self.assertLess(text.index("$killConfirmed = $true"), text.index("$manifest.deleted = $(try { Remove-ExportOutput }"), "the kill is settled before any output is read or deleted")
        proc, got = run_pwsh_json("$e = [pscustomobject]@{ metrics = [pscustomobject]@{}; stages = $null; problems = @(); classMismatch = $false; classDetail = $null }\n"
                                  "[ordered]@{ unconfirmed = (Get-DvExportOutcome -ResultToken 'EXPORT_KILL_UNCONFIRMED' -ExitCode 48 -Evidence $e -Criteria @()).outcome; "
                                  "timeout = (Get-DvExportOutcome -ResultToken 'EXPORT_TIMEOUT' -ExitCode 40 -Evidence $e -Criteria @()).outcome } | ConvertTo-Json -Compress")
        self.assertEqual(got, {"unconfirmed": "INVALID", "timeout": "FAIL"}, proc.stdout + proc.stderr)

    def test_r11_adversary_a3_the_stage_record_size_read_cannot_cost_the_typed_kill_terminal(self) -> None:
        """adversary r11 A3: after an unconfirmed kill the stage record can be removed or locked between Test-Path and Get-Item; that unguarded read threw into the finally and bypassed
        EXPORT_KILL_UNCONFIRMED, the summary and exit 48. The read is best effort like every other file access on that path."""
        text = EXPORT_JOB.read_text(encoding="utf-8")
        self.assertNotIn("$stagePresent = (Test-Path -LiteralPath $stageEvidence -PathType Leaf) -and ((Get-Item -LiteralPath $stageEvidence).Length -gt 0)", text)
        self.assertRegex(text, r"\$stagePresent = try \{ \(Test-Path -LiteralPath \$stageEvidence -PathType Leaf\) -and \(\(Get-Item -LiteralPath \$stageEvidence -ErrorAction Stop\)\.Length -gt 0\) \} catch \{")
        self.assertLess(text.index("$stagePresent = try {"), text.index("$result = $(if ($timedOut -and -not $killConfirmed)"), "the read is settled before the result is typed")

    def test_r13_adversary_a3_the_evidence_writes_cannot_cost_the_typed_kill_terminal(self) -> None:
        """adversary r13 A3: after an unconfirmed kill a survivor may hold output-manifest.json or summary.json without sharing; the unguarded Save-Json / Write-ExportSummary threw through
        the finally before RESULT=EXPORT_KILL_UNCONFIRMED and exit 48. On that terminal both writes are best effort; on every other terminal they stay fatal."""
        text = EXPORT_JOB.read_text(encoding="utf-8")
        self.assertIn("$evidenceBestEffort = ($timedOut -and -not $killConfirmed)", text)
        self.assertRegex(text, r"try \{ Save-Json \$manifest \(Join-Path \$Pub 'output-manifest\.json'\) \} catch \{ if \(-not \$evidenceBestEffort\) \{ throw \}")
        self.assertRegex(text, r"\} catch \{ if \(-not \$evidenceBestEffort\) \{ throw \}; Write-JobTrace \"step export summary write error=")
        tail = text[text.index("$evidenceBestEffort = "):]
        self.assertLess(tail.index("Write-ExportSummary $result"), tail.index('Write-Output "RESULT=$result'), "the summary write is settled before the RESULT line")
        self.assertNotRegex(text, r"(?m)^    Save-Json \$manifest \(Join-Path \$Pub 'output-manifest\.json'\)\s*$")

    def test_every_schema_valid_quiescence_threshold_binds(self) -> None:
        """adversary r1 A5: the schema admits any threshold in (0, 100]; the generator binds each one (0.05 was refused by ValidateRange(0.1, 100))."""
        for value, ok in (("0.05", True), ("100", True), ("0", False), ("100.5", False)):
            with self.subTest(value=value):
                proc = run_pwsh(["-Command", f"try {{ & '{EXPORT_JOB}' -DescribeTemplate -CpuQuiescenceThresholdPercent {value} -ErrorAction Stop | Out-Null; 'BOUND' }} catch {{ 'REFUSED' }}"])
                self.assertEqual("BOUND" in proc.stdout, ok, proc.stdout + proc.stderr)
                self.assertEqual("REFUSED" in proc.stdout, not ok, proc.stdout + proc.stderr)

    def test_the_emitted_job_parses_with_every_token_substituted(self) -> None:
        proc = run_pwsh(["-Command", f"$d = & '{EXPORT_JOB}' -DescribeTemplate\n"
                         "$t = [regex]::Replace($d.template, '__(?:MAX_FRAMES|PLAY_SECONDS|EXPORT_TIMEOUT_SEC|CPU_QUIESCENCE_THRESHOLD_PERCENT)__', '20')\n"
                         "$t = $t.Replace('__DUAL_ISO_EXPECTED__', '$true').Replace('__EMBEDDED_FUNCTIONS__', '').Replace('__SHARED_FUNCTIONS__', '')\n"
                         "$t = [regex]::Replace($t, '__[A-Z0-9_]+__', 'x')\n"
                         "$errs = $null; [void][System.Management.Automation.Language.Parser]::ParseInput($t, [ref]$null, [ref]$errs)\n"
                         "[ordered]@{ errors = @($errs | ForEach-Object { $_.Message }); unresolved = @($d.unresolved); shared = @($d.shared) } | ConvertTo-Json -Compress"])
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        got = json.loads(proc.stdout)
        self.assertEqual(got["errors"], [], got)
        self.assertEqual(sorted(got["shared"]), sorted(["Assert-UnderMlvTmp", "Save-Json", "Write-JobTrace", "Get-Sha", "Get-Mean"]))

    def test_the_generator_refuses_a_non_cpu_backend_and_a_bad_format(self) -> None:
        with tempfile.TemporaryDirectory() as d:
            out = Path(d) / "j.job.ps1"
            for flag, value in (("-Backend", "cuda"), ("-Format", "h264")):
                args = ["-File", str(EXPORT_JOB), "-SourceCommit", "e" * 40, "-BuildManifestSha256", "ab" * 32, "-ClipId", "M16-1243", "-Venue", "bachelor",
                        "-Backend", "cpu", "-Format", "prores", "-MaxFrames", "480", "-ReceiptPath", str(out), "-PlaySeconds", "20", "-OutFile", str(out)]
                args[args.index(flag) + 1] = value
                proc = run_pwsh(args)
                self.assertNotEqual(proc.returncode, 0, flag)
                self.assertIn(flag.lstrip("-"), proc.stdout + proc.stderr)
                self.assertFalse(out.exists())

    def test_r20_a2_a_receipt_file_that_is_not_the_committed_bytes_is_refused_before_any_job_is_written(self) -> None:
        """r20 (adversary pass 24 A2 on 9b8c4753): a receipt file replaced after the leg wrote it (here: other bytes than the spec's receiptSha256) is refused typed,
        DUAL_VENUE_EXPORT_RECEIPT_CHANGED, before git or the job text (and after the preflight's return, r8 A3); the generator refuses to run without the expected hash.
        The check is the generator's own top-level block, lifted from its AST and run on the replaced file (the owner clip it resolves first is not on a CI host)."""
        committed = leg(EXPORT_LEGS[0])["export"]["receiptSha256"]
        text = EXPORT_JOB.read_text(encoding="utf-8")
        self.assertLess(text.index("if ($PreflightBudgetOnly) {\n    if ($MaxFrames"), text.index("DUAL_VENUE_EXPORT_RECEIPT_CHANGED the batch receipt"))
        self.assertLess(text.index("DUAL_VENUE_EXPORT_RECEIPT_CHANGED the batch receipt"), text.index("& git -C $RepoRoot cat-file"))
        with tempfile.TemporaryDirectory() as d:
            out = Path(d) / "j.job.ps1"
            receipt = Path(d) / "replaced.marxml"
            receipt.write_bytes(b"<receipt>replacement bytes</receipt>")
            actual = hashlib.sha256(receipt.read_bytes()).hexdigest()
            self.assertNotEqual(actual, committed)
            lift = ("$ast = [System.Management.Automation.Language.Parser]::ParseFile('" + str(EXPORT_JOB) + "', [ref]$null, [ref]$null)\n"
                    "$blocks = @($ast.EndBlock.Statements | Where-Object { $_ -is [System.Management.Automation.Language.IfStatementAst] -and $_.Extent.Text.Contains('DUAL_VENUE_EXPORT_RECEIPT_CHANGED') })\n"
                    "if ($blocks.Count -ne 1) { 'BLOCKS ' + $blocks.Count; exit 0 }\n"
                    "$PreflightBudgetOnly = $false; $ReceiptPath = '" + str(receipt) + "'; $ExpectReceiptSha256 = $args[0]\n"
                    "try { . ([scriptblock]::Create($blocks[0].Extent.Text)); 'ACCEPTED ' + $receiptSha256 } catch { 'REFUSED ' + $_.Exception.Message }\n")
            lifter = Path(d) / "lift.ps1"
            lifter.write_text(lift, encoding="utf-8")
            for expect, want in ((committed, "REFUSED DUAL_VENUE_EXPORT_RECEIPT_CHANGED"), (actual, "ACCEPTED " + actual)):
                with self.subTest(expect=expect):
                    proc = run_pwsh(["-File", str(lifter), expect])
                    self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
                    self.assertTrue(proc.stdout.strip().startswith(want), proc.stdout + proc.stderr)
            proc = run_pwsh(["-File", str(EXPORT_JOB), "-SourceCommit", "e" * 40, "-BuildManifestSha256", "ab" * 32, "-ClipId", "M16-1243", "-Venue", "bachelor",
                             "-Backend", "cpu", "-Format", "prores", "-MaxFrames", "480", "-ReceiptPath", str(receipt), "-PlaySeconds", "20", "-OutFile", str(out)])
            self.assertNotEqual(proc.returncode, 0, proc.stdout + proc.stderr)
            self.assertIn("DUAL_VENUE_EXPORT_ARG_MISSING -ExpectReceiptSha256", proc.stdout + proc.stderr)
            self.assertFalse(out.exists())


ARTIFACTS_MODULE = ROOT / "tools" / "profiling" / "bachelor" / "AttrCudaArtifacts.psm1"
# VENUE-LEASE-BATCH-TIMEDOUT-KILLCONFIRMED-1: Invoke-VenueBoundedProcess proves a kill from its job object when it has one, and falls back to the process-listing proof (the snapshot and
# Wait-AttrCudaProcessTreeGone) when the job is unavailable. A case that injects a listing failure and asserts its fail-closed result runs on that fallback: this line (after `$m = Import-Module
# ... -PassThru`) marks the job type unavailable in that process, exactly as a failed compile does. The job path's own cases are in test_venue_lease_batch.BoundedProcessKillConfirmedTests.
LISTING_PROOF_ONLY = "& $m { $script:VenueBoundedJobType = $false }\n"
# A root pwsh that starts one child pwsh (its pid goes to the file) and then sleeps: a two-process tree, no app, no clip.
TREE_ROOT_COMMAND = ("$c = Start-Process -FilePath (Get-Process -Id $PID).Path -ArgumentList '-NoProfile','-Command','Start-Sleep 90' -NoNewWindow -PassThru; "
                     "Set-Content -LiteralPath '{pid_file}' -Value ('' + $c.Id + ' ' + $c.StartTime.ToFileTimeUtc()); Start-Sleep 90")


# A1-CLOCK-FREE-ANCESTRY-1 r2 (B1): the real two-process tree still runs, but the process LISTING the job's block and the wait read is injected, so the verdict never depends on the host's
# unrelated process churn. The proof is not widened: the module's own Get-CimInstance Win32_Process scan is shadowed by a global function that returns the real rows filtered to (a) every
# row of the FIRST call (the listing before the root starts: same pid and stamp) and (b) the processes that descend from this harness (the root and its child), so a process another lane
# starts on a busy host (unproven, hence fail closed in production) is simply not part of the fixture's world. A survivor of the tree stays in it, so the survivor test is unchanged.
# CI-FLAKE-REAL-ROOT-REUSED-PARENT-PID-1: $global:fixtureLast keeps the rows of the last scan (the one a stop's verdict came from), Get-FixtureKillTrialRows gives each pid a stop named
# its row there and in the first scan (fixtureFirst), and Add-FixtureOlderChildren is the seam for a root that got a number four older processes still name as their parent: they join the
# listing taken before the root ($Baseline, the table the helper made of it, fixtureBase and fixtureFirst) and every later scan. $global:fixtureOld is empty unless a test calls it.
# r4 (pass r3b A3): rows that never go hold a wait to the end of its window, where one slow listing reads as late. So under that seam, once the wait has begun (fixtureInWait: after the
# kill), the first listing that shows the tree as it will stay is kept and every later one answers with it, with no process query. As it will stay: after a tree kill nothing new since
# the baseline is listed; after a root-only kill (ChildLives) what is new is listed and still running. A listing from before the kill is never kept.
PROCESS_LISTING_FIXTURE = KILL_TRIAL_ROWS_PS + (
    "$global:fixtureBase = $null; $global:fixtureHarnessPid = $PID; $global:fixtureScans = 0; $global:fixtureKept = @{}; $global:fixtureOld = @(); $global:fixtureLast = @(); $global:fixtureFirst = @()\n"
    "$global:fixtureInWait = $false; $global:fixtureChildLives = $false; $global:fixtureReplay = $null\n"
    "function global:Get-FixtureKillTrialRows($Pids) { Get-KillTrialRows $Pids $global:fixtureLast $global:fixtureFirst }\n"
    "function global:Add-FixtureOlderChildren($RootId, $Baseline, $ChildLives) {\n"
    "    $global:fixtureChildLives = [bool]$ChildLives\n"
    "    $at = [datetime]::UtcNow.Date.AddDays(-1)\n"
    "    $global:fixtureOld = @(" + ", ".join(map(str, OLDER_CHILD_PIDS)) + " | ForEach-Object { [pscustomobject]@{ ProcessId = $_; ParentProcessId = $RootId; CreationDate = $at; Name = 'older.exe' } })\n"
    "    foreach ($o in $global:fixtureOld) { $Baseline[[int64]$o.ProcessId] = [int64[]]@($at.Ticks, [int64]$RootId); $global:fixtureBase[[int64]$o.ProcessId] = $at.Ticks }\n"
    "    $global:fixtureFirst += $global:fixtureOld\n"
    "}\n"
    "function global:Get-CimInstance {\n"
    "    [CmdletBinding()] param([string]$ClassName, [string[]]$Property, [uint32]$OperationTimeoutSec)\n"
    "    if ($ClassName -eq 'Win32_Process' -and $null -ne $global:fixtureReplay) { $global:fixtureScans++; return $global:fixtureReplay }\n"
    "    $all = @(CimCmdlets\\Get-CimInstance @PSBoundParameters)\n"
    "    if ($ClassName -ne 'Win32_Process') { return $all }\n"
    "    $all += $global:fixtureOld\n"
    "    $global:fixtureScans++\n"
    "    if ($null -eq $global:fixtureBase) {\n"
    "        $global:fixtureBase = @{}; $global:fixtureFirst = $all\n"
    # sol r2 A7: a row with no readable stamp (or pid) is kept out of the fixture's identity tables instead of throwing in the filter\n"
    "        foreach ($r in $all) { if ($null -ne $r.ProcessId -and $null -ne $r.CreationDate) { $global:fixtureBase[[int64]$r.ProcessId] = ([datetime]$r.CreationDate).ToUniversalTime().Ticks } }\n"
    "        return $all\n"
    "    }\n"
    "    $kids = @{}\n"
    "    foreach ($r in $all) { $k = [int64]$r.ParentProcessId; if (-not $kids.ContainsKey($k)) { $kids[$k] = [System.Collections.Generic.List[object]]::new() }; $kids[$k].Add($r) }\n"
    # a descendant stays part of the fixture's world once seen (an orphan whose parent exited is still the harness's process), by pid AND stamp
    "    $stamp = @{}; foreach ($r in $all) { if ($null -ne $r.ProcessId -and $null -ne $r.CreationDate) { $stamp[[int64]$r.ProcessId] = ([datetime]$r.CreationDate).ToUniversalTime().Ticks } }\n"
    "    $queue = [System.Collections.Generic.Queue[int64]]::new(); $queue.Enqueue([int64]$global:fixtureHarnessPid)\n"
    "    foreach ($kp in @($global:fixtureKept.Keys)) { if ($stamp.ContainsKey($kp) -and $stamp[$kp] -eq $global:fixtureKept[$kp]) { $queue.Enqueue($kp) } }\n"
    "    while ($queue.Count -gt 0) { $p = $queue.Dequeue(); if ($kids.ContainsKey($p)) { foreach ($c in $kids[$p]) { $cid = [int64]$c.ProcessId; if (-not $global:fixtureKept.ContainsKey($cid) -or $global:fixtureKept[$cid] -ne $stamp[$cid]) { $global:fixtureKept[$cid] = $stamp[$cid]; $queue.Enqueue($cid) } } } }\n"
    "    $global:fixtureLast = @(foreach ($r in $all) { $id = [int64]$r.ProcessId; $t = $stamp[$id]; if (($global:fixtureKept.ContainsKey($id) -and $global:fixtureKept[$id] -eq $t) -or ($global:fixtureBase.ContainsKey($id) -and $global:fixtureBase[$id] -eq $t)) { $r } })\n"
    "    if ($global:fixtureInWait -and $global:fixtureOld.Count) {\n"
    "        $new = @($global:fixtureLast | Where-Object { $id = [int64]$_.ProcessId; -not ($global:fixtureBase.ContainsKey($id) -and $global:fixtureBase[$id] -eq $stamp[$id]) })\n"
    "        $gone = @($new | Where-Object { -not (Test-ListedProcessRuns $_.ProcessId $stamp[[int64]$_.ProcessId]) })\n"
    "        if ($gone.Count -eq 0 -and ($new.Count -gt 0) -eq $global:fixtureChildLives) { $global:fixtureReplay = $global:fixtureLast }\n"
    "    }\n"
    "    $global:fixtureLast\n"
    "}\n")


def fixture_kill_trial(got: dict, faults: list[str]) -> KillTrial:
    """One real root stopped through Wait-AttrCudaProcessTreeGone under PROCESS_LISTING_FIXTURE, for first_valid_trial: got["named"] is Get-FixtureKillTrialRows of the wait's survivors and
    got["treeError"] its error. Only the error 'survivors' leaves them as the one reason (adversary d473eecb-A1)."""
    if got["treeError"] != "survivors":
        faults = [*faults, f"the tree wait ended on {got['treeError']}"]
    return KillTrial(survivors_from(got["named"]), "; ".join(faults), got)


@requires_windows_pwsh
class ExportKillDescendantConfirmTests(unittest.TestCase):
    """EXPORT-KILL-DESCENDANT-CONFIRM-1 (adversary pass 26 A1 on 559536d7, split from EXPORT-VENUE-LEG-1 r20). Kill($true) may return, and the root's wait read true,
    while a descendant (ffmpeg under a ProRes export) is still alive: the .NET contract allows it. The kill was confirmed by the root alone, so the job inspected output
    a live process held and typed EXPORT_TIMEOUT / 40. The descendants are now recorded before the kill (pid + creation time) and each must be seen gone, or the run is
    EXPORT_KILL_UNCONFIRMED / 48 and no output is enumerated. The survivor is simulated by turning the tree kill into a root-only kill in a copy of the code (the
    state the contract permits); no MLVApp, no clip."""

    def export_kill_block(self, survivor: bool, older_children: bool = False) -> dict:
        """Run the job's own export-wait-through-classification block (sliced from the generator's template) on a real two-process tree that times out."""
        src = EXPORT_JOB.read_text(encoding="utf-8")
        # A1-CLOCK-FREE-ANCESTRY-1 r1: the block starts at the listing of the processes alive BEFORE the root starts (it sits just ahead of the export stopwatch, so the scan is never timed)
        start = src.index("    $exportBaseline = $null\n    try { $exportBaseline = Get-AttrCudaProcessTreeSnapshot -BaselineOnly")
        self.assertLess(start, src.index("    $exportWatch = [Diagnostics.Stopwatch]::StartNew()\n"))
        end_anchor = src.index("    $exitFor = @{", start)
        end = src.index("\n", end_anchor) + 1
        block = src[start:end]
        if survivor:
            self.assertEqual(block.count("try { $app.Kill($true) }"), 1, "the survivor seam must apply")
            block = block.replace("try { $app.Kill($true) }", "try { $app.Kill() }")
        if older_children:
            for anchor, seam in (("    $app = [Diagnostics.Process]::Start($psi)\n",
                                  f"    $app = [Diagnostics.Process]::Start($psi)\n    Add-FixtureOlderChildren $app.Id $exportBaseline ${str(survivor).lower()}\n"),
                                 # rows that never go would hold the wait for its whole 15 s: 4 s hold the same verdict
                                 ("Wait-AttrCudaProcessTreeGone -Snapshot $exportTree -WaitMs 15000", "Wait-AttrCudaProcessTreeGone -Snapshot $exportTree -WaitMs 4000")):
                self.assertEqual(block.count(anchor), 1, f"the older-children seam must apply: {anchor}")
                block = block.replace(anchor, seam)
        with tempfile.TemporaryDirectory() as d:
            work = Path(d)
            out_dir = work / "out"
            out_dir.mkdir()
            (out_dir / "clip.mov").write_bytes(b"not a movie")
            pid_file = work / "child.pid"
            script = work / "run.ps1"
            script.write_text(
                "$ErrorActionPreference = 'Stop'\n"
                f"Import-Module '{ARTIFACTS_MODULE}' -Force -DisableNameChecking\n"
                + PROCESS_LISTING_FIXTURE +
                # r8 (merge of fork/master c6ec83ae): the sliced block now reads batch.log through the central reader's one line grammar and binding verdict
                # (ConvertFrom-DvBatchExportLog, Get-DvBatchExportBindingProblems; EXPORT-RENDER-PIPE-TIMING-2/-3). The job embeds that text from DualVenueRunner.psm1,
                # so the harness loads the same embedded text the generator describes (never a re-typed copy).
                f"$described = & '{EXPORT_JOB}' -DescribeTemplate; . ([scriptblock]::Create([string]$described.batchLineGrammar))\n"
                "$traceLines = [System.Collections.Generic.List[string]]::new()\n"
                "function Write-JobTrace([string]$Message) { $traceLines.Add($Message) }\n"
                # the block's own verdict on the kill and the root's wait, as it stands when the tree wait starts (a function reads its caller's $killConfirmed); the wait itself is the module's
                "function Wait-AttrCudaProcessTreeGone { $global:confirmedBeforeTree = $killConfirmed; $global:fixtureInWait = $true; AttrCudaArtifacts\\Wait-AttrCudaProcessTreeGone @args }\n"
                "function Get-AttrCudaFileSha256Blocks { param($Path, $TracePath, $Label) [pscustomobject]@{ sha256 = 'stub' } }\n"
                f"$Format = 'prores'; $MaxFrames = 24; $ExportTimeoutSec = 6; $outDir = '{out_dir}'\n"
                f"$batchLog = '{work / 'batch.log'}'; $profilePath = '{work / 'export-profile.json'}'; $stageLog = '{work / 'stage-timing.log'}'; $Trace = '{work / 'trace.txt'}'\n"
                "$psi = [Diagnostics.ProcessStartInfo]::new((Get-Process -Id $PID).Path)\n"
                f"foreach ($a in @('-NoProfile', '-Command', @'\n{TREE_ROOT_COMMAND.format(pid_file=pid_file)}\n'@)) {{ $psi.ArgumentList.Add($a) }}\n"
                "$psi.UseShellExecute = $false; $psi.CreateNoWindow = $true\n"
                f"$childPid = $null; function Test-FixtureChild($id) {{ if ($null -eq $id) {{ return $false }}; $ft = try {{ [int64]((Get-Content -LiteralPath '{pid_file}' -Raw).Trim() -split ' ')[1] }} catch {{ $null }}; $cp = Get-Process -Id $id -ErrorAction SilentlyContinue; ($null -ne $cp) -and ($null -ne $ft) -and ($cp.StartTime.ToFileTimeUtc() -eq $ft) }}\n"
                "try {\n" + block +
                f"    $childPid = try {{ [int]((Get-Content -LiteralPath '{pid_file}' -Raw).Trim() -split ' ')[0] }} catch {{ $null }}\n"
                "    $childAlive = Test-FixtureChild $childPid\n"
                "    $named = @(Get-FixtureKillTrialRows $exportTreeGone.survivors)\n"
                "    [ordered]@{ result = $result; exit = $exitFor[$result]; outputs = $outputs.Count; killConfirmed = $killConfirmed; childStarted = ($null -ne $childPid); childPid = $childPid;\n"
                "                childAlive = $childAlive; rootExited = $app.HasExited; confirmedBeforeTree = $global:confirmedBeforeTree; treeError = $exportTreeGone.error; named = $named; listingScans = $global:fixtureScans; trace = @($traceLines) } | ConvertTo-Json -Compress -Depth 4\n"
                "} finally {\n"
                f"    if ($null -eq $childPid) {{ $childPid = try {{ [int]((Get-Content -LiteralPath '{pid_file}' -Raw).Trim() -split ' ')[0] }} catch {{ $null }} }}\n"
                "    if (Test-FixtureChild $childPid) { Stop-Process -Id $childPid -Force -ErrorAction SilentlyContinue }\n"
                "    if ($null -ne $app -and -not $app.HasExited) { $app.Kill($true) }\n"
                "}\n", encoding="utf-8")
            proc = run_pwsh(["-File", str(script)], timeout=300)
            self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
            got = json.loads(proc.stdout.strip().splitlines()[-1])
            self.assertTrue(got["childStarted"], f"the tree had its descendant before the timeout: {got}")
            self.assertGreaterEqual(got["listingScans"], 3, f"the injected process listing served the baseline, the snapshot and the wait: {got}")
            return got

    def test_a_descendant_that_outlives_the_root_makes_the_kill_unconfirmed_and_no_output_is_read(self) -> None:
        got = self.export_kill_block(survivor=True)
        self.assertTrue(got["childAlive"], f"the seam left a live descendant after the root exited: {got}")
        self.assertEqual((got["result"], got["exit"]), ("EXPORT_KILL_UNCONFIRMED", 48), got)
        self.assertFalse(got["killConfirmed"], got)
        self.assertEqual(got["outputs"], 0, f"no output is enumerated while a descendant may hold it: {got}")
        self.assertTrue(any("survivors=" in line for line in got["trace"]), f"the survivor pids are traced: {got}")
        self.assert_fails_on_the_first_trial(got)

    @staticmethod
    def export_trial(got: dict) -> KillTrial:
        return fixture_kill_trial(got, [name for name, bad in (("the root did not exit", not got["rootExited"]), ("the root's own child is alive", got["childAlive"]),
                                                               ("the kill or the root's wait had already failed", got["confirmedBeforeTree"] is not True)) if bad])

    def assert_fails_on_the_first_trial(self, got: dict) -> None:
        """A kill that left the root's real child is no void trial: it fails at once, and the message names the child."""
        ran: list[int] = []
        with self.assertRaises(AssertionError) as failed:
            first_valid_trial(lambda number: ran.append(number) or self.export_trial(got))
        self.assertEqual(ran, [1], "no second trial")
        self.assertRegex(str(failed.exception), rf"pid={got['childPid']} name=[^\n]*? parent=\d+ created=\S+Z in-the-listing-before-the-root=no\b")

    def test_a_child_whose_name_is_missing_or_in_another_case_still_fails_on_the_first_trial(self) -> None:
        """Sol r1 B1: the name is for the message only."""
        for name in (None, "PWSH.EXE"):
            child = {"pid": 6440, "name": name, "parent": 5120, "created": 639000000900000000, "earlier": None, "earlier_parent": None}
            with self.subTest(name=name):
                self.assert_fails_on_the_first_trial({"childPid": 6440, "treeError": "survivors", "named": [child], "rootExited": True, "childAlive": True, "trace": [], "confirmedBeforeTree": True})

    def test_a_kill_that_was_unconfirmed_before_the_tree_wait_is_no_void_trial(self) -> None:
        """Adversary f503565e-A2: a kill that threw, or a root still running after its 30 s wait, leaves the kill unconfirmed whatever the tree wait then says (the root may exit a moment later)."""
        older = {"pid": 7860, "name": "older.exe", "parent": 5120, "created": 639000000000000010, "earlier": 639000000000000010, "earlier_parent": 5120}
        got = {"treeError": "survivors", "named": [older], "rootExited": True, "childAlive": False, "trace": [], "confirmedBeforeTree": True}
        self.assertTrue(self.export_trial(got).is_void)
        self.assertFalse(self.export_trial({**got, "confirmedBeforeTree": False}).is_void)

    def test_only_a_wait_that_ended_on_its_survivors_alone_can_be_a_void_trial(self) -> None:
        """Adversary d473eecb-A1: the wait writes scan-ended-past-the-bound over every other error of its last scan (an unreadable row included), so that error, like any other, is a fault of
        its own and never a second trial."""
        older = [{"pid": 7860, "name": "older.exe", "parent": 5120, "created": 639000000000000010, "earlier": 639000000000000010, "earlier_parent": 5120}]
        self.assertTrue(fixture_kill_trial({"treeError": "survivors", "named": older}, []).is_void)
        for error in ("scan-ended-past-the-bound", "descendant-unreadable parent=5120", "scan-failed: denied", "clock-stepped-back pid=5120", "tree-unknown: no snapshot", None):
            with self.subTest(error=error):
                trial = fixture_kill_trial({"treeError": error, "named": older}, [])
                self.assertFalse(trial.is_void, trial)
                with self.assertRaisesRegex(AssertionError, "^trial 1 of a real kill"):
                    first_valid_trial(lambda number: trial)

    def test_older_rows_on_the_roots_id_never_hide_a_descendant_that_outlives_the_root(self) -> None:
        """CI-FLAKE-REAL-ROOT-REUSED-PARENT-PID-1: four older processes name the root's id as their parent AND the root's real child survives the kill (the root-only seam)."""
        got = self.export_kill_block(survivor=True, older_children=True)
        self.assertTrue(got["childAlive"], got)
        self.assert_fails_on_the_first_trial(got)
        self.assertTrue(names_the_older_children(self.export_trial(got)), got)

    def test_a_trial_whose_only_survivors_are_older_than_the_root_is_run_again_with_a_new_root(self) -> None:
        """CI-FLAKE-REAL-ROOT-REUSED-PARENT-PID-1 (run 51681622722): the exact state that failed the control below on 92a5065d. The helper still counts the four rows and the job still types the
        kill unconfirmed (that fail-closed rule is unchanged); the trial is void and a new root is judged."""
        first = self.export_trial(self.export_kill_block(survivor=False, older_children=True))
        self.assertEqual((first.result["result"], first.result["childAlive"]), ("EXPORT_KILL_UNCONFIRMED", False), first)
        self.assertTrue(names_the_older_children(first), first)
        self.assertTrue(first.is_void, first)
        ran: list[int] = []
        self.assert_an_ordinary_timeout(first_valid_trial(lambda number: ran.append(number) or (first if number == 1 else self.export_trial(self.export_kill_block(survivor=False)))).result)
        self.assertGreaterEqual(len(ran), 2)

    def test_under_the_older_rows_no_listing_after_the_settled_one_can_change_the_wait(self) -> None:
        """r4 (pass r3b A3). The real wait over PROCESS_LISTING_FIXTURE, with a fake process query, a fake clock and fake sleeps: how long the first listing after the kill takes, how long
        every later query would take, and the two windows the callers grant (export 4 s, venue 5 s). The wait must end on its survivors alone whenever that first listing fits."""
        script = PROCESS_LISTING_FIXTURE + (
            "$global:t = [double]0\n"
            "function global:Start-Sleep { param([int]$Milliseconds) $global:t += $Milliseconds }\n"
            "function global:CimCmdlets\\Get-CimInstance { [CmdletBinding()] param([string]$ClassName, [string[]]$Property, [uint32]$OperationTimeoutSec)\n"
            "    $global:calls++; $post = $global:calls - 2\n"
            "    if ($post -eq 1) { $global:t += $global:first } elseif ($post -gt 1) { $global:t += $global:later }\n"
            "    if ($post -le 0) { if ($global:calls -eq 1) { $global:harness } else { $global:harness; $global:root; $global:child } }\n"
            "    elseif ($post -eq 1) { $global:harness; $global:shown } else { $global:harness; $global:stays } }\n"
            "function global:Row($Id, $Parent, $At) { [pscustomobject]@{ ProcessId = $Id; ParentProcessId = $Parent; CreationDate = $At; Name = 'x.exe' } }\n"
            "function global:Run($Case, $First, $Later, $Window) {\n"
            "    $self = (Get-Process -Id $PID).StartTime.ToUniversalTime(); $old = $self.AddHours(-1); $global:first = $First; $global:later = $Later; $global:calls = 0\n"
            "    $global:fixtureBase = $null; $global:fixtureHarnessPid = 900101; $global:fixtureKept = @{}; $global:fixtureOld = @(); $global:fixtureInWait = $false; $global:fixtureReplay = $null\n"
            "    $global:harness = Row 900101 4 $old; $global:root = Row 900201 900101 $self.AddSeconds(-1)\n"
            # the child is this process (running, its own creation time) where it is meant to live; 'dying' is a number no process has; 'reused'
            # is a running process's number with another creation time: under a root-only kill the listed child is gone and its number taken
            "    $childId = if ($Case -eq 'dying') { 900011 } else { $PID }; $global:child = Row $childId 900201 $(if ($Case -eq 'reused') { $self.AddSeconds(-0.5) } else { $self })\n"
            "    $global:shown = if ($Case -eq 'gone') { @() } else { @($global:child) }; $global:stays = if ($Case -eq 'lives') { @($global:child) } else { @() }\n"
            "    $snap = [pscustomobject]@{ ok = $true; rootProcessId = [int64]900201; rootCreationTicks = [int64]$global:root.CreationDate.Ticks\n"
            "                              members = @([pscustomobject]@{ processId = [int64]$childId; creationTicks = [int64]$global:child.CreationDate.Ticks })\n"
            "                              others = @{}; baseline = @{ [int64]900101 = [int64[]]@($old.Ticks, 4) }; error = $null }\n"
            "    $null = Get-CimInstance -ClassName Win32_Process\n"
            "    Add-FixtureOlderChildren 900201 $snap.baseline ($Case -in 'lives', 'reused')\n"
            "    $null = Get-CimInstance -ClassName Win32_Process\n"
            "    $atKill = $global:calls; $global:t = [double]0; $global:fixtureInWait = $true\n"
            # each read ticks 1 ms: in the wait's last 100 ms it sleeps 0 ms, so a clock that only sleeps and queries move would stand still
            "    $wait = Wait-AttrCudaProcessTreeGone -Snapshot $snap -WaitMs $Window -Clock { $global:t += 1; $global:t }\n"
            "    [ordered]@{ case = $Case; first = $First; later = $Later; window = $Window; error = $wait.error; queries = $global:calls - $atKill; childNamed = ($wait.survivors -contains $childId)\n"
            "                survivors = @($wait.survivors).Count }\n"
            "}\n"
            "@(foreach ($window in 4000, 5000) { foreach ($first in 0, 500, 2900, 3900, 4100) { foreach ($later in 0, 500, 1000, 1500, 2000, 2900, 4000, 6000, 20000) {\n"
            "    foreach ($case in 'gone', 'lives') { Run $case $first $later $window } } } }\n"
            "  foreach ($later in 0, 500) { Run 'dying' 500 $later 5000; Run 'reused' 500 $later 5000 }) | ConvertTo-Json -Compress\n"
        )
        proc = run_pwsh(["-Command", f"$ErrorActionPreference = 'Stop'; Import-Module '{ARTIFACTS_MODULE}' -Force -DisableNameChecking\n" + script], timeout=600)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        rows = json.loads(proc.stdout.strip().splitlines()[-1])
        self.assertEqual(len(rows), 184)
        for row in rows:
            with self.subTest(**{k: row[k] for k in ("case", "first", "later", "window")}):
                if row["first"] > row["window"]:
                    # what is left of pass r3b A3: the one listing that is still made after the kill has to end inside the window
                    self.assertEqual(row["error"], "scan-ended-past-the-bound", row)
                    continue
                self.assertEqual(row["error"], "survivors", row)
                if row["case"] == "reused":
                    # the listed child's number is another running process's: that listing is never kept, so the wait goes on querying and ends
                    # without the child
                    self.assertGreater(row["queries"], 1, row)
                else:
                    # a child on its way out in the first listing is not kept: the next one is asked for too, and only that
                    self.assertEqual(row["queries"], 2 if row["case"] == "dying" else 1, row)
                self.assertEqual((row["childNamed"], row["survivors"]), (True, 5) if row["case"] == "lives" else (False, 4), row)

    def test_control_a_tree_that_is_all_gone_is_an_ordinary_timeout(self) -> None:
        # a trial whose every survivor ran before the root (the root or its child got a number they still name as their parent) says nothing and is run again: test_real_root_kill_trials
        self.assert_an_ordinary_timeout(first_valid_trial(lambda number: self.export_trial(self.export_kill_block(survivor=False))).result)

    def assert_an_ordinary_timeout(self, got: dict) -> None:
        self.assertFalse(got["childAlive"], got)
        self.assertEqual((got["result"], got["exit"]), ("EXPORT_TIMEOUT", 40), got)
        self.assertTrue(got["killConfirmed"], got)
        self.assertEqual(got["outputs"], 1, got)

    def test_the_job_records_the_tree_before_the_kill_and_confirms_it_after_the_root_wait(self) -> None:
        text = EXPORT_JOB.read_text(encoding="utf-8")
        snap = text.index("$exportTree = try { Get-AttrCudaProcessTreeSnapshot -RootProcessId $app.Id -Baseline $exportBaseline -OperationTimeoutSec 5 } catch { $null }")
        self.assertLess(text.index("try { $exportBaseline = Get-AttrCudaProcessTreeSnapshot -BaselineOnly"), text.index("$app = [Diagnostics.Process]::Start($psi)"),
                        "the listing of the processes alive before the root is taken BEFORE the root starts")
        kill = text.index("try { $app.Kill($true) }")
        root_wait = text.index("if (-not $app.WaitForExit(30000)) { $killConfirmed = $false }")
        tree_wait = text.index("$exportTreeGone = try { Wait-AttrCudaProcessTreeGone -Snapshot $exportTree -WaitMs 15000 } catch {")
        self.assertLess(snap, kill, "the descendants are recorded while their parents still exist")
        self.assertLess(root_wait, tree_wait)
        self.assertLess(tree_wait, text.index("$logText = try {"), "the tree is settled before any output is read")
        self.assertIn("if (-not $exportTreeGone.confirmed) { $killConfirmed = $false;", text)

    def snapshot_and_wait(self, body: str, timeout: int = 600) -> dict:
        proc = run_pwsh(["-Command", f"$ErrorActionPreference = 'Stop'; Import-Module '{ARTIFACTS_MODULE}' -Force -DisableNameChecking\n"
                         "$t = [datetime]::new(2026, 11, 19, 12, 0, 0, [DateTimeKind]::Utc)\n"
                         "function Row($p, $pp, $c) { [pscustomobject]@{ ProcessId = $p; ParentProcessId = $pp; CreationDate = $c } }\n"
                         + self.BASELINE_FIXTURE_PROXY + body], timeout=timeout)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        return json.loads(proc.stdout.strip().splitlines()[-1])

    # A1-CLOCK-FREE-ANCESTRY-1 r1: ancestry is proved from the listing taken before the root starts, and the fixtures here describe a tree whose root was created at $t. This proxy hands the
    # real snapshot, as that listing, every row of its -Processes created strictly BEFORE $t (a fixture's own statement of which processes predate the root), unless the test gives its own
    # -Baseline. The tests of the clock-free proof itself call the real function as & $realSnapshot with an explicit baseline.
    BASELINE_FIXTURE_PROXY = (
        "$realSnapshot = 'AttrCudaArtifacts\\Get-AttrCudaProcessTreeSnapshot'\n"
        "function Get-AttrCudaProcessTreeSnapshot {\n"
        "    $names = @($args | ForEach-Object { [string]$_ }); $pi = [array]::IndexOf($names, '-Processes')\n"
        "    if ($names -contains '-Baseline' -or $names -contains '-BaselineOnly' -or $pi -lt 0) { return (& $realSnapshot @args) }\n"
        "    $b = @{}; foreach ($r in @($args[$pi + 1])) { if ($null -ne $r -and $null -ne $r.ProcessId -and $null -ne $r.CreationDate -and ([datetime]$r.CreationDate).ToUniversalTime().Ticks -lt $t.Ticks) { $b[[int64]$r.ProcessId] = ([datetime]$r.CreationDate).ToUniversalTime().Ticks } }\n"
        "    & $realSnapshot @args -Baseline $b\n"
        "}\n")

    def test_the_snapshot_walks_the_tree_skips_a_reused_parent_pid_and_fails_closed_on_an_unreadable_tree(self) -> None:
        got = self.snapshot_and_wait(
            # r3 fix 2: a real scan always holds pid 4 (System, older than everything); without it 400 would be an orphan created after the root, i.e. a member
            "$rows = @((Row 4 0 $t.AddDays(-1)), (Row 100 4 $t), (Row 201 100 $t.AddSeconds(1)), (Row 202 201 $t.AddSeconds(2)), (Row 300 100 $t.AddHours(-3)), (Row 400 4 $t.AddSeconds(3)))\n"
            # A1-CLOCK-FREE-ANCESTRY-1 r1: 300 reads three hours older than the root (a clock stepped back) but is NOT in the listing taken before the root started: only 4 is
            "$s = Get-AttrCudaProcessTreeSnapshot -RootProcessId 100 -Processes $rows -Baseline @{ 4 = $t.AddDays(-1).Ticks }\n"
            "$bad =Get-AttrCudaProcessTreeSnapshot -RootProcessId 100 -Processes @($rows + @(Row 203 201 $null))\n"
            "$gone = Get-AttrCudaProcessTreeSnapshot -RootProcessId 100 -Processes @((Row 201 100 $t)) -Baseline @{ 4 = $t.AddDays(-1).Ticks }\n"
            "[ordered]@{ ok = $s.ok; members = @($s.members | ForEach-Object { $_.processId }); bad = $bad.ok; badWhy = $bad.error; rootGone = $gone.ok; rootGoneWhy = $gone.error } | ConvertTo-Json -Compress")
        self.assertTrue(got["ok"], got)
        # r1 fix iteration (adversary A2 on 2223cc4d): a child that reads three hours older than its parent (a clock stepped back) is still a member; creation times
        # never order the walk, so a process on a reused pid is adopted too, which can only leave the kill unconfirmed. A stranger (parent 4) is not.
        self.assertEqual(sorted(got["members"]), [201, 202, 300], "the walk follows ParentProcessId alone")
        self.assertFalse(got["bad"], got)
        self.assertIn("descendant-unreadable", got["badWhy"])
        self.assertFalse(got["rootGone"], got)
        self.assertIn("root-not-in-scan", got["rootGoneWhy"])

    def test_the_wait_names_a_survivor_ignores_a_reused_pid_and_fails_closed_on_a_failed_scan(self) -> None:
        got = self.snapshot_and_wait(
            "$s = Get-AttrCudaProcessTreeSnapshot -RootProcessId 100 -Processes @((Row 0 0 $t.AddDays(-1)), (Row 4 0 $t.AddDays(-1)), (Row 100 4 $t), (Row 201 100 $t.AddSeconds(1)), (Row 400 4 $t), (Row 600 999 $t.AddHours(-1)))\n"
            "$alive = Wait-AttrCudaProcessTreeGone -Snapshot $s -WaitMs 1200 -Scan { @((Row 201 100 $t.AddSeconds(1))) }\n"
            # r3 (A1 on 4d69f211): a real scan always holds pid 4 (System, older than everything); without it the reused 201 would have no provable parent
            "$reused = Wait-AttrCudaProcessTreeGone -Snapshot $s -WaitMs 1200 -Scan { @((Row 4 0 $t.AddDays(-1)), (Row 201 4 $t.AddMinutes(5))) }\n"
            "$unread = Wait-AttrCudaProcessTreeGone -Snapshot $s -WaitMs 1200 -Scan { @((Row 201 4 $null)) }\n"
            "$failed = Wait-AttrCudaProcessTreeGone -Snapshot $s -WaitMs 1200 -Scan { throw 'wmi down' }\n"
            "$unknown = Wait-AttrCudaProcessTreeGone -Snapshot ([pscustomobject]@{ ok = $false; members = @(); error = 'scan-failed: x' }) -WaitMs 1200\n"
            "$none = Wait-AttrCudaProcessTreeGone -Snapshot $null -WaitMs 1200\n"
            "[ordered]@{ alive = $alive.confirmed; survivors = @($alive.survivors); reused = $reused.confirmed; unread = $unread.confirmed; failed = $failed.confirmed;\n"
            "            failedWhy = $failed.error; unknown = $unknown.confirmed; none = $none.confirmed } | ConvertTo-Json -Compress")
        self.assertFalse(got["alive"], got)
        self.assertEqual(got["survivors"], [201], got)
        self.assertTrue(got["reused"], "the same pid with another creation time is a reused number, not a survivor")
        self.assertFalse(got["unread"], "a member pid whose creation time cannot be read is not known gone")
        self.assertFalse(got["failed"], got)
        self.assertIn("scan-failed", got["failedWhy"])
        self.assertFalse(got["unknown"], got)
        self.assertFalse(got["none"], got)

    def test_r1_fix_the_wait_rewalks_late_descendants_keeps_its_bound_and_takes_only_a_boolean_ok(self) -> None:
        """r1 fix iteration on 2223cc4d. A1: member 201 starts 202 after the snapshot and exits before the kill; 202 (parent 201) is a survivor. A3: -WaitMs 0 is
        no time to confirm, and an empty scan that ENDS past the bound confirms nothing. A6: ok='false' (a string) is not the boolean $true."""
        got = self.snapshot_and_wait(
            "$s = Get-AttrCudaProcessTreeSnapshot -RootProcessId 100 -Processes @((Row 0 0 $t.AddDays(-1)), (Row 4 0 $t.AddDays(-1)), (Row 100 4 $t), (Row 201 100 $t.AddSeconds(1)), (Row 400 4 $t), (Row 600 999 $t.AddHours(-1)))\n"
            "$late = Wait-AttrCudaProcessTreeGone -Snapshot $s -WaitMs 1200 -Scan { @((Row 202 201 $t.AddSeconds(5)), (Row 203 202 $t.AddSeconds(6)), (Row 400 4 $t)) }\n"
            "$rootChild = Wait-AttrCudaProcessTreeGone -Snapshot $s -WaitMs 1200 -Scan { @((Row 205 100 $t.AddSeconds(7))) }\n"
            "$zero = Wait-AttrCudaProcessTreeGone -Snapshot $s -WaitMs 0 -Scan { @() }\n"
            "$slow = Wait-AttrCudaProcessTreeGone -Snapshot $s -WaitMs 1200 -Scan { Start-Sleep -Milliseconds 1500; @() }\n"
            "$str = Wait-AttrCudaProcessTreeGone -Snapshot ([pscustomobject]@{ ok = 'false'; rootProcessId = 100; rootCreationTicks = 1; members = @(); error = 'scan-failed: denied' }) -WaitMs 1200 -Scan { @() }\n"
            "$empty = Wait-AttrCudaProcessTreeGone -Snapshot $s -WaitMs 1200 -Scan { @((Row 400 4 $t)) }\n"
            "[ordered]@{ late = $late.confirmed; lateSurvivors = @($late.survivors); rootChild = $rootChild.confirmed; zero = $zero.confirmed; slow = $slow.confirmed;\n"
            "            slowWhy = $slow.error; str = $str.confirmed; empty = $empty.confirmed } | ConvertTo-Json -Compress")
        self.assertFalse(got["late"], got)
        self.assertEqual(sorted(got["lateSurvivors"]), [202, 203], got)
        self.assertFalse(got["rootChild"], "a child the root started after the snapshot is a survivor too")
        self.assertFalse(got["zero"], got)
        self.assertFalse(got["slow"], got)
        self.assertEqual(got["slowWhy"], "scan-ended-past-the-bound", got)
        self.assertFalse(got["str"], got)
        self.assertTrue(got["empty"], "a tree with no live member and no live descendant is confirmed gone")

    def test_r1_fix2_a_found_descendant_stays_recorded_and_no_scan_starts_past_the_bound(self) -> None:
        """r1 fix 2 on 348c4357. A1: the first scan finds 202 (parent 201) and 203 (parent 202); the second shows only 203, whose parent is gone: 203 is still a
        survivor. A2: with a survivor that never goes, every scan starts while CIM's 1 s floor is still left, and a bound under 1 s runs no scan at all."""
        got = self.snapshot_and_wait(
            "$s = Get-AttrCudaProcessTreeSnapshot -RootProcessId 100 -Processes @((Row 0 0 $t.AddDays(-1)), (Row 4 0 $t.AddDays(-1)), (Row 100 4 $t), (Row 201 100 $t.AddSeconds(1)), (Row 400 4 $t), (Row 600 999 $t.AddHours(-1)))\n"
            "$n = [ref]0\n"
            "$kept = Wait-AttrCudaProcessTreeGone -Snapshot $s -WaitMs 1600 -Scan { $n.Value++; if ($n.Value -eq 1) { @((Row 202 201 $t.AddSeconds(5)), (Row 203 202 $t.AddSeconds(6))) } else { @((Row 203 202 $t.AddSeconds(6))) } }\n"
            "$sw = [Diagnostics.Stopwatch]::StartNew(); $starts = [System.Collections.Generic.List[double]]::new()\n"
            "$stuck = Wait-AttrCudaProcessTreeGone -Snapshot $s -WaitMs 1800 -Scan { $starts.Add($sw.Elapsed.TotalMilliseconds); @((Row 201 100 $t.AddSeconds(1))) }\n"
            "$total = $sw.Elapsed.TotalMilliseconds\n"
            "$m = [ref]0\n"
            "$tight = Wait-AttrCudaProcessTreeGone -Snapshot $s -WaitMs 900 -Scan { $m.Value++; @() }\n"
            "[ordered]@{ kept = $kept.confirmed; keptSurvivors = @($kept.survivors); scans = $n.Value; stuck = $stuck.confirmed; lastStart = ($starts | Measure-Object -Maximum).Maximum;\n"
            "            total = $total; tight = $tight.confirmed; tightScans = $m.Value; tightWhy = $tight.error } | ConvertTo-Json -Compress")
        self.assertFalse(got["kept"], got)
        self.assertEqual(got["keptSurvivors"], [203], got)
        self.assertGreaterEqual(got["scans"], 2, got)
        self.assertFalse(got["stuck"], got)
        self.assertLessEqual(got["lastStart"], 1800 - 1000 + 50, f"no scan starts once less than the 1 s floor is left: {got}")
        self.assertLess(got["total"], 1800 + 300, got)
        self.assertFalse(got["tight"], got)
        self.assertEqual(got["tightScans"], 0, got)
        self.assertEqual(got["tightWhy"], "no-time-to-confirm", got)

    def test_the_venue_bounded_process_confirms_its_kill_by_the_whole_tree(self) -> None:
        """Sibling (pass 26 A1 siblings): Invoke-VenueBoundedProcess (VenueChain.psm1) confirmed its kill by the root's HasExited; Invoke-VenueLeaseBatch.ps1 reads that
        killConfirmed for both export budget preflight children. A descendant that outlives the root now leaves it unconfirmed."""
        with tempfile.TemporaryDirectory() as d:
            root = Path(d)
            dv = root / "tools" / "profiling" / "dual-venue"
            shutil.copytree(DV, dv, ignore=shutil.ignore_patterns("__pycache__", "legs", "legsets", "receipts"))
            (root / "tools" / "profiling" / "bachelor").mkdir(parents=True)
            shutil.copyfile(ARTIFACTS_MODULE, root / "tools" / "profiling" / "bachelor" / "AttrCudaArtifacts.psm1")
            module = dv / "VenueChain.psm1"
            text = module.read_text(encoding="utf-8")
            self.assertEqual(text.count("try { $p.Kill($true) }"), 1, "the survivor seam must apply")
            # VENUE-LEASE-BATCH-TIMEDOUT-KILLCONFIRMED-1: the root is in a job object now, and the job is terminated after the kill (it reaches a descendant Kill() leaves), so the
            # seam turns that off too: the descendant stays alive in the job, and the job's proof must leave the kill unconfirmed
            job_kill = "try { [void][MlvVenueBoundedJob]::Terminate($job) } catch { }"
            self.assertEqual(text.count(job_kill), 1, "the job-terminate seam must apply")
            module.write_text(text.replace("try { $p.Kill($true) }", "try { $p.Kill() }").replace(job_kill, "$null = $job"), encoding="utf-8")
            pid_file = root / "child.pid"
            script = root / "run.ps1"
            script.write_text(
                "$ErrorActionPreference = 'Stop'\n"
                f"Import-Module '{module}' -Force -DisableNameChecking\n"
                f"$childPid = $null; function Test-FixtureChild($id) {{ if ($null -eq $id) {{ return $false }}; $ft = try {{ [int64]((Get-Content -LiteralPath '{pid_file}' -Raw).Trim() -split ' ')[1] }} catch {{ $null }}; $cp = Get-Process -Id $id -ErrorAction SilentlyContinue; ($null -ne $cp) -and ($null -ne $ft) -and ($cp.StartTime.ToFileTimeUtc() -eq $ft) }}\n"
                "try {\n"
                f"    $r = Invoke-VenueBoundedProcess -FilePath (Get-Process -Id $PID).Path -ArgumentList @('-NoProfile', '-Command', @'\n{TREE_ROOT_COMMAND.format(pid_file=pid_file)}\n'@) -TimeoutSec 6 -CleanupWaitMs 3000\n"
                f"    $childPid = try {{ [int]((Get-Content -LiteralPath '{pid_file}' -Raw).Trim() -split ' ')[0] }} catch {{ $null }}\n"
                "    $childAlive = Test-FixtureChild $childPid\n"
                "    [ordered]@{ timedOut = $r.timedOut; killConfirmed = $r.killConfirmed; childStarted = ($null -ne $childPid); childAlive = $childAlive } | ConvertTo-Json -Compress\n"
                "} finally {\n"
                f"    if ($null -eq $childPid) {{ $childPid = try {{ [int]((Get-Content -LiteralPath '{pid_file}' -Raw).Trim() -split ' ')[0] }} catch {{ $null }} }}\n"
                "    if (Test-FixtureChild $childPid) { Stop-Process -Id $childPid -Force -ErrorAction SilentlyContinue }\n"
                "}\n", encoding="utf-8")
            proc = run_pwsh(["-File", str(script)], timeout=300)
            self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
            got = json.loads(proc.stdout.strip().splitlines()[-1])
        self.assertTrue(got["childStarted"] and got["childAlive"], f"the seam left a live descendant after the root exited: {got}")
        self.assertTrue(got["timedOut"], got)
        self.assertFalse(got["killConfirmed"], f"a live descendant is never a confirmed kill: {got}")

    def test_r3_a_late_grandchild_whose_parents_are_gone_is_a_survivor(self) -> None:
        """r3, adversary A1 on 4d69f211. After the snapshot, member 201 starts 202, 202 starts 203, then 201 and 202 exit: the scan shows only 203, whose parent is gone.
        Its ancestry cannot be proved either way, and it was created after the root, so it is a survivor (fail closed). Same for a parent pid that a YOUNGER process
        now holds (a reused number cannot be 203's parent). Controls: a process whose live parent is older (pid 4, System) and an orphan created before the root are
        not survivors."""
        got = self.snapshot_and_wait(
            "$s = Get-AttrCudaProcessTreeSnapshot -RootProcessId 100 -Processes @((Row 0 0 $t.AddDays(-1)), (Row 4 0 $t.AddDays(-1)), (Row 100 4 $t), (Row 201 100 $t.AddSeconds(1)), (Row 400 4 $t), (Row 600 999 $t.AddHours(-1)))\n"
            "$sys = @((Row 0 0 $t.AddDays(-1)), (Row 4 0 $t.AddDays(-1)))\n"
            "$orphan = Wait-AttrCudaProcessTreeGone -Snapshot $s -WaitMs 1200 -Scan { @($sys + @((Row 203 202 $t.AddSeconds(4)))) }\n"
            "$young = Wait-AttrCudaProcessTreeGone -Snapshot $s -WaitMs 1200 -Scan { @($sys + @((Row 203 202 $t.AddSeconds(4)), (Row 202 4 $t.AddSeconds(9)))) }\n"
            "$chain = Wait-AttrCudaProcessTreeGone -Snapshot $s -WaitMs 1200 -Scan { @($sys + @((Row 202 777 $t.AddSeconds(3)), (Row 203 202 $t.AddSeconds(4)))) }\n"
            "$unrelated = Wait-AttrCudaProcessTreeGone -Snapshot $s -WaitMs 1200 -Scan { @($sys + @((Row 500 4 $t.AddSeconds(4)), (Row 600 999 $t.AddHours(-1)))) }\n"
            # r3 fix 2 (adversary A1 on 6b788356): after a one-hour clock rollback 203 reads OLDER than the root; it is still no outsider the snapshot saw
            "$rollback = Wait-AttrCudaProcessTreeGone -Snapshot $s -WaitMs 1200 -Scan { @($sys + @((Row 203 202 $t.AddHours(-1).AddSeconds(4)))) }\n"
            # a pre-snapshot orphan (its parent 202 already gone) created after the root is a member of the snapshot itself
            "$pre = Get-AttrCudaProcessTreeSnapshot -RootProcessId 100 -Processes @($sys + @((Row 100 4 $t), (Row 201 100 $t.AddSeconds(1)), (Row 203 202 $t.AddSeconds(4)), (Row 600 999 $t.AddHours(-1))))\n"
            "$preWait = Wait-AttrCudaProcessTreeGone -Snapshot $pre -WaitMs 1200 -Scan { @($sys + @((Row 203 202 $t.AddSeconds(4)), (Row 600 999 $t.AddHours(-1)))) }\n"
            # adversary A2 advisory on 6b788356: a snapshot missing its fields under strict mode is an unknown tree, never a throw
            "Set-StrictMode -Version Latest\n"
            "$bare = Wait-AttrCudaProcessTreeGone -Snapshot ([pscustomobject]@{}) -WaitMs 1200 -Scan { @() }\n"
            "$noErr = Wait-AttrCudaProcessTreeGone -Snapshot ([pscustomobject]@{ ok = $false }) -WaitMs 1200 -Scan { @() }\n"
            "Set-StrictMode -Off\n"
            "[ordered]@{ orphan = $orphan.confirmed; orphanSurvivors = @($orphan.survivors); young = $young.confirmed; youngSurvivors = @($young.survivors);\n"
            "            chain = $chain.confirmed; chainSurvivors = @($chain.survivors); unrelated = $unrelated.confirmed;\n"
            "            rollback = $rollback.confirmed; rollbackSurvivors = @($rollback.survivors); preMembers = @($pre.members | ForEach-Object { $_.processId });\n"
            "            preOthers = @($pre.others.Keys | Sort-Object); preWait = $preWait.confirmed; bare = $bare.confirmed; noErr = $noErr.confirmed; noErrWhy = $noErr.error } | ConvertTo-Json -Compress")
        self.assertFalse(got["orphan"], f"a late grandchild with no provable ancestry is never confirmed gone: {got}")
        self.assertEqual(got["orphanSurvivors"], [203], got)
        self.assertFalse(got["young"], got)
        self.assertEqual(got["youngSurvivors"], [203], f"a parent younger than its child is a reused number, not the parent: {got}")
        self.assertFalse(got["chain"], got)
        self.assertEqual(sorted(got["chainSurvivors"]), [202, 203], got)
        self.assertTrue(got["unrelated"], f"a process under a live older outsider, or an outsider the snapshot saw, is not the tree: {got}")
        self.assertFalse(got["rollback"], f"a clock stepped back never proves a late orphan predates the tree: {got}")
        self.assertEqual(got["rollbackSurvivors"], [203], got)
        self.assertEqual(sorted(got["preMembers"]), [201, 203], f"an orphan created after the root is a snapshot member: {got}")
        self.assertEqual(got["preOthers"], [0, 4, 600], got)
        self.assertFalse(got["preWait"], got)
        self.assertFalse(got["bare"], got)
        self.assertFalse(got["noErr"], got)
        self.assertIn("tree-unknown", got["noErrWhy"])

    def test_r5b_a_clock_stepped_back_makes_the_tree_unknown_and_the_kill_unconfirmed(self) -> None:
        """r5b, adversary A1 and A2 on 2420b65f, plus advisory A4. A1: the clock is stepped back an hour after the root (T) and member 201 started, and a pre-snapshot
        orphan 203 (parent 202 already gone) reads OLDER than the root; the old code classified it as an outsider and confirmed the kill while it lived. A creation time
        ahead of the clock proves the step, so the snapshot is unknown. A2: the same on the wait side, with a reused parent pid. Controls: a normal clock, and a skew
        inside the 2 s tolerance (r6: cut from 10 s; a 5 s rollback is now a step), change nothing. A4: a snapshot whose property getter throws is an unknown tree, never a throw."""
        got = self.snapshot_and_wait(
            "$sys = @((Row 0 0 $t.AddDays(-1)), (Row 4 0 $t.AddDays(-1)))\n"
            "$rows = @($sys + @((Row 100 4 $t), (Row 201 100 $t.AddSeconds(1)), (Row 203 202 $t.AddHours(-1).AddSeconds(4)), (Row 600 4 $t.AddHours(-2))))\n"
            "$back = $t.AddHours(-1).AddMinutes(10).Ticks\n"
            "$a1 = Get-AttrCudaProcessTreeSnapshot -RootProcessId 100 -Processes $rows -NowTicks $back\n"
            "$a1Control = Get-AttrCudaProcessTreeSnapshot -RootProcessId 100 -Processes $rows -NowTicks $t.AddMinutes(5).Ticks\n"
            "$skew = Get-AttrCudaProcessTreeSnapshot -RootProcessId 100 -Processes $rows -NowTicks $t.AddSeconds(-1).Ticks\n"
            # r6 (adversary pass 7 A1(b)): a five-second rollback is past the 2 s tolerance, on the snapshot side and on the wait side
            "$a1b = Get-AttrCudaProcessTreeSnapshot -RootProcessId 100 -Processes $rows -NowTicks $t.AddSeconds(-5).Ticks\n"
            "$s = Get-AttrCudaProcessTreeSnapshot -RootProcessId 100 -Processes @($sys + @((Row 100 4 $t), (Row 201 100 $t.AddSeconds(1)), (Row 600 4 $t.AddHours(-2)))) -NowTicks $t.AddMinutes(5).Ticks\n"
            "$scan = { @($sys + @((Row 600 4 $t.AddHours(-2)), (Row 202 600 $t.AddMinutes(-1)), (Row 203 202 $t.AddSeconds(4)))) }\n"
            "$a2 = Wait-AttrCudaProcessTreeGone -Snapshot $s -WaitMs 1200 -Scan $scan -NowTicks $t.AddMinutes(-1).AddSeconds(30).Ticks\n"
            "$a2Control = Wait-AttrCudaProcessTreeGone -Snapshot $s -WaitMs 1200 -Scan { @($sys + @((Row 201 100 $t.AddSeconds(1)))) } -NowTicks $t.AddMinutes(5).Ticks\n"
            "$a2b = Wait-AttrCudaProcessTreeGone -Snapshot $s -WaitMs 1200 -Scan { @($sys + @((Row 201 100 $t.AddSeconds(1)))) } -NowTicks $t.AddSeconds(-5).Ticks\n"
            "$a2Skew = Wait-AttrCudaProcessTreeGone -Snapshot $s -WaitMs 1200 -Scan { @($sys + @((Row 201 100 $t.AddSeconds(1)))) } -NowTicks $t.AddSeconds(-1).Ticks\n"
            "$getter = [pscustomobject]@{ rootProcessId = 100; rootCreationTicks = 1; members = @(); error = $null }\n"
            "Add-Member -InputObject $getter -MemberType ScriptProperty -Name ok -Value { throw 'snapshot getter failed' }\n"
            "$a4 = Wait-AttrCudaProcessTreeGone -Snapshot $getter -WaitMs 1200 -Scan { @() }\n"
            "[ordered]@{ a1 = $a1.ok; a1Why = $a1.error; a1Control = $a1Control.ok; skew = $skew.ok; a1b = $a1b.ok; a1bWhy = $a1b.error; a2 = $a2.confirmed; a2Why = $a2.error; a2Control = $a2Control.confirmed;\n"
            "            a2b = $a2b.confirmed; a2bWhy = $a2b.error; a2Skew = $a2Skew.confirmed; a2SkewWhy = $a2Skew.error;\n"
            "            a2ControlSurvivors = @($a2Control.survivors); a4 = $a4.confirmed; a4Why = $a4.error } | ConvertTo-Json -Compress")
        self.assertFalse(got["a1"], f"a creation time ahead of the clock means a stepped-back clock: the tree is unknown: {got}")
        self.assertIn("clock-stepped-back", got["a1Why"], got)
        self.assertTrue(got["a1Control"], f"a normal clock changes nothing: {got}")
        self.assertTrue(got["skew"], f"a skew inside the 2 s tolerance is not a step: {got}")
        self.assertFalse(got["a1b"], f"r6 A1(b): a five-second rollback is past the 2 s tolerance: the tree is unknown: {got}")
        self.assertIn("clock-stepped-back", got["a1bWhy"], got)
        self.assertFalse(got["a2b"], f"r6 A1(b): a five-second rollback on the wait side is never a confirmed kill: {got}")
        self.assertIn("clock-stepped-back", got["a2bWhy"], got)
        self.assertNotIn("clock-stepped-back", str(got["a2SkewWhy"]), f"a 2 s skew on the wait side is inside the tolerance: {got}")
        self.assertFalse(got["a2"], f"a live descendant is never confirmed gone on a stepped-back clock: {got}")
        self.assertIn("clock-stepped-back", got["a2Why"], got)
        self.assertFalse(got["a2Control"], f"a normal clock still names the live recorded member 201 as a survivor: {got}")
        self.assertEqual(got["a2ControlSurvivors"], [201], got)
        self.assertFalse(got["a4"], got)
        self.assertIn("tree-unknown", got["a4Why"], got)

    def test_r6_no_scan_is_granted_with_under_its_one_second_floor_left(self) -> None:
        """r6, adversary pass 7 A2 on e75704ae. The wait granted `Max(1, floor(left/1000))` s from a budget read earlier, so a scan could start with 950 ms left and end past
        the bound; Invoke-VenueBoundedProcess did the same from a stored leftMs. Behavior: a -WaitMs under 1 s starts no scan; 1200 ms starts one. Source: the grant re-reads
        the clock where the timeout is computed, breaks under the floor, and no 1 s minimum is forced on either site."""
        got = self.snapshot_and_wait(
            "$sys = @((Row 0 0 $t.AddDays(-1)), (Row 4 0 $t.AddDays(-1)))\n"
            "$s = Get-AttrCudaProcessTreeSnapshot -RootProcessId 100 -Processes @($sys + @((Row 100 4 $t), (Row 201 100 $t.AddSeconds(1))))\n"
            "$global:scans = 0\n"
            "$under = Wait-AttrCudaProcessTreeGone -Snapshot $s -WaitMs 950 -Scan { $global:scans++; @($sys) }\n"
            "$underScans = $global:scans; $global:scans = 0\n"
            "$fits = Wait-AttrCudaProcessTreeGone -Snapshot $s -WaitMs 1200 -Scan { $global:scans++; @($sys) }\n"
            "[ordered]@{ under = $under.confirmed; underWhy = $under.error; underScans = $underScans; fits = $fits.confirmed; fitsScans = $global:scans } | ConvertTo-Json -Compress")
        self.assertFalse(got["under"], f"a bound under the 1 s floor is no time to confirm: {got}")
        self.assertEqual(got["underScans"], 0, f"no scan starts with under 1 s left: {got}")
        self.assertEqual(got["underWhy"], "no-time-to-confirm", got)
        self.assertTrue(got["fits"], got)
        self.assertEqual(got["fitsScans"], 1, got)
        wait_src = ARTIFACTS_MODULE.read_text(encoding="utf-8")
        start = wait_src.index("function Wait-AttrCudaProcessTreeGone")
        body = wait_src[start:wait_src.index("function Get-AttrCudaProcessCpuSnapshot")]
        self.assertIn("$remainMs = $WaitMs - (& $elapsedMs)\n", body)   # R2-RESIDUE-3 r2: every read is the caller's clock when it passed one (was $clock.Elapsed.TotalMilliseconds)
        # r2 (sol r1 A2): the floor now includes the dispatch margin, and the grant is the whole seconds of the exact remaining milliseconds less that margin
        self.assertIn("if ($remainMs -lt ($scanFloorMs + $scanMarginMs)) { break }", body, "the floor and margin are re-checked where the scan's timeout is granted")
        # r2c (sol r3 A2): the grant is re-read, and under one whole second no scan starts (a 0 s CIM timeout would select the server default)
        self.assertIn("$leftSec = [int][Math]::Floor(($WaitMs - (& $elapsedMs) - $scanMarginMs) / 1000.0)\n            if ($leftSec -lt 1) { break }\n", body)
        self.assertIn("-OperationTimeoutSec $leftSec -ErrorAction Stop", body)
        self.assertNotIn("[Math]::Max(1,", body, "no 1 s minimum is forced on a scan the budget cannot cover")
        venue = (DV / "VenueChain.psm1").read_text(encoding="utf-8")
        line = next(ln for ln in venue.splitlines() if "Get-AttrCudaProcessTreeSnapshot -RootProcessId $p.Id" in ln and "$grantSec" in ln)
        self.assertIn("$grantSec = [int][Math]::Floor(($CleanupWaitMs - $cleanup.Elapsed.TotalMilliseconds - 100.0) / 1000.0); if ($grantSec -ge 1)", line)
        # r2b (sol r2 A3): the timeout is read again inside the call's own argument, so no statement sits between the last clock read and the dispatch
        self.assertIn("-OperationTimeoutSec ([int][Math]::Floor(($CleanupWaitMs - $cleanup.Elapsed.TotalMilliseconds - 100.0) / 1000.0))", line)
        self.assertNotIn("$leftMs", line, "the snapshot timeout is read at the grant, never from a stored value")

    def test_r3_a_new_child_on_a_reused_member_pid_is_a_survivor(self) -> None:
        """r3, adversary A2 on 4d69f211. Old member 201 exits; the root starts a NEW child that reuses pid 201 (another creation time). It is not the recorded identity,
        but its parent is the root, so the walk adopts it: identity is (pid, creation time), and a recorded pid number never hides a new process."""
        got = self.snapshot_and_wait(
            "$s = Get-AttrCudaProcessTreeSnapshot -RootProcessId 100 -Processes @((Row 0 0 $t.AddDays(-1)), (Row 4 0 $t.AddDays(-1)), (Row 100 4 $t), (Row 201 100 $t.AddSeconds(1)), (Row 400 4 $t), (Row 600 999 $t.AddHours(-1)))\n"
            "$sys = @((Row 0 0 $t.AddDays(-1)), (Row 4 0 $t.AddDays(-1)))\n"
            "$reuse = Wait-AttrCudaProcessTreeGone -Snapshot $s -WaitMs 1200 -Scan { @($sys + @((Row 201 100 $t.AddSeconds(5)))) }\n"
            "$grand = Wait-AttrCudaProcessTreeGone -Snapshot $s -WaitMs 1200 -Scan { @($sys + @((Row 201 100 $t.AddSeconds(5)), (Row 300 201 $t.AddSeconds(6)))) }\n"
            "[ordered]@{ reuse = $reuse.confirmed; reuseSurvivors = @($reuse.survivors); grand = $grand.confirmed; grandSurvivors = @($grand.survivors) } | ConvertTo-Json -Compress")
        self.assertFalse(got["reuse"], f"a new child of the root on a reused member pid is a survivor: {got}")
        self.assertEqual(got["reuseSurvivors"], [201], got)
        self.assertFalse(got["grand"], got)
        self.assertEqual(sorted(got["grandSurvivors"]), [201, 300], got)

    def test_r3_the_bounded_process_starts_no_tree_scan_once_its_cleanup_budget_is_spent(self) -> None:
        """r3, adversary A3 on 4d69f211. Invoke-VenueBoundedProcess checked the ORIGINAL -CleanupWaitMs once, then gave the snapshot scan floor(CleanupWaitMs/1000) s
        after the helper source loaded. Here the source takes 1600 ms to load under a 1500 ms budget: no scan may start, and the kill is unconfirmed. With 5000 ms
        and a 1200 ms load, the scan gets at most the remaining whole seconds (3), never the original 5."""
        module = DV / "VenueChain.psm1"
        fake = ("function Get-AttrCudaProcessTreeSnapshot { param($RootProcessId, $OperationTimeoutSec, $Baseline, $BudgetMs, $Clock, [switch]$BaselineOnly) if ($BaselineOnly) { return @{ ([int64]4) = [int64]1 } }; $global:snapCalls++; $global:snapTimeout = $OperationTimeoutSec; "
                "[pscustomobject]@{ ok = $true; rootProcessId = [int64]$RootProcessId; rootCreationTicks = [int64]1; members = @(); error = $null } }\n"
                "function Wait-AttrCudaProcessTreeGone { param($Snapshot, $WaitMs, $Clock) [pscustomobject]@{ confirmed = $true; survivors = @(); error = $null } }")
        got = json.loads(run_pwsh(["-Command",
            "$ErrorActionPreference = 'Stop'\n"
            f"$m = Import-Module '{module}' -Force -DisableNameChecking -PassThru\n"
            # r7b: the helpers are defined when the module loads, so the fakes replace them in the module's own scope; the old source seam is slowed to prove no
            # call reads it any more
            "& $m { " + fake.replace("function Get-", "function script:Get-").replace("function Wait-", "function script:Wait-") + " }\n"
            "& $m { function script:Get-VenueProcessTreeHelperSource { Start-Sleep -Milliseconds $global:srcDelay; throw 'no call reads the source' } }\n"
            "$exe = (Get-Process -Id $PID).Path; $out = [ordered]@{}\n"
            "foreach ($case in @(@('spent', 1600, 1500), @('left', 1200, 5000))) {\n"
            "    $global:snapCalls = 0; $global:snapTimeout = $null; $global:srcDelay = $case[1]\n"
            "    $r = Invoke-VenueBoundedProcess -FilePath $exe -ArgumentList @('-NoProfile', '-Command', 'Start-Sleep 60') -TimeoutSec 1 -CleanupWaitMs $case[2]\n"
            "    $out[$case[0]] = [ordered]@{ timedOut = $r.timedOut; killConfirmed = $r.killConfirmed; snapCalls = $global:snapCalls; snapTimeout = $global:snapTimeout }\n"
            "}\n"
            "$out | ConvertTo-Json -Compress -Depth 4"], timeout=300).stdout.strip().splitlines()[-1])
        self.assertTrue(got["spent"]["timedOut"], got)
        # r7 (sol r6d B2): the source now loads BEFORE the child starts, outside the cleanup window, so a 1600 ms load no longer spends the 1500 ms allowance: the
        # scan starts with its whole second and the (fake) wait confirms. A load that DID run inside the window is still held to the floor by the grant below.
        self.assertEqual(got["spent"]["snapCalls"], 1, f"a slow source load before the child starts costs the cleanup allowance nothing: {got}")
        self.assertTrue(got["spent"]["killConfirmed"], got)
        self.assertEqual(got["left"]["snapCalls"], 1, got)
        self.assertLessEqual(got["left"]["snapTimeout"], 5, f"the scan gets only the whole seconds that remain: {got}")

    def test_r7_b1_an_orphan_at_the_roots_exact_creation_time_is_never_a_proven_outsider(self) -> None:
        """r7, sol r6d B1. Root 100 and a live orphan 203 (parent 202 gone) share one CreationDate. The snapshot used `-gt` against the root's time, so 203 was recorded
        as an outsider and the wait, seeing it unchanged, confirmed the kill (EXPORT_TIMEOUT / 40 while it lived). An EQUAL time proves nothing: only a strictly older
        time does. Sibling (same class, the ancestry climb): a parent no younger than the child was followed, so an orphan created after the root whose dead parent's pid
        a process of the SAME creation time reused climbed into the outsiders through it. A real parent is strictly older, so an equal one is a reuse and the climb stops.
        Controls: an orphan strictly older than the root is still an outsider, and the wait still confirms the kill with it alive."""
        got = self.snapshot_and_wait(
            "$sys = @((Row 0 0 $t.AddDays(-1)), (Row 4 0 $t.AddDays(-1)))\n"
            "$eq = Get-AttrCudaProcessTreeSnapshot -RootProcessId 100 -Processes @($sys + @((Row 100 4 $t), (Row 201 100 $t.AddSeconds(1)), (Row 203 202 $t)))\n"
            "$eqWait = Wait-AttrCudaProcessTreeGone -Snapshot $eq -WaitMs 1200 -Scan { @($sys + @((Row 203 202 $t))) }\n"
            "$reuse = Get-AttrCudaProcessTreeSnapshot -RootProcessId 100 -Processes @($sys + @((Row 100 4 $t), (Row 203 202 $t.AddSeconds(5)), (Row 202 4 $t.AddSeconds(5))))\n"
            "$s = Get-AttrCudaProcessTreeSnapshot -RootProcessId 100 -Processes @($sys + @((Row 100 4 $t), (Row 201 100 $t.AddSeconds(1))))\n"
            "$reuseWait = Wait-AttrCudaProcessTreeGone -Snapshot $s -WaitMs 1200 -Scan { @($sys + @((Row 203 202 $t.AddSeconds(5)), (Row 202 4 $t.AddSeconds(5)))) }\n"
            # r2 (sol r1 A1): "strictly older" is no longer enough: an outsider is older than the root by MORE than the 2 s clock-ambiguity band (see the r2 A1 test)
            "$old = Get-AttrCudaProcessTreeSnapshot -RootProcessId 100 -Processes @($sys + @((Row 100 4 $t), (Row 201 100 $t.AddSeconds(1)), (Row 203 202 $t.AddSeconds(-5))))\n"
            "$oldWait = Wait-AttrCudaProcessTreeGone -Snapshot $old -WaitMs 1200 -Scan { @($sys + @((Row 203 202 $t.AddSeconds(-5)))) }\n"
            "[ordered]@{ eqMembers = @($eq.members | ForEach-Object { $_.processId }); eqOthers = @($eq.others.Keys | Sort-Object); eqWait = $eqWait.confirmed;\n"
            "            eqSurvivors = @($eqWait.survivors); reuseMembers = @($reuse.members | ForEach-Object { $_.processId }); reuseWait = $reuseWait.confirmed;\n"
            "            reuseSurvivors = @($reuseWait.survivors); oldMembers = @($old.members | ForEach-Object { $_.processId }); oldOthers = @($old.others.Keys | Sort-Object);\n"
            "            oldWait = $oldWait.confirmed } | ConvertTo-Json -Compress")
        self.assertEqual(sorted(got["eqMembers"]), [201, 203], f"an orphan at the root's exact creation time is a member (fail closed): {got}")
        self.assertNotIn(203, got["eqOthers"], got)
        self.assertFalse(got["eqWait"], f"a live equal-time orphan is never a confirmed kill: {got}")
        self.assertEqual(got["eqSurvivors"], [203], got)
        self.assertIn(203, got["reuseMembers"], f"an equal-time parent is a reused number, never a proof of ancestry: {got}")
        self.assertFalse(got["reuseWait"], f"a late orphan never climbs to an outsider through an equal-time parent: {got}")
        self.assertEqual(got["reuseSurvivors"], [203], got)
        self.assertEqual(got["oldMembers"], [201], f"control: an orphan strictly older than the root is no member: {got}")
        self.assertEqual(got["oldOthers"], [0, 4, 203], got)
        self.assertTrue(got["oldWait"], f"control: a known older outsider alive in the wait is not a survivor: {got}")

    def test_r7_a_wait_row_with_no_pid_under_the_tree_is_never_a_confirmed_kill(self) -> None:
        """r7 fold-in (sol r6d hardening; fable EKDC-WAIT-NULL-PID-ROW-FAIL-CLOSED-1). The snapshot fails closed on a row with no readable pid under a member
        (descendant-unreadable); the wait dropped the same row and confirmed. It now fails closed the same way, under a recorded member, the root, or a process the
        wait found in the tree. r5 (sol r4 B3): a no-pid row under an unrelated parent is no longer ignored: it carries no identity, so it is unreadable evidence there too."""
        got = self.snapshot_and_wait(
            "$sys = @((Row 0 0 $t.AddDays(-1)), (Row 4 0 $t.AddDays(-1)))\n"
            "$s = Get-AttrCudaProcessTreeSnapshot -RootProcessId 100 -Processes @($sys + @((Row 100 4 $t), (Row 201 100 $t.AddSeconds(1)), (Row 400 4 $t.AddSeconds(-5))))\n"
            "$member = Wait-AttrCudaProcessTreeGone -Snapshot $s -WaitMs 1200 -Scan { @($sys + @((Row $null 201 $t.AddSeconds(5)))) }\n"
            "$root = Wait-AttrCudaProcessTreeGone -Snapshot $s -WaitMs 1200 -Scan { @($sys + @((Row $null 100 $t.AddSeconds(5)))) }\n"
            "$late = Wait-AttrCudaProcessTreeGone -Snapshot $s -WaitMs 1200 -Scan { @($sys + @((Row 202 201 $t.AddSeconds(4)), (Row $null 202 $t.AddSeconds(5)))) }\n"
            "$other = Wait-AttrCudaProcessTreeGone -Snapshot $s -WaitMs 1200 -Scan { @($sys + @((Row 400 4 $t.AddSeconds(-5)), (Row $null 400 $t.AddSeconds(5)))) }\n"
            "[ordered]@{ member = $member.confirmed; memberWhy = $member.error; root = $root.confirmed; late = $late.confirmed; lateWhy = $late.error;\n"
            "            other = $other.confirmed; otherWhy = $other.error } | ConvertTo-Json -Compress")
        self.assertFalse(got["member"], f"a no-pid row under a recorded member is an unreadable descendant: {got}")
        self.assertIn("descendant-unreadable", str(got["memberWhy"]), got)
        self.assertFalse(got["root"], got)
        self.assertFalse(got["late"], got)
        self.assertIn("descendant-unreadable", str(got["lateWhy"]), got)
        # r5 (sol r4 B3): a no-pid row carries no identity, so it is unreadable evidence wherever its parent is (this was a control that confirmed; it is now unconfirmed, typed)
        self.assertFalse(got["other"], f"a no-pid row under an outsider is unreadable evidence too: {got}")
        self.assertIn("row-without-pid", str(got["otherWhy"]), got)

    def test_r7_b2_the_helper_source_loads_before_the_child_starts_so_the_kill_never_waits_on_it(self) -> None:
        """r7, sol r6d B2. Invoke-VenueBoundedProcess read and compiled the helper source AFTER its child timed out, inside the -CleanupWaitMs allowance and before
        the kill: a 1600 ms read under a 1500 ms allowance spent it all, so no scan ran and the kill came after the allowance. The source is now loaded before the
        child starts. Behavior: a 1600 ms load under 1500 ms still gets its snapshot scan and the kill. A load that throws leaves the tree unknown (unconfirmed)
        and the child is still killed inside the bound. Source: the load precedes Process.Start, and nothing reads the source after the timeout."""
        module = DV / "VenueChain.psm1"
        fake = ("function Get-AttrCudaProcessTreeSnapshot { param($RootProcessId, $OperationTimeoutSec, $Baseline, $BudgetMs, $Clock, [switch]$BaselineOnly) if ($BaselineOnly) { return @{ ([int64]4) = [int64]1 } }; $global:snapCalls++; $global:snapTimeout = $OperationTimeoutSec; "
                "[pscustomobject]@{ ok = $true; rootProcessId = [int64]$RootProcessId; rootCreationTicks = [int64]1; members = @(); error = $null } }\n"
                "function Wait-AttrCudaProcessTreeGone { param($Snapshot, $WaitMs, $Clock) [pscustomobject]@{ confirmed = $true; survivors = @(); error = $null } }")
        # r7b (adversary A2 on 1413e30f): r7 loaded the source before Process.Start, which delayed a start its caller had timed against an absolute deadline. The
        # helpers are now defined once when the module loads: the fakes replace them in the module's own scope, and the old source seam is slowed (and throws) to
        # prove no call reads it. 'quick': a child that exits at once returns in well under the slow read. A3 on 1413e30f: 'late' is a wait that returns its
        # confirmation past the one cleanup allowance; that is late evidence and confirms nothing.
        late_wait = "function script:Wait-AttrCudaProcessTreeGone { param($Snapshot, $WaitMs, $Clock) if ($global:lateWait) { Start-Sleep -Milliseconds ($WaitMs + 400) }; [pscustomobject]@{ confirmed = $true; survivors = @(); error = $null } }"
        got = json.loads(run_pwsh(["-Command",
            "$ErrorActionPreference = 'Stop'\n"
            f"$m = Import-Module '{module}' -Force -DisableNameChecking -PassThru\n"
            "$loadedAtImport = & $m { $script:VenueProcessTreeHelpersLoaded }\n"
            "& $m { " + fake.replace("function Get-", "function script:Get-").split("\n")[0] + " }\n"
            "& $m { " + late_wait + " }\n"
            "& $m { function script:Get-VenueProcessTreeHelperSource { Start-Sleep -Milliseconds 3000; throw 'no call reads the source' } }\n"
            "$exe = (Get-Process -Id $PID).Path; $out = [ordered]@{ loadedAtImport = $loadedAtImport }\n"
            "$sw = [Diagnostics.Stopwatch]::StartNew()\n"
            "$q = Invoke-VenueBoundedProcess -FilePath $exe -ArgumentList @('-NoProfile', '-Command', 'exit 0') -TimeoutSec 30 -CleanupWaitMs 1500\n"
            "$out['quick'] = [ordered]@{ timedOut = $q.timedOut; exit = $q.exit; ms = $sw.ElapsedMilliseconds }\n"
            "foreach ($case in @(@('slow', $true, $false), @('late', $true, $true), @('broken', $false, $false))) {\n"
            "    $global:snapCalls = 0; $global:snapTimeout = $null; $global:lateWait = $case[2]; $flag = $case[1]\n"
            "    & $m { param($f) $script:VenueProcessTreeHelpersLoaded = $f } $flag\n"
            "    $sw = [Diagnostics.Stopwatch]::StartNew()\n"
            "    $r = Invoke-VenueBoundedProcess -FilePath $exe -ArgumentList @('-NoProfile', '-Command', 'Start-Sleep 60') -TimeoutSec 2 -CleanupWaitMs 1500\n"
            "    $out[$case[0]] = [ordered]@{ timedOut = $r.timedOut; killConfirmed = $r.killConfirmed; snapCalls = $global:snapCalls; snapTimeout = $global:snapTimeout; ms = $sw.ElapsedMilliseconds }\n"
            "}\n"
            "$out | ConvertTo-Json -Compress -Depth 4"], timeout=300).stdout.strip().splitlines()[-1])
        self.assertTrue(got["loadedAtImport"], f"the real helpers load with the module: {got}")
        self.assertFalse(got["quick"]["timedOut"], got)
        self.assertLess(got["quick"]["ms"], 2500, f"no call reads the helper source before its child starts: {got}")
        self.assertTrue(got["slow"]["timedOut"], got)
        self.assertEqual(got["slow"]["snapCalls"], 1, f"a slow helper-source read never spends the cleanup allowance: {got}")
        self.assertEqual(got["slow"]["snapTimeout"], 1, got)
        self.assertTrue(got["slow"]["killConfirmed"], got)
        self.assertTrue(got["late"]["timedOut"], got)
        self.assertFalse(got["late"]["killConfirmed"], f"a confirmation returned past the cleanup allowance confirms nothing: {got}")
        self.assertTrue(got["broken"]["timedOut"], got)
        self.assertEqual(got["broken"]["snapCalls"], 0, got)
        self.assertFalse(got["broken"]["killConfirmed"], f"a helper source that did not load is an unknown tree, an unconfirmed kill: {got}")
        self.assertLess(got["broken"]["ms"], 2000 + 1500 + 1500, f"the child is still killed inside the bound: {got}")
        text = module.read_text(encoding="utf-8")
        body = text[text.index("function Invoke-VenueBoundedProcess"):text.index("function Get-VenueDriverScriptMissing")]
        self.assertNotIn("Get-VenueProcessTreeHelperSource", body, "no call reads the helper source: not before its child starts, not inside the cleanup allowance")
        load = text.index("try { . ([scriptblock]::Create((Get-VenueProcessTreeHelperSource))); $script:VenueProcessTreeHelpersLoaded = $true }")
        self.assertLess(load, text.index("function Invoke-VenueBoundedProcess"), "the helpers are defined once, at the module's top level")
        self.assertIn("if ($cleanup.Elapsed.TotalMilliseconds -gt $CleanupWaitMs) { $treeGone = $false }", body)
        dvr = (DV / "DualVenueRunner.psm1").read_text(encoding="utf-8")
        # r2 (sol r1 A3): the listing is a script block that is never invoked, so no read (stalled, throwing or slow) can ever cost the health probe
        self.assertIn("$null = { Get-AttrCudaEmbeddedFunctionSource -Name @('Get-AttrCudaProcessTreeSnapshot', 'Wait-AttrCudaProcessTreeGone') }", dvr,
                      "adversary A3 on 76dd1e12: the discarded listing is off the synchronous probe path")
        self.assertNotIn("try { $null = Get-AttrCudaEmbeddedFunctionSource -Name @('Get-AttrCudaProcessTreeSnapshot'", dvr)

    def test_r7_b3_the_health_probe_carries_no_process_tree_helper_and_the_scan_still_reads_both(self) -> None:
        """r7, sol r6d B3. DualVenueRunner.psm1 lists the two process-tree helpers by a literal -Name so the ATTR-3 spliced-body scan reads and clears them (forced by
        test_attr3_spliced_body_scan.py test_a_dynamic_splice_source_embeds_only_bodies_the_scan_already_enumerates). That listing needs no splice: the health probe
        defined both and called neither. The probe now carries only Get-AttrCudaSessionLocked, and the literal listing stays."""
        got = json.loads(run_pwsh(["-Command",
            "$ErrorActionPreference = 'Stop'\n"
            f"Import-Module '{DV / 'DualVenueRunner.psm1'}' -Force -DisableNameChecking\n"
            "$p = New-DvHealthProbeJobText -AgentRoot 'C:\\mlvtmp\\mlv-agent'\n"
            "[ordered]@{ snap = $p.Contains('function Get-AttrCudaProcessTreeSnapshot'); wait = $p.Contains('function Wait-AttrCudaProcessTreeGone');\n"
            "            locked = $p.Contains('function Get-AttrCudaSessionLocked') } | ConvertTo-Json -Compress"], timeout=300).stdout.strip().splitlines()[-1])
        self.assertFalse(got["snap"], f"the probe never calls the snapshot helper, so it does not carry it: {got}")
        self.assertFalse(got["wait"], got)
        self.assertTrue(got["locked"], got)
        text = (DV / "DualVenueRunner.psm1").read_text(encoding="utf-8")
        self.assertIn("Get-AttrCudaEmbeddedFunctionSource -Name @('Get-AttrCudaProcessTreeSnapshot', 'Wait-AttrCudaProcessTreeGone')", text,
                      "the literal listing the ATTR-3 scan reads stays")

    def test_r2_a3_the_discarded_helper_listing_is_never_executed_on_the_probe_path(self) -> None:
        """r2, sol r1 A3 on 76dd1e12. The listing that keeps the ATTR-3 scan's literal -Name list was a synchronous extractor read inside New-DvHealthProbeJobText, so a
        read that stalled (a 65 s IOException against a 60 s bound) spent the probe's bound before the probe was submitted. It is now a script block that is never
        invoked. AST: the call sits inside a ScriptBlockExpression that is not the target of any invocation, and no CommandAst of the extractor with these names is
        reachable outside one."""
        got = json.loads(run_pwsh(["-Command",
            "$ErrorActionPreference = 'Stop'\n"
            f"$ast = [System.Management.Automation.Language.Parser]::ParseFile('{DV / 'DualVenueRunner.psm1'}', [ref]$null, [ref]$null)\n"
            "$fn = $ast.Find({ param($n) $n -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $n.Name -eq 'New-DvHealthProbeJobText' }, $true)\n"
            "$calls = @($fn.FindAll({ param($n) $n -is [System.Management.Automation.Language.CommandAst] -and $n.GetCommandName() -eq 'Get-AttrCudaEmbeddedFunctionSource' -and $n.Extent.Text -like '*Get-AttrCudaProcessTreeSnapshot*' }, $true))\n"
            "$inBlock = 0; $outside = 0; $invoked = 0\n"
            "foreach ($c in $calls) { $p = $c.Parent; $blk = $null; while ($null -ne $p -and $p -ne $fn) { if ($p -is [System.Management.Automation.Language.ScriptBlockExpressionAst]) { $blk = $p; break }; $p = $p.Parent }\n"
            "  if ($null -eq $blk) { $outside++ } else { $inBlock++; $par = $blk.Parent; if ($par -is [System.Management.Automation.Language.CommandAst] -or $par -is [System.Management.Automation.Language.InvokeMemberExpressionAst]) { $invoked++ } } }\n"
            "[ordered]@{ calls = $calls.Count; inBlock = $inBlock; outside = $outside; invoked = $invoked } | ConvertTo-Json -Compress"], timeout=300).stdout.strip().splitlines()[-1])
        self.assertEqual(got["calls"], 1, got)
        self.assertEqual(got["outside"], 0, f"the listing is never a statement that runs on the probe path: {got}")
        self.assertEqual(got["inBlock"], 1, got)
        self.assertEqual(got["invoked"], 0, f"the script block is never invoked: {got}")

    # A1-CLOCK-FREE-ANCESTRY-1 r1: the scenarios below call the REAL snapshot (never the fixture proxy) with an explicit listing taken before the root started. On a head without the
    # -Baseline parameter they call it without one, so the same scenarios run there and show the stamp-based verdicts the adversary's A1 found.
    CLOCK_FREE_PREAMBLE = (
        "$realSnapshot = 'AttrCudaArtifacts\\Get-AttrCudaProcessTreeSnapshot'\n"
        "$hasBaseline = (Get-Command $realSnapshot).Parameters.ContainsKey('Baseline')\n"
        "function Snap($rows, $bl) { if ($hasBaseline) { & $realSnapshot -RootProcessId 100 -Processes $rows -Baseline $bl } else { & $realSnapshot -RootProcessId 100 -Processes $rows } }\n"
        # what was alive BEFORE root 100 started: System (4), the idle row (0) and an old service (600, parent gone)
        "$sys = @((Row 0 0 $t.AddDays(-1)), (Row 4 0 $t.AddDays(-1)), (Row 600 999 $t.AddHours(-1)))\n"
        "$bl = @{ 0 = $t.AddDays(-1).Ticks; 4 = $t.AddDays(-1).Ticks; 600 = $t.AddHours(-1).Ticks }\n"
        "$tree = @((Row 100 4 $t), (Row 201 100 $t.AddSeconds(1)))\n")

    def test_a1_clock_free_a_rolled_back_live_orphan_is_never_a_proven_outsider(self) -> None:
        """A1-CLOCK-FREE-ANCESTRY-1 r1 (adversary A1, introduced, on 141a7bd4 and d3e7d6d5). The wall clock was stepped back by 10 s (more than the 2 s band) with no stamp ahead of
        it. A live orphan 203 (its parent 202, a member, exited) reads 10 s OLDER than the root although it started after it; and a process that recycled the dead parent's number
        reads older still, under an old outsider. Stamps cannot prove ancestry then: only the listing taken before the root started can. 203 is in no such listing, so it is a
        member, the wait names it a survivor and the kill is NOT confirmed. Controls: a process the listing holds, and a new direct child of one, are outsiders and the wait
        confirms the kill with them alive."""
        got = self.snapshot_and_wait(
            self.CLOCK_FREE_PREAMBLE +
            # (1) rollback beyond the band: orphan 203 (parent 202 gone) reads 10 s older than the root
            "$a = Snap @($sys + $tree + @((Row 203 202 $t.AddSeconds(-10)))) $bl\n"
            "$aWait = Wait-AttrCudaProcessTreeGone -Snapshot $a -WaitMs 1200 -Scan { @($sys + @((Row 203 202 $t.AddSeconds(-10)))) }\n"
            # (2) recycled parent number: 202 is now a process with parent 4 reading older than 203, so a stamp climb 203 -> 202 -> 4 would end at an outsider
            "$b = Snap @($sys + $tree + @((Row 202 4 $t.AddSeconds(-20)), (Row 203 202 $t.AddSeconds(-10)))) $bl\n"
            "$bWait = Wait-AttrCudaProcessTreeGone -Snapshot $b -WaitMs 1200 -Scan { @($sys + @((Row 202 4 $t.AddSeconds(-20)), (Row 203 202 $t.AddSeconds(-10)))) }\n"
            # controls: a baseline process, and a new direct child of one (stamp after the root), are outsiders
            "$c = Snap @($sys + $tree + @((Row 700 4 $t.AddSeconds(5)))) $bl\n"
            "$cWait = Wait-AttrCudaProcessTreeGone -Snapshot $c -WaitMs 1200 -Scan { @($sys + @((Row 700 4 $t.AddSeconds(5)), (Row 701 700 $t.AddSeconds(6)))) }\n"
            "$c2Wait = Wait-AttrCudaProcessTreeGone -Snapshot $c -WaitMs 1200 -Scan { @($sys + @((Row 700 4 $t.AddSeconds(5)), (Row 702 600 $t.AddSeconds(6)))) }\n"
            "[ordered]@{ c2 = $c2Wait.confirmed; aMembers = @($a.members | ForEach-Object { $_.processId }); aOthers = @($a.others.Keys | Sort-Object); aWait = $aWait.confirmed; aSurvivors = @($aWait.survivors);\n"
            "            bMembers = @($b.members | ForEach-Object { $_.processId }); bOthers = @($b.others.Keys | Sort-Object); bWait = $bWait.confirmed; bSurvivors = @($bWait.survivors);\n"
            "            cMembers = @($c.members | ForEach-Object { $_.processId }); cOthers = @($c.others.Keys | Sort-Object); cWait = $cWait.confirmed; cSurvivors = @($cWait.survivors) } | ConvertTo-Json -Compress")
        self.assertIn(203, got["aMembers"], f"a rolled-back live orphan is a member: {got}")
        self.assertNotIn(203, got["aOthers"], got)
        self.assertFalse(got["aWait"], f"a live orphan reading older after a clock rollback must never confirm the kill: {got}")
        self.assertEqual(got["aSurvivors"], [203], got)
        self.assertIn(203, got["bMembers"], f"a recycled parent number reading older is no proof of ancestry: {got}")
        self.assertNotIn(203, got["bOthers"], got)
        self.assertIn(202, got["bOthers"], f"the recycled holder is a direct child of a baseline process: an outsider itself: {got}")
        self.assertFalse(got["bWait"], got)
        self.assertEqual(got["bSurvivors"], [203], got)
        self.assertEqual(sorted(got["cOthers"]), [0, 4, 600, 700], f"control: baseline processes and their new direct children are outsiders: {got}")
        self.assertEqual(got["cMembers"], [201], got)
        self.assertEqual(got["cSurvivors"], [701], f"a grandchild started AFTER the root by a non-baseline process is unproven (fail closed): {got}")
        self.assertFalse(got["cWait"], got)
        self.assertTrue(got["c2"], f"control: a new direct child of a baseline process alive in the wait is not a survivor: {got}")

    def test_a1_clock_free_the_baseline_is_the_only_proof_and_a_missing_one_is_an_unknown_tree(self) -> None:
        """A1-CLOCK-FREE-ANCESTRY-1 r1. -BaselineOnly lists pid -> creation ticks (null when nothing could be read). A snapshot with no usable listing is an UNKNOWN tree (never
        an empty one), and a root that is itself in the listing proves nothing. A baseline row never becomes a member by holding a member's pid number, and a baseline pid
        with ANOTHER stamp is not that process. A tree whose wait scan shows only baseline rows is confirmed gone, with no stamp compared with the root's."""
        got = self.snapshot_and_wait(
            "$realSnapshot = 'AttrCudaArtifacts\\Get-AttrCudaProcessTreeSnapshot'\n"
            "$sys = @((Row 0 0 $t.AddDays(-1)), (Row 4 0 $t.AddDays(-1)), (Row 600 999 $t.AddHours(-1)))\n"
            "$tree = @((Row 100 4 $t), (Row 201 100 $t.AddSeconds(1)))\n"
            "$bl = & $realSnapshot -BaselineOnly -Processes @($sys + @((Row 9 4 $null)))\n"
            "$none = & $realSnapshot -BaselineOnly -Processes @()\n"
            "$noBase = & $realSnapshot -RootProcessId 100 -Processes @($sys + $tree) -Baseline $null\n"
            "$emptyBase = & $realSnapshot -RootProcessId 100 -Processes @($sys + $tree) -Baseline @{}\n"
            "$rootIn = & $realSnapshot -RootProcessId 100 -Processes @($sys + $tree) -Baseline @{ 100 = $t.Ticks; 4 = $t.AddDays(-1).Ticks }\n"
            # baseline process 600 holds member 201's number is impossible; here baseline 500 has parent 201 (a reused number): not adopted, an outsider
            "$s = & $realSnapshot -RootProcessId 100 -Processes @($sys + $tree + @((Row 500 201 $t.AddHours(-2)))) -Baseline @{ 0 = $t.AddDays(-1).Ticks; 4 = $t.AddDays(-1).Ticks; 600 = $t.AddHours(-1).Ticks; 500 = $t.AddHours(-2).Ticks }\n"
            "$sWait = Wait-AttrCudaProcessTreeGone -Snapshot $s -WaitMs 1200 -Scan { @($sys + @((Row 500 201 $t.AddHours(-2)))) }\n"
            # a baseline pid holding ANOTHER stamp is a new process: under member 201 it is a survivor
            "$diff = Wait-AttrCudaProcessTreeGone -Snapshot $s -WaitMs 1200 -Scan { @($sys + @((Row 500 201 $t.AddHours(-1)))) }\n"
            "[ordered]@{ blKeys = @($bl.Keys | Sort-Object); blTicks = $bl[[int64]600][0]; blParent = $bl[[int64]600][1]; blWant = $t.AddHours(-1).Ticks; none = ($null -eq $none); noBase = $noBase.ok; noBaseWhy = $noBase.error; emptyBase = $emptyBase.ok;\n"
            "            rootIn = $rootIn.ok; rootInWhy = $rootIn.error; sOk = $s.ok; sMembers = @($s.members | ForEach-Object { $_.processId }); sOthers = @($s.others.Keys | Sort-Object);\n"
            "            sWait = $sWait.confirmed; diff = $diff.confirmed; diffSurvivors = @($diff.survivors) } | ConvertTo-Json -Compress")
        self.assertEqual(sorted(got["blKeys"]), [0, 4, 600], f"a row with no readable stamp is not in the listing: {got}")
        self.assertEqual(got["blTicks"], got["blWant"], got)
        self.assertEqual(got["blParent"], 999, f"the listing keeps the parent pid beside the stamp: {got}")
        self.assertTrue(got["none"], got)
        self.assertFalse(got["noBase"], got)
        self.assertEqual(got["noBaseWhy"], "baseline-unknown", got)
        self.assertFalse(got["emptyBase"], got)
        self.assertFalse(got["rootIn"], got)
        self.assertIn("root-in-baseline", got["rootInWhy"], got)
        self.assertTrue(got["sOk"], got)
        # sol r2 A1 on b428e461: a child of a member is a member even when pid, stamp and parent number match a baseline row (indistinguishable from a recycled-number impostor): fail closed
        self.assertEqual(sorted(got["sMembers"]), [201, 500], f"a baseline-looking child of a member's number is a member, never an outsider: {got}")
        self.assertNotIn(500, got["sOthers"], got)
        self.assertFalse(got["sWait"], f"a baseline-looking row under a member's number is not confirmed gone: {got}")
        self.assertFalse(got["diff"], f"a baseline number with another stamp under a member is a new process: {got}")
        self.assertEqual(got["diffSurvivors"], [500], got)

    def test_a1_clock_free_both_launch_sites_take_the_listing_before_the_root_starts_and_no_stamp_ordering_remains(self) -> None:
        """A1-CLOCK-FREE-ANCESTRY-1 r1, source. Invoke-VenueBoundedProcess lists the processes before Process.Start and passes the listing to the snapshot; the snapshot and the wait
        classify an outsider with no `-lt`/`-gt` between two creation stamps (only the future-row check compares a stamp with the clock, and it can only make a kill unconfirmed)."""
        venue = (DV / "VenueChain.psm1").read_text(encoding="utf-8")
        body = venue[venue.index("function Invoke-VenueBoundedProcess"):venue.index("function Get-VenueDriverScriptMissing")]
        self.assertLess(body.index("Get-AttrCudaProcessTreeSnapshot -BaselineOnly"), body.index("[Diagnostics.Process]::Start($psi)"), "the listing precedes the root's start")
        self.assertIn("Get-AttrCudaProcessTreeSnapshot -RootProcessId $p.Id -Baseline $script:VenueBaseline", body)
        src = ARTIFACTS_MODULE.read_text(encoding="utf-8")
        snap = src[src.index("function Get-AttrCudaProcessTreeSnapshot"):src.index("function Wait-AttrCudaProcessTreeGone")]
        wait = src[src.index("function Wait-AttrCudaProcessTreeGone"):src.index("function Get-AttrCudaProcessCpuSnapshot")]
        cut = snap[snap.index("$late = @{}"):snap.index("$others = @{}")]
        self.assertNotRegex(cut, r"-(lt|gt|le|ge)\b", "no ordering of two stamps decides ancestry in the snapshot")
        unproven = wait[wait.index("$unproven = @{}"):wait.index("$adopted.Add([int64]$q)")]
        self.assertNotRegex(unproven, r"-(lt|gt|le|ge)\b", "no ordering of two stamps decides ancestry in the wait")
        self.assertNotIn("$climb", cut + unproven, "no ParentProcessId climb through processes the listing does not hold")
        # R3 (sol r9 B1): the ONE ordering left is the belt inside the baseline-identity test ($inBase, defined outside the two sections above): a baseline entry not strictly older than the root's own
        # stamp matches nothing. It only removes outsiders (a kill can only become unconfirmed), so it does not reopen the stepped-back-clock hole this test pins shut.
        self.assertIn("([int64]$BaseTicks -lt [int64]$rootTicks)", snap[:snap.index("$late = @{}")])
        self.assertIn("([int64]$BaseTicks -lt [int64]$rootStamp)", wait[:wait.index("$unproven = @{}")])

    def test_a1_clock_free_a_recycled_pid_that_repeats_a_baseline_stamp_is_not_that_process_unless_its_parent_matches(self) -> None:
        """sol A1 on 91e548f8. The listing records pid, stamp AND parent pid. Baseline process 600 (stamp t-1h, parent 999) died; after a clock rollback a live DESCENDANT took
        pid 600 and the very same stamp, under member 201. Pid and stamp alone would call it the baseline process; its parent (201, not 999) proves it is not. Control: the
        real 600 (parent 999) alive is an outsider and the kill is confirmed."""
        got = self.snapshot_and_wait(
            "$realSnapshot = 'AttrCudaArtifacts\\Get-AttrCudaProcessTreeSnapshot'\n"
            "$sys0 = @((Row 0 0 $t.AddDays(-1)), (Row 4 0 $t.AddDays(-1)))\n"
            "$tree = @((Row 100 4 $t), (Row 201 100 $t.AddSeconds(1)))\n"
            "$bl = & $realSnapshot -BaselineOnly -Processes @($sys0 + @((Row 600 999 $t.AddHours(-1))))\n"
            "$a = & $realSnapshot -RootProcessId 100 -Processes @($sys0 + $tree + @((Row 600 201 $t.AddHours(-1)))) -Baseline $bl\n"
            "$aWait = Wait-AttrCudaProcessTreeGone -Snapshot $a -WaitMs 1200 -Scan { @($sys0 + @((Row 600 201 $t.AddHours(-1)))) }\n"
            "$b = & $realSnapshot -RootProcessId 100 -Processes @($sys0 + $tree + @((Row 600 999 $t.AddHours(-1)))) -Baseline $bl\n"
            "$bWait = Wait-AttrCudaProcessTreeGone -Snapshot $b -WaitMs 1200 -Scan { @($sys0 + @((Row 600 999 $t.AddHours(-1)))) }\n"
            "[ordered]@{ aMembers = @($a.members | ForEach-Object { $_.processId }); aOthers = @($a.others.Keys | Sort-Object); aWait = $aWait.confirmed; aSurvivors = @($aWait.survivors);\n"
            "            bMembers = @($b.members | ForEach-Object { $_.processId }); bOthers = @($b.others.Keys | Sort-Object); bWait = $bWait.confirmed } | ConvertTo-Json -Compress")
        self.assertIn(600, got["aMembers"], f"a pid + stamp repeat under a member is a member: {got}")
        self.assertNotIn(600, got["aOthers"], got)
        self.assertFalse(got["aWait"], got)
        self.assertEqual(got["aSurvivors"], [600], got)
        self.assertEqual(got["bMembers"], [201], f"control: the real baseline process is no member: {got}")
        self.assertIn(600, got["bOthers"], got)
        self.assertTrue(got["bWait"], got)

    def test_r3_sol_r9_b2_a_scan_that_lands_past_the_bound_is_rejected_and_the_kill_is_the_next_act(self) -> None:
        """R3 (sol r9 B2 on d35aca43). User-mode code cannot stop its own thread being suspended between the dispatch guard and the CIM call, so no guard order closes that window; the contract the
        code CAN keep is pinned here by driving the clock past the bound INSIDE the query seam (the stub of Get-CimInstance is the scan that lands late). (1) The native OperationTimeoutSec handed to
        the query never exceeds the whole seconds left at the guard (the guard read 1101 ms left: timeout 1). (2) The result that lands past the bound is rejected (the tree is unknown, the kill
        unconfirmed). (3) NOTHING else waits between that result and the kill: the next event is the root's wait seam, which grants no wait on a spent allowance, and no confirmation scan, second
        query or sleep runs. Two shapes: the early record (TimeoutSec >= 5, fake clock) and the cleanup record (TimeoutSec < 5, the real cleanup stopwatch, a 1.6 s scan against 1.5 s)."""
        module = DV / "VenueChain.psm1"
        stubs = (
            LISTING_PROOF_ONLY +
            "& $m { function script:New-VenueBoundedClock { $c = [pscustomobject]@{}; Add-Member -InputObject $c -MemberType ScriptProperty -Name Elapsed -Value { [pscustomobject]@{ TotalMilliseconds = [double]$global:fakeMs } }; $c }\n"
            "  function script:Wait-VenueBoundedExit { param($Process, $Clock, [double]$BoundMs) $left = $BoundMs - [double](& $Clock); $global:ev.Add(('exit-wait left=' + [int][Math]::Round($left)))\n"
            "    if ($global:waitJumps.Count -gt 0) { $global:fakeMs = [double]$global:waitJumps[0]; $global:waitJumps.RemoveAt(0) } elseif ($left -gt 0.0) { $global:fakeMs = [double]$global:fakeMs + $left }; $false }\n"
            "  function script:Get-AttrCudaProcessTreeSnapshot { param($RootProcessId, $OperationTimeoutSec, $Baseline, [double]$BudgetMs, $Clock, [switch]$BaselineOnly)\n"
            "    if ($BaselineOnly) { return @{ ([int64]4) = [int64[]]@(1) } }\n"
            "    $global:ev.Add('snapshot'); & $script:realSnap @PSBoundParameters }\n"
            "  function script:Get-CimInstance { [CmdletBinding()] param($ClassName, $Property, $OperationTimeoutSec) $global:ev.Add(('cim timeout=' + $OperationTimeoutSec)); if ($global:lateSleepMs -gt 0) { Start-Sleep -Milliseconds $global:lateSleepMs } else { $global:fakeMs = 5400.0 }; @() }\n"
            "  function script:Wait-AttrCudaProcessTreeGone { param($Snapshot, $WaitMs, $Clock) $global:ev.Add('tree-wait'); [pscustomobject]@{ confirmed = $true; survivors = @(); error = $null } } }\n")
        run = (
            "$out = [ordered]@{}\n"
            # name, TimeoutSec, CleanupWaitMs, wait jumps, late sleep (real ms; 0 = the fake clock jumps past the bound)
            "foreach ($case in @(@('early', 5, 1500, @(3899.0), 0), @('cleanup', 2, 1500, @(2001.0), 1600))) {\n"
            "  $global:ev = [System.Collections.Generic.List[string]]::new(); $global:fakeMs = 0.0; $global:lateSleepMs = [int]$case[4]\n"
            "  $global:waitJumps = [System.Collections.Generic.List[double]]::new(); foreach ($j in $case[3]) { $global:waitJumps.Add([double]$j) }\n"
            "  $r = Invoke-VenueBoundedProcess -FilePath $exe -ArgumentList @('-NoProfile', '-Command', 'Start-Sleep 60') -TimeoutSec ([int]$case[1]) -CleanupWaitMs ([int]$case[2])\n"
            "  $out[$case[0]] = [ordered]@{ events = @($global:ev); timedOut = $r.timedOut; killConfirmed = $r.killConfirmed }\n"
            "}\n"
            "$out | ConvertTo-Json -Compress -Depth 5")
        proc = run_pwsh(["-Command", self.ABSOLUTE_DEADLINE_PRELUDE.replace("{module}", str(module)) + stubs + run], timeout=300)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        got = json.loads(proc.stdout.strip().splitlines()[-1])
        early, cleanup = got["early"], got["cleanup"]
        for name, c in (("early", early), ("cleanup", cleanup)):
            self.assertTrue(c["timedOut"], f"{name}: {got}")
            self.assertFalse(c["killConfirmed"], f"{name}: a result that landed past the bound is rejected: the tree is unknown, the kill unconfirmed: {got}")
            self.assertNotIn("tree-wait", c["events"], f"{name}: no confirmation scan runs after a late result: {got}")
            self.assertEqual(sum(1 for e in c["events"] if e.startswith("cim ")), 1, f"{name}: exactly the one late query, no second scan: {got}")
        self.assertEqual(early["events"], ["exit-wait left=3000", "snapshot", "cim timeout=1", "exit-wait left=-400"],
                         f"(1) the query is granted the whole seconds left at the guard (1101 ms: 1 s); (3) after the late result the next event is the spent root wait, which grants no wait: {early}")
        self.assertEqual(cleanup["events"], ["exit-wait left=2000", "snapshot", "cim timeout=1"],
                         f"cleanup record: the granted timeout fits the cleanup bound and the late result is followed by nothing but the kill: {cleanup}")

    def test_r3_sol_r9_b1_a_baseline_match_at_or_after_the_roots_own_stamp_is_never_an_outsider(self) -> None:
        """R3 (sol r9 B1 on d35aca43). Identity is (pid, creation stamp, parent pid); on Windows that triple names ONE process for the whole boot, and a process in the listing taken before
        the root started was created BEFORE the root, so its stamp is strictly older than the root's. The code reads the stamp at full precision (([datetime]CreationDate).ToUniversalTime().Ticks
        at every site), so a repeat can only come from a stamp that collides with the root's (a coarse or reformatted value) or from a stepped-back clock. A late row that repeats a baseline
        tuple whose stamp is AT or AFTER the root's own stamp contradicts 'alive before the root' and is never classified an outsider (snapshot, wait, and the direct-parent path), so the
        kill is UNCONFIRMED (fail closed). Controls: a baseline stamp strictly older than the root's stays an outsider, and the kill is confirmed."""
        got = self.snapshot_and_wait(
            "$sys0 = @((Row 0 0 $t.AddDays(-1)), (Row 4 0 $t.AddDays(-1)))\n"
            "$tree = @((Row 100 4 $t), (Row 201 100 $t.AddSeconds(1)))\n"
            "$o = [ordered]@{}\n"
            # name, stamp of the repeated baseline process 600 (parent 999)
            "foreach ($case in @(@('older', $t.AddSeconds(-30)), @('equal', $t), @('after', $t.AddSeconds(2)))) {\n"
            "  $st = $case[1]\n"
            "  $bl = @{ 0 = $t.AddDays(-1).Ticks; 4 = $t.AddDays(-1).Ticks; 600 = [int64[]]@($st.Ticks, 999) }\n"
            "  $s = & $realSnapshot -RootProcessId 100 -Processes @($sys0 + $tree + @((Row 600 999 $st))) -Baseline $bl\n"
            "  $w = Wait-AttrCudaProcessTreeGone -Snapshot $s -WaitMs 1200 -Scan { @($sys0 + @((Row 600 999 $st))) }\n"
            # the wait on its own: a snapshot (hand-made, as an older one) whose baseline holds that tuple
            "  $hand = [pscustomobject]@{ ok = $true; rootProcessId = 100; rootCreationTicks = $t.Ticks; members = @(); others = @{}; baseline = @{ 0 = [int64[]]@($t.AddDays(-1).Ticks); 4 = [int64[]]@($t.AddDays(-1).Ticks); 600 = [int64[]]@($st.Ticks, 999) } }\n"
            "  $hw = Wait-AttrCudaProcessTreeGone -Snapshot $hand -WaitMs 1200 -Scan { @($sys0 + @((Row 600 999 $st))) }\n"
            # the direct-parent path: a new child 700 of baseline process 500 (stamp as above)
            "  $bl2 = @{ 0 = $t.AddDays(-1).Ticks; 4 = $t.AddDays(-1).Ticks; 500 = [int64[]]@($st.Ticks, 4) }\n"
            "  $s2 = & $realSnapshot -RootProcessId 100 -Processes @($sys0 + $tree + @((Row 500 4 $st), (Row 700 500 $t.AddSeconds(5)))) -Baseline $bl2\n"
            "  $w2 = Wait-AttrCudaProcessTreeGone -Snapshot $s2 -WaitMs 1200 -Scan { @($sys0 + @((Row 500 4 $st), (Row 700 500 $t.AddSeconds(5)))) }\n"
            "  $o[$case[0]] = [ordered]@{ members = @($s.members | ForEach-Object { $_.processId } | Sort-Object); others = @($s.others.Keys | Sort-Object); confirmed = $w.confirmed; survivors = @($w.survivors);\n"
            "                              handConfirmed = $hw.confirmed; handSurvivors = @($hw.survivors); parentOthers = @($s2.others.Keys | Sort-Object); parentConfirmed = $w2.confirmed }\n"
            "}\n"
            "$o | ConvertTo-Json -Compress -Depth 5")
        older = got["older"]
        self.assertIn(600, older["others"], f"control: a baseline process strictly older than the root is an outsider: {got}")
        self.assertTrue(older["confirmed"], f"control: the kill is confirmed with that outsider alive: {got}")
        self.assertTrue(older["handConfirmed"], got)
        self.assertTrue(older["parentConfirmed"], f"control: a new child of a strictly older baseline process is an outsider: {got}")
        for name in ("equal", "after"):
            c = got[name]
            self.assertNotIn(600, c["others"], f"{name}: a baseline match not older than the root is no outsider: {got}")
            self.assertIn(600, c["members"], got)
            self.assertFalse(c["confirmed"], f"{name}: a late row repeating that tuple must not confirm the kill: {got}")
            self.assertEqual(c["survivors"], [600], got)
            self.assertFalse(c["handConfirmed"], f"{name}: the wait applies the same ordering to the snapshot's own baseline: {got}")
            self.assertEqual(c["handSurvivors"], [600], got)
            self.assertNotIn(700, c["parentOthers"], got)
            self.assertFalse(c["parentConfirmed"], f"{name}: a child of a baseline process not older than the root is unproven: {got}")

    def test_r5_sol_r4_b2_a_clock_that_reads_nothing_or_stands_still_never_holds_the_wait_open(self) -> None:
        """r5 (sol r4 B2 on eb70c475). `-Clock {}` returns nothing, which [double] turns into 0 on every read: with a survivor that never goes, the loop test kept the whole 1200 ms bound, every
        scan was granted and the wait never returned. A clock read that is not ONE finite number (nothing, $null, a string, NaN, two values) is now a spent bound ('clock-unreadable'), and every
        read is held to the helper's own stopwatch, so a caller clock that stands still ends the wait inside the bound too ('clock-not-advancing'). Each returns unconfirmed, inside the bound.
        Controls: a real caller clock with the survivor is an ordinary unconfirmed wait ('survivors') that ends at the bound, and with the tree gone it confirms."""
        body = (
            "$sys = @((Row 0 0 $t.AddDays(-1)), (Row 4 0 $t.AddDays(-1)))\n"
            "$s = & $realSnapshot -RootProcessId 100 -Processes @($sys + @((Row 100 4 $t))) -Baseline (& $realSnapshot -BaselineOnly -Processes $sys)\n"
            "$o = [ordered]@{}\n"
            "$cases = [ordered]@{ empty = {}; null = { $null }; text = { 'soon' }; nan = { [double]::NaN }; two = { 1.0; 2.0 }; still = { 5.0 } }\n"
            "foreach ($k in @($cases.Keys)) {\n"
            "  $global:n = 0; $sw = [Diagnostics.Stopwatch]::StartNew()\n"
            "  $w = Wait-AttrCudaProcessTreeGone -Snapshot $s -WaitMs 1200 -Clock $cases[$k] -Scan { $global:n++; @($sys + @((Row 100 4 $t))) }\n"
            "  $o[$k] = [ordered]@{ confirmed = $w.confirmed; why = $w.error; ms = $sw.Elapsed.TotalMilliseconds; survivors = @($w.survivors) }\n"
            "}\n"
            "foreach ($k in @('real', 'gone')) {\n"
            "  $global:real = [Diagnostics.Stopwatch]::StartNew(); $sw = [Diagnostics.Stopwatch]::StartNew()\n"
            "  $w = Wait-AttrCudaProcessTreeGone -Snapshot $s -WaitMs 1200 -Clock { $global:real.Elapsed.TotalMilliseconds } -Scan { if ($k -eq 'real') { @($sys + @((Row 100 4 $t))) } else { @($sys) } }\n"
            "  $o[$k] = [ordered]@{ confirmed = $w.confirmed; why = $w.error; ms = $sw.Elapsed.TotalMilliseconds; survivors = @($w.survivors) }\n"
            "}\n"
            # adversary A3 on 1c3c94f9: a clock block that writes a number and THEN throws left that number in the read, so an empty scan confirmed before the throw was ever counted
            "$global:n = 0; $w = Wait-AttrCudaProcessTreeGone -Snapshot $s -WaitMs 1200 -Clock { 0.0; throw 'clock-down' } -Scan { $global:n++; @($sys) }\n"
            "$o['valueThenThrow'] = [ordered]@{ confirmed = $w.confirmed; why = $w.error; scans = $global:n }\n"
            "$o | ConvertTo-Json -Compress -Depth 4")
        try:
            got = self.snapshot_and_wait(body, timeout=180)
        except subprocess.TimeoutExpired:
            self.fail("sol r4 B2: the wait never returned: a caller clock that reads nothing held the bounded wait open (killed after 180 s)")
        for name in ("empty", "null", "text", "nan", "two", "still"):
            c = got[name]
            self.assertIs(c["confirmed"], False, f"{name}: {got}")
            self.assertLess(c["ms"], 3000, f"{name}: the wait returns inside its bound whatever the caller's clock reads: {got}")
            self.assertEqual(c["why"], "clock-not-advancing" if name == "still" else "clock-unreadable", f"{name}: the refusal is typed: {got}")
        self.assertIs(got["real"]["confirmed"], False, got)
        self.assertEqual(got["real"]["why"], "survivors", got)
        self.assertEqual(got["real"]["survivors"], [100], got)
        # a 1200 ms bound scans only while 1.1 s (CIM's 1 s floor plus the 100 ms margin) is left: about 100 ms of real scanning
        self.assertGreater(got["real"]["ms"], 90, f"control: a real clock scans until only the floor is left: {got}")
        self.assertLess(got["real"]["ms"], 3000, got)
        self.assertIs(got["gone"]["confirmed"], True, f"control: a real clock with the tree gone confirms: {got}")
        self.assertIs(got["valueThenThrow"]["confirmed"], False, f"adversary A3: a clock that throws after writing a number is unreadable, even with the tree gone: {got}")
        self.assertEqual(got["valueThenThrow"]["why"], "clock-unreadable", got)
        self.assertEqual(got["valueThenThrow"]["scans"], 0, f"no scan is granted on an unreadable clock: {got}")

    def test_r5_sol_r4_b3_a_row_with_no_pid_is_unreadable_evidence_wherever_its_parent_is(self) -> None:
        """r5 (sol r4 B3 on eb70c475). The sol literal: a valid snapshot of root 100 at T (no members, baseline process 400 older than T); the wait's scan holds baseline 400 and
        {ProcessId=$null; ParentProcessId=900; CreationDate=T+1s}, 900 absent and unrecorded. The row was kept only by its parent, 900 was neither expanded nor adopted, so the row was dropped
        and the kill confirmed. A row with no readable pid carries no identity, so its ancestry cannot be proved: it is unreadable evidence wherever its parent is and the scan confirms
        nothing. The snapshot (sibling) makes the tree unknown on the same row. Control: the same scan without the row confirms."""
        got = self.snapshot_and_wait(
            "$sys0 = @((Row 0 0 $t.AddDays(-1)), (Row 4 0 $t.AddDays(-1)), (Row 400 4 $t.AddHours(-1)))\n"
            "$bl = & $realSnapshot -BaselineOnly -Processes $sys0\n"
            "$s = & $realSnapshot -RootProcessId 100 -Processes @($sys0 + @((Row 100 4 $t))) -Baseline $bl\n"
            "$noPid = [pscustomobject]@{ ProcessId = $null; ParentProcessId = 900; CreationDate = $t.AddSeconds(1) }\n"
            "$w = Wait-AttrCudaProcessTreeGone -Snapshot $s -WaitMs 1200 -Scan { @($sys0 + @($noPid)) }\n"
            "$snap = & $realSnapshot -RootProcessId 100 -Processes @($sys0 + @((Row 100 4 $t), $noPid)) -Baseline $bl\n"
            "$ctl = Wait-AttrCudaProcessTreeGone -Snapshot $s -WaitMs 1200 -Scan { @($sys0) }\n"
            "[ordered]@{ sOk = $s.ok; confirmed = $w.confirmed; why = $w.error; snapOk = $snap.ok; snapWhy = $snap.error; ctl = $ctl.confirmed } | ConvertTo-Json -Compress")
        self.assertIs(got["sOk"], True, got)
        self.assertIs(got["confirmed"], False, f"a no-pid row under an absent, unrecorded parent must not confirm the kill: {got}")
        self.assertIn("row-without-pid", str(got["why"]), got)
        self.assertIs(got["snapOk"], False, f"sibling: the snapshot cannot classify a no-pid row either: {got}")
        self.assertIn("row-without-pid", str(got["snapWhy"]), got)
        self.assertIs(got["ctl"], True, f"control: the same scan without the row confirms: {got}")

    def test_r2_sol_a1_a2_a9_a_baseline_look_alike_under_the_tree_is_a_member_an_outsider_keeps_its_parent_and_a_blind_row_confirms_nothing(self) -> None:
        """sol r2 on b428e461. A1: baseline process 600 (parent 100, stamp t-30s) died, the old 100 died, the root reuses 100 and its child reuses 600 and (after a rollback) the very
        stamp: pid, stamp and parent number all match the baseline row, yet it is a descendant. A child of the root or a member is a member whatever the listing says, and the wait
        (root already exited) still finds it. A2: an outsider the snapshot recorded (700, parent 4) is that process only while its parent is still 4; a replacement under a tree
        descendant's number (parent 202, itself gone) is unproven. A9: a scan row with neither a pid nor a parent is no evidence, so a scan holding one confirms nothing."""
        got = self.snapshot_and_wait(
            "$realSnapshot = 'AttrCudaArtifacts\\Get-AttrCudaProcessTreeSnapshot'\n"
            "$sys0 = @((Row 0 0 $t.AddDays(-1)), (Row 4 0 $t.AddDays(-1)))\n"
            "$bl = & $realSnapshot -BaselineOnly -Processes @($sys0 + @((Row 100 4 $t.AddHours(-1)), (Row 600 100 $t.AddSeconds(-30))))\n"
            "$a = & $realSnapshot -RootProcessId 100 -Processes @($sys0 + @((Row 100 4 $t), (Row 600 100 $t.AddSeconds(-30)))) -Baseline $bl\n"
            "$aWait = Wait-AttrCudaProcessTreeGone -Snapshot $a -WaitMs 1200 -Scan { @($sys0 + @((Row 600 100 $t.AddSeconds(-30)))) }\n"
            "$bl2 = & $realSnapshot -BaselineOnly -Processes $sys0\n"
            "$s = & $realSnapshot -RootProcessId 100 -Processes @($sys0 + @((Row 100 4 $t), (Row 201 100 $t.AddSeconds(1)), (Row 700 4 $t.AddSeconds(2)))) -Baseline $bl2\n"
            "$sameWait = Wait-AttrCudaProcessTreeGone -Snapshot $s -WaitMs 1200 -Scan { @($sys0 + @((Row 700 4 $t.AddSeconds(2)))) }\n"
            "$replWait = Wait-AttrCudaProcessTreeGone -Snapshot $s -WaitMs 1200 -Scan { @($sys0 + @((Row 700 202 $t.AddSeconds(2)))) }\n"
            "$blind = Wait-AttrCudaProcessTreeGone -Snapshot $s -WaitMs 1200 -Scan { @($sys0 + @([pscustomobject]@{ ProcessId = $null; ParentProcessId = $null; CreationDate = $null })) }\n"
            "$empty = Wait-AttrCudaProcessTreeGone -Snapshot $s -WaitMs 1200 -Scan { @($sys0) }\n"
            "$nullMembers = Wait-AttrCudaProcessTreeGone -Snapshot ([pscustomobject]@{ ok = $true; rootProcessId = 100; rootCreationTicks = 1; members = $null }) -WaitMs 1200 -Scan { @() }\n"
            "[ordered]@{ nullMembers = $nullMembers.confirmed; aMembers = @($a.members | ForEach-Object { $_.processId }); aWait = $aWait.confirmed; aSurvivors = @($aWait.survivors); sOthers = @($s.others.Keys | Sort-Object);\n"
            "            sameWait = $sameWait.confirmed; replWait = $replWait.confirmed; replSurvivors = @($replWait.survivors); blind = $blind.confirmed; blindWhy = $blind.error; empty = $empty.confirmed } | ConvertTo-Json -Compress")
        self.assertEqual(got["aMembers"], [600], f"a baseline look-alike under the root is a member: {got}")
        self.assertFalse(got["aWait"], got)
        self.assertEqual(got["aSurvivors"], [600], got)
        self.assertIn(700, got["sOthers"], got)
        self.assertTrue(got["sameWait"], f"control: the recorded outsider with its own parent is not a survivor: {got}")
        self.assertFalse(got["replWait"], f"a replacement under another parent number is unproven: {got}")
        self.assertEqual(got["replSurvivors"], [700], got)
        self.assertFalse(got["blind"], got)
        self.assertIn("descendant-unreadable", str(got["blindWhy"]), got)
        self.assertTrue(got["empty"], got)
        self.assertFalse(got["nullMembers"], f"a members field that is null is an unknown tree (sol r2-b A7): {got}")
        venue = (DV / "VenueChain.psm1").read_text(encoding="utf-8")
        body = venue[venue.index("function Invoke-VenueBoundedProcess"):venue.index("function Get-VenueDriverScriptMissing")]
        # sol r2-b A4: a short grant never reuses a listing older than 30 s; A2: a listing past the whole allowance starts no child, and a root seen exiting after the allowance is a timeout
        self.assertIn("} elseif ($TimeoutSec -lt 5 -and $null -ne $script:VenueBaselineClock -and $script:VenueBaselineClock.Elapsed.TotalSeconds -gt 30) {", body)
        self.assertLess(body.index("if ($censusClock.Elapsed.TotalMilliseconds -ge $TimeoutSec * 1000.0) { return"), body.index("[Diagnostics.Process]::Start($psi)"))
        self.assertIn("$timedOut = (-not $exited) -or ($censusClock.Elapsed.TotalMilliseconds -gt $TimeoutSec * 1000.0)", body)   # R2-RESIDUE-2 r1: the clock is read again when the wait returns

    def test_r2_residue_a3_no_early_record_scan_starts_past_the_bound_and_a2_no_one_ms_wait_floor(self) -> None:
        """R2-RESIDUE r1 (sol A3, A2 on 96cbe079). A3: a 5 s call whose cold listing returns at about 4.85 s resumes with under 150 ms left; the early record is a scan with a 1 s CIM timeout, so
        it must not start (the tree is unknown, an unconfirmed kill, and the kill is not held behind a scan that ends after the deadline). A2: the child's wait is never granted a 1 ms floor
        once the allowance is spent (a root seen exiting 0.7 ms past the bound would read as a success): the grant is the whole milliseconds left, 0 being a poll."""
        module = DV / "VenueChain.psm1"
        proc = run_pwsh(["-Command",
            "$ErrorActionPreference = 'Stop'\n"
            f"$m = Import-Module '{module}' -Force -DisableNameChecking -PassThru\n"
            "& $m { function script:Get-AttrCudaProcessTreeSnapshot { param($RootProcessId, $OperationTimeoutSec, $Baseline, $BudgetMs, $Clock, [switch]$BaselineOnly) if ($BaselineOnly) { Start-Sleep -Milliseconds 4850; return @{ ([int64]4) = [int64]1 } }; "
            "$global:rootScans++; [pscustomobject]@{ ok = $true; rootProcessId = [int64]$RootProcessId; rootCreationTicks = [int64]1; members = @(); error = $null } } }\n"
            "$global:rootScans = 0; $exe = (Get-Process -Id $PID).Path\n"
            "$r = Invoke-VenueBoundedProcess -FilePath $exe -ArgumentList @('-NoProfile', '-Command', 'Start-Sleep 60') -TimeoutSec 5 -CleanupWaitMs 1500\n"
            "[ordered]@{ timedOut = $r.timedOut; killConfirmed = $r.killConfirmed; rootScans = $global:rootScans } | ConvertTo-Json -Compress"], timeout=300)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        got = json.loads(proc.stdout.strip().splitlines()[-1])
        self.assertTrue(got["timedOut"], got)
        self.assertEqual(got["rootScans"], 0, f"no record scan starts with under 1.1 s of the allowance left: {got}")
        self.assertFalse(got["killConfirmed"], f"an unrecorded tree is an unconfirmed kill: {got}")
        venue = module.read_text(encoding="utf-8")
        body = venue[venue.index("function Invoke-VenueBoundedProcess"):venue.index("function Get-VenueDriverScriptMissing")]
        self.assertNotIn("[Math]::Max(1.0, [Math]::Floor($TimeoutSec", body, "the child's wait has no 1 ms floor past the allowance")
        self.assertIn("Wait-VenueBoundedExit -Process $p -Clock $callMs -BoundMs ($TimeoutSec * 1000.0)", body)   # R2-RESIDUE-2 r1: the grant is the whole milliseconds left, rounded up from one read; nothing left grants no wait

    # R2-RESIDUE-2 r1 (KEY-CR on 353fa492). The module's two test seams (New-VenueBoundedClock, Wait-VenueBoundedExit) are replaced in the module's own scope, so a clock read and the
    # root's exit can sit on either side of the bound with no real sleep: the fake clock returns $global:fakeMs and then advances it by $global:stepMs; the fake wait is a poll of
    # $Ms milliseconds with $global:slackMs of timer slack against a child that exits at $global:exitAtMs (the real child is awaited so its exit code is readable).
    FAKE_BOUNDED_SEAMS = (
        "& $m { function script:New-VenueBoundedClock { $c = [pscustomobject]@{}; Add-Member -InputObject $c -MemberType ScriptProperty -Name Elapsed -Value { $v = [double]$global:fakeMs; $global:fakeMs = $v + [double]$global:stepMs; [pscustomobject]@{ TotalMilliseconds = $v } }; $c } }\n"
        # R2-RESIDUE-3 r2 (adversary A1 on 3853fb75): the real seam takes the caller's clock and the absolute bound and reads the clock once at the dispatch; this fake does the same (one read, the grant is the
        # whole milliseconds left rounded up, nothing left grants no wait), so the read counts of the calibrated cases below are unchanged.
        "& $m { function script:Wait-VenueBoundedExit { param($Process, $Clock, [double]$BoundMs) $left = $BoundMs - [double](& $Clock); if ($left -le 0.0) { return $false }; $Ms = [int][Math]::Ceiling($left); $global:waitGrants.Add($Ms); [void]$Process.WaitForExit(60000); $now = [double]$global:fakeMs; $gap = [double]$global:exitAtMs - $now; "
        "if ($Ms + [double]$global:slackMs -ge $gap) { if ($gap -gt 0) { $global:fakeMs = $now + $gap }; return $true } else { $global:fakeMs = $now + $Ms; return $false } } }\n")

    def test_r2_residue_2_b1_the_roots_exit_is_judged_by_the_clock_read_when_the_wait_returns(self) -> None:
        """R2-RESIDUE-2 r1, sol B1 = key3 B1 (refiled A2). Against a 2 s bound: 'late-slack': the wait is granted 2000 ms and returns true for an exit at 2005 ms (the wait's timer-tick slack)
        and the helper returned success; 'straddle': the two clock reads before a 0 ms poll straddle the bound (1999.999, then 2000.0045) and the poll sees an exit at 2000.003: success.
        Both are a typed timeout now (the clock is read AGAIN when the wait returns). 'on-time': 0.65 ms left, the child exits 0.55 ms later: the old floor granted a 0 ms poll and
        rejected it; the grant is now the whole milliseconds rounded UP (the post-read keeps that honest) and the exit is a success. Controls: an exit at the bound is on time, and a spent
        allowance grants no wait at all."""
        module = DV / "VenueChain.psm1"
        proc = run_pwsh(["-Command",
            "$ErrorActionPreference = 'Stop'\n"
            f"$m = Import-Module '{module}' -Force -DisableNameChecking -PassThru\n" + self.FAKE_BOUNDED_SEAMS +
            "$exe = (Get-Process -Id $PID).Path; $out = [ordered]@{}\n"
            # name, first clock value, step per read, exit time, wait slack
            "foreach ($case in @(@('late-slack', 0.0, 0.0, 2005.0, 15.6), @('straddle', 1999.9935, 0.0055, 2000.003, 0.0), @('on-time', 1999.35, 0.0, 1999.90, 0.0), @('at-bound', 0.0, 0.0, 1999.0, 0.0), @('spent', 2000.0, 0.0, 2000.0, 0.0))) {\n"
            "    $global:waitGrants = [System.Collections.Generic.List[int]]::new(); $global:fakeMs = [double]$case[1]; $global:stepMs = [double]$case[2]; $global:exitAtMs = [double]$case[3]; $global:slackMs = [double]$case[4]\n"
            "    $r = Invoke-VenueBoundedProcess -FilePath $exe -ArgumentList @('-NoProfile', '-Command', 'exit 0') -TimeoutSec 2 -CleanupWaitMs 1500\n"
            "    $out[$case[0]] = [ordered]@{ timedOut = $r.timedOut; exit = $r.exit; grants = @($global:waitGrants) }\n"
            "}\n"
            "$out | ConvertTo-Json -Compress -Depth 4"], timeout=300)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        got = json.loads(proc.stdout.strip().splitlines()[-1])
        self.assertTrue(got["late-slack"]["timedOut"], f"an exit seen after the bound inside the wait's slack is a timeout: {got}")
        self.assertIsNone(got["late-slack"]["exit"], got)
        self.assertTrue(got["straddle"]["timedOut"], f"a poll that straddles the bound is judged by the clock read when it returns: {got}")
        self.assertFalse(got["on-time"]["timedOut"], f"an exit 0.55 ms away inside the allowance is on time: {got}")
        self.assertEqual(got["on-time"]["exit"], 0, got)
        self.assertEqual(got["on-time"]["grants"], [1], f"0.65 ms left grants 1 ms, never a 0 ms poll: {got}")
        self.assertFalse(got["at-bound"]["timedOut"], got)
        self.assertTrue(got["spent"]["timedOut"], got)
        self.assertEqual(got["spent"]["grants"], [], f"a spent allowance grants no wait: {got}")

    def test_r2_residue_2_b1_source_one_clock_read_before_the_wait_and_one_after(self) -> None:
        """R2-RESIDUE-2 r1 (B1 source pin): the grant is the whole milliseconds rounded UP from ONE read taken before the wait, and the verdict reads the clock again when the wait returns."""
        venue = (DV / "VenueChain.psm1").read_text(encoding="utf-8")
        body = venue[venue.index("function Invoke-VenueBoundedProcess"):venue.index("function Get-VenueDriverScriptMissing")]
        # R2-RESIDUE-3 r2 (adversary A1 on 3853fb75): the one read moved INTO the seam, at the dispatch, from the caller's clock and the absolute bound; no figure read in the body crosses the call
        self.assertNotIn("$leftMs = $TimeoutSec * 1000.0 - $censusClock.Elapsed.TotalMilliseconds", body)
        self.assertIn("$leftMs = $BoundMs - [double](& $Clock); if ($leftMs -le 0.0) { return $false }; [bool]$Process.WaitForExit([int][Math]::Ceiling($leftMs))", venue)
        self.assertIn("Wait-VenueBoundedExit -Process $p -Clock $callMs -BoundMs ($TimeoutSec * 1000.0)", body)
        self.assertIn("$timedOut = (-not $exited) -or ($censusClock.Elapsed.TotalMilliseconds -gt $TimeoutSec * 1000.0)", body)
        self.assertLess(body.index("Wait-VenueBoundedExit -Process $p -Clock $callMs -BoundMs ($TimeoutSec * 1000.0)"), body.index("$timedOut = (-not $exited)"))
        self.assertNotIn("$p.WaitForExit(", body.split("$cleanup = [Diagnostics.Stopwatch]::StartNew()")[0], "the root's wait before the bound goes through the one seam")

    def test_r2_residue_2_b2_a_snapshot_decoded_past_its_budget_is_unknown_and_a_late_one_is_never_used(self) -> None:
        """R2-RESIDUE-2 r1, sol B2 (refiled A3). Get-AttrCudaProcessTreeSnapshot bounded the CIM query but decoded its rows with no deadline (dispatch 3899 ms, CIM back at 4894 ms, decode
        150 ms: the kill starts at 5044 ms against a 5000 ms bound). It takes -BudgetMs (its own clock starts at its first statement; -Clock is the test seam) and returns the typed unknown
        `deadline-exceeded` when the rows run it out. The caller passes what is left of the allowance and refuses a snapshot that came back past the bound, so the tree is unknown and the
        kill is unconfirmed. Controls: no budget decodes as before, and a budget that holds returns the tree."""
        got = self.snapshot_and_wait(
            "$sys = @((Row 0 0 $t.AddDays(-1)), (Row 4 0 $t.AddDays(-1)))\n"
            "$rows = @($sys + @((Row 100 4 $t), (Row 201 100 $t.AddSeconds(1)), (Row 202 201 $t.AddSeconds(2))))\n"
            "$bl = & $realSnapshot -BaselineOnly -Processes $sys\n"
            "$global:ck = 0.0\n"
            "$over = & $realSnapshot -RootProcessId 100 -Processes $rows -Baseline $bl -BudgetMs 100 -Clock { $global:ck += 60.0; $global:ck }\n"
            "$none = & $realSnapshot -RootProcessId 100 -Processes $rows -Baseline $bl -Clock { $global:ck += 60.0; $global:ck }\n"
            "$holds = & $realSnapshot -RootProcessId 100 -Processes $rows -Baseline $bl -BudgetMs 100 -Clock { 5.0 }\n"
            "[ordered]@{ overOk = $over.ok; overWhy = $over.error; noneOk = $none.ok; holdsOk = $holds.ok; holdsMembers = @($holds.members | ForEach-Object { $_.processId }) } | ConvertTo-Json -Compress")
        self.assertFalse(got["overOk"], f"a decode that runs past its budget is an unknown tree: {got}")
        self.assertEqual(got["overWhy"], "deadline-exceeded", got)
        self.assertTrue(got["noneOk"], f"control: no budget decodes as before: {got}")
        self.assertTrue(got["holdsOk"], got)
        self.assertEqual(sorted(got["holdsMembers"]), [201, 202], got)
        module = DV / "VenueChain.psm1"
        proc = run_pwsh(["-Command",
            "$ErrorActionPreference = 'Stop'\n"
            f"$m = Import-Module '{module}' -Force -DisableNameChecking -PassThru\n" + self.FAKE_BOUNDED_SEAMS + LISTING_PROOF_ONLY +
            "& $m { function script:Get-AttrCudaProcessTreeSnapshot { param($RootProcessId, $OperationTimeoutSec, $Baseline, [double]$BudgetMs, $Clock, [switch]$BaselineOnly) if ($BaselineOnly) { return @{ ([int64]4) = [int64]1 } }; "
            "$global:budgetSeen = $BudgetMs; $global:fakeMs = 6044.0; [pscustomobject]@{ ok = $true; rootProcessId = [int64]$RootProcessId; rootCreationTicks = [int64]1; members = @(); error = $null } } }\n"
            "& $m { function script:Wait-AttrCudaProcessTreeGone { param($Snapshot, $WaitMs, $Clock) [pscustomobject]@{ confirmed = $true; survivors = @(); error = $null } } }\n"
            "$global:waitGrants = [System.Collections.Generic.List[int]]::new(); $global:fakeMs = 0.0; $global:stepMs = 0.0; $global:exitAtMs = 1e9; $global:slackMs = 0.0; $global:budgetSeen = $null\n"
            "$exe = (Get-Process -Id $PID).Path\n"
            "$r = Invoke-VenueBoundedProcess -FilePath $exe -ArgumentList @('-NoProfile', '-Command', 'Start-Sleep 60') -TimeoutSec 6 -CleanupWaitMs 1500\n"
            "[ordered]@{ timedOut = $r.timedOut; killConfirmed = $r.killConfirmed; budget = $global:budgetSeen } | ConvertTo-Json -Compress"], timeout=300)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        late = json.loads(proc.stdout.strip().splitlines()[-1])
        self.assertTrue(late["timedOut"], late)
        self.assertIsNotNone(late["budget"], f"the caller passes the bound the record is held to: {late}")
        self.assertEqual(late["budget"], 6000.0, f"R2-RESIDUE-3 r2: the ABSOLUTE bound on the caller's clock (-TimeoutSec 6), not what was left of it: {late}")
        self.assertFalse(late["killConfirmed"], f"a snapshot that came back past the bound is never used: the tree is unknown, the kill unconfirmed: {late}")

    def test_r2_residue_2_b3_a_call_that_never_launched_reports_no_kill_and_both_preflight_callers_say_so(self) -> None:
        """R2-RESIDUE-2 r1, sol B3 = key3 H5. A cold listing that used the whole allowance returned before Process.Start with killConfirmed=true, and both export preflight callers printed
        'was killed (kill confirmed)'. The result now carries started=$false and killConfirmed=$false (nothing was started, so nothing was killed); every launched call carries started=$true;
        both callers read started first and say that nothing was launched."""
        module = DV / "VenueChain.psm1"
        proc = run_pwsh(["-Command",
            "$ErrorActionPreference = 'Stop'\n"
            f"$m = Import-Module '{module}' -Force -DisableNameChecking -PassThru\n" + self.FAKE_BOUNDED_SEAMS +
            "& $m { function script:Get-AttrCudaProcessTreeSnapshot { param($RootProcessId, $OperationTimeoutSec, $Baseline, [double]$BudgetMs, $Clock, [switch]$BaselineOnly) if ($BaselineOnly) { return @{ ([int64]4) = [int64]1 } }; $null } }\n"
            "$global:waitGrants = [System.Collections.Generic.List[int]]::new(); $global:fakeMs = 5100.0; $global:stepMs = 0.0; $global:exitAtMs = 0.0; $global:slackMs = 0.0\n"
            "$r = Invoke-VenueBoundedProcess -FilePath (Join-Path (Get-Location).Path 'no-such-child.exe') -ArgumentList @('x') -TimeoutSec 5 -CleanupWaitMs 1500\n"
            "$global:fakeMs = 0.0; $exe = (Get-Process -Id $PID).Path\n"
            "$q = Invoke-VenueBoundedProcess -FilePath $exe -ArgumentList @('-NoProfile', '-Command', 'exit 0') -TimeoutSec 2 -CleanupWaitMs 1500\n"
            "[ordered]@{ timedOut = $r.timedOut; started = $r.started; killConfirmed = $r.killConfirmed; ranStarted = $q.started } | ConvertTo-Json -Compress"], timeout=300)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        got = json.loads(proc.stdout.strip().splitlines()[-1])
        self.assertTrue(got["timedOut"], got)
        self.assertIs(got["started"], False, f"nothing was launched and the result says so: {got}")
        self.assertIs(got["killConfirmed"], False, f"nothing was launched, so no kill is claimed: {got}")
        self.assertIs(got["ranStarted"], True, got)
        lease = (DV / "Invoke-VenueLeaseBatch.ps1").read_text(encoding="utf-8")
        for var in ("$bp", "$fp"):
            line = next(ln for ln in lease.splitlines() if ln.lstrip().startswith(f"if ({var}.timedOut) {{ return 'EXPORT_BUDGET_PREFLIGHT_TIMEOUT'"))
            self.assertIn(f"if ({var}.started -eq $false)", line, f"{var}: the not-launched case is worded before any kill claim")
            self.assertLess(line.index(f"{var}.started -eq $false"), line.index("kill confirmed"), line)
        # adversary A2 on 36c22ed2: the two LEG callers read started too. A leg whose listing used the whole allowance launched nothing: it is not consumed (no LEASE_EXPIRED row, nothing removed from
        # pending) and goes to the next batch; a supplementary offer arms no unresolved-job guard and is skipped.
        leg_at = lease.index("$lp = Invoke-VenueBoundedProcess -FilePath $pwshExe -ArgumentList $lArgs -TimeoutSec $legBoundSec")
        not_launched = lease.index("if ($lp.started -eq $false) {", leg_at)
        self.assertLess(not_launched, lease.index("if ($lp.timedOut) {", leg_at), "the not-launched case is judged before the lease-expired row")
        block = lease[not_launched:lease.index("break", not_launched) + 5]
        self.assertIn("$b.legsAttempted--", block)
        self.assertIn("$inFlightLeg = $null", block)
        self.assertNotIn("RemoveAt", block, "an unlaunched leg stays pending")
        chain = (DV / "Invoke-VenueChain.ps1").read_text(encoding="utf-8")
        sr_at = chain.index("$sr = Invoke-VenueBoundedProcess")
        self.assertLess(chain.index("if ($sr.started -eq $false) { Write-SuppSkip", sr_at), chain.index("$script:suppRemote = @{", sr_at), "no unresolved-job guard is armed for a call that launched nothing")

    def test_r2_residue_2_a3_adversary_no_scan_is_dispatched_when_the_budget_cannot_hold_its_timeout(self) -> None:
        """R2-RESIDUE-2 r1, adversary A3 on 36c22ed2. The caller read 3899 ms, was suspended past the bound, and passed BudgetMs=Max(1.0, 5000-5001)=1 with OperationTimeoutSec 1: the snapshot
        dispatched its 1 s CIM query before it looked at the budget. A budget under the query's own timeout (here 1 ms against 1000 ms) now starts no scan: the typed unknown, no CIM call. Control:
        a budget that holds the timeout dispatches (the fixture rows are given, so no CIM runs) and decodes."""
        got = self.snapshot_and_wait(
            "$sys = @((Row 0 0 $t.AddDays(-1)), (Row 4 0 $t.AddDays(-1)))\n"
            "$bl = & $realSnapshot -BaselineOnly -Processes $sys\n"
            "$short = & $realSnapshot -RootProcessId 100 -Baseline $bl -OperationTimeoutSec 1 -BudgetMs 1\n"
            "$rows = @($sys + @((Row 100 4 $t), (Row 201 100 $t.AddSeconds(1))))\n"
            "$holds = & $realSnapshot -RootProcessId 100 -Processes $rows -Baseline $bl -OperationTimeoutSec 1 -BudgetMs 1100 -Clock { 5.0 }\n"
            "[ordered]@{ shortOk = $short.ok; shortWhy = $short.error; holdsOk = $holds.ok } | ConvertTo-Json -Compress")
        self.assertFalse(got["shortOk"], got)
        self.assertEqual(got["shortWhy"], "deadline-exceeded", f"no CIM query is dispatched under a budget smaller than its timeout: {got}")
        self.assertTrue(got["holdsOk"], got)

    def test_r2_residue_2_a1_adversary_pass_2_the_scan_needs_its_timeout_in_what_is_LEFT_of_the_budget(self) -> None:
        """R2-RESIDUE-2 r1, adversary pass 2 A1 on 9a98b537. The guard compared the whole budget with the query's timeout: BudgetMs=1100 against a 1000 ms query passed with 900 ms
        already spent (200 ms left), so the 1 s query ran and the kill came at 5800 ms against a 5000 ms bound. The scan is dispatched only when the budget LESS the time spent still
        holds the timeout. Literal input: OperationTimeoutSec=1, BudgetMs=1100, no -Processes, the clock at 900 (the passing side of the guard is the 'holds' control of the A3 test above)."""
        got = self.snapshot_and_wait(
            "$sys = @((Row 0 0 $t.AddDays(-1)), (Row 4 0 $t.AddDays(-1)))\n"
            "$bl = & $realSnapshot -BaselineOnly -Processes $sys\n"
            "$spent = & $realSnapshot -RootProcessId 100 -Baseline $bl -OperationTimeoutSec 1 -BudgetMs 1100 -Clock { 900.0 }\n"
            "[ordered]@{ spentOk = $spent.ok; spentWhy = $spent.error } | ConvertTo-Json -Compress")
        self.assertFalse(got["spentOk"], got)
        self.assertEqual(got["spentWhy"], "deadline-exceeded", f"900 ms of a 1100 ms budget are spent: a 1000 ms query is not dispatched: {got}")

    # R2-RESIDUE-3 r2 (sol r8 A3). The two snapshot calls and the confirmation call used to get a RELATIVE allowance (what was left when the caller read its clock). A caller suspended between that
    # read and the helper's first statement handed over a stale figure, and the helper's own new stopwatch read the suspension as free time. These tests stand in for the suspension: a stub of
    # the helper sleeps (or advances the injected clock) and THEN runs the real embedded helper with exactly the arguments the caller passed. A counted Get-CimInstance shows whether the
    # helper still dispatched its query. The helpers are the real ones: the copies VenueChain embeds, taken before the stubs replace them.
    ABSOLUTE_DEADLINE_PRELUDE = (
        "$ErrorActionPreference = 'Stop'\n"
        "$m = Import-Module '{module}' -Force -DisableNameChecking -PassThru\n"
        "& $m { $script:realSnap = (Get-Item function:Get-AttrCudaProcessTreeSnapshot).ScriptBlock; $script:realWait = (Get-Item function:Wait-AttrCudaProcessTreeGone).ScriptBlock\n"
        "  function script:Get-CimInstance { [CmdletBinding()] param($ClassName, $Property, $OperationTimeoutSec) $global:cim++; @() } }\n"
        "$global:cim = 0; $global:seen = $null; $global:waitGrants = [System.Collections.Generic.List[int]]::new(); $exe = (Get-Process -Id $PID).Path\n")

    def test_r2_residue_3_a3_the_early_snapshot_dispatches_no_query_when_the_caller_is_suspended_past_the_bound(self) -> None:
        """R2-RESIDUE-3 r2, sol r8 A3, early record. TimeoutSec=5, the caller reads outer 3899 ms (grant 1 s, 1101 ms left), is suspended until outer 5001 ms and only then does the helper start: at
        HEAD it started its own stopwatch, read 1101-5 >= 1000 and dispatched its CIM query at 5006 ms (the kill held to about 6006 ms against a 5000 ms bound). The caller now passes the
        ABSOLUTE bound (5000) and its own clock; the helper reads that clock at the dispatch, finds 5001, and dispatches nothing. Control: with no suspension (clock 3899) the query is dispatched."""
        module = DV / "VenueChain.psm1"
        stubs = (
            LISTING_PROOF_ONLY +
            "& $m { function script:New-VenueBoundedClock { $c = [pscustomobject]@{}; Add-Member -InputObject $c -MemberType ScriptProperty -Name Elapsed -Value { [pscustomobject]@{ TotalMilliseconds = [double]$global:fakeMs } }; $c }\n"
            "  function script:Wait-VenueBoundedExit { param($Process, $Clock, [double]$BoundMs) $global:waitGrants.Add([int]$BoundMs); if ($global:waitGrants.Count -eq 1) { $global:fakeMs = 3899.0; return $false }; $left = $BoundMs - [double](& $Clock); if ($left -gt 0.0) { $global:fakeMs = [double]$global:fakeMs + $left }; $false }\n"
            "  function script:Get-AttrCudaProcessTreeSnapshot { param($RootProcessId, $OperationTimeoutSec, $Baseline, [double]$BudgetMs, $Clock, [switch]$BaselineOnly)\n"
            "    if ($BaselineOnly) { return @{ ([int64]4) = [int64[]]@(1) } }\n"
            "    $global:seen = [ordered]@{ grant = $OperationTimeoutSec; budget = $BudgetMs; clock = ($null -ne $Clock) }\n"
            "    if ($global:suspend) { $global:fakeMs = 5001.0 }\n"
            "    & $script:realSnap @PSBoundParameters }\n"
            "  function script:Wait-AttrCudaProcessTreeGone { param($Snapshot, $WaitMs, $Clock) [pscustomobject]@{ confirmed = $true; survivors = @(); error = $null } } }\n")
        run = (
            "$out = [ordered]@{}\n"
            "foreach ($case in @(@('suspended', $true), @('control', $false))) {\n"
            "  $global:cim = 0; $global:seen = $null; $global:waitGrants.Clear(); $global:fakeMs = 0.0; $global:suspend = [bool]$case[1]\n"
            "  $r = Invoke-VenueBoundedProcess -FilePath $exe -ArgumentList @('-NoProfile', '-Command', 'Start-Sleep 60') -TimeoutSec 5 -CleanupWaitMs 1500\n"
            "  $out[$case[0]] = [ordered]@{ cim = $global:cim; seen = $global:seen; timedOut = $r.timedOut; killConfirmed = $r.killConfirmed }\n"
            "}\n"
            "$out | ConvertTo-Json -Compress -Depth 5")
        proc = run_pwsh(["-Command", self.ABSOLUTE_DEADLINE_PRELUDE.replace("{module}", str(module)) + stubs + run], timeout=300)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        got = json.loads(proc.stdout.strip().splitlines()[-1])
        self.assertEqual(got["suspended"]["seen"]["grant"], 1, got)
        self.assertEqual(got["suspended"]["cim"], 0, f"a helper that starts after the bound dispatches no query: {got}")
        self.assertTrue(got["suspended"]["timedOut"], got)
        self.assertFalse(got["suspended"]["killConfirmed"], f"the tree is unknown, the kill unconfirmed: {got}")
        self.assertEqual(got["suspended"]["seen"]["budget"], 5000.0, f"the caller hands over the ABSOLUTE bound, not what was left: {got}")
        self.assertTrue(got["suspended"]["seen"]["clock"], f"the caller hands over its own clock: {got}")
        self.assertEqual(got["control"]["cim"], 1, f"control: an in-time helper still dispatches its query: {got}")

    def test_r2_residue_3_a3_the_cleanup_snapshot_dispatches_no_query_when_the_caller_is_suspended_past_the_cleanup_bound(self) -> None:
        """R2-RESIDUE-3 r2, sol r8 A3, cleanup snapshot (a call granted under 5 s records the tree at its timeout, under -CleanupWaitMs). The caller grants a 2 s scan from a 2500 ms
        allowance, is suspended 2600 ms before the helper starts, and the helper used to start a new stopwatch and dispatch. It now reads the caller's cleanup clock (and the absolute
        bound -CleanupWaitMs) at the dispatch and dispatches nothing. Control: with no suspension the query is dispatched."""
        module = DV / "VenueChain.psm1"
        stubs = (
            "& $m { $script:VenueBaseline = @{ ([int64]4) = [int64[]]@(1) }; $script:VenueBaselineClock = [Diagnostics.Stopwatch]::StartNew()\n"
            "  function script:Wait-VenueBoundedExit { param($Process, $Clock, [double]$BoundMs) $global:waitGrants.Add([int]$BoundMs); $false }\n"
            "  function script:Get-AttrCudaProcessTreeSnapshot { param($RootProcessId, $OperationTimeoutSec, $Baseline, [double]$BudgetMs, $Clock, [switch]$BaselineOnly)\n"
            "    if ($BaselineOnly) { return @{ ([int64]4) = [int64[]]@(1) } }\n"
            "    $global:seen = [ordered]@{ grant = $OperationTimeoutSec; budget = $BudgetMs; clock = ($null -ne $Clock) }\n"
            "    if ($global:suspend) { Start-Sleep -Milliseconds 2600 }\n"
            "    & $script:realSnap @PSBoundParameters }\n"
            "  function script:Wait-AttrCudaProcessTreeGone { param($Snapshot, $WaitMs, $Clock) [pscustomobject]@{ confirmed = $true; survivors = @(); error = $null } } }\n")
        run = (
            "$out = [ordered]@{}\n"
            "foreach ($case in @(@('suspended', $true), @('control', $false))) {\n"
            "  $global:cim = 0; $global:seen = $null; $global:waitGrants.Clear(); $global:suspend = [bool]$case[1]\n"
            "  $r = Invoke-VenueBoundedProcess -FilePath $exe -ArgumentList @('-NoProfile', '-Command', 'Start-Sleep 60') -TimeoutSec 2 -CleanupWaitMs 2500\n"
            "  $out[$case[0]] = [ordered]@{ cim = $global:cim; seen = $global:seen; timedOut = $r.timedOut; killConfirmed = $r.killConfirmed }\n"
            "}\n"
            "$out | ConvertTo-Json -Compress -Depth 5")
        proc = run_pwsh(["-Command", self.ABSOLUTE_DEADLINE_PRELUDE.replace("{module}", str(module)) + stubs + run], timeout=300)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        got = json.loads(proc.stdout.strip().splitlines()[-1])
        self.assertEqual(got["suspended"]["seen"]["grant"], 2, got)
        self.assertEqual(got["suspended"]["cim"], 0, f"a cleanup helper that starts after the cleanup bound dispatches no query: {got}")
        self.assertTrue(got["suspended"]["timedOut"], got)
        self.assertFalse(got["suspended"]["killConfirmed"], got)
        self.assertEqual(got["suspended"]["seen"]["budget"], 2500.0, f"the caller hands over the ABSOLUTE cleanup bound: {got}")
        self.assertTrue(got["suspended"]["seen"]["clock"], got)
        self.assertEqual(got["control"]["cim"], 1, f"control: an in-time helper still dispatches its query: {got}")

    def test_r2_residue_3_a3_the_confirmation_call_scans_nothing_when_the_caller_is_suspended_past_the_cleanup_bound(self) -> None:
        """R2-RESIDUE-3 r2, sol r8 A3, the sibling confirmation call (Wait-AttrCudaProcessTreeGone). It was handed -WaitMs = what was left of -CleanupWaitMs when the caller read it, and its own
        stopwatch started at its first statement. The caller is suspended 2600 ms past a 2500 ms cleanup bound before the helper starts: the helper now reads the caller's clock, finds the bound
        spent, and scans nothing (confirmed False). Control: with no suspension it scans (and, on an empty tree, confirms)."""
        module = DV / "VenueChain.psm1"
        stubs = (
            "& $m { $script:VenueBaseline = @{ ([int64]4) = [int64[]]@(1) }; $script:VenueBaselineClock = [Diagnostics.Stopwatch]::StartNew()\n"
            "  function script:Wait-VenueBoundedExit { param($Process, $Clock, [double]$BoundMs) $global:waitGrants.Add([int]$BoundMs); $false }\n"
            "  function script:Get-AttrCudaProcessTreeSnapshot { param($RootProcessId, $OperationTimeoutSec, $Baseline, [double]$BudgetMs, $Clock, [switch]$BaselineOnly)\n"
            "    if ($BaselineOnly) { return @{ ([int64]4) = [int64[]]@(1) } }\n"
            "    [pscustomobject]@{ ok = $true; rootProcessId = [int64]$RootProcessId; rootCreationTicks = [int64]1; members = @(); others = @{}; baseline = @{ ([int64]4) = [int64[]]@(1) }; error = $null } }\n"
            "  function script:Wait-AttrCudaProcessTreeGone { param($Snapshot, $WaitMs, $Clock)\n"
            "    $global:seen = [ordered]@{ waitMs = $WaitMs; clock = ($null -ne $Clock) }\n"
            "    if ($global:suspend) { Start-Sleep -Milliseconds 2600 }\n"
            "    $w = & $script:realWait @PSBoundParameters; $global:waitErr = $w.error; $w } }\n")
        run = (
            "$out = [ordered]@{}\n"
            "foreach ($case in @(@('suspended', $true), @('control', $false))) {\n"
            "  $global:cim = 0; $global:seen = $null; $global:waitErr = $null; $global:waitGrants.Clear(); $global:suspend = [bool]$case[1]\n"
            "  $r = Invoke-VenueBoundedProcess -FilePath $exe -ArgumentList @('-NoProfile', '-Command', 'Start-Sleep 60') -TimeoutSec 2 -CleanupWaitMs 2500\n"
            "  $out[$case[0]] = [ordered]@{ cim = $global:cim; seen = $global:seen; waitErr = $global:waitErr; killConfirmed = $r.killConfirmed }\n"
            "}\n"
            "$out | ConvertTo-Json -Compress -Depth 5")
        proc = run_pwsh(["-Command", self.ABSOLUTE_DEADLINE_PRELUDE.replace("{module}", str(module)) + stubs + run], timeout=300)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        got = json.loads(proc.stdout.strip().splitlines()[-1])
        self.assertEqual(got["suspended"]["cim"], 0, f"a confirmation that starts after the cleanup bound scans nothing: {got}")
        self.assertEqual(got["suspended"]["waitErr"], "no-time-to-confirm", got)
        self.assertFalse(got["suspended"]["killConfirmed"], got)
        self.assertEqual(got["suspended"]["seen"]["waitMs"], 2500, f"the caller hands over the ABSOLUTE cleanup bound: {got}")
        self.assertTrue(got["suspended"]["seen"]["clock"], got)
        self.assertGreaterEqual(got["control"]["cim"], 1, f"control: an in-time confirmation still scans: {got}")

    def test_r2_residue_3_a3_the_helpers_read_the_callers_clock_at_every_decision(self) -> None:
        """R2-RESIDUE-3 r2, helper contract. With the caller's -Clock the snapshot's -BudgetMs is the absolute bound: a clock already past it dispatches no query (typed unknown), and the wait's
        -WaitMs is the absolute bound on the caller's clock for the loop test, the grant, the post-scan check and the sleep: a clock past it scans nothing; a scan that moves the clock past it
        confirms nothing; a clock that holds lets one scan run. Without -Clock the wait keeps its own stopwatch (the job's 15 s wait has no outer bound)."""
        got = self.snapshot_and_wait(
            "$sys = @((Row 0 0 $t.AddDays(-1)), (Row 4 0 $t.AddDays(-1)))\n"
            "$bl = & $realSnapshot -BaselineOnly -Processes $sys\n"
            "$late = & $realSnapshot -RootProcessId 100 -Baseline $bl -OperationTimeoutSec 1 -BudgetMs 5000 -Clock { 5001.0 }\n"
            "$rows = @($sys + @((Row 100 4 $t), (Row 201 100 $t.AddSeconds(1))))\n"
            "$s = & $realSnapshot -RootProcessId 100 -Processes $rows -Baseline $bl\n"
            "$global:n = 0; $global:ck = 1201.0\n"
            "$spent = Wait-AttrCudaProcessTreeGone -Snapshot $s -WaitMs 1200 -Clock { $global:ck } -Scan { $global:n++; @() }\n"
            "$nSpent = $global:n; $global:n = 0; $global:ck = 0.0\n"
            "$moves = Wait-AttrCudaProcessTreeGone -Snapshot $s -WaitMs 1200 -Clock { $global:ck } -Scan { $global:n++; $global:ck = 1300.0; @() }\n"
            "$nMoves = $global:n; $global:n = 0; $global:ck = 0.0\n"
            "$holds = Wait-AttrCudaProcessTreeGone -Snapshot $s -WaitMs 1200 -Clock { $global:ck } -Scan { $global:n++; @() }\n"
            "$nHolds = $global:n; $global:n = 0\n"
            "$own = Wait-AttrCudaProcessTreeGone -Snapshot $s -WaitMs 1200 -Scan { $global:n++; @() }\n"
            "[ordered]@{ lateOk = $late.ok; lateWhy = $late.error; spent = $spent.confirmed; spentWhy = $spent.error; nSpent = $nSpent; moves = $moves.confirmed; movesWhy = $moves.error; nMoves = $nMoves;\n"
            "            holds = $holds.confirmed; nHolds = $nHolds; own = $own.confirmed; nOwn = $global:n } | ConvertTo-Json -Compress")
        self.assertFalse(got["lateOk"], got)
        self.assertEqual(got["lateWhy"], "deadline-exceeded", got)
        self.assertFalse(got["spent"], got)
        self.assertEqual(got["spentWhy"], "no-time-to-confirm", got)
        self.assertEqual(got["nSpent"], 0, f"no scan is granted once the caller's clock is past the bound: {got}")
        self.assertFalse(got["moves"], got)
        self.assertEqual(got["movesWhy"], "scan-ended-past-the-bound", got)
        self.assertEqual(got["nMoves"], 1, got)
        self.assertTrue(got["holds"], got)
        self.assertEqual(got["nHolds"], 1, got)
        self.assertTrue(got["own"], f"without -Clock the wait keeps its own stopwatch: {got}")
        self.assertEqual(got["nOwn"], 1, got)

    def test_r2_residue_3_adversary_a1_the_roots_exit_wait_is_granted_from_the_clock_read_at_its_dispatch(self) -> None:
        """R2-RESIDUE-3 r2, adversary A1 on 3853fb75. The caller read 3899 ms, computed leftMs=1101, was suspended until 5001 ms and then called the wait with Ms=1102: the root's wait ran
        another 1.1 s and the timeout cleanup came at about 6100 ms against a 5000 ms bound. The seam now takes the caller's clock and the absolute bound and reads the clock ONCE at the
        dispatch: a clock at 5001 against 5000 grants no wait (no 1.1 s block, the verdict is 'not exited'); a clock at 4999.4 grants the 1 ms left; no figure read earlier crosses the call."""
        module = DV / "VenueChain.psm1"
        proc = run_pwsh(["-Command",
            "$ErrorActionPreference = 'Stop'\n"
            f"$m = Import-Module '{module}' -Force -DisableNameChecking -PassThru\n"
            "$exe = (Get-Process -Id $PID).Path\n"
            "$psi = [Diagnostics.ProcessStartInfo]::new($exe); [void]$psi.ArgumentList.Add('-NoProfile'); [void]$psi.ArgumentList.Add('-Command'); [void]$psi.ArgumentList.Add('Start-Sleep 60'); $psi.UseShellExecute = $false; $psi.CreateNoWindow = $true\n"
            "$p = [Diagnostics.Process]::Start($psi)\n"
            "try {\n"
            "  $sw = [Diagnostics.Stopwatch]::StartNew(); $late = & $m { param($p) Wait-VenueBoundedExit -Process $p -Clock { 5001.0 } -BoundMs 5000.0 } $p; $lateMs = $sw.Elapsed.TotalMilliseconds\n"
            "  $sw.Restart(); $edge = & $m { param($p) Wait-VenueBoundedExit -Process $p -Clock { 4999.4 } -BoundMs 5000.0 } $p; $edgeMs = $sw.Elapsed.TotalMilliseconds\n"
            "  $sw.Restart(); $held = & $m { param($p) Wait-VenueBoundedExit -Process $p -Clock { 4000.0 } -BoundMs 5000.0 } $p; $heldMs = $sw.Elapsed.TotalMilliseconds\n"
            "} finally { $p.Kill($true); [void]$p.WaitForExit(5000) }\n"
            "[ordered]@{ late = $late; lateMs = $lateMs; edge = $edge; edgeMs = $edgeMs; held = $held; heldMs = $heldMs } | ConvertTo-Json -Compress"], timeout=300)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        got = json.loads(proc.stdout.strip().splitlines()[-1])
        self.assertIs(got["late"], False, got)
        self.assertLess(got["lateMs"], 500, f"a clock past the bound grants no wait at all (it used to be handed a stale 1101 ms): {got}")
        self.assertIs(got["edge"], False, got)
        self.assertLess(got["edgeMs"], 700, got)
        self.assertIs(got["held"], False, got)
        self.assertGreater(got["heldMs"], 900, f"control: 1000 ms left is waited for: {got}")

    def test_r2_residue_3_adversary_a2_the_baseline_listing_dispatches_no_query_past_the_bound_and_a6_a_throwing_clock_fails_closed(self) -> None:
        """R2-RESIDUE-3 r2, adversary A2 and A6 on 3853fb75. A2: the cold baseline listing ignored the bound (-BaselineOnly -OperationTimeoutSec 1 -BudgetMs 5000 -Clock {5001} still queried and decoded):
        past the bound it dispatches nothing and returns $null (unknown tree); a listing that comes back past the bound is $null too; with the bound holding it returns the listing (control: a real
        scan). A6: Wait-AttrCudaProcessTreeGone never throws: a caller clock that throws reads as no time (confirmed False, nothing scanned)."""
        got = self.snapshot_and_wait(
            "$late = & $realSnapshot -BaselineOnly -OperationTimeoutSec 1 -BudgetMs 5000 -Clock { 5001.0 }\n"
            "$global:reads = 0\n"
            "$back = & $realSnapshot -BaselineOnly -OperationTimeoutSec 1 -BudgetMs 5000 -Clock { $global:reads++; if ($global:reads -le 1) { 3000.0 } else { 5001.0 } }\n"
            # fix iteration 2 (adversary A2 on 342a1ac7): the rows are decoded under the bound too. A row whose CreationDate getter moves the caller's clock past it (the last row, read after the
            # per-row check) makes the listing past-the-bound: $null, never a table the caller would cache.
            "$global:ms = 0.0\n"
            "$slow = New-Object psobject -Property @{ ProcessId = 4; ParentProcessId = 0 }; Add-Member -InputObject $slow -MemberType ScriptProperty -Name CreationDate -Value { $global:ms = 5001.0; $t.AddDays(-1) }\n"
            "$decoded = & $realSnapshot -BaselineOnly -Processes @($slow) -BudgetMs 5000 -Clock { $global:ms }\n"
            "$global:ms = 0.0; $fast = New-Object psobject -Property @{ ProcessId = 4; ParentProcessId = 0; CreationDate = $t.AddDays(-1) }\n"
            "$decodedOk = & $realSnapshot -BaselineOnly -Processes @($fast) -BudgetMs 5000 -Clock { $global:ms }\n"
            "$holds = & $realSnapshot -BaselineOnly -OperationTimeoutSec 1 -BudgetMs 5000 -Clock { 3000.0 }\n"
            "$none = & $realSnapshot -BaselineOnly -OperationTimeoutSec 1\n"
            "$sys = @((Row 0 0 $t.AddDays(-1)), (Row 4 0 $t.AddDays(-1)))\n"
            "$s = & $realSnapshot -RootProcessId 100 -Processes @($sys + @((Row 100 4 $t), (Row 201 100 $t.AddSeconds(1)))) -Baseline (& $realSnapshot -BaselineOnly -Processes $sys)\n"
            "$global:n = 0\n"
            "$thrown = $null; try { $w = Wait-AttrCudaProcessTreeGone -Snapshot $s -WaitMs 1200 -Clock { throw 'clock-down' } -Scan { $global:n++; @() } } catch { $thrown = [string]$_.Exception.Message }\n"
            "[ordered]@{ late = ($null -eq $late); back = ($null -eq $back); decoded = ($null -eq $decoded); decodedOk = ($null -ne $decodedOk -and $decodedOk.Count -eq 1); holds = ($null -ne $holds -and $holds.Count -gt 0); none = ($null -ne $none -and $none.Count -gt 0);\n"
            "            thrown = $thrown; confirmed = $w.confirmed; why = $w.error; scans = $global:n } | ConvertTo-Json -Compress")
        self.assertTrue(got["late"], f"a listing whose bound is already past is never dispatched: {got}")
        self.assertTrue(got["back"], f"a listing that came back past the bound is no listing: {got}")
        self.assertTrue(got["decoded"], f"a listing whose rows are decoded past the bound is $null: {got}")
        self.assertTrue(got["decodedOk"], f"control: rows decoded inside the bound return the table: {got}")
        self.assertTrue(got["holds"], f"control: a bound that holds returns the listing: {got}")
        self.assertTrue(got["none"], f"control: no bound, as before: {got}")
        self.assertIsNone(got["thrown"], f"the wait never throws on a caller clock that throws: {got}")
        self.assertFalse(got["confirmed"], got)
        self.assertEqual(got["why"], "clock-unreadable", got)   # r5 (sol r4 B2): an unusable caller clock is typed as such
        self.assertEqual(got["scans"], 0, got)

    def test_r2_residue_3_a3_every_call_site_in_the_pr_hands_the_helpers_the_absolute_bound_and_its_clock(self) -> None:
        """R2-RESIDUE-3 r2 (source pin, sol r8 A3 sibling sweep). No call of the snapshot or the wait in the tree hands a RELATIVE allowance across the call boundary: the early snapshot and the cleanup
        snapshot pass -BudgetMs as the absolute bound with the caller's clock, the confirmation call passes -WaitMs=-CleanupWaitMs with that clock; the old relative forms are gone."""
        venue = (DV / "VenueChain.psm1").read_text(encoding="utf-8")
        body = venue[venue.index("function Invoke-VenueBoundedProcess"):venue.index("function Get-VenueDriverScriptMissing")]
        self.assertIn("-BudgetMs ($TimeoutSec * 1000.0) -Clock $callMs", body)
        self.assertIn("-BudgetMs $CleanupWaitMs -Clock $cleanupMs", body)
        self.assertIn("Wait-AttrCudaProcessTreeGone -Snapshot $tree -WaitMs $CleanupWaitMs -Clock $cleanupMs", body)
        self.assertIn("$callMs = { $censusClock.Elapsed.TotalMilliseconds }.GetNewClosure()", body)
        self.assertIn("$cleanupMs = { $cleanup.Elapsed.TotalMilliseconds }.GetNewClosure()", body)
        self.assertNotIn("-BudgetMs ([Math]::Max(", body, "no relative allowance is handed to the snapshot")
        self.assertNotIn("-WaitMs ([int][Math]::Floor(", body, "no relative allowance is handed to the wait")
        # the late-result rejections stay as defence in depth
        self.assertIn("if ($censusClock.Elapsed.TotalMilliseconds -gt $TimeoutSec * 1000.0) { $tree = $null }", body)
        self.assertIn("if ($cleanup.Elapsed.TotalMilliseconds -gt $CleanupWaitMs) { $treeGone = $false }", body)
        # the other callers in the tree carry no outer bound (the job's own waits): they pass no budget, so no stale allowance can cross
        job = (ROOT / "tools" / "profiling" / "bachelor" / "export-stage-job.ps1").read_text(encoding="utf-8")
        self.assertNotIn("-BudgetMs", job)
        self.assertIn("Wait-AttrCudaProcessTreeGone -Snapshot $exportTree -WaitMs 15000 }", job)

    def test_r2_sol_a3_a4_the_tree_is_recorded_before_the_bound_so_the_kill_is_at_the_bound(self) -> None:
        """sol r2 A3 on b428e461: a call granted 5 s or more records the tree one lead (2 s) BEFORE the bound, so the kill is not held behind a slow scan; a call granted less records it
        at the timeout (the earlier rule). Behavior: the fake snapshot reports when it ran."""
        module = DV / "VenueChain.psm1"
        proc = run_pwsh(["-Command",
            "$ErrorActionPreference = 'Stop'\n"
            f"$m = Import-Module '{module}' -Force -DisableNameChecking -PassThru\n"
            "& $m { function script:Get-AttrCudaProcessTreeSnapshot { param($RootProcessId, $OperationTimeoutSec, $Baseline, $BudgetMs, $Clock, [switch]$BaselineOnly) if ($BaselineOnly) { return @{ ([int64]4) = [int64]1 } }; "
            "$global:snapAt = $global:sw.Elapsed.TotalMilliseconds; [pscustomobject]@{ ok = $true; rootProcessId = [int64]$RootProcessId; rootCreationTicks = [int64]1; members = @(); error = $null } } }\n"
            "$exe = (Get-Process -Id $PID).Path; $out = [ordered]@{}\n"
            "foreach ($sec in @(6, 2)) {\n"
            "    $global:snapAt = $null; $global:sw = [Diagnostics.Stopwatch]::StartNew()\n"
            "    $r = Invoke-VenueBoundedProcess -FilePath $exe -ArgumentList @('-NoProfile', '-Command', 'Start-Sleep 60') -TimeoutSec $sec -CleanupWaitMs 1500\n"
            "    $out[[string]$sec] = [ordered]@{ timedOut = $r.timedOut; snapAt = $global:snapAt; ms = $global:sw.Elapsed.TotalMilliseconds }\n"
            "}\n"
            "$out | ConvertTo-Json -Compress -Depth 4"], timeout=300)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        got = json.loads(proc.stdout.strip().splitlines()[-1])
        self.assertTrue(got["6"]["timedOut"], got)
        self.assertGreater(got["6"]["snapAt"], 3000, got)
        self.assertLess(got["6"]["snapAt"], 4800, f"the tree is recorded about 2 s before the 6 s bound, not at it: {got}")
        self.assertTrue(got["2"]["timedOut"], got)
        self.assertGreater(got["2"]["snapAt"], 1900, f"a 2 s grant records the tree at its timeout: {got}")

    def test_a1_clock_free_sol_r4_a2_a3_a4_the_listing_cannot_delay_the_deadline_the_wait_clock_starts_first_and_a_missing_helper_never_aborts_the_job(self) -> None:
        """sol A2, A3, A4 on 91e548f8 (source). A2: Invoke-VenueBoundedProcess refreshes the listing only when the caller granted at least 3 s, under a 1 s CIM timeout, and takes the
        listing's time OFF the child's wait. A3: the wait's stopwatch is its first statement, before the snapshot is decoded. A4: the job guards the three helper calls, so a helper the
        job does not carry is an unknown tree (an unconfirmed kill, typed EXPORT_KILL_UNCONFIRMED), never an abort before the root starts or before the typed result."""
        venue = (DV / "VenueChain.psm1").read_text(encoding="utf-8")
        body = venue[venue.index("function Invoke-VenueBoundedProcess"):venue.index("function Get-VenueDriverScriptMissing")]
        # sol r2 A4 on b428e461: one call clock; the census needs 5 s granted and the wait is what that clock leaves after listing, launch and stream setup
        self.assertIn("$TimeoutSec -ge 5 -and", body)
        self.assertIn("-BaselineOnly -OperationTimeoutSec 1 -BudgetMs ($TimeoutSec * 1000.0) -Clock $callMs }", body)   # R2-RESIDUE-3 r2 (adversary A2 on 3853fb75): the cold listing carries the bound too
        self.assertIn("Wait-VenueBoundedExit -Process $p -Clock $callMs -BoundMs ($TimeoutSec * 1000.0)", body)   # R2-RESIDUE r1 (sol A2): was Max(1.0, ...); R2-RESIDUE-2 r1: one read, rounded up, re-read on return
        self.assertLess(body.index("$censusClock = New-VenueBoundedClock"), body.index("Get-AttrCudaProcessTreeSnapshot -BaselineOnly"))
        self.assertLess(body.index("[Diagnostics.Process]::Start($psi)"), body.index("Wait-VenueBoundedExit -Process $p -Clock $callMs -BoundMs ($TimeoutSec * 1000.0)"))
        self.assertNotIn("$censusMs", body, "the wait is not reduced by the census alone")
        src = ARTIFACTS_MODULE.read_text(encoding="utf-8")
        wait = src[src.index("function Wait-AttrCudaProcessTreeGone"):src.index("function Get-AttrCudaProcessCpuSnapshot")]
        # R2-RESIDUE-3 r2: the own stopwatch is $ownStopwatch (PowerShell names are case-insensitive: `$clock` would overwrite the new -Clock parameter); it is still the first statement
        self.assertLess(wait.index("$ownStopwatch = [Diagnostics.Stopwatch]::StartNew()"), wait.index("$snapProps = $null"), "the bound's clock starts before the snapshot is decoded")
        self.assertEqual(wait.count("$ownStopwatch = [Diagnostics.Stopwatch]::StartNew()"), 1, wait)
        job = EXPORT_JOB.read_text(encoding="utf-8")
        self.assertIn("try { $exportBaseline = Get-AttrCudaProcessTreeSnapshot -BaselineOnly -OperationTimeoutSec 10 } catch {", job)
        self.assertIn("$exportTree = try { Get-AttrCudaProcessTreeSnapshot -RootProcessId $app.Id -Baseline $exportBaseline -OperationTimeoutSec 5 } catch { $null }", job)
        self.assertIn("$exportTreeGone = try { Wait-AttrCudaProcessTreeGone -Snapshot $exportTree -WaitMs 15000 } catch { [pscustomobject]@{ confirmed = $false;", job)

    def test_r2_a2_no_scan_starts_without_its_floor_plus_margin_left_and_the_grants_are_floored_doubles(self) -> None:
        """r2, sol r1 A2 on 76dd1e12 (margin 50 -> 100 ms and the timeout re-read inside the call's argument: sol r2 A3 on 8cf9cae3). A scan needs CIM's 1 s floor plus the
        dispatch margin; a clock read at 499.6 ms that dispatched at 500.2 ms started a 1 s scan with 999.8 ms left. Behavior: -WaitMs 1090 starts no scan, 1200 starts one.
        Source: no truncated ElapsedMilliseconds read feeds a grant in the wait or the bounded process. r2b (sol r2 A6): a snapshot with no members field is an unknown tree."""
        got = self.snapshot_and_wait(
            "$sys = @((Row 0 0 $t.AddDays(-1)), (Row 4 0 $t.AddDays(-1)))\n"
            "$s = Get-AttrCudaProcessTreeSnapshot -RootProcessId 100 -Processes @($sys + @((Row 100 4 $t), (Row 201 100 $t.AddSeconds(1))))\n"
            "$global:scans = 0\n"
            "$band = Wait-AttrCudaProcessTreeGone -Snapshot $s -WaitMs 1090 -Scan { $global:scans++; @($sys) }\n"
            "$bandScans = $global:scans; $global:scans = 0\n"
            "$fits = Wait-AttrCudaProcessTreeGone -Snapshot $s -WaitMs 1200 -Scan { $global:scans++; @($sys) }\n"
            "$fitsScans = $global:scans\n"
            "$nomem = Wait-AttrCudaProcessTreeGone -Snapshot ([pscustomobject]@{ ok = $true; rootProcessId = 100; rootCreationTicks = 1 }) -WaitMs 1500 -Scan { @() }\n"
            "[ordered]@{ band = $band.confirmed; bandWhy = $band.error; bandScans = $bandScans; fits = $fits.confirmed; fitsScans = $fitsScans; nomem = $nomem.confirmed; nomemWhy = $nomem.error } | ConvertTo-Json -Compress")
        self.assertFalse(got["nomem"], got)
        self.assertIn("tree-unknown", got["nomemWhy"], got)
        self.assertFalse(got["band"], got)
        self.assertEqual(got["bandScans"], 0, f"no scan starts with under floor + margin left: {got}")
        self.assertEqual(got["bandWhy"], "no-time-to-confirm", got)
        self.assertTrue(got["fits"], got)
        self.assertEqual(got["fitsScans"], 1, got)
        wait_src = ARTIFACTS_MODULE.read_text(encoding="utf-8")
        body = wait_src[wait_src.index("function Wait-AttrCudaProcessTreeGone"):wait_src.index("function Get-AttrCudaProcessCpuSnapshot")]
        # r2b (sol r2 A2): the comment above the loop names the truncating property, so the code lines are checked, not the raw text
        code = "\n".join(ln for ln in body.splitlines() if not ln.lstrip().startswith("#"))
        self.assertNotRegex(code, r"\.ElapsedMilliseconds\b", "the wait reads the clock to the fraction of a millisecond everywhere")
        venue = (DV / "VenueChain.psm1").read_text(encoding="utf-8")
        bounded = venue[venue.index("function Invoke-VenueBoundedProcess"):venue.index("function Get-VenueDriverScriptMissing")]
        self.assertNotIn("$cleanup.ElapsedMilliseconds", bounded, "every cleanup grant is read from the exact remaining time")
        self.assertNotIn("[Math]::Max(0,", bounded)


if __name__ == "__main__":
    unittest.main()
