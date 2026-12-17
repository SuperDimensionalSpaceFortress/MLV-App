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

import base64
import functools
import hashlib
import json
import math
import re
import shutil
import subprocess
import tempfile
import unittest
from fractions import Fraction
from pathlib import Path

from tools.repo_hygiene.test_dual_venue_evidence import (
    DV,
    ROOT,
    RunnerHarness,
    requires_windows_pwsh,
    run_pwsh,
    run_pwsh_json,
)

CARD = "EXPORT-VENUE-LEG-1"
EXPORT_LEGS = ("m16-1243-export-cdng-lossless", "m16-1243-export-prores", "m16-1456-export-cdng-lossless", "m16-1456-export-prores")
RECEIPTS = {"dualiso": "look-receipts/export-owner-hq-dualiso.marxml", "nodualiso": "look-receipts/export-owner-hq-nodualiso.marxml"}
EXPORT_JOB = ROOT / "tools" / "profiling" / "bachelor" / "export-stage-job.ps1"
BUILD_ID = "e" * 40
# r11 (fable r9 B1(a)): the measured dual-ISO class of each clip an export leg ships on. M16-1243: 480 of 480 frames ran dual-ISO (receipts 638671c5, 0fc26d37, 2fcd3cf4, 64185ab8, dbd2fc28).
# M16-1456: 360 of 360 frames ran dual-ISO on the three Bachelor receipts f23fa981, 1e9153b6, 01905cfe (each INVALID CLIP_CLASS_MISMATCH against the first declaration, false).
KNOWN_CLIP_DUAL_ISO_CLASS = {"M16-1243": True, "M16-1456": True}
# EXPORT-KILL-BASELINE-HANDLE-PIN-1 r13 (adversary pass 19 advisory A6 on 8322b174): a native read's spent check is the guard that RETURNS when spent: `if (spent()) { ... return ...; }`
# or `if (spent == null || spent()) { ... return ...; }`. The substring "spent()" also matched the inverted `if (!spent()) { return -1; }`, which lets the read run past the bound.
SPENT_GUARD = re.compile(r"\bif \((?:spent == null \|\| )?spent\(\)\) \{[^{}]*\breturn\b[^{}]*\}")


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
)
TOTAL_CONTAINMENT_CONTROLS = (
    ("normal", dict(), {}),
    ("total_absent_children_present", dict(drop=("llrawproc_ms",)), {}),
    ("other_absent_the_sum_cannot_be_derived", dict(drop=("llrawproc_other_ms",)), {}),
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
    ("other_omitted_worker_total_agrees_with_the_present_children", dict(drop=("llrawproc_other_ms",), set_rows={"llrawproc_total_ms": 40.0}), {}),
    ("other_omitted_present_children_just_inside_the_tolerance", dict(zero=True, drop=("llrawproc_other_ms",), set_rows={"producer_frame_ms": 120.0, "llrawproc_ms": 106.0, "llrawproc_dual_iso_ms": 100.0}), {}),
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


# EXPORT-KILL-BASELINE-HANDLE-PIN-1 r5 (adversary A1 on 7e28bd79): the fixture's child is found, checked and stopped through ONE process object whose handle is open, so its pid cannot be
# reused between the check (the start time the root wrote to the pid file) and the stop. {pid_file} is the file TREE_ROOT_COMMAND / ORPHAN_ROOT_COMMAND writes.
FIXTURE_CHILD_HELPERS = (
    "function Get-FixtureChild($Id) { if ($null -eq $Id) { return $null }; $ft = try { [int64]((Get-Content -LiteralPath '{pid_file}' -Raw).Trim() -split ' ')[1] } catch { $null }; "
    "$cp = Get-Process -Id $Id -ErrorAction SilentlyContinue; if ($null -eq $cp -or $null -eq $ft) { return $null }; "
    "try { $null = $cp.Handle; if ((-not $cp.HasExited) -and ($cp.StartTime.ToFileTimeUtc() -eq $ft)) { $cp } } catch { } }\n"
    "function Test-FixtureChild($Id) { $null -ne (Get-FixtureChild $Id) }\n"
    "function Stop-FixtureChild($Id) { $cp = Get-FixtureChild $Id; if ($null -ne $cp) { try { $cp.Kill() } catch { } } }\n")


# EXPORT-KILL-BASELINE-HANDLE-PIN-1 r4: a root whose child (cmd) starts ping and exits, so ping is an orphan no tree kill reaches. Its pid and start time go to the file.
ORPHAN_ROOT_COMMAND = ("$m = Start-Process -FilePath cmd.exe -ArgumentList '/c start /b ping.exe -n 90 127.0.0.1' -NoNewWindow -PassThru; $m.WaitForExit(); "
                       "$c = $null; while ($null -eq $c) { $c = Get-CimInstance Win32_Process -Filter ('ParentProcessId=' + $m.Id) | Where-Object { $_.Name -eq 'PING.EXE' } | Select-Object -First 1 }; "
                       "$p = Get-Process -Id $c.ProcessId; Set-Content -LiteralPath '{pid_file}' -Value ('' + $p.Id + ' ' + $p.StartTime.ToFileTimeUtc()); Start-Sleep 90")


# A1-CLOCK-FREE-ANCESTRY-1 r2 (B1): the real two-process tree still runs, but the process LISTING the job's block and the wait read is injected, so the verdict never depends on the host's
# unrelated process churn. The proof is not widened: the module's own Get-CimInstance Win32_Process scan is shadowed by a global function that returns the real rows filtered to (a) every
# row of the FIRST call (the listing before the root starts: same pid and stamp) and (b) the processes that descend from this harness (the root and its child), so a process another lane
# starts on a busy host (unproven, hence fail closed in production) is simply not part of the fixture's world. A survivor of the tree stays in it, so the survivor test is unchanged.
# EXPORT-KILL-BASELINE-HANDLE-PIN-1 r16: two seams keyed by the n-th Win32_Process query ($global:fixtureQueries, counted at the dispatch): $global:fixtureThrowOn[n] makes that query
# throw as CIM's own timeout does on a busy host, and $global:fixtureDelayMs[n] holds its rows back that many milliseconds after the real query returned (a slow return). A test sets
# them AFTER this text; this text resets them.
PROCESS_LISTING_FIXTURE = (
    "$global:fixtureBase = $null; $global:fixtureHarnessPid = $PID; $global:fixtureScans = 0; $global:fixtureKept = @{}\n"
    "$global:fixtureQueries = 0; $global:fixtureThrowOn = @{}; $global:fixtureDelayMs = @{}\n"
    "function global:Get-CimInstance {\n"
    "    [CmdletBinding()] param([string]$ClassName, [string[]]$Property, [uint32]$OperationTimeoutSec)\n"
    # r16: a scan is counted when it is DISPATCHED, so a query CIM timed out on a busy host is still the scan the module made (it used to be counted only once it returned)
    "    if ($ClassName -eq 'Win32_Process') { $global:fixtureQueries++; $global:fixtureScans++; if ($global:fixtureThrowOn.ContainsKey($global:fixtureQueries)) { throw 'fixture: the Win32_Process query timed out' } }\n"
    "    $all = @(CimCmdlets\\Get-CimInstance @PSBoundParameters)\n"
    "    if ($ClassName -ne 'Win32_Process') { return $all }\n"
    "    if ($global:fixtureDelayMs.ContainsKey($global:fixtureQueries)) { [System.Threading.Thread]::Sleep([int]$global:fixtureDelayMs[$global:fixtureQueries]) }\n"
    "    if ($null -eq $global:fixtureBase) {\n"
    "        $global:fixtureBase = @{}\n"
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
    "    foreach ($r in $all) { $id = [int64]$r.ProcessId; $t = $stamp[$id]; if (($global:fixtureKept.ContainsKey($id) -and $global:fixtureKept[$id] -eq $t) -or ($global:fixtureBase.ContainsKey($id) -and $global:fixtureBase[$id] -eq $t)) { $r } }\n"
    "}\n")


@requires_windows_pwsh
class ExportKillDescendantConfirmTests(unittest.TestCase):
    """EXPORT-KILL-DESCENDANT-CONFIRM-1 (adversary pass 26 A1 on 559536d7, split from EXPORT-VENUE-LEG-1 r20). Kill($true) may return, and the root's wait read true,
    while a descendant (ffmpeg under a ProRes export) is still alive: the .NET contract allows it. The kill was confirmed by the root alone, so the job inspected output
    a live process held and typed EXPORT_TIMEOUT / 40. The descendants are now recorded before the kill (pid + creation time) and each must be seen gone, or the run is
    EXPORT_KILL_UNCONFIRMED / 48 and no output is enumerated. The survivor is simulated by turning the tree kill into a root-only kill in a copy of the code (the
    state the contract permits); no MLVApp, no clip."""

    def export_kill_block(self, survivor: bool, job: bool = True, root_command: str = TREE_ROOT_COMMAND) -> dict:
        """Run the job's own export-wait-through-classification block (sliced from the generator's template) on a real two-process tree that times out. job=False: the harness refuses the
        job object, so the block falls back to the process-listing proof."""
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
                "function Get-AttrCudaFileSha256Blocks { param($Path, $TracePath, $Label) [pscustomobject]@{ sha256 = 'stub' } }\n"
                f"$Format = 'prores'; $MaxFrames = 24; $ExportTimeoutSec = 6; $outDir = '{out_dir}'\n"
                f"$batchLog = '{work / 'batch.log'}'; $profilePath = '{work / 'export-profile.json'}'; $stageLog = '{work / 'stage-timing.log'}'; $Trace = '{work / 'trace.txt'}'\n"
                "$psi = [Diagnostics.ProcessStartInfo]::new((Get-Process -Id $PID).Path)\n"
                f"foreach ($a in @('-NoProfile', '-Command', @'\n{root_command.replace('{pid_file}', str(pid_file))}\n'@)) {{ $psi.ArgumentList.Add($a) }}\n"
                + ("" if job else "function Enter-AttrCudaProcessJob { [pscustomobject]@{ ok = $false; error = 'refused by the test'; closed = $false; selfPid = [int64]$PID; handle = $null } }\n") +
                "$psi.UseShellExecute = $false; $psi.CreateNoWindow = $true\n"
                "$childPid = $null\n" + FIXTURE_CHILD_HELPERS.replace("{pid_file}", str(pid_file)) +
                "try {\n" + block +
                f"    $childPid = try {{ [int]((Get-Content -LiteralPath '{pid_file}' -Raw).Trim() -split ' ')[0] }} catch {{ $null }}\n"
                "    $childAlive = Test-FixtureChild $childPid\n"
                "    [ordered]@{ result = $result; exit = $exitFor[$result]; outputs = $outputs.Count; killConfirmed = $killConfirmed; childStarted = ($null -ne $childPid);\n"
                "                childAlive = $childAlive; listingScans = $global:fixtureScans; trace = @($traceLines) } | ConvertTo-Json -Compress\n"
                "} finally {\n"
                f"    if ($null -eq $childPid) {{ $childPid = try {{ [int]((Get-Content -LiteralPath '{pid_file}' -Raw).Trim() -split ' ')[0] }} catch {{ $null }} }}\n"
                "    Stop-FixtureChild $childPid\n"
                "    if ($null -ne $app -and -not $app.HasExited) { $app.Kill($true) }\n"
                "}\n", encoding="utf-8")
            proc = run_pwsh(["-File", str(script)], timeout=300)
            self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
            got = json.loads(proc.stdout.strip().splitlines()[-1])
            self.assertTrue(got["childStarted"], f"the tree had its descendant before the timeout: {got}")
            # r4: with the job entered only the listing before the root is read; the job decides, so no snapshot and no wait scan runs
            self.assertGreaterEqual(got["listingScans"], 1 if job else 3, f"the injected process listing served the baseline (and, without the job, the snapshot and the wait): {got}")
            return got

    def test_a_descendant_that_outlives_the_root_makes_the_kill_unconfirmed_and_no_output_is_read(self) -> None:
        got = self.export_kill_block(survivor=True)
        self.assertTrue(got["childAlive"], f"the seam left a live descendant after the root exited: {got}")
        self.assertEqual((got["result"], got["exit"]), ("EXPORT_KILL_UNCONFIRMED", 48), got)
        self.assertFalse(got["killConfirmed"], got)
        self.assertEqual(got["outputs"], 0, f"no output is enumerated while a descendant may hold it: {got}")
        self.assertTrue(any("survivors=" in line for line in got["trace"]), f"the survivor pids are traced: {got}")

    def test_control_a_tree_that_is_all_gone_is_an_ordinary_timeout(self) -> None:
        got = self.export_kill_block(survivor=False)
        self.assertFalse(got["childAlive"], got)
        self.assertEqual((got["result"], got["exit"]), ("EXPORT_TIMEOUT", 40), got)
        self.assertTrue(got["killConfirmed"], got)
        self.assertEqual(got["outputs"], 1, got)

    def test_the_job_records_the_tree_before_the_kill_and_confirms_it_after_the_root_wait(self) -> None:
        text = EXPORT_JOB.read_text(encoding="utf-8")
        snap = text.index("$exportTree = try { Get-AttrCudaProcessTreeSnapshot -RootProcessId $app.Id -Baseline $exportBaseline -Pins $exportPins -OperationTimeoutSec 5 } catch { $null }")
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
            job_kill = "try { [void][MlvVenueBoundedJob2]::Terminate($job) } catch { }"
            self.assertEqual(text.count(job_kill), 1, "the job-terminate seam must apply")
            module.write_text(text.replace("try { $p.Kill($true) }", "try { $p.Kill() }").replace(job_kill, "$null = $job"), encoding="utf-8")
            pid_file = root / "child.pid"
            script = root / "run.ps1"
            script.write_text(
                "$ErrorActionPreference = 'Stop'\n"
                f"$m = Import-Module '{module}' -Force -DisableNameChecking -PassThru\n"
                # r5: warm the job, as the callers do, so the job decides. On the listing proof a cold call (no pins) and a token that is not elevated (a refused same-session pid) are both
                # unconfirmed whatever the tree does, so this test would pass without a survivor.
                "$wsw = [Diagnostics.Stopwatch]::StartNew(); $ready = $false\n"
                "while (-not $ready -and $wsw.Elapsed.TotalSeconds -lt 60) { $ready = & $m { Initialize-VenueBoundedJobType }; if (-not $ready) { Start-Sleep -Milliseconds 50 } }\n"
                "if (-not $ready) { throw 'the job type never became ready' }\n"
                "$childPid = $null\n" + FIXTURE_CHILD_HELPERS.replace("{pid_file}", str(pid_file)) +
                "try {\n"
                f"    $r = Invoke-VenueBoundedProcess -FilePath (Get-Process -Id $PID).Path -ArgumentList @('-NoProfile', '-Command', @'\n{TREE_ROOT_COMMAND.format(pid_file=pid_file)}\n'@) -TimeoutSec 6 -CleanupWaitMs 3000\n"
                f"    $childPid = try {{ [int]((Get-Content -LiteralPath '{pid_file}' -Raw).Trim() -split ' ')[0] }} catch {{ $null }}\n"
                "    $childAlive = Test-FixtureChild $childPid\n"
                "    [ordered]@{ timedOut = $r.timedOut; killConfirmed = $r.killConfirmed; childStarted = ($null -ne $childPid); childAlive = $childAlive } | ConvertTo-Json -Compress\n"
                "} finally {\n"
                f"    if ($null -eq $childPid) {{ $childPid = try {{ [int]((Get-Content -LiteralPath '{pid_file}' -Raw).Trim() -split ' ')[0] }} catch {{ $null }} }}\n"
                "    Stop-FixtureChild $childPid\n"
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
        fake = ("function Get-AttrCudaProcessTreeSnapshot { param($RootProcessId, $OperationTimeoutSec, $Baseline, $Pins, $BudgetMs, $Clock, [switch]$BaselineOnly) if ($BaselineOnly) { return @{ ([int64]4) = [int64]1 } }; $global:snapCalls++; $global:snapTimeout = $OperationTimeoutSec; "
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
        fake = ("function Get-AttrCudaProcessTreeSnapshot { param($RootProcessId, $OperationTimeoutSec, $Baseline, $Pins, $BudgetMs, $Clock, [switch]$BaselineOnly) if ($BaselineOnly) { return @{ ([int64]4) = [int64]1 } }; $global:snapCalls++; $global:snapTimeout = $OperationTimeoutSec; "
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
        self.assertIn("if ($cleanup.Elapsed.TotalMilliseconds -ge $CleanupWaitMs) { $treeGone = $false }", body)
        dvr = (DV / "DualVenueRunner.psm1").read_text(encoding="utf-8")
        # r2 (sol r1 A3): the listing is a script block that is never invoked, so no read (stalled, throwing or slow) can ever cost the health probe
        self.assertIn("$null = { Get-AttrCudaEmbeddedFunctionSource -Name @('Get-AttrCudaProcessTreeSnapshot', 'Wait-AttrCudaProcessTreeGone', 'Initialize-AttrCudaProcessPinNative', 'Open-AttrCudaProcessBaselinePins', 'Close-AttrCudaProcessBaselinePins', 'Test-AttrCudaBaselinePin', 'Initialize-AttrCudaProcessJobNative', 'Enter-AttrCudaProcessJob', 'Wait-AttrCudaProcessJobEmpty', 'Close-AttrCudaProcessJob', 'Test-AttrCudaBudgetSpent') }", dvr,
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
        self.assertIn("Get-AttrCudaEmbeddedFunctionSource -Name @('Get-AttrCudaProcessTreeSnapshot', 'Wait-AttrCudaProcessTreeGone', 'Initialize-AttrCudaProcessPinNative', 'Open-AttrCudaProcessBaselinePins', 'Close-AttrCudaProcessBaselinePins', 'Test-AttrCudaBaselinePin', 'Initialize-AttrCudaProcessJobNative', 'Enter-AttrCudaProcessJob', 'Wait-AttrCudaProcessJobEmpty', 'Close-AttrCudaProcessJob', 'Test-AttrCudaBudgetSpent')", text,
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
            "  function script:Get-AttrCudaProcessTreeSnapshot { param($RootProcessId, $OperationTimeoutSec, $Baseline, $Pins, [double]$BudgetMs, $Clock, [switch]$BaselineOnly)\n"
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

    # EXPORT-KILL-BASELINE-HANDLE-PIN-1 (sol r4 B1 / adversary A1 on #863). A test seam for Open-AttrCudaProcessBaselinePins: pid 600 and 500 are 'pinned' with a probe that reads
    # $global:p600 / $global:p500 (alive | exited); the kernel pids 0 and 4 never reach the seam.
    PIN_SEAM = (
        "$sys0 = @((Row 0 0 $t.AddDays(-1)), (Row 4 0 $t.AddDays(-1)))\n"
        "$tree = @((Row 100 4 $t), (Row 201 100 $t.AddSeconds(1)))\n"
        "$old = $t.AddSeconds(-30)\n"
        "$global:p600 = 'alive'; $global:p500 = 'alive'\n"
        "$seam = { param($Id, $Ticks) [pscustomobject]@{ state = 'pinned'; win32Error = 0; probe = $(if ($Id -eq 600) { { $global:p600 } } else { { $global:p500 } }); reopen = $null; handle = $null } }\n")

    def test_pin_sol_r4_b1_literal_a_reused_pid_under_the_listed_identity_never_confirms(self) -> None:
        """sol r4 B1 literal: the baseline holds 600/(T-30s)/999 and a late row repeats that whole tuple. On the row alone it is indistinguishable from the genuine process (csrss with
        its parent gone). The pin held since the listing tells them apart: while it probes 'exited' the row cannot be the listed process (Windows hands no pid to a new process while a
        handle on the old object is open), so the kill is UNCONFIRMED (self match, the .others match and the direct-parent match). Controls: the same literal with the pin 'alive' (the
        genuine csrss case) confirms, and the legacy row-only call (no -Pins) is unchanged."""
        got = self.snapshot_and_wait(
            self.PIN_SEAM +
            "$bl = @{ 0 = [int64[]]@($t.AddDays(-1).Ticks); 4 = [int64[]]@($t.AddDays(-1).Ticks); 600 = [int64[]]@($old.Ticks, 999) }\n"
            "$pins = Open-AttrCudaProcessBaselinePins -Baseline $bl -OpenPin $seam\n"
            "$s = & $realSnapshot -RootProcessId 100 -Processes @($sys0 + $tree + @((Row 600 999 $old))) -Baseline $bl -Pins $pins\n"
            "$scan = { @($sys0 + @((Row 600 999 $old))) }\n"
            "$ctl = Wait-AttrCudaProcessTreeGone -Snapshot $s -WaitMs 1200 -Scan $scan\n"
            "$global:p600 = 'exited'\n"
            "$w = Wait-AttrCudaProcessTreeGone -Snapshot $s -WaitMs 1200 -Scan $scan\n"
            "$hand = [pscustomobject]@{ ok = $true; rootProcessId = 100; rootCreationTicks = $t.Ticks; members = @(); others = @{ 600 = [int64[]]@($old.Ticks, 999) }; baseline = $bl; pins = $pins }\n"
            "$hw = Wait-AttrCudaProcessTreeGone -Snapshot $hand -WaitMs 1200 -Scan $scan\n"
            # the .others path in isolation: the baseline names another parent, so only the .others record matches the row
            "$handKnown = [pscustomobject]@{ ok = $true; rootProcessId = 100; rootCreationTicks = $t.Ticks; members = @(); others = @{ 600 = [int64[]]@($old.Ticks, 999) }; baseline = @{ 0 = [int64[]]@($t.AddDays(-1).Ticks); 4 = [int64[]]@($t.AddDays(-1).Ticks); 600 = [int64[]]@($old.Ticks, 998) }; pins = $pins }\n"
            "$hk = Wait-AttrCudaProcessTreeGone -Snapshot $handKnown -WaitMs 1200 -Scan $scan\n"
            "$handKnownLegacy = [pscustomobject]@{ ok = $true; rootProcessId = 100; rootCreationTicks = $t.Ticks; members = @(); others = @{ 600 = [int64[]]@($old.Ticks, 999) }; baseline = @{ 0 = [int64[]]@($t.AddDays(-1).Ticks); 4 = [int64[]]@($t.AddDays(-1).Ticks); 600 = [int64[]]@($old.Ticks, 998) } }\n"
            "$hkl = Wait-AttrCudaProcessTreeGone -Snapshot $handKnownLegacy -WaitMs 1200 -Scan $scan\n"
            # the direct-parent path: baseline 500 (parent 4) exits on its pin while its row shows, and 700 (parent 500) started after the snapshot
            "$bl2 = @{ 0 = [int64[]]@($t.AddDays(-1).Ticks); 4 = [int64[]]@($t.AddDays(-1).Ticks); 500 = [int64[]]@($old.Ticks, 4) }\n"
            "$pins2 = Open-AttrCudaProcessBaselinePins -Baseline $bl2 -OpenPin $seam\n"
            "$s2 = & $realSnapshot -RootProcessId 100 -Processes @($sys0 + $tree + @((Row 500 4 $old))) -Baseline $bl2 -Pins $pins2\n"
            "$scan2 = { @($sys0 + @((Row 500 4 $old), (Row 700 500 $t.AddSeconds(5)))) }\n"
            "$ctl2 = Wait-AttrCudaProcessTreeGone -Snapshot $s2 -WaitMs 1200 -Scan $scan2\n"
            "$global:p500 = 'exited'\n"
            "$w2 = Wait-AttrCudaProcessTreeGone -Snapshot $s2 -WaitMs 1200 -Scan $scan2\n"
            "$legacy = & $realSnapshot -RootProcessId 100 -Processes @($sys0 + $tree + @((Row 600 999 $old))) -Baseline $bl\n"
            "$lw = Wait-AttrCudaProcessTreeGone -Snapshot $legacy -WaitMs 1200 -Scan $scan\n"
            "[ordered]@{ census = $pins.census; others = @($s.others.Keys | Sort-Object); ctl = $ctl.confirmed; confirmed = $w.confirmed; survivors = @($w.survivors); pinFailed = $w.pinFailed;\n"
            "            hand = $hw.confirmed; handSurvivors = @($hw.survivors); handKnown = $hk.confirmed; handKnownPinFailed = $hk.pinFailed; handKnownLegacy = $hkl.confirmed;\n"
            "            ctl2 = $ctl2.confirmed; parent = $w2.confirmed; parentSurvivors = @($w2.survivors); parentPinFailed = $w2.pinFailed; legacy = $lw.confirmed; legacyPins = ($null -eq $legacy.pins) } | ConvertTo-Json -Compress -Depth 5",
            timeout=180)
        self.assertEqual(got["census"], {"pinned": 1, "refused": 0, "kernel": 2, "gone": 0, "mismatch": 0, "unverified": 0}, got)
        self.assertIn(600, got["others"], f"the listed process, pinned and alive, is an outsider at the snapshot: {got}")
        self.assertTrue(got["ctl"], f"control: the genuine process (pin alive) confirms, the csrss case: {got}")
        self.assertFalse(got["confirmed"], f"the literal: a row repeating the tuple while the pin reads exited never confirms: {got}")
        self.assertEqual(got["survivors"], [600], got)
        self.assertEqual(got["pinFailed"], {"600": "exited"}, got)
        self.assertFalse(got["hand"], f"the hand-made snapshot (pins plus .others) gives the same: {got}")
        self.assertEqual(got["handSurvivors"], [600], got)
        self.assertFalse(got["handKnown"], f"a .others match whose pid is in the baseline needs the pin proof too: {got}")
        self.assertEqual(got["handKnownPinFailed"], {"600": "exited"}, got)
        self.assertTrue(got["handKnownLegacy"], f"(the same .others snapshot without pins is the legacy row-only match: {got})")
        self.assertTrue(got["ctl2"], f"control: a new child of a baseline process whose pin is alive is an outsider: {got}")
        self.assertFalse(got["parent"], f"the direct-parent path: an exited pinned parent proves nothing for its 'child': {got}")
        self.assertIn(700, got["parentSurvivors"], got)
        self.assertEqual(got["parentPinFailed"].get("500"), "exited", got)
        self.assertTrue(got["legacy"], f"the legacy row-only call (no -Pins) is unchanged: {got}")
        self.assertTrue(got["legacyPins"], got)

    def test_pin_a_process_gone_at_the_listing_is_dropped_without_a_false_unconfirmed(self) -> None:
        """A listed process that exited before its pin opened (ERROR_INVALID_PARAMETER: 'gone') leaves the baseline: a scan without it confirms, and an impostor repeating its tuple
        is unproven (a member), never an outsider."""
        got = self.snapshot_and_wait(
            self.PIN_SEAM +
            "$gone = { param($Id, $Ticks) [pscustomobject]@{ state = 'gone'; win32Error = 87; probe = $null; reopen = $null; handle = $null } }\n"
            "$bl = @{ 0 = [int64[]]@($t.AddDays(-1).Ticks); 4 = [int64[]]@($t.AddDays(-1).Ticks); 600 = [int64[]]@($old.Ticks, 999) }\n"
            "$pins = Open-AttrCudaProcessBaselinePins -Baseline $bl -OpenPin $gone\n"
            "$s = & $realSnapshot -RootProcessId 100 -Processes @($sys0 + $tree) -Baseline $bl -Pins $pins\n"
            "$clean = Wait-AttrCudaProcessTreeGone -Snapshot $s -WaitMs 1200 -Scan { @($sys0) }\n"
            "$imp = Wait-AttrCudaProcessTreeGone -Snapshot $s -WaitMs 1200 -Scan { @($sys0 + @((Row 600 999 $old))) }\n"
            "[ordered]@{ census = $pins.census; ok = $s.ok; baseline = @($s.baseline.Keys | Sort-Object); clean = $clean.confirmed; imp = $imp.confirmed; impSurvivors = @($imp.survivors) } | ConvertTo-Json -Compress -Depth 5",
            timeout=180)
        self.assertEqual(got["census"]["gone"], 1, got)
        self.assertTrue(got["ok"], got)
        self.assertEqual(got["baseline"], [0, 4], f"a gone entry has no record and leaves the baseline: {got}")
        self.assertTrue(got["clean"], f"a process gone at the listing is no false unconfirmed: {got}")
        self.assertFalse(got["imp"], f"an impostor on a gone pid is unproven: {got}")
        self.assertEqual(got["impSurvivors"], [600], got)

    def test_pin_a_refused_pin_proves_only_while_this_token_is_still_refused(self) -> None:
        """A pid this token could not open is kept as 'refused' with its code. A reopen that now succeeds ('refused-now-open': another process holds the number) or reads gone
        ('refused-gone') is no proof, and the kill is unconfirmed. r2 (hub ruling, adversary A1 on 6e97ab25): a reopen still refused with the listing's code is NOT proof on its own (a
        custom-DACL impostor reads the same); these rows carry no SessionId, so the refused pid is the typed 'refused-session-unknown' survivor."""
        got = self.snapshot_and_wait(
            self.PIN_SEAM +
            "$global:r600 = 'denied'\n"
            "$ref = { param($Id, $Ticks) [pscustomobject]@{ state = 'refused'; win32Error = 5; probe = $null; reopen = { $global:r600 }; handle = $null } }\n"
            "$bl = @{ 0 = [int64[]]@($t.AddDays(-1).Ticks); 4 = [int64[]]@($t.AddDays(-1).Ticks); 600 = [int64[]]@($old.Ticks, 999) }\n"
            "$pins = Open-AttrCudaProcessBaselinePins -Baseline $bl -OpenPin $ref\n"
            "$s = & $realSnapshot -RootProcessId 100 -Processes @($sys0 + $tree + @((Row 600 999 $old))) -Baseline $bl -Pins $pins\n"
            "$scan = { @($sys0 + @((Row 600 999 $old))) }\n"
            "$o = [ordered]@{ census = $pins.census }\n"
            "foreach ($r in 'denied', 'opened', 'gone') { $global:r600 = $r; $w = Wait-AttrCudaProcessTreeGone -Snapshot $s -WaitMs 1200 -Scan $scan; $o[$r] = [ordered]@{ confirmed = $w.confirmed; survivors = @($w.survivors); pinFailed = $w.pinFailed } }\n"
            "$o | ConvertTo-Json -Compress -Depth 5",
            timeout=180)
        self.assertEqual(got["census"]["refused"], 1, got)
        self.assertFalse(got["denied"]["confirmed"], f"r2: a repeated denial alone proves nothing (no session evidence on these rows): {got}")
        self.assertEqual(got["denied"]["survivors"], [600], got)
        self.assertEqual(got["denied"]["pinFailed"], {"600": "refused-session-unknown"}, got)
        self.assertFalse(got["opened"]["confirmed"], got)
        self.assertEqual(got["opened"]["pinFailed"], {"600": "refused-now-open"}, got)
        self.assertFalse(got["gone"]["confirmed"], got)
        self.assertEqual(got["gone"]["pinFailed"], {"600": "refused-gone"}, got)

    # r2 (hub ruling 20261203T0148Z, adversary A1 on 6e97ab25): rows that carry the SessionId CIM reports without opening the process
    SESSION_ROWS = (
        "function SRow($p, $pp, $c, $sid) { [pscustomobject]@{ ProcessId = $p; ParentProcessId = $pp; CreationDate = $c; SessionId = $sid } }\n"
        "$stree = @((SRow 100 4 $t 1), (SRow 201 100 $t.AddSeconds(1) 1))\n")

    def test_pin_r2_a1_a_refused_pin_is_out_of_scope_only_on_cross_session_evidence(self) -> None:
        """r2, adversary A1 on 6e97ab25 (introduced, major): a refused pid whose reopen is refused again proved the listed process, so a custom-DACL impostor on that pid was an
        outsider and the kill confirmed. The hub ruling: a refused pid is out of scope only when the CURRENT row's SessionId (read by CIM without opening the process) differs from the
        export child's (the root's row in the snapshot), and the token that started the child is not elevated (an elevated or SYSTEM token can place a descendant in another session).
        A refused pid in the child's session, or with either session unreadable (absent, $null, not an integer), stays an unconfirmed survivor with its own typed reason. Many
        cross-session refused services do not make the kill unconfirmed; one same-session refused impostor among them does."""
        got = self.snapshot_and_wait(
            self.PIN_SEAM + self.SESSION_ROWS +
            "$global:r600 = 'denied'\n"
            "$ref = { param($Id, $Ticks) [pscustomobject]@{ state = 'refused'; win32Error = 5; probe = $null; reopen = { $global:r600 }; handle = $null } }\n"
            "$bl = @{ 0 = [int64[]]@($t.AddDays(-1).Ticks); 4 = [int64[]]@($t.AddDays(-1).Ticks); 600 = [int64[]]@($old.Ticks, 999) }\n"
            "$pins = Open-AttrCudaProcessBaselinePins -Baseline $bl -OpenPin $ref -Elevated $false\n"
            "function Mk($sid) { if ($sid -is [string] -and $sid -eq 'absent') { Row 600 999 $old } else { SRow 600 999 $old $sid } }\n"
            "$o = [ordered]@{ census = $pins.census; pinsElevated = $pins.elevated }\n"
            # label, the 600 row's session at the snapshot, at the wait, and the reopen answer at the wait
            "foreach ($c in @(@('cross', 0, 0, 'denied'), @('same', 1, 1, 'denied'), @('crossThenSame', 0, 1, 'denied'), @('absent', 'absent', 'absent', 'denied'), @('nullSession', $null, $null, 'denied'), @('stringSession', '0', '0', 'denied'), @('crossOpened', 0, 0, 'opened'), @('crossGone', 0, 0, 'gone'))) {\n"
            "  $global:r600 = 'denied'\n"
            "  $s = & $realSnapshot -RootProcessId 100 -Processes @($sys0 + $stree + @((Mk $c[1]))) -Baseline $bl -Pins $pins\n"
            "  $global:scanRow = Mk $c[2]\n"
            "  $global:r600 = $c[3]\n"
            "  $w = Wait-AttrCudaProcessTreeGone -Snapshot $s -WaitMs 1200 -Scan { @($sys0 + @($global:scanRow)) }\n"
            "  $o[$c[0]] = [ordered]@{ snapOk = $s.ok; rootSession = $s.rootSessionId; snapOther = ($null -ne $s.others -and $s.others.ContainsKey([int64]600)); confirmed = $w.confirmed; survivors = @($w.survivors); pinFailed = $w.pinFailed }\n"
            "}\n"
            # the root's own session unreadable (tree rows without SessionId): no refused pid is out of scope
            "$global:r600 = 'denied'\n"
            "$rootless = & $realSnapshot -RootProcessId 100 -Processes @($sys0 + $tree + @((SRow 600 999 $old 0))) -Baseline $bl -Pins $pins\n"
            "$rw = Wait-AttrCudaProcessTreeGone -Snapshot $rootless -WaitMs 1200 -Scan { @($sys0 + @((SRow 600 999 $old 0))) }\n"
            "$o['rootUnknown'] = [ordered]@{ rootSession = $rootless.rootSessionId; snapOther = $rootless.others.ContainsKey([int64]600); confirmed = $rw.confirmed; survivors = @($rw.survivors); pinFailed = $rw.pinFailed }\n"
            # a snapshot of the older shape (no rootSessionId) with pins
            "$hand = [pscustomobject]@{ ok = $true; rootProcessId = 100; rootCreationTicks = $t.Ticks; members = @(); others = @{}; baseline = $bl; pins = $pins }\n"
            "$hw = Wait-AttrCudaProcessTreeGone -Snapshot $hand -WaitMs 1200 -Scan { @($sys0 + @((SRow 600 999 $old 0))) }\n"
            "$o['handNoRootSession'] = [ordered]@{ confirmed = $hw.confirmed; pinFailed = $hw.pinFailed }\n"
            # the token that started the child is elevated, or its elevation is unreadable: cross-session evidence is not admitted
            "$pinsElev = Open-AttrCudaProcessBaselinePins -Baseline $bl -OpenPin $ref -Elevated $true\n"
            "$se = & $realSnapshot -RootProcessId 100 -Processes @($sys0 + $stree + @((SRow 600 999 $old 0))) -Baseline $bl -Pins $pinsElev\n"
            "$ew = Wait-AttrCudaProcessTreeGone -Snapshot $se -WaitMs 1200 -Scan { @($sys0 + @((SRow 600 999 $old 0))) }\n"
            "$o['elevated'] = [ordered]@{ flag = $pinsElev.elevated; snapOther = $se.others.ContainsKey([int64]600); confirmed = $ew.confirmed; pinFailed = $ew.pinFailed }\n"
            "$pinsUnk = Open-AttrCudaProcessBaselinePins -Baseline $bl -OpenPin $ref -Elevated 'no'\n"
            "$su = & $realSnapshot -RootProcessId 100 -Processes @($sys0 + $stree + @((SRow 600 999 $old 0))) -Baseline $bl -Pins $pinsUnk\n"
            "$uw = Wait-AttrCudaProcessTreeGone -Snapshot $su -WaitMs 1200 -Scan { @($sys0 + @((SRow 600 999 $old 0))) }\n"
            "$o['tokenUnknown'] = [ordered]@{ confirmed = $uw.confirmed; pinFailed = $uw.pinFailed }\n"
            # 60 refused session-0 services (the hub's census: 121 of 130 refused pids are in session 0) and one refused same-session impostor 1904
            "$svcBl = @{ 0 = [int64[]]@($t.AddDays(-1).Ticks); 4 = [int64[]]@($t.AddDays(-1).Ticks); 1904 = [int64[]]@($old.Ticks, 1888) }\n"
            "$svcRows = [System.Collections.Generic.List[object]]::new()\n"
            "foreach ($q in 1000..1059) { $svcBl[[int64]$q] = [int64[]]@($old.Ticks, 4); $svcRows.Add((SRow $q 4 $old 0)) }\n"
            "$refAll = { param($Id, $Ticks) [pscustomobject]@{ state = 'refused'; win32Error = 5; probe = $null; reopen = { 'denied' }; handle = $null } }\n"
            "$svcPins = Open-AttrCudaProcessBaselinePins -Baseline $svcBl -OpenPin $refAll -Elevated $false\n"
            "$sv = & $realSnapshot -RootProcessId 100 -Processes @($sys0 + $stree + @($svcRows)) -Baseline $svcBl -Pins $svcPins\n"
            "$global:svcScan = @($sys0 + @($svcRows))\n"
            "$svw = Wait-AttrCudaProcessTreeGone -Snapshot $sv -WaitMs 1200 -Scan { $global:svcScan }\n"
            "$global:svcScan2 = @($sys0 + @($svcRows) + @((SRow 1904 1888 $old 1)))\n"
            "$svw2 = Wait-AttrCudaProcessTreeGone -Snapshot $sv -WaitMs 1200 -Scan { $global:svcScan2 }\n"
            "$o['services'] = [ordered]@{ refused = $svcPins.census['refused']; svcOthers = @(1000..1059 | Where-Object { $sv.others.ContainsKey([int64]$_) }).Count; confirmed = $svw.confirmed; pinFailed = $svw.pinFailed;\n"
            "                             impConfirmed = $svw2.confirmed; impSurvivors = @($svw2.survivors); impPinFailed = $svw2.pinFailed }\n"
            "$o | ConvertTo-Json -Compress -Depth 6",
            timeout=300)
        self.assertEqual(got["census"]["refused"], 1, got)
        self.assertIs(got["pinsElevated"], False, got)
        cross = got["cross"]
        self.assertTrue(cross["snapOk"], got)
        self.assertEqual(cross["rootSession"], 1, f"the snapshot carries the root's session: {got}")
        self.assertTrue(cross["snapOther"], f"control: a refused pid in another session is out of scope at the snapshot: {got}")
        self.assertTrue(cross["confirmed"], f"control: and at the wait: {got}")
        self.assertEqual(cross["pinFailed"], {}, got)
        for label, why, snap_other in (("same", "refused-same-session", False), ("crossThenSame", "refused-same-session", True),
                                       ("absent", "refused-session-unknown", False), ("nullSession", "refused-session-unknown", False),
                                       ("stringSession", "refused-session-unknown", False), ("crossOpened", "refused-now-open", True),
                                       ("crossGone", "refused-gone", True)):
            c = got[label]
            self.assertTrue(c["snapOk"], (label, got))
            self.assertEqual(c["snapOther"], snap_other, (label, got))
            self.assertFalse(c["confirmed"], f"{label}: the refused pid is an unconfirmed survivor: {got}")
            self.assertEqual(c["survivors"], [600], (label, got))
            self.assertEqual(c["pinFailed"], {"600": why}, (label, got))
        ru = got["rootUnknown"]
        self.assertIsNone(ru["rootSession"], got)
        self.assertFalse(ru["snapOther"], got)
        self.assertFalse(ru["confirmed"], got)
        self.assertEqual(ru["pinFailed"], {"600": "refused-session-unknown"}, got)
        self.assertFalse(got["handNoRootSession"]["confirmed"], got)
        self.assertEqual(got["handNoRootSession"]["pinFailed"], {"600": "refused-session-unknown"}, got)
        el = got["elevated"]
        self.assertIs(el["flag"], True, got)
        self.assertFalse(el["snapOther"], got)
        self.assertFalse(el["confirmed"], got)
        self.assertEqual(el["pinFailed"], {"600": "refused-token-elevated"}, got)
        self.assertFalse(got["tokenUnknown"]["confirmed"], got)
        self.assertEqual(got["tokenUnknown"]["pinFailed"], {"600": "refused-token-unknown"}, got)
        svc = got["services"]
        self.assertEqual(svc["refused"], 61, got)
        self.assertEqual(svc["svcOthers"], 60, f"every cross-session refused service is out of scope: {got}")
        self.assertTrue(svc["confirmed"], f"cross-session refused services do not make the kill unconfirmed: {got}")
        self.assertEqual(svc["pinFailed"], {}, got)
        self.assertFalse(svc["impConfirmed"], f"one same-session refused impostor among them is caught: {got}")
        self.assertEqual(svc["impSurvivors"], [1904], got)
        self.assertEqual(svc["impPinFailed"], {"1904": "refused-same-session"}, got)

    def test_pin_r2_pass3_a1_a_refused_parent_never_proves_continuity_for_a_child(self) -> None:
        """r2 pass 3, adversary A1 on dcbfe1fe (introduced, major): cross-session evidence on a refused pid says only that the row's CURRENT occupant is out of the child's session; it
        never says the pid was held continuously, which the direct-parent rule needs. Literal: refused 600 (session 0) at the snapshot; member 200 starts a replacement 600 that starts
        700 (session 1); an unrelated session-0 process later repeats 600's tuple. 700 must be a survivor ('refused-no-continuity' on 600), never an outsider through 600; an orphan
        701 under 600 already at the snapshot is a member, not a recorded outsider. Control: 600 itself, cross-session, stays out of scope."""
        got = self.snapshot_and_wait(
            self.PIN_SEAM + self.SESSION_ROWS +
            "$ref = { param($Id, $Ticks) [pscustomobject]@{ state = 'refused'; win32Error = 5; probe = $null; reopen = { 'denied' }; handle = $null } }\n"
            "$bl = @{ 4 = [int64[]]@($t.AddDays(-1).Ticks); 600 = [int64[]]@($old.Ticks, 996) }\n"
            "$pins = Open-AttrCudaProcessBaselinePins -Baseline $bl -OpenPin $ref -Elevated $false\n"
            "$snapRows = @((SRow 4 0 $t.AddDays(-1) 0), (SRow 100 4 $t 1), (SRow 200 100 $t.AddSeconds(1) 1), (SRow 600 996 $old 0), (SRow 701 600 $t.AddSeconds(2) 1))\n"
            "$s = & $realSnapshot -RootProcessId 100 -Processes $snapRows -Baseline $bl -Pins $pins -NowTicks $t.AddSeconds(10).Ticks\n"
            "$w = Wait-AttrCudaProcessTreeGone -Snapshot $s -WaitMs 1200 -NowTicks $t.AddSeconds(10).Ticks -Scan { @((SRow 4 0 $t.AddDays(-1) 0), (SRow 600 996 $old 0), (SRow 700 600 $t.AddSeconds(3) 1)) }\n"
            "$ctl = Wait-AttrCudaProcessTreeGone -Snapshot $s -WaitMs 1200 -NowTicks $t.AddSeconds(10).Ticks -Scan { @((SRow 4 0 $t.AddDays(-1) 0), (SRow 600 996 $old 0)) }\n"
            "$orphan = Wait-AttrCudaProcessTreeGone -Snapshot $s -WaitMs 1200 -NowTicks $t.AddSeconds(10).Ticks -Scan { @((SRow 4 0 $t.AddDays(-1) 0), (SRow 600 996 $old 0), (SRow 701 600 $t.AddSeconds(2) 1)) }\n"
            "[ordered]@{ snapOk = $s.ok; others = @($s.others.Keys | Sort-Object); members = @($s.members | ForEach-Object { $_.processId } | Sort-Object);\n"
            "            confirmed = $w.confirmed; survivors = @($w.survivors); pinFailed = $w.pinFailed; ctl = $ctl.confirmed; ctlPinFailed = $ctl.pinFailed;\n"
            "            orphan = $orphan.confirmed; orphanSurvivors = @($orphan.survivors) } | ConvertTo-Json -Compress -Depth 5",
            timeout=180)
        self.assertTrue(got["snapOk"], got)
        self.assertIn(600, got["others"], f"control: the cross-session refused row itself is out of scope: {got}")
        self.assertNotIn(701, got["others"], f"an orphan under a refused parent is not a recorded outsider: {got}")
        self.assertIn(701, got["members"], got)
        self.assertFalse(got["confirmed"], f"the literal: 700 under a refused 600 is a survivor: {got}")
        self.assertEqual(got["survivors"], [700], got)
        self.assertEqual(got["pinFailed"], {"600": "refused-no-continuity"}, got)
        self.assertTrue(got["ctl"], f"control: without a child, the cross-session refused 600 confirms: {got}")
        self.assertEqual(got["ctlPinFailed"], {}, got)
        self.assertFalse(got["orphan"], got)
        self.assertEqual(got["orphanSurvivors"], [701], got)

    def test_pin_r2_session_evidence_matches_an_exact_oracle_over_generated_values(self) -> None:
        """r2: Test-AttrCudaBaselinePin on a refused pid (reopen denied, token not elevated) over every pair of session values against an exact oracle: proof only when both are
        non-negative integers of an integer type and differ; equal integers are 'refused-same-session'; anything else ($null, a string, a double, a negative, an array) is
        'refused-session-unknown'. Pinned and kernel records ignore the session arguments."""
        vals = {"i0": 0, "i1": 1, "i2": 2, "u0": 0, "u1": 1, "l1": 1, "u64": 7, "b3": 3, "neg": None, "nul": None, "s0": None, "d1": None, "arr": None}
        got = self.snapshot_and_wait(
            "$vals = [ordered]@{ i0 = [int]0; i1 = [int]1; i2 = [int]2; u0 = [uint32]0; u1 = [uint32]1; l1 = [long]1; u64 = [uint64]7; b3 = [byte]3; neg = [int]-1; nul = $null; s0 = '0'; d1 = [double]1; arr = @(1, 1) }\n"
            "$ref = { param($Id, $Ticks) [pscustomobject]@{ state = 'refused'; win32Error = 5; probe = $null; reopen = { 'denied' }; handle = $null } }\n"
            "$pins = Open-AttrCudaProcessBaselinePins -Baseline @{ 600 = [int64[]]@(1, 999) } -OpenPin $ref -Elevated $false\n"
            "$alive = Open-AttrCudaProcessBaselinePins -Baseline @{ 600 = [int64[]]@(1, 999); 4 = [int64[]]@(1) } -OpenPin { param($Id, $Ticks) [pscustomobject]@{ state = 'pinned'; win32Error = 0; probe = { 'alive' }; reopen = $null; handle = $null } } -Elevated $true\n"
            "$o = [ordered]@{}\n"
            "foreach ($a in @($vals.Keys)) { foreach ($b in @($vals.Keys)) { $r = Test-AttrCudaBaselinePin -Pins $pins -ProcessId 600 -RowSessionId $vals[$a] -ChildSessionId $vals[$b]; $o[\"$a|$b\"] = \"$($r.proof)|$($r.reason)\" } }\n"
            "$p1 = Test-AttrCudaBaselinePin -Pins $alive -ProcessId 600 -RowSessionId 1 -ChildSessionId 1; $k1 = Test-AttrCudaBaselinePin -Pins $alive -ProcessId 4 -RowSessionId $null -ChildSessionId 1\n"
            "$o['pinned'] = \"$($p1.proof)|$($p1.reason)\"; $o['kernel'] = \"$($k1.proof)|$($k1.reason)\"\n"
            "$o | ConvertTo-Json -Compress",
            timeout=120)
        for a, ra in vals.items():
            for b, rb in vals.items():
                if ra is None or rb is None:
                    want = "False|refused-session-unknown"
                elif ra == rb:
                    want = "False|refused-same-session"
                else:
                    want = "True|refused-cross-session"
                self.assertEqual(got[f"{a}|{b}"], want, (a, b, got[f"{a}|{b}"]))
        self.assertEqual(got["pinned"], "True|pinned-alive", got)
        self.assertEqual(got["kernel"], "True|kernel", got)

    def test_pin_r2_real_host_root_session_reads_without_opening(self) -> None:
        """r2, real host: a real snapshot of a live child carries the child's SessionId (a UInt32 from CIM, read without opening any process) equal to this process's own, and the
        pin set records whether this token is elevated. The refused pids of the real listing, split by session against the child's, are printed for the PR body."""
        got = self.snapshot_and_wait(
            "$b = Get-AttrCudaProcessTreeSnapshot -BaselineOnly\n"
            "$p = Open-AttrCudaProcessBaselinePins -Baseline $b\n"
            "$c = Start-Process -FilePath (Get-Process -Id $PID).Path -ArgumentList '-NoProfile','-Command','Start-Sleep 60' -NoNewWindow -PassThru\n"
            "try {\n"
            "  $s = & $realSnapshot -RootProcessId $c.Id -Baseline $b -Pins $p -OperationTimeoutSec 20\n"
            "  $rows = @{}; Get-CimInstance -ClassName Win32_Process | ForEach-Object { $rows[[int64]$_.ProcessId] = $_ }\n"
            "  $bySession = [ordered]@{ cross = 0; same = 0; null = 0; gone = 0 }\n"
            "  foreach ($k in @($p.pins.Keys)) { if ($p.pins[$k].state -eq 'refused') { $r = $rows[[int64]$k]; $key = $(if ($null -eq $r) { 'gone' } elseif ($null -eq $r.SessionId -or $null -eq $s.rootSessionId) { 'null' } elseif ([int64]$r.SessionId -eq [int64]$s.rootSessionId) { 'same' } else { 'cross' }); $bySession[$key] = 1 + [int]$bySession[$key] } }\n"
            "  $mine = $rows[[int64]$PID].SessionId\n"
            "} finally { if (-not $c.HasExited) { try { $c.Kill() } catch { } }; Close-AttrCudaProcessBaselinePins -Pins $p }\n"
            "[ordered]@{ ok = $s.ok; error = $s.error; rootSession = $s.rootSessionId; rootSessionType = $(if ($null -ne $s.rootSessionId) { $s.rootSessionId.GetType().Name } else { 'null' }); mine = $mine;\n"
            "            elevated = $p.elevated; refusedBySession = $bySession } | ConvertTo-Json -Compress -Depth 5",
            timeout=120)
        print(f"\nPIN_REFUSED_BY_SESSION_REAL_HOST elevated={got['elevated']} {json.dumps(got['refusedBySession'])}")
        self.assertTrue(got["ok"], got)
        self.assertEqual(got["rootSessionType"], "UInt32", got)
        self.assertEqual(got["rootSession"], got["mine"], f"the child runs in this process's session: {got}")
        self.assertIn(got["elevated"], (True, False), got)

    def test_pin_unavailable_or_closed_pins_make_the_tree_unknown(self) -> None:
        """A pin set that is not ok, a closed set, or -Pins $null bound is no proof: the snapshot is the typed unknown 'baseline-pins-unavailable' (before any scan) and the wait
        cannot confirm. Malformed pins in a snapshot are an unreadable identity, never a throw."""
        got = self.snapshot_and_wait(
            self.PIN_SEAM +
            "$bl = @{ 0 = [int64[]]@($t.AddDays(-1).Ticks); 4 = [int64[]]@($t.AddDays(-1).Ticks); 600 = [int64[]]@($old.Ticks, 999) }\n"
            "$rows = @($sys0 + $tree + @((Row 600 999 $old)))\n"
            "$notOk = [pscustomobject]@{ ok = $false; error = 'pin-open-failed: x'; closed = $false; pins = @{}; census = [ordered]@{} }\n"
            "$closed = Open-AttrCudaProcessBaselinePins -Baseline $bl -OpenPin $seam; Close-AttrCudaProcessBaselinePins -Pins $closed\n"
            "$o = [ordered]@{}\n"
            "foreach ($c in @(@('notOk', $notOk), @('closed', $closed), @('null', $null))) { $s = & $realSnapshot -RootProcessId 100 -Processes $rows -Baseline $bl -Pins $c[1]; $w = Wait-AttrCudaProcessTreeGone -Snapshot $s -WaitMs 1200 -Scan { @($sys0) }; $o[$c[0]] = [ordered]@{ ok = $s.ok; error = $s.error; confirmed = $w.confirmed } }\n"
            "$bad = [pscustomobject]@{ ok = $true; rootProcessId = 100; rootCreationTicks = $t.Ticks; members = @(); others = @{}; baseline = $bl; pins = 'not a pin set' }\n"
            "$bw = Wait-AttrCudaProcessTreeGone -Snapshot $bad -WaitMs 1200 -Scan { @($sys0) }\n"
            "$o['malformed'] = [ordered]@{ confirmed = $bw.confirmed; error = $bw.error }\n"
            "$o | ConvertTo-Json -Compress -Depth 5",
            timeout=180)
        for name in ("notOk", "closed", "null"):
            self.assertFalse(got[name]["ok"], f"{name}: {got}")
            self.assertEqual(got[name]["error"], "baseline-pins-unavailable", f"{name}: {got}")
            self.assertFalse(got[name]["confirmed"], f"{name}: {got}")
        self.assertFalse(got["malformed"]["confirmed"], got)
        self.assertEqual(got["malformed"]["error"], "tree-unknown: unreadable snapshot identity", got)

    def test_pin_lifecycle_never_leaks_and_never_double_closes(self) -> None:
        """A throw mid-open disposes every handle opened so far (ok=$false, typed); Close disposes each handle once and a second Close is a no-op; a real probe after Close reads
        'unreadable' (an ObjectDisposedException never escapes) and the closed set proves nothing ('pins-closed')."""
        got = self.snapshot_and_wait(
            "$global:disposed = [System.Collections.Generic.List[int64]]::new(); $global:calls = 0\n"
            "$mkH = { param($Id) $h = [pscustomobject]@{ id = [int64]$Id }; $h | Add-Member -MemberType ScriptMethod -Name Dispose -Value { $global:disposed.Add($this.id) }; $h }\n"
            "$throwing = { param($Id, $Ticks) $global:calls++; if ($global:calls -eq 3) { throw 'native open blew up' }; [pscustomobject]@{ state = 'pinned'; win32Error = 0; probe = { 'alive' }; reopen = $null; handle = (& $mkH $Id) } }\n"
            "$bl = @{ 600 = [int64[]]@(1); 601 = [int64[]]@(1); 602 = [int64[]]@(1); 603 = [int64[]]@(1) }\n"
            "$failed = Open-AttrCudaProcessBaselinePins -Baseline $bl -OpenPin $throwing\n"
            "$afterFail = @($global:disposed | Sort-Object)\n"
            "$global:disposed.Clear(); $global:calls = 0\n"
            "$ok = Open-AttrCudaProcessBaselinePins -Baseline @{ 600 = [int64[]]@(1); 601 = [int64[]]@(1); 4 = [int64[]]@(1) } -OpenPin { param($Id, $Ticks) [pscustomobject]@{ state = 'pinned'; win32Error = 0; probe = { 'alive' }; reopen = $null; handle = (& $mkH $Id) } }\n"
            "Close-AttrCudaProcessBaselinePins -Pins $ok; Close-AttrCudaProcessBaselinePins -Pins $ok; Close-AttrCudaProcessBaselinePins -Pins $null; Close-AttrCudaProcessBaselinePins -Pins 'junk'\n"
            "$afterClose = @($global:disposed | Sort-Object)\n"
            "$me = Get-CimInstance -ClassName Win32_Process -Filter \"ProcessId=$PID\"\n"
            "$real = Open-AttrCudaProcessBaselinePins -Baseline @{ ([int64]$PID) = [int64[]]@(([datetime]$me.CreationDate).ToUniversalTime().Ticks, [int64]$me.ParentProcessId) }\n"
            "$before = (Test-AttrCudaBaselinePin -Pins $real -ProcessId $PID).reason\n"
            "Close-AttrCudaProcessBaselinePins -Pins $real; Close-AttrCudaProcessBaselinePins -Pins $real\n"
            "$probeAfter = & $real.pins[[int64]$PID].probe\n"
            "[ordered]@{ failedOk = $failed.ok; failedError = $failed.error; afterFail = $afterFail; closedFlag = $ok.closed; afterClose = $afterClose; realState = $real.pins[[int64]$PID].state;\n"
            "            before = $before; probeAfter = $probeAfter; testAfter = (Test-AttrCudaBaselinePin -Pins $real -ProcessId $PID).reason } | ConvertTo-Json -Compress -Depth 5",
            timeout=180)
        self.assertFalse(got["failedOk"], got)
        self.assertTrue(got["failedError"].startswith("pin-open-failed"), got)
        self.assertEqual(len(got["afterFail"]), 2, f"the two handles opened before the throw are disposed, once each: {got}")
        self.assertEqual(len(set(got["afterFail"])), 2, got)
        self.assertTrue(got["closedFlag"], got)
        self.assertEqual(got["afterClose"], [600, 601], f"Close disposes each handle exactly once, and a second Close is a no-op: {got}")
        self.assertEqual(got["realState"], "pinned", got)
        self.assertEqual(got["before"], "pinned-alive", got)
        self.assertEqual(got["probeAfter"], "unreadable", got)
        self.assertEqual(got["testAfter"], "pins-closed", got)

    def test_pin_r1_adversary_a2_a3_the_opener_keeps_the_callers_bound_and_never_strands_an_emitted_handle(self) -> None:
        """r1 fix (adversary A2 on 989d3956): Invoke-VenueBoundedProcess's opener ran every remaining pid after the call's absolute bound was spent. With -BudgetMs on the caller's -Clock,
        no pid is opened once the bound is spent (ok=$false, typed, the handles already opened disposed); an unreadable clock is a spent bound. A3: a handle the opener emitted beside a
        malformed record, or inside a 'gone' record, is disposed, never stranded. Control: inside the bound every pid is opened."""
        got = self.snapshot_and_wait(
            "$global:disposed = [System.Collections.Generic.List[int64]]::new(); $global:calls = 0; $global:fakeMs = 0.0\n"
            "$mkH = { param($Id) $h = [pscustomobject]@{ id = [int64]$Id }; $h | Add-Member -MemberType ScriptMethod -Name Dispose -Value { $global:disposed.Add($this.id) }; $h }\n"
            "$late = { param($Id, $Ticks) $global:calls++; $global:fakeMs = 6000.0; [pscustomobject]@{ state = 'pinned'; win32Error = 0; probe = { 'alive' }; reopen = $null; handle = (& $mkH $Id) } }\n"
            "$bl = @{ 600 = [int64[]]@(1); 601 = [int64[]]@(1); 602 = [int64[]]@(1) }\n"
            "$spent = Open-AttrCudaProcessBaselinePins -Baseline $bl -OpenPin $late -BudgetMs 5000 -Clock { $global:fakeMs }\n"
            "$o = [ordered]@{ spentOk = $spent.ok; spentError = $spent.error; spentCalls = $global:calls; spentDisposed = $global:disposed.Count }\n"
            "$global:calls = 0; $global:disposed.Clear()\n"
            "$blind = Open-AttrCudaProcessBaselinePins -Baseline $bl -OpenPin $late -BudgetMs 5000 -Clock { }\n"
            "$o['blindOk'] = $blind.ok; $o['blindCalls'] = $global:calls\n"
            "$global:calls = 0; $global:fakeMs = 0.0\n"
            "$inside = Open-AttrCudaProcessBaselinePins -Baseline $bl -OpenPin { param($Id, $Ticks) $global:calls++; [pscustomobject]@{ state = 'pinned'; win32Error = 0; probe = { 'alive' }; reopen = $null; handle = $null } } -BudgetMs 5000 -Clock { $global:fakeMs }\n"
            "$o['insideOk'] = $inside.ok; $o['insideCalls'] = $global:calls\n"
            "$global:disposed.Clear()\n"
            "$noisy = Open-AttrCudaProcessBaselinePins -Baseline @{ 600 = [int64[]]@(1) } -OpenPin { param($Id, $Ticks) 'diagnostic'; [pscustomobject]@{ state = 'pinned'; win32Error = 0; probe = { 'alive' }; reopen = $null; handle = (& $mkH 600) } }\n"
            "$goneH = Open-AttrCudaProcessBaselinePins -Baseline @{ 601 = [int64[]]@(1) } -OpenPin { param($Id, $Ticks) [pscustomobject]@{ state = 'gone'; win32Error = 87; probe = $null; reopen = $null; handle = (& $mkH 601) } }\n"
            "$o['noisyOk'] = $noisy.ok; $o['goneOk'] = $goneH.ok; $o['a3Disposed'] = @($global:disposed | Sort-Object)\n"
            # r1 fix 2 (adversary on 6e97ab25): A2 an open that FINISHES past the bound; A3 an opener that emits its record and then throws; A4 two keys naming one pid
            # r13 (adversary pass 20 A1): the opener's callback keeps the 100 ms dispatch margin, so the last in-time open starts at 4800 ms (4999 is now refused before the open)
            "$global:disposed.Clear(); $global:fakeMs = 4800.0\n"
            "$lastLate = Open-AttrCudaProcessBaselinePins -Baseline @{ 600 = [int64[]]@(1) } -OpenPin $late -BudgetMs 5000 -Clock { $global:fakeMs }\n"
            "$o['lastLateOk'] = $lastLate.ok; $o['lastLateError'] = $lastLate.error; $o['lastLateDisposed'] = @($global:disposed)\n"
            "$global:disposed.Clear()\n"
            "$emitThrow = Open-AttrCudaProcessBaselinePins -Baseline @{ 602 = [int64[]]@(1) } -OpenPin { param($Id, $Ticks) [pscustomobject]@{ state = 'pinned'; win32Error = 0; probe = { 'alive' }; reopen = $null; handle = (& $mkH 602) }; throw 'after-emission' }\n"
            "$o['emitThrowOk'] = $emitThrow.ok; $o['emitThrowDisposed'] = @($global:disposed)\n"
            "$global:disposed.Clear()\n"
            "$dup = Open-AttrCudaProcessBaselinePins -Baseline @{ ([int64]603) = [int64[]]@(1); '603' = [int64[]]@(1) } -OpenPin { param($Id, $Ticks) [pscustomobject]@{ state = 'pinned'; win32Error = 0; probe = { 'alive' }; reopen = $null; handle = (& $mkH $Id) } }\n"
            "$o['dupOk'] = $dup.ok; $o['dupError'] = $dup.error; $o['dupDisposed'] = @($global:disposed)\n"
            "$o | ConvertTo-Json -Compress -Depth 5",
            timeout=180)
        self.assertFalse(got["spentOk"], got)
        self.assertIn("deadline-exceeded", got["spentError"], got)
        self.assertEqual(got["spentCalls"], 1, f"no pid is opened once the caller's bound is spent: {got}")
        self.assertEqual(got["spentDisposed"], 1, f"the handle opened before the bound ran out is disposed: {got}")
        self.assertFalse(got["blindOk"], got)
        self.assertEqual(got["blindCalls"], 0, f"a clock that reads nothing is a spent bound: {got}")
        self.assertTrue(got["insideOk"], got)
        self.assertEqual(got["insideCalls"], 3, got)
        self.assertFalse(got["noisyOk"], got)
        self.assertTrue(got["goneOk"], got)
        self.assertEqual(got["a3Disposed"], [600, 601], f"an emitted handle beside a malformed record, and one inside a gone record, are disposed: {got}")
        self.assertFalse(got["lastLateOk"], f"an open that finished past the bound is late: {got}")
        self.assertIn("deadline-exceeded", got["lastLateError"], got)
        self.assertEqual(got["lastLateDisposed"], [600], got)
        self.assertFalse(got["emitThrowOk"], got)
        self.assertEqual(got["emitThrowDisposed"], [602], f"a record emitted before the opener threw is disposed: {got}")
        self.assertFalse(got["dupOk"], got)
        self.assertIn("duplicate baseline pid=603", got["dupError"], got)
        self.assertEqual(got["dupDisposed"], [603], f"the one handle opened before the duplicate key is disposed: {got}")
        venue = (DV / "VenueChain.psm1").read_text(encoding="utf-8")
        self.assertIn("Open-AttrCudaProcessBaselinePins -Baseline $script:VenueBaseline -BudgetMs ($TimeoutSec * 1000.0) -Clock $callMs", venue)

    def test_pin_r3_advisory_a1_a_dictionary_record_never_strands_its_handle(self) -> None:
        """r3 (ADVISORY A1 on fabebeac): an -OpenPin seam that emits a HASHTABLE record carries its handle as a key, which PSObject.Properties does not show, so the handle was never
        registered and the unknown-state refusal returned ok=$false without disposing it. Every emitted record's handle is registered whether it is a property or a dictionary key; the
        record is still refused (typed, ok=$false) and the handle is disposed exactly once. Control: a PSCustomObject record with the same fields pins as before."""
        got = self.snapshot_and_wait(
            "$global:disposed = [System.Collections.Generic.List[int64]]::new()\n"
            "$mkH = { param($Id) $h = [pscustomobject]@{ id = [int64]$Id }; $h | Add-Member -MemberType ScriptMethod -Name Dispose -Value { $global:disposed.Add($this.id) }; $h }\n"
            "$hashRec = Open-AttrCudaProcessBaselinePins -Baseline @{ 600 = [int64[]]@(1) } -Elevated $false -OpenPin { param($Id, $Ticks) @{ state = 'pinned'; win32Error = 0; probe = { 'alive' }; reopen = $null; handle = (& $mkH $Id) } }\n"
            "$o = [ordered]@{ hashOk = $hashRec.ok; hashError = $hashRec.error; hashDisposed = @($global:disposed) }\n"
            "$global:disposed.Clear()\n"
            "$ordRec = Open-AttrCudaProcessBaselinePins -Baseline @{ 601 = [int64[]]@(1) } -Elevated $false -OpenPin { param($Id, $Ticks) [ordered]@{ state = 'gone'; win32Error = 87; probe = $null; reopen = $null; handle = (& $mkH $Id) } }\n"
            "$o['ordOk'] = $ordRec.ok; $o['ordDisposed'] = @($global:disposed)\n"
            "$global:disposed.Clear()\n"
            "$objRec = Open-AttrCudaProcessBaselinePins -Baseline @{ 602 = [int64[]]@(1) } -Elevated $false -OpenPin { param($Id, $Ticks) [pscustomobject]@{ state = 'pinned'; win32Error = 0; probe = { 'alive' }; reopen = $null; handle = (& $mkH $Id) } }\n"
            "$o['objOk'] = $objRec.ok; $o['objState'] = $objRec.pins[[int64]602].state; $o['objDisposedBeforeClose'] = @($global:disposed)\n"
            "Close-AttrCudaProcessBaselinePins -Pins $objRec; $o['objDisposedAfterClose'] = @($global:disposed)\n"
            # sibling: Close reads a dictionary record's handle as a key too
            "$global:disposed.Clear()\n"
            "$handMade = [pscustomobject]@{ ok = $true; error = $null; closed = $false; pins = @{ ([int64]603) = @{ state = 'pinned'; handle = (& $mkH 603) } }; census = [ordered]@{} }\n"
            "Close-AttrCudaProcessBaselinePins -Pins $handMade; Close-AttrCudaProcessBaselinePins -Pins $handMade; $o['closeDictDisposed'] = @($global:disposed); $o['closeDictClosed'] = $handMade.closed\n"
            # adversary A2 advisory on 96d544db: an ordinal-comparer dictionary whose key is 'Handle' (another case), at open and at close
            "$global:disposed.Clear()\n"
            "$ordinal = { param($Id) $d = [System.Collections.Generic.Dictionary[string,object]]::new([StringComparer]::Ordinal); $d['state'] = 'pinned'; $d['Handle'] = (& $mkH $Id); $d }\n"
            "$ordOpen = Open-AttrCudaProcessBaselinePins -Baseline @{ 604 = [int64[]]@(1) } -Elevated $false -OpenPin { param($Id, $Ticks) & $ordinal $Id }\n"
            "$ordSet = [pscustomobject]@{ ok = $true; error = $null; closed = $false; pins = @{ ([int64]605) = (& $ordinal 605) }; census = [ordered]@{} }\n"
            "Close-AttrCudaProcessBaselinePins -Pins $ordSet; $o['ordinalOk'] = $ordOpen.ok; $o['ordinalDisposed'] = @($global:disposed | Sort-Object)\n"
            "$o | ConvertTo-Json -Compress -Depth 5",
            timeout=180)
        self.assertFalse(got["hashOk"], got)
        self.assertIn("pin state unknown pid=600", got["hashError"], got)
        self.assertEqual(got["hashDisposed"], [600], f"the handle inside a hashtable record is disposed, once: {got}")
        self.assertFalse(got["ordOk"], got)
        self.assertEqual(got["ordDisposed"], [601], f"the handle inside an ordered-dictionary record is disposed, once: {got}")
        self.assertTrue(got["objOk"], got)
        self.assertEqual(got["objState"], "pinned", got)
        self.assertEqual(got["objDisposedBeforeClose"], [], got)
        self.assertEqual(got["objDisposedAfterClose"], [602], got)
        self.assertEqual(got["closeDictDisposed"], [603], f"Close disposes a dictionary record's handle exactly once: {got}")
        self.assertTrue(got["closeDictClosed"], got)
        self.assertFalse(got["ordinalOk"], got)
        self.assertEqual(got["ordinalDisposed"], [604, 605], f"a 'Handle' key under an ordinal comparer is disposed at open and at close: {got}")

    # r3 (adversary A1 on f9874bb4): the privileges a token may hold and still be read as unable to place a descendant in another session (the standard-user set); any other privilege, SeTcb,
    # SeAssignPrimaryToken, SeImpersonate, SeDebug or SeTakeOwnership among them, is cross-session capable
    PIN_BENIGN_PRIVILEGES = ("SeChangeNotifyPrivilege", "SeShutdownPrivilege", "SeUndockPrivilege", "SeIncreaseWorkingSetPrivilege", "SeTimeZonePrivilege")

    @classmethod
    def pin_elevated_oracle(cls, sid, admin, privileges):
        """The exact rule: unknown (None) when the SID, the administrator flag or the privilege list is unreadable or not of its type; else SYSTEM, an administrator, or any privilege
        outside the benign set (compared case-sensitively, so a name in another case is not benign)."""
        if not isinstance(sid, str) or not isinstance(admin, bool) or not isinstance(privileges, list) or not all(isinstance(p, str) for p in privileges):
            return None
        # r10 (adversary pass 13 A5): the SID is parsed (SecurityIdentifier); a string that is not one SID ('S' or 's', revision 1, an authority, at most 15 sub-authorities, decimal
        # digits only) is unreadable, and the parsed (canonical) form is what is compared with SYSTEM
        m = re.fullmatch(r"[Ss]-1-([0-9]+)((?:-[0-9]+){0,15})", sid)
        if m is None or int(m.group(1)) >= 2 ** 48 or any(int(s) >= 2 ** 32 for s in m.group(2).split("-")[1:]):
            return None
        canonical = "S-1-" + str(int(m.group(1))) + "".join("-" + str(int(s)) for s in m.group(2).split("-")[1:])
        return canonical == "S-1-5-18" or admin or any(p not in cls.PIN_BENIGN_PRIVILEGES for p in privileges)

    def test_pin_r3_a1_a_non_admin_token_with_a_cross_session_privilege_is_elevated(self) -> None:
        """r3 (adversary A1 on f9874bb4, introduced, major): elevated was SYSTEM-or-administrator only, so a non-admin token holding SeTcbPrivilege (which can set a token's session and start
        a descendant in another session) read elevated=$false and a refused cross-session impostor 600 proved itself out of scope: the kill confirmed with the descendant alive. The token's
        privileges now count, on an allow-list (fail closed): generated (sid, admin, privileges) facts against an exact Python oracle through the -TokenFacts seam, then the A1 literal
        (non-admin + SeTcbPrivilege, refused 600 in session 1, root in session 0) must NOT confirm, and the real token reads a boolean."""
        sids = ["S-1-5-18", "S-1-5-21-100-200-300-1100", None, 7]
        admins = [True, False, None, "False"]
        privs = [None, [], ["SeChangeNotifyPrivilege"], list(self.PIN_BENIGN_PRIVILEGES), ["SeChangeNotifyPrivilege", "SeTcbPrivilege"], ["SeAssignPrimaryTokenPrivilege"],
                 ["SeImpersonatePrivilege"], ["SeDebugPrivilege"], ["SeTakeOwnershipPrivilege"], ["sechangenotifyprivilege"], ["SeSystemProfilePrivilege", "SeShutdownPrivilege"], "SeTcbPrivilege"]
        cases = [{"sid": s, "admin": a, "privileges": p} for s in sids for a in admins for p in privs]
        cases_json = json.dumps(cases).replace("'", "''")
        got = self.snapshot_and_wait(
            f"$cases = '{cases_json}' | ConvertFrom-Json -NoEnumerate\n"
            "$out = [System.Collections.Generic.List[object]]::new()\n"
            "foreach ($c in $cases) {\n"
            # (plain assignments: a $( ) subexpression would unroll an empty or one-element array into $null or a bare string)
            "  if ($null -eq $c.privileges) { $pv = $null } elseif ($c.privileges -is [string]) { $pv = $c.privileges } else { $pv = [string[]]@($c.privileges) }\n"
            "  $set = Open-AttrCudaProcessBaselinePins -Baseline @{ 600 = [int64[]]@(1) } -OpenPin { param($Id, $Ticks) [pscustomobject]@{ state = 'refused'; win32Error = 5; probe = $null; reopen = { 'denied' }; handle = $null } } -TokenFacts @{ sid = $c.sid; admin = $c.admin; privileges = $pv }\n"
            "  $out.Add($set.elevated)\n"
            "}\n"
            # the A1 literal: non-admin, SeTcbPrivilege; 600 refused in session 1, the root in session 0, its parent 996 gone
            "$o = Get-Date '2026-12-02T11:59:30Z'; $T = Get-Date '2026-12-02T12:00:00Z'\n"
            "function SRow($p, $pp, $c, $s) { [pscustomobject]@{ ProcessId = $p; ParentProcessId = $pp; CreationDate = $c; SessionId = [uint32]$s } }\n"
            "$bl = @{ 4 = [int64[]]@($T.AddDays(-1).ToUniversalTime().Ticks); 600 = [int64[]]@($o.ToUniversalTime().Ticks, 996) }\n"
            "$pins = Open-AttrCudaProcessBaselinePins -Baseline $bl -OpenPin { param($Id, $Ticks) [pscustomobject]@{ state = 'refused'; win32Error = 5; probe = $null; reopen = { 'denied' }; handle = $null } } -TokenFacts @{ sid = 'S-1-5-21-100-200-300-1100'; admin = $false; privileges = [string[]]@('SeChangeNotifyPrivilege', 'SeTcbPrivilege') }\n"
            "$rows = @((SRow 4 0 $T.AddDays(-1) 0), (SRow 100 4 $T 0), (SRow 201 100 $T.AddSeconds(1) 0), (SRow 600 996 $o 1))\n"
            "$s = & $realSnapshot -RootProcessId 100 -Processes $rows -Baseline $bl -Pins $pins -NowTicks $T.AddSeconds(10).ToUniversalTime().Ticks\n"
            "$w = Wait-AttrCudaProcessTreeGone -Snapshot $s -WaitMs 1200 -Scan { @((SRow 4 0 $T.AddDays(-1) 0), (SRow 600 996 $o 1)) } -NowTicks $T.AddSeconds(10).ToUniversalTime().Ticks\n"
            "$real = Open-AttrCudaProcessBaselinePins -Baseline @{ 600 = [int64[]]@(1) } -OpenPin { param($Id, $Ticks) [pscustomobject]@{ state = 'gone'; win32Error = 87; probe = $null; reopen = $null; handle = $null } }\n"
            "[ordered]@{ elevated = @($out); a1Elevated = $pins.elevated; a1Confirmed = $w.confirmed; a1Survivors = @($w.survivors); a1PinFailed = $w.pinFailed; realElevated = $real.elevated;\n"
            "            realIsBool = ($real.elevated -is [bool]) } | ConvertTo-Json -Compress -Depth 5",
            timeout=180)
        self.assertEqual(len(got["elevated"]), len(cases), got)
        for case, value in zip(cases, got["elevated"]):
            want = self.pin_elevated_oracle(case["sid"], case["admin"], case["privileges"])
            self.assertIs(value, want, f"{case} -> {value!r}, oracle {want!r}")
        self.assertIs(got["a1Elevated"], True, got)
        self.assertFalse(got["a1Confirmed"], f"A1 literal: a non-admin SeTcb token's refused cross-session 600 stays a survivor: {got}")
        self.assertIn(600, got["a1Survivors"], got)
        self.assertEqual(got["a1PinFailed"].get("600"), "refused-token-elevated", got)
        self.assertTrue(got["realIsBool"], f"the real token's privileges read: {got}")
        print(f"\nPIN_REAL_TOKEN elevated={got['realElevated']}")

    def test_pin_r4_a1_no_compile_or_token_read_starts_on_a_bad_baseline_a_spent_bound_or_a_cold_bounded_call(self) -> None:
        """r4 (adversary A1 on b910eede, introduced, major): the token read and its first-use Add-Type ran before the baseline was validated and before the caller's bound was read, and the pin's
        Add-Type ran before the first bound check. Each case starts in a FRESH worker (no native type loaded). A bad baseline and a spent bound compile nothing; a call with a bound never
        compiles at all (Add-Type has no bound of its own): a cold one is the typed refusal 'native-not-loaded'. Controls: an unbounded call compiles and pins; a bounded call after it does too."""
        got = self.snapshot_and_wait(
            "$loaded = { @(@('ProcessPinNative1', 'ProcessPinNative2', 'ProcessPinNative3', 'ProcessPinNative4', 'ProcessPinNative5', 'ProcessPinNative6', 'ProcessPinNative7', 'ProcessPinNative8', 'TokenPrivNative1') | Where-Object { $null -ne (('AttrCudaWin32.' + $_) -as [type]) }).Count }\n"
            "$bl = @{ 600 = [int64[]]@(1) }; $o = [ordered]@{}\n"
            "$goneRec = { param($Id, $Ticks) $global:opens++; [pscustomobject]@{ state = 'gone'; win32Error = 87; probe = $null; reopen = $null; handle = $null } }\n"
            "$r = Open-AttrCudaProcessBaselinePins -Baseline $null -BudgetMs 5000 -Clock { 5000.0 }; $o['literal'] = @($r.ok, $r.error, (& $loaded))\n"
            "$r = Open-AttrCudaProcessBaselinePins -Baseline $null; $o['nullUnbounded'] = @($r.ok, $r.error, (& $loaded))\n"
            "$r = Open-AttrCudaProcessBaselinePins -Baseline $bl -BudgetMs 5000 -Clock { 5000.0 }; $o['spent'] = @($r.ok, $r.error, (& $loaded))\n"
            "$r = Open-AttrCudaProcessBaselinePins -Baseline $bl -BudgetMs 5000 -Clock { 0.0 }; $o['coldBounded'] = @($r.ok, $r.error, (& $loaded))\n"
            "$r = Open-AttrCudaProcessBaselinePins -Baseline @{ 4 = [int64[]]@(1) } -BudgetMs 5000 -Clock { 0.0 }; $o['coldKernel'] = @($r.ok, $r.elevated, (& $loaded))\n"
            "$global:opens = 0; $r = Open-AttrCudaProcessBaselinePins -Baseline $bl -OpenPin $goneRec -BudgetMs 5000 -Clock { 0.0 }; $o['coldSeam'] = @($r.ok, $r.elevated, (& $loaded), $global:opens)\n"
            "$mine = @{ ([int64]$PID) = [int64[]]@((Get-CimInstance Win32_Process -Filter \"ProcessId=$PID\").CreationDate.ToUniversalTime().Ticks) }\n"
            "$r = Open-AttrCudaProcessBaselinePins -Baseline $mine; $o['unbounded'] = @($r.ok, $r.pins[[int64]$PID].state, ($r.elevated -is [bool]), ((& $loaded) -gt 0)); Close-AttrCudaProcessBaselinePins -Pins $r\n"
            "$r = Open-AttrCudaProcessBaselinePins -Baseline $mine -BudgetMs 5000 -Clock { 0.0 }; $o['warmBounded'] = @($r.ok, $r.pins[[int64]$PID].state, ($r.elevated -is [bool])); Close-AttrCudaProcessBaselinePins -Pins $r\n"
            # the bound runs out between the first read and the next one: nothing is opened after it
            "$global:opens = 0; $global:reads = 0; $r = Open-AttrCudaProcessBaselinePins -Baseline $bl -OpenPin $goneRec -BudgetMs 5000 -Clock { $global:reads++; if ($global:reads -le 1) { 0.0 } else { 6000.0 } }\n"
            "$o['crossed'] = @($r.ok, $r.error, $global:opens)\n"
            "$o | ConvertTo-Json -Compress -Depth 5", timeout=180)
        self.assertEqual(got["literal"], [False, "baseline-unknown", 0], f"the A1 literal compiles nothing: {got}")
        self.assertEqual(got["nullUnbounded"], [False, "baseline-unknown", 0], got)
        self.assertFalse(got["spent"][0], got)
        self.assertIn("deadline-exceeded", got["spent"][1], got)
        self.assertEqual(got["spent"][2], 0, f"a spent bound starts no compile and no token read: {got}")
        self.assertFalse(got["coldBounded"][0], got)
        self.assertIn("native-not-loaded", got["coldBounded"][1], got)
        self.assertEqual(got["coldBounded"][2], 0, f"a call with a bound never compiles: {got}")
        self.assertEqual(got["coldKernel"], [True, None, 0], f"a listing of kernel pids alone opens nothing, so it needs no native type: {got}")
        self.assertEqual(got["coldSeam"], [True, None, 0, 1], f"the token is then unknown (fail closed), never read through a compile: {got}")
        self.assertEqual(got["unbounded"], [True, "pinned", True, True], got)
        self.assertEqual(got["warmBounded"], [True, "pinned", True], got)
        self.assertFalse(got["crossed"][0], got)
        self.assertIn("deadline-exceeded", got["crossed"][1], got)
        self.assertEqual(got["crossed"][2], 0, got)

    def test_pin_r4_a1_the_venue_module_compiles_the_pin_types_on_a_background_runspace(self) -> None:
        """r4 (A1 sibling, VenueChain): Invoke-VenueBoundedProcess opens pins under a bound, so it may never compile. The module starts the compile in the background (never waited for), and
        the type is then loaded for a later call. The call's path only starts it."""
        module = DV / "VenueChain.psm1"
        proc = run_pwsh(["-Command",
            "$ErrorActionPreference = 'Stop'\n"
            f"$m = Import-Module '{module}' -Force -DisableNameChecking -PassThru\n"
            "$cold = $null -eq ('AttrCudaWin32.ProcessPinNative8' -as [type])\n"
            "& $m { Start-VenuePinNativeCompile }; & $m { Start-VenuePinNativeCompile }\n"
            "$sw = [Diagnostics.Stopwatch]::StartNew(); while ($sw.Elapsed.TotalSeconds -lt 60 -and $null -eq ('AttrCudaWin32.ProcessPinNative8' -as [type])) { Start-Sleep -Milliseconds 50 }\n"
            "[ordered]@{ cold = $cold; loaded = ($null -ne ('AttrCudaWin32.ProcessPinNative8' -as [type])) } | ConvertTo-Json -Compress"], timeout=180)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertEqual(json.loads(proc.stdout.strip().splitlines()[-1]), {"cold": True, "loaded": True})
        text = module.read_text(encoding="utf-8")
        body = text[text.index("function Invoke-VenueBoundedProcess"):text.index("function Get-VenueDriverScriptMissing")]
        self.assertLess(body.index("Start-VenuePinNativeCompile"), body.index("$script:VenueBaselinePins = Open-AttrCudaProcessBaselinePins"))
        self.assertNotIn("Initialize-AttrCudaProcessPinNative", body)
        warm = text[text.index("function Initialize-VenueBoundedJobType"):text.index("function Test-VenueBoundedJobReady")]
        self.assertIn("Start-VenuePinNativeCompile", warm, "the caller's own warm-up starts it long before the first bounded call")

    def test_pin_r4_a2_an_entry_named_keys_or_values_never_hides_a_handle(self) -> None:
        """r4 (adversary A2 on b910eede, minor): PowerShell reads $dict.Keys as the ENTRY named Keys when there is one, so a record with such an entry was never registered and its handle leaked;
        Close had the same on a record's Keys and on the pin table's Values. Generated over every dictionary kind and every hiding entry: each handle is disposed exactly once."""
        got = self.snapshot_and_wait(
            "$global:disposed = [System.Collections.Generic.List[int64]]::new()\n"
            "$mkH = { param($Id) $h = [pscustomobject]@{ id = [int64]$Id }; $h | Add-Member -MemberType ScriptMethod -Name Dispose -Value { $global:disposed.Add($this.id) }; $h }\n"
            "$mk = { param($Kind, $Hide, $Id) $d = $(switch ($Kind) { 'hash' { @{} } 'ordered' { [ordered]@{} } 'generic' { [System.Collections.Generic.Dictionary[string,object]]::new() } 'ordinal' { [System.Collections.Generic.Dictionary[string,object]]::new([StringComparer]::Ordinal) } })\n"
            "  $d['state'] = 'pinned'; $d['Handle'] = (& $mkH $Id); foreach ($n in $Hide) { $d[$n] = @() }; , $d }\n"
            "$hides = @(@(, 'Keys'), @(, 'Values'), @(, 'Count'), @('Keys', 'Values', 'Count', 'PSObject'))\n"
            "$out = [ordered]@{ open = @(); close = @() }; $id = 700\n"
            "foreach ($kind in 'hash', 'ordered', 'generic', 'ordinal') { foreach ($hide in $hides) { $id++\n"
            "  $global:disposed.Clear(); $global:rec = & $mk $kind $hide $id; $r = Open-AttrCudaProcessBaselinePins -Baseline @{ $id = [int64[]]@(1) } -Elevated $false -OpenPin { param($Id, $Ticks) , $global:rec }\n"
            "  $out.open += (\"$kind/$($hide -join '+')=$($r.ok)/$($global:disposed -join ',')/$id\")\n"
            "  $global:disposed.Clear(); $set = [pscustomobject]@{ ok = $true; error = $null; closed = $false; pins = @{ ([int64]$id) = (& $mk $kind $hide $id) }; census = [ordered]@{} }\n"
            "  Close-AttrCudaProcessBaselinePins -Pins $set; Close-AttrCudaProcessBaselinePins -Pins $set; $out.close += (\"$kind/$($hide -join '+')=$($set.closed)/$($global:disposed -join ',')/$id\")\n"
            "} }\n"
            "$global:disposed.Clear(); $table = @{ ([int64]900) = [pscustomobject]@{ state = 'pinned'; handle = (& $mkH 900) } }; $table['Values'] = @()\n"
            "$set = [pscustomobject]@{ ok = $true; error = $null; closed = $false; pins = $table; census = [ordered]@{} }; Close-AttrCudaProcessBaselinePins -Pins $set; $out['table'] = @($global:disposed)\n"
            "$out | ConvertTo-Json -Compress -Depth 5", timeout=180)
        self.assertEqual(len(got["open"]), 16, got)
        for row in got["open"]:
            result, want = row.rsplit("/", 1)
            self.assertTrue(result.endswith(f"=False/{want}"), f"refused, and the one handle is disposed once: {row}")
        for row in got["close"]:
            result, want = row.rsplit("/", 1)
            self.assertTrue(result.endswith(f"=True/{want}"), f"closed, and the one handle is disposed once: {row}")
        self.assertEqual(got["table"], [900], f"a table entry named Values hides no record: {got}")

    def test_pin_r4_a3_a_privilege_name_is_benign_only_when_every_character_matches(self) -> None:
        """r4 (adversary A3 on b910eede, minor): -cnotcontains compares by culture and skips ignorable characters, so 'SeChangeNotify' + U+00AD + 'Privilege' read benign. Generated: every benign
        name with each ignorable (or look-alike) character put at the start, in the middle and at the end, against the exact Python oracle; the same for the SYSTEM SID."""
        marks = ["", "­", "​", "‍", "\u0000", "́", "﻿", " "]
        names = []
        for name in self.PIN_BENIGN_PRIVILEGES:
            for mark in marks:
                names += [mark + name, name[:7] + mark + name[7:], name + mark]
            names += [name.upper(), name.replace("i", "ı"), name[:-1]]
        cases = [{"sid": "S-1-5-21-1-2-3-1100", "admin": False, "privileges": [n]} for n in names]
        cases += [{"sid": s, "admin": False, "privileges": []} for s in ("S-1-5-18", "S-1-5­-18", "s-1-5-18", "S-1-5-18​", "S-1-5-181")]
        payload = base64.b64encode(json.dumps(cases).encode("utf-8")).decode("ascii")
        got = self.snapshot_and_wait(
            f"$cases = [Text.Encoding]::UTF8.GetString([Convert]::FromBase64String('{payload}')) | ConvertFrom-Json -NoEnumerate\n"
            "$out = [System.Collections.Generic.List[object]]::new()\n"
            "foreach ($c in $cases) { $set = Open-AttrCudaProcessBaselinePins -Baseline @{ 4 = [int64[]]@(1) } -TokenFacts @{ sid = $c.sid; admin = $c.admin; privileges = [string[]]@($c.privileges) }; $out.Add($set.elevated) }\n"
            "[ordered]@{ elevated = @($out) } | ConvertTo-Json -Compress", timeout=180)
        self.assertEqual(len(got["elevated"]), len(cases))
        for case, value in zip(cases, got["elevated"]):
            self.assertIs(value, self.pin_elevated_oracle(case["sid"], case["admin"], case["privileges"]), f"{case!a} -> {value!r}")

    def test_job_r4_the_wait_confirms_only_a_readable_job_that_holds_this_process_alone(self) -> None:
        """r4 (the r3 hold): the export root runs inside a job object this process entered first, so the job's own process list is the whole tree, orphans included. Every generated list of pids is
        checked against the exact oracle: confirmed only when the last read inside the bound is exactly {this process}. Every unreadable shape, a root outside the job, and a closed, refused
        or foreign job record is unconfirmed with its typed reason."""
        got = self.snapshot_and_wait(
            "$job = { param($Ok, $Closed, $Self) [pscustomobject]@{ ok = $Ok; error = $null; closed = $Closed; selfPid = $Self; handle = 'h' } }\n"
            "$me = [int64]$PID; $o = [ordered]@{}; $in = { $true }\n"
            "$run = { param($J, $Pids, $Root) $r = Wait-AttrCudaProcessJobEmpty -Job $J -RootHandle 'r' -WaitMs 250 -ReadPids $Pids -RootInJob $Root; \"$($r.confirmed)|$(@($r.survivors) -join ',')|$($r.error)\" }\n"
            "$good = & $job $true $false $me\n"
            "$o['empty'] = & $run $good { $me } $in\n"
            "$o['one'] = & $run $good { $me; [int64]70001 } $in\n"
            "$o['three'] = & $run $good { [int64]70003; $me; [int64]70001; [int64]70002 } $in\n"
            "$o['selfMissing'] = & $run $good { [int64]70001 } $in\n"
            "$o['nothing'] = & $run $good { } $in\n"
            "$o['null'] = & $run $good { $null } $in\n"
            "$o['text'] = & $run $good { \"$me\" } $in\n"
            "$o['double'] = & $run $good { [double]$me } $in\n"
            "$o['throws'] = & $run $good { throw 'x' } $in\n"
            "$o['emitThrow'] = & $run $good { $me; throw 'x' } $in\n"
            "$o['twice'] = & $run $good { $me; $me } $in\n"
            "$global:n = 0; $o['goesEmpty'] = & $run $good { $global:n++; $me; if ($global:n -lt 2) { [int64]70001 } } $in\n"
            "$o['rootOut'] = & $run $good { $me } { $false }\n"
            "$o['rootUnknown'] = & $run $good { $me } { }\n"
            "$o['rootThrows'] = & $run $good { $me } { throw 'x' }\n"
            "$o['rootTwo'] = & $run $good { $me } { $true; $true }\n"
            "$o['notOk'] = & $run (& $job $false $false $me) { $me } $in\n"
            "$o['okText'] = & $run (& $job 'True' $false $me) { $me } $in\n"
            "$o['closed'] = & $run (& $job $true $true $me) { $me } $in\n"
            "$o['foreign'] = & $run (& $job $true $false ([int64]70001)) { [int64]70001 } $in\n"
            "$o['noJob'] = & $run $null { $me } $in\n"
            "$o['malformed'] = & $run ([pscustomobject]@{ ok = $true }) { $me } $in\n"
            # r14 (adversary pass 21 A1 sibling): 300 ms admits the read past the 100 ms dispatch margin (50 ms admitted none, so the late answer was never read); it ends past the bound
            "$global:lateReads = 0; $late = Wait-AttrCudaProcessJobEmpty -Job $good -RootHandle 'r' -WaitMs 300 -ReadPids { $global:lateReads++; Start-Sleep -Milliseconds 400; $me } -RootInJob $in; $o['late'] = \"$($late.confirmed)||$($late.error)|reads=$($global:lateReads)\"\n"
            "$zero = Wait-AttrCudaProcessJobEmpty -Job $good -RootHandle 'r' -WaitMs 0 -ReadPids { $me; [int64]70001 } -RootInJob $in; $o['zero'] = \"$($zero.confirmed)||$($zero.error)\"\n"
            "$o | ConvertTo-Json -Compress", timeout=180)
        self.assertEqual(got["empty"], "True||", got)
        self.assertEqual(got["goesEmpty"], "True||", got)
        self.assertEqual(got["one"], "False|70001|survivors", got)
        self.assertEqual(got["three"], "False|70001,70002,70003|survivors", got)
        for name in ("selfMissing", "nothing", "null", "text", "double", "throws", "emitThrow", "twice"):
            self.assertEqual(got[name], "False||job-unreadable", (name, got))
        for name in ("rootOut", "rootUnknown", "rootThrows", "rootTwo"):
            self.assertEqual(got[name], "False||root-not-in-job", (name, got))
        for name in ("notOk", "okText", "closed", "foreign", "noJob", "malformed"):
            self.assertEqual(got[name], "False||job-unavailable", (name, got))
        self.assertEqual(got["late"], "False||deadline-exceeded|reads=1", f"an answer past the bound confirms nothing (and the read was admitted): {got}")
        self.assertTrue(got["zero"].startswith("False|"), got)

    def test_job_r6_no_read_starts_after_the_wait_allowance_is_spent(self) -> None:
        """r6 (adversary A1 on 1c6031d9): the clock is read before EVERY job read, so no membership or list read starts once -WaitMs is spent. A zero allowance reads nothing; a membership read
        that returns past the bound starts no list read; a list read that starts inside the bound and ends past it is still not believed. Each case counts the reader calls."""
        got = self.snapshot_and_wait(
            "$me = [int64]$PID; $o = [ordered]@{}\n"
            "$good = [pscustomobject]@{ ok = $true; error = $null; closed = $false; selfPid = $me; handle = 'h' }\n"
            "$run = { param($Ms, $Pids, $Root) $global:rootCalls = 0; $global:pidCalls = 0\n"
            "  $r = Wait-AttrCudaProcessJobEmpty -Job $good -RootHandle 'r' -WaitMs $Ms -ReadPids { $global:pidCalls++; & $Pids } -RootInJob { $global:rootCalls++; & $Root }\n"
            "  \"$($r.confirmed)|$(@($r.survivors) -join ',')|$($r.error)|root=$($global:rootCalls)|pids=$($global:pidCalls)\" }\n"
            "$o['zero'] = & $run 0 { $me } { $true }\n"
            "$o['zeroSurvivor'] = & $run 0 { $me; [int64]70001 } { $true }\n"
            "$o['rootLate'] = & $run 50 { $me } { [Threading.Thread]::Sleep(200); $true }\n"
            # r14 (adversary pass 21 A1): the list read is admitted only with the 100 ms dispatch margin left, so this allowance (300 ms) admits it and the read (400 ms) ends past it
            "$o['listLate'] = & $run 300 { [Threading.Thread]::Sleep(400); $me } { $true }\n"
            "$global:n = 0; $o['survivorLate'] = & $run 400 { $global:n++; if ($global:n -eq 2) { [Threading.Thread]::Sleep(600) }; $me; [int64]70001 } { $true }\n"
            "$o['inTime'] = & $run 2000 { $me } { $true }\n"
            "$o | ConvertTo-Json -Compress", timeout=180)
        self.assertEqual(got["zero"], "False||deadline-exceeded|root=0|pids=0", got)
        self.assertEqual(got["zeroSurvivor"], "False||deadline-exceeded|root=0|pids=0", got)
        self.assertEqual(got["rootLate"], "False||deadline-exceeded|root=1|pids=0", got)
        self.assertEqual(got["listLate"], "False||deadline-exceeded|root=1|pids=1", got)
        # the second list read starts inside the bound and ends past it: its survivor is reported, and no third read starts
        self.assertEqual(got["survivorLate"], "False|70001|survivors|root=1|pids=2", got)
        self.assertEqual(got["inTime"], "True|||root=1|pids=1", got)

    def test_r14_pass21_a5_timing_sweep_a_job_confirmation_whose_validation_ends_past_the_bound_confirms_nothing(self) -> None:
        """r14 (adversary pass 21 A5 on e3d98131, introduced, major). The job wait read its late flag right after the list read returned, then validated the list and projected the
        survivors on no clock, and confirmed: a read back at 14999.8 ms whose validation ended at 15000.1 ms confirmed the kill past -WaitMs. The confirmation is now judged on a clock read
        taken after that work, against the absolute bound. -Clock is the wait's test seam (fake time, no real sleep): every read before the list read returns 0, the first read after it
        returns r (the list read's return), and every later read r + v (v = the validation's cost). Sweep: r over 14800..15000 ms in 10 ms steps plus 14999.8 and 14999.9, against v in
        {0, 0.3, 50, 99.9, 250} ms: a confirmation needs r + v under 15000, and every refusal is deadline-exceeded (the list read named this process alone)."""
        rs = [14800.0 + 10.0 * k for k in range(21)] + [14999.8, 14999.9]
        vs = [0.0, 0.3, 50.0, 99.9, 250.0]
        pts = ", ".join(f"@({r!r}, {v!r})" for r in rs for v in vs)
        got = self.snapshot_and_wait(
            "$me = [int64]$PID; $o = [Collections.Generic.List[string]]::new()\n"
            "$good = [pscustomobject]@{ ok = $true; error = $null; closed = $false; selfPid = $me; handle = 'h' }\n"
            "$clk = { if ($global:after -lt 0) { 0.0 } elseif ($global:after -eq 0) { $global:after = 1; [double]$global:r } else { [double]$global:r + [double]$global:v } }\n"
            f"foreach ($pt in @({pts})) {{\n"
            "  $global:r = [double]$pt[0]; $global:v = [double]$pt[1]; $global:after = -1; $global:pidCalls = 0\n"
            "  $w = Wait-AttrCudaProcessJobEmpty -Job $good -RootHandle 'r' -WaitMs 15000 -ReadPids { $global:pidCalls++; $global:after = 0; $me } -RootInJob { $true } -Clock $clk\n"
            "  $o.Add(\"$($global:r)|$($global:v)|$($w.confirmed)|$($w.error)|$($global:pidCalls)\") }\n"
            "@{ rows = @($o) } | ConvertTo-Json -Compress", timeout=300)
        rows = got["rows"]
        self.assertEqual(len(rows), len(rs) * len(vs), got)
        bad = []
        for row in rows:
            r, v, confirmed, error, calls = row.split("|")
            in_time = float(r) + float(v) < 15000.0
            want = ("True", "", "1") if in_time else ("False", "deadline-exceeded", "1")
            if (confirmed, error, calls) != want:
                bad.append(row)
        self.assertEqual(bad, [], f"a confirmation judged on the stale late flag (read r) ended past the 15000 ms bound (r + v), or an in-time one was refused: {bad}")

    def test_r14_pass21_a4_sibling_timing_sweep_the_job_waits_sleep_never_runs_into_the_dispatch_margin(self) -> None:
        """r14 (adversary pass 21 A4 sibling in Wait-AttrCudaProcessJobEmpty). After a read that still lists a survivor the wait slept Min(100, the whole milliseconds left), but the next read
        needs the 100 ms dispatch margin: a sleep into the margin could read nothing after it, and it woke at (or, late, past) -WaitMs before the wait returned. The sleep is now granted what
        is left after the margin.
        r15: the r14 sweep drove -Clock with e plus REAL stopwatch time and let the wait really sleep, so a guard read at 100.01 ms left plus the unclocked managed gap before the -ReadPids
        seam put a read start at 99.95 ms left (fast suites on b8544526, e=1540): the sweep was non-deterministic. It now runs on a pure fake clock through the -Sleep seam (no real sleep,
        no real elapsed time): the clock reads 0 until the first list read, which returns at e; every later read takes d ms; every sleep takes its grant plus an overshoot o (a late
        wake-up). Sweep: e from 1000 to 1980 ms in 20 ms steps plus 1899.5, 1899.99, 1900, 1900.01, 1950.3 and 1999.9, against d in {0, 0.3, 7.5, 40} and o in {0, 0.5, 15.6, 99.9}, with
        WaitMs 2000: every wait returns 'survivors' (70001 never leaves) before 2000 ms, every list read after the first starts with the margin left, and every sleep is granted at least
        1 ms and ends (before its overshoot) at or before 1900 ms."""
        es = [1000.0 + 20.0 * k for k in range(50)] + [1899.5, 1899.99, 1900.0, 1900.01, 1950.3, 1999.9]
        ds = [0.0, 0.3, 7.5, 40.0]
        os_ = [0.0, 0.5, 15.6, 99.9]
        pts = ", ".join(f"@({e!r}, {d!r}, {o!r})" for e in es for d in ds for o in os_)
        got = self.snapshot_and_wait(
            "$me = [int64]$PID; $rowsOut = [Collections.Generic.List[string]]::new()\n"
            "$good = [pscustomobject]@{ ok = $true; error = $null; closed = $false; selfPid = $me; handle = 'h' }\n"
            "$clk = { [double]$global:t }\n"
            "$read = { $global:starts.Add([double]$global:t); if ($global:first) { $global:first = $false; $global:t = [double]$global:e } else { $global:t = [double]$global:t + [double]$global:d }; $me; [int64]70001 }\n"
            "$nap = { param($Ms) $global:sleeps.Add(\"$($global:t)+$Ms\"); $global:t = [double]$global:t + [double]$Ms + [double]$global:o }\n"
            f"foreach ($pt in @({pts})) {{\n"
            "  $global:e = [double]$pt[0]; $global:d = [double]$pt[1]; $global:o = [double]$pt[2]; $global:t = 0.0; $global:first = $true\n"
            "  $global:starts = [Collections.Generic.List[double]]::new(); $global:sleeps = [Collections.Generic.List[string]]::new()\n"
            "  $w = Wait-AttrCudaProcessJobEmpty -Job $good -RootHandle 'r' -WaitMs 2000 -RootInJob { $true } -Clock $clk -ReadPids $read -Sleep $nap\n"
            "  $rowsOut.Add(\"$($pt[0])|$($pt[1])|$($pt[2])|$($w.confirmed)|$($w.error)|$($global:t)|$(@($global:starts) -join ',')|$(@($global:sleeps) -join ',')\") }\n"
            "@{ rows = @($rowsOut) } | ConvertTo-Json -Compress", timeout=300)
        rows = got["rows"]
        self.assertEqual(len(rows), len(es) * len(ds) * len(os_), got)
        bad = []
        slept = 0
        for row in rows:
            e, d, o, confirmed, error, end, starts, sleeps = row.split("|")
            st = [float(x) for x in starts.split(",") if x != ""]
            late_start = [s for s in st[1:] if 2000.0 - s < 100.0]
            naps = [tuple(float(y) for y in x.split("+")) for x in sleeps.split(",") if x != ""]
            slept += len(naps)
            bad_nap = [n for n in naps if n[1] < 1.0 or n[0] + n[1] > 1900.0]
            if confirmed != "False" or error != "survivors" or float(end) >= 2000.0 or late_start or bad_nap or not st or st[0] != 0.0:
                bad.append(row)
        self.assertEqual(bad, [], f"the job wait slept into the 100 ms dispatch margin and returned at or past the 2000 ms bound (or read inside the margin): {bad[:12]} ({len(bad)} rows)")
        self.assertGreater(slept, len(rows), "control: the sweep reaches the sleep (most points sleep at least once)")
        body = ARTIFACTS_MODULE.read_text(encoding="utf-8")
        wait = body[body.index("function Wait-AttrCudaProcessJobEmpty"):body.index("function Close-AttrCudaProcessJob")]
        # r17 (adversary pass 23 advisory A6): the seam's output is discarded
        self.assertIn("if ($null -ne $Sleep) { $null = & $Sleep $grantMs } else { [System.Threading.Thread]::Sleep($grantMs) }", wait, "without -Sleep the wait really sleeps the same grant")

    def test_r14_pass22_a2_timing_sweep_a_set_whose_native_read_refused_for_time_is_never_complete(self) -> None:
        """r14 (adversary pass 22 A2 on d6c3cc41, introduced, major). With the completed set judged against the absolute bound (pass 21 A3), a live baseline pid whose native open (or
        creation-time read) refused because its spent callback read inside the 100 ms margin became 'unverified', was dropped, and the set still read ok: a set incomplete for lack of
        time was cached as fresh and the listing fallback could count that live outsider as a survivor. A refusal for time now makes the set deadline-exceeded. The REAL native opener
        on this live process: the loop's own guards read 4850 ms and every later read (the opener's guards, the native callbacks, the final check) reads c, swept over {4850, 4899,
        4899.9, 4900, 4900.1, 4920, 4950, 4999.9} against BudgetMs 5000: a set is ok exactly when c leaves the margin (5000 - c >= 100), and deadline-exceeded otherwise."""
        cs = [4850.0, 4899.0, 4899.9, 4900.0, 4900.1, 4920.0, 4950.0, 4999.9]
        lit = ", ".join(repr(c) for c in cs)
        got = self.snapshot_and_wait(
            "$warm = Open-AttrCudaProcessBaselinePins -Baseline @{ 4 = [int64[]]@(1) }; Close-AttrCudaProcessBaselinePins -Pins $warm\n"   # an unbounded call compiles the native half
            "$me = [int64]$PID; $mine = @{ $me = [int64[]]@((Get-Process -Id $PID).StartTime.ToUniversalTime().Ticks) }; $o = [Collections.Generic.List[string]]::new()\n"
            f"foreach ($c in @({lit})) {{\n"
            "  $global:n = 0; $global:c = [double]$c\n"
            # reads 1-3 are the PowerShell guards (the set's entry check, the loop's per-pid check, the opener's own check before OpenProcess); read 4 on is the native callback and after
            "  $set = Open-AttrCudaProcessBaselinePins -Baseline $mine -BudgetMs 5000.0 -Clock { $global:n++; if ($global:n -le 3) { 4850.0 } else { $global:c } } -Elevated $false -TokenFacts @{}\n"
            "  $o.Add(\"reads|$c|$($global:n)\")\n"
            "  Close-AttrCudaProcessBaselinePins -Pins $set\n"
            "  $o.Add(\"$c|$($set.ok)|$($set.error)\") }\n"
            "@{ rows = @($o) } | ConvertTo-Json -Compress", timeout=300)
        reads = {r.split("|")[1]: int(r.split("|")[2]) for r in got["rows"] if r.startswith("reads|")}
        self.assertTrue(all(n >= 4 for n in reads.values()), f"the native callback was reached at every point (read 4): {reads}")
        bad = []
        for row in (r for r in got["rows"] if not r.startswith("reads|")):
            c, ok, error = row.split("|", 2)
            in_margin = 5000.0 - float(c) >= 100.0
            if in_margin and ok != "True":
                bad.append(row)
            if not in_margin and (ok != "False" or "deadline-exceeded" not in error):
                bad.append(row)
        self.assertEqual(bad, [], f"a pin set whose native read refused for lack of time was accepted as complete (or an in-time set was refused): {bad}")

    def test_r14_pass21_a3_timing_sweep_a_completed_pin_set_is_judged_against_the_absolute_bound(self) -> None:
        """r14 (adversary pass 21 A3 on e3d98131, introduced, major). The 100 ms dispatch margin guards an open about to START (its native read runs on no clock). The completed set was judged
        with the same margin callback, so a last open admitted at a 4850 ms sample that finished at 4900.1 ms against a 5000 ms bound was refused (deadline-exceeded, every handle disposed) and
        the venue listing lost its proof. The completed set is now judged against the absolute bound. Sweep: the pre-open sample s in {4800, 4850, 4899.8, 4900, 4900.1, 4950} and the
        completion c from s to 5000 ms in 5 ms steps plus 4999.9, 5000 and 5000.1 (fake clock, no real sleep): an open starts only when s leaves the 100 ms margin, and an admitted set is ok
        exactly when c is under 5000."""
        samples = [4800.0, 4850.0, 4899.8, 4900.0, 4900.1, 4950.0]
        pts = []
        for s in samples:
            cs = sorted({c for c in [s + 5.0 * k for k in range(41)] + [4999.9, 5000.0, 5000.1] if s <= c <= 5000.1})
            pts.extend((s, c) for c in cs)
        lit = ", ".join(f"@({s!r}, {c!r})" for s, c in pts)
        got = self.snapshot_and_wait(
            "$o = [Collections.Generic.List[string]]::new()\n"
            "$open = { param($Id, $Ticks) $global:calls++; $global:fakeMs = [double]$global:c; [pscustomobject]@{ state = 'pinned'; win32Error = 0; probe = { 'alive' }; reopen = $null; handle = $null } }\n"
            f"foreach ($pt in @({lit})) {{\n"
            "  $global:fakeMs = [double]$pt[0]; $global:c = [double]$pt[1]; $global:calls = 0\n"
            "  $set = Open-AttrCudaProcessBaselinePins -Baseline @{ 600 = [int64[]]@(1) } -OpenPin $open -BudgetMs 5000 -Clock { $global:fakeMs }\n"
            "  $o.Add(\"$($pt[0])|$($pt[1])|$($set.ok)|$($global:calls)|$($set.error)\") }\n"
            "@{ rows = @($o) } | ConvertTo-Json -Compress", timeout=300)
        rows = got["rows"]
        self.assertEqual(len(rows), len(pts), got)
        bad = []
        for row in rows:
            s, c, ok, calls, error = row.split("|", 4)
            admitted = 5000.0 - float(s) >= 100.0
            if not admitted:
                good = ok == "False" and calls == "0" and "deadline-exceeded" in error
            elif float(c) < 5000.0:
                good = ok == "True" and calls == "1"
            else:
                good = ok == "False" and calls == "1" and "deadline-exceeded" in error
            if not good:
                bad.append(row)
        self.assertEqual(bad, [], f"a completed pin set was judged with the dispatch margin instead of the absolute 5000 ms bound (or an open started inside the margin): {bad}")

    def test_job_r7_an_answer_read_at_exactly_the_bound_confirms_nothing(self) -> None:
        """r7 fix 3 (adversary A1 on e3b0392f, introduced, major): the job wait judged a list read late only when the stopwatch read MORE than -WaitMs after it, so a read that ended at
        exactly the bound (14999.9 ms start, 15000.0 ms after) confirmed the kill with no allowance left. The wait has no clock seam (its own stopwatch), so the comparison is pinned in the
        source: every allowance test in the body is -ge (spent at the bound), as in the r6 guards before each read and in the listing and venue job waits."""
        text = ARTIFACTS_MODULE.read_text(encoding="utf-8")
        body = text[text.index("function Wait-AttrCudaProcessJobEmpty"):text.index("function Close-AttrCudaProcessJob")]
        # r14 (adversary pass 21 A5): the wait now reads its clock through the -Clock seam ($now), and the test is written so a NaN read is late too (the A5 sweep drives it on a fake clock)
        self.assertIn("$late = -not ((& $now) -lt $WaitMs)\n", body)
        self.assertNotIn("-gt $WaitMs", body, "no allowance test in the job wait treats a read at exactly the bound as in time")

    def test_pin_r7_no_pin_read_starts_after_the_allowance_is_spent(self) -> None:
        """r7 (adversary A1 on 3ef5fb12, introduced, major): on the listing fallback a pin proof (a refused pid's reopen, a pinned pid's probe: both native reads) started after the shared
        cleanup allowance was spent, because only the post-scan check read the clock. The literal: -WaitMs 4000 on a caller clock at 0; the scan moves the clock to 5000 and returns refused
        baseline pid 600 (parent 999, its listed stamp, session 0) while the root is in session 1. No reopen may start; 600 is recorded 'deadline-exceeded' in pinFailed and the kill is
        unconfirmed. The same holds for the .others match of 600 and for a direct-parent probe at the wait, and in the snapshot a parent probe after the row's own probe spent -BudgetMs.
        Controls: inside the allowance the reopen runs and the cross-session 600 confirms."""
        got = self.snapshot_and_wait(
            self.PIN_SEAM + self.SESSION_ROWS +
            "$global:reopens = 0; $global:fakeMs = 0.0\n"
            "$ref = { param($Id, $Ticks) [pscustomobject]@{ state = 'refused'; win32Error = 5; probe = $null; reopen = { $global:reopens++; 'denied' }; handle = $null } }\n"
            "$bl = @{ 600 = [int64[]]@($old.Ticks, 999) }\n"
            "$pins = Open-AttrCudaProcessBaselinePins -Baseline $bl -OpenPin $ref -Elevated $false\n"
            "$mk = { param($Others) [pscustomobject]@{ ok = $true; rootProcessId = 100; rootCreationTicks = $t.Ticks; rootSessionId = 1; members = @(); others = $Others; baseline = $bl; pins = $pins } }\n"
            "$run = { param($Snap, $Late) $global:reopens = 0; $global:fakeMs = 0.0\n"
            "  $w = Wait-AttrCudaProcessTreeGone -Snapshot $Snap -WaitMs 4000 -Clock { $global:fakeMs } -Scan $(if ($Late) { { $global:fakeMs = 5000.0; @((SRow 600 999 $old 0)) } } else { { @((SRow 600 999 $old 0)) } })\n"
            "  [ordered]@{ confirmed = $w.confirmed; error = $w.error; survivors = @($w.survivors); pinFailed = $w.pinFailed; reopens = $global:reopens } }\n"
            "$o = [ordered]@{}\n"
            "$o['late'] = & $run (& $mk @{}) $true\n"
            "$o['lateOthers'] = & $run (& $mk @{ 600 = [int64[]]@($old.Ticks, 999) }) $true\n"
            "$o['inTime'] = & $run (& $mk @{}) $false\n"
            # a pinned parent probed after the allowance is spent (the direct-parent rule at the wait): 700, a child of the pinned baseline 600, is in the late scan
            "$global:lateProbes = 0\n"
            "$pinned = { param($Id, $Ticks) [pscustomobject]@{ state = 'pinned'; win32Error = 0; probe = { if ($global:fakeMs -gt 4000) { $global:lateProbes++ }; 'alive' }; reopen = $null; handle = $null } }\n"
            "$pinsP = Open-AttrCudaProcessBaselinePins -Baseline $bl -OpenPin $pinned -Elevated $false\n"
            "$snapP = [pscustomobject]@{ ok = $true; rootProcessId = 100; rootCreationTicks = $t.Ticks; rootSessionId = 1; members = @(); others = @{}; baseline = $bl; pins = $pinsP }\n"
            "$global:fakeMs = 0.0\n"
            "$wp = Wait-AttrCudaProcessTreeGone -Snapshot $snapP -WaitMs 4000 -Clock { $global:fakeMs } -Scan { $global:fakeMs = 5000.0; @((SRow 600 999 $old 1), (SRow 700 600 $t.AddSeconds(5) 1)) }\n"
            "$o['parentWait'] = [ordered]@{ confirmed = $wp.confirmed; error = $wp.error; lateProbes = $global:lateProbes; pinFailed = $wp.pinFailed }\n"
            # the snapshot: baseline 700 (a child of baseline 600) probes 'exited' and spends -BudgetMs inside its own probe; the parent probe of 600 must not start after it
            "$global:lateProbes = 0; $global:fakeMs = 0.0\n"
            "$bl2 = @{ 600 = [int64[]]@($old.Ticks, 999); 700 = [int64[]]@($old.AddSeconds(5).Ticks, 600) }\n"
            "$seam2 = { param($Id, $Ticks) [pscustomobject]@{ state = 'pinned'; win32Error = 0; probe = $(if ($Id -eq 700) { { $global:fakeMs = 5000.0; 'exited' } } else { { if ($global:fakeMs -gt 4000) { $global:lateProbes++ }; 'alive' } }); reopen = $null; handle = $null } }\n"
            "$pins2 = Open-AttrCudaProcessBaselinePins -Baseline $bl2 -OpenPin $seam2 -Elevated $false\n"
            "$s2 = & $realSnapshot -RootProcessId 100 -Processes @((SRow 100 4 $t 1), (SRow 600 999 $old 1), (SRow 700 600 $old.AddSeconds(5) 1)) -Baseline $bl2 -Pins $pins2 -BudgetMs 4000 -Clock { $global:fakeMs }\n"
            "$o['snapshot'] = [ordered]@{ ok = $s2.ok; error = $s2.error; lateProbes = $global:lateProbes }\n"
            "$o | ConvertTo-Json -Compress -Depth 6", timeout=180)
        for name in ("late", "lateOthers"):
            c = got[name]
            self.assertEqual(c["reopens"], 0, f"{name}: no reopen starts once the allowance is spent: {got}")
            self.assertFalse(c["confirmed"], (name, got))
            # r17 (adversary pass 24 A2): a scan that came back past the bound has no row decoded at all, so no pin proof is even attempted (it used to be refused one by one,
            # 'deadline-exceeded', and the row kept as a survivor); the kill stays unconfirmed with no survivor list from the late scan
            self.assertEqual(c["survivors"], [], (name, got))
            self.assertEqual(c["pinFailed"], {}, (name, got))
            self.assertEqual(c["error"], "scan-ended-past-the-bound", (name, got))
        self.assertTrue(got["inTime"]["confirmed"], f"control: inside the allowance the cross-session refused 600 confirms: {got}")
        self.assertEqual(got["inTime"]["reopens"], 1, got)
        self.assertEqual(got["inTime"]["pinFailed"], {}, got)
        pw = got["parentWait"]
        self.assertEqual(pw["lateProbes"], 0, f"no parent probe starts once the allowance is spent: {got}")
        self.assertFalse(pw["confirmed"], got)
        self.assertEqual(pw["pinFailed"], {}, f"r17 (pass 24 A2): the late scan is not decoded, so no parent proof is attempted: {got}")
        sn = got["snapshot"]
        self.assertEqual(sn["lateProbes"], 0, f"the snapshot starts no parent probe once -BudgetMs is spent: {got}")
        self.assertFalse(sn["ok"], got)
        self.assertEqual(sn["error"], "deadline-exceeded", got)

    def test_pin_r7_fix2_a_clock_at_exactly_the_bound_starts_no_read_and_the_opener_rechecks_between_reads(self) -> None:
        """r7 fix 2. A1 on cebea179: a clock that reads EXACTLY the bound has no allowance left (4000.0 -gt 4000 is false, so the r7 guard admitted the reopen and the wait could confirm).
        A2 on cebea179: Open-AttrCudaProcessBaselinePins read the bound once per pid, then ran OpenProcess AND GetProcessTimes; the token path ran the privilege read after the role read
        with no second check. Each native read now starts only while the bound is not spent: a spent bound after the open leaves the record 'unverified' (no creation-time read), and a
        spent bound before the privilege read leaves the token unknown ($null)."""
        got = self.snapshot_and_wait(
            self.PIN_SEAM + self.SESSION_ROWS +
            "$global:reopens = 0; $global:fakeMs = 0.0\n"
            "$ref = { param($Id, $Ticks) [pscustomobject]@{ state = 'refused'; win32Error = 5; probe = $null; reopen = { $global:reopens++; 'denied' }; handle = $null } }\n"
            "$bl = @{ 600 = [int64[]]@($old.Ticks, 999) }\n"
            "$pins = Open-AttrCudaProcessBaselinePins -Baseline $bl -OpenPin $ref -Elevated $false\n"
            "$snap = [pscustomobject]@{ ok = $true; rootProcessId = 100; rootCreationTicks = $t.Ticks; rootSessionId = 1; members = @(); others = @{}; baseline = $bl; pins = $pins }\n"
            "$w = Wait-AttrCudaProcessTreeGone -Snapshot $snap -WaitMs 4000 -Clock { $global:fakeMs } -Scan { $global:fakeMs = 4000.0; @((SRow 600 999 $old 0)) }\n"
            "$o = [ordered]@{ wait = [ordered]@{ confirmed = $w.confirmed; error = $w.error; pinFailed = $w.pinFailed; reopens = $global:reopens } }\n"
            "$global:lateProbes = 0; $global:fakeMs = 0.0\n"
            "$bl2 = @{ 600 = [int64[]]@($old.Ticks, 999); 700 = [int64[]]@($old.AddSeconds(5).Ticks, 600) }\n"
            "$seam2 = { param($Id, $Ticks) [pscustomobject]@{ state = 'pinned'; win32Error = 0; probe = $(if ($Id -eq 700) { { $global:fakeMs = 4000.0; 'exited' } } else { { if ($global:fakeMs -ge 4000) { $global:lateProbes++ }; 'alive' } }); reopen = $null; handle = $null } }\n"
            "$pins2 = Open-AttrCudaProcessBaselinePins -Baseline $bl2 -OpenPin $seam2 -Elevated $false\n"
            "$s2 = & $realSnapshot -RootProcessId 100 -Processes @((SRow 100 4 $t 1), (SRow 600 999 $old 1), (SRow 700 600 $old.AddSeconds(5) 1)) -Baseline $bl2 -Pins $pins2 -BudgetMs 4000 -Clock { $global:fakeMs }\n"
            "$o['snapshot'] = [ordered]@{ ok = $s2.ok; lateProbes = $global:lateProbes }\n"
            # A2: the real native opener on this very process; the bound is spent at the third clock read (the first two are the entry check and the per-pid check)
            # (an unbounded open compiles the native type once; a bounded one never compiles)
            "$null = Open-AttrCudaProcessBaselinePins -Baseline @{ ([int64]4) = [int64[]]@(1) } -Elevated $false\n"
            "$me = Get-Process -Id $PID; $myTicks = $me.StartTime.ToUniversalTime().Ticks\n"
            "$global:n = 0\n"
            "$op = Open-AttrCudaProcessBaselinePins -Baseline @{ ([int64]$PID) = [int64[]]@($myTicks) } -Elevated $false -BudgetMs 4000 -Clock { $global:n++; if ($global:n -ge 3) { 4000.0 } else { 0.0 } }\n"
            "$o['opener'] = [ordered]@{ ok = $op.ok; error = $op.error; pinned = $op.census['pinned']; mismatch = $op.census['mismatch']; unverified = $op.census['unverified'] }\n"
            # A2 token path: a kernel-only listing opens nothing; the bound is spent at the second clock read (the one before the privilege read)
            "$global:n = 0\n"
            "$tk = Open-AttrCudaProcessBaselinePins -Baseline @{ ([int64]4) = [int64[]]@(1) } -BudgetMs 4000 -Clock { $global:n++; if ($global:n -ge 2) { 4000.0 } else { 0.0 } }\n"
            "$o['token'] = [ordered]@{ ok = $tk.ok; elevatedIsNull = ($null -eq $tk.elevated) }\n"
            "$o | ConvertTo-Json -Compress -Depth 6", timeout=180)
        wt = got["wait"]
        self.assertEqual(wt["reopens"], 0, f"a clock at exactly the bound starts no reopen: {got}")
        self.assertFalse(wt["confirmed"], got)
        # r17 (adversary pass 24 A2): a scan back at exactly the bound is late, and a late scan has no row decoded (no pin proof attempted)
        self.assertEqual(wt["pinFailed"], {}, got)
        self.assertEqual(wt["error"], "scan-ended-past-the-bound", got)
        self.assertEqual(got["snapshot"]["lateProbes"], 0, f"the snapshot starts no parent probe at exactly the bound: {got}")
        self.assertFalse(got["snapshot"]["ok"], got)
        op = got["opener"]
        self.assertFalse(op["ok"], got)
        self.assertEqual(op["pinned"] + op["mismatch"], 0, f"no creation-time read starts once the bound is spent after the open: {got}")
        self.assertEqual(op["unverified"], 1, got)
        self.assertFalse(got["token"]["ok"], got)
        self.assertTrue(got["token"]["elevatedIsNull"], f"no privilege read starts once the bound is spent: the token stays unknown: {got}")

    def test_pin_r7_fix2_the_venue_call_dispatches_no_compile_past_its_allowance_and_never_caches_a_not_loaded_pin_set(self) -> None:
        """r7 fix 2 (VenueChain). A4 on cebea179: a listing that returned after the whole allowance still started the pins' and the job's background compiles before the call's typed
        not-started refusal. A3 on cebea179: a pin set refused 'native-not-loaded' (the compile still running) was stamped as a fresh 30 s cache, so a later call with the type loaded
        reused the failed set (an unknown tree on every timeout for 30 s). Neither compile starts past the allowance, and such a set leaves the cache stale (the next call lists and pins again)."""
        module = DV / "VenueChain.psm1"
        proc = run_pwsh(["-Command",
            "$ErrorActionPreference = 'Stop'\n"
            f"$m = Import-Module '{module}' -Force -DisableNameChecking -PassThru\n"
            "$exe = (Get-Process -Id $PID).Path; $global:fakeMs = 0.0; $global:late = $true\n"
            "& $m { function script:New-VenueBoundedClock { $c = [pscustomobject]@{}; Add-Member -InputObject $c -MemberType ScriptProperty -Name Elapsed -Value { [pscustomobject]@{ TotalMilliseconds = [double]$global:fakeMs } }; $c }\n"
            "  function script:Get-AttrCudaProcessTreeSnapshot { param($RootProcessId, $OperationTimeoutSec, $Baseline, $Pins, [double]$BudgetMs, $Clock, [switch]$BaselineOnly)\n"
            "    if ($BaselineOnly) { if ($global:late) { $global:fakeMs = 5001.0; return $null }; return @{ ([int64]600) = [int64[]]@(1) } }\n"
            "    $null } }\n"
            "$cold = $null -eq ('AttrCudaWin32.ProcessPinNative8' -as [type])\n"
            "$r = Invoke-VenueBoundedProcess -FilePath $exe -ArgumentList @('-NoProfile', '-Command', 'exit 0') -TimeoutSec 5\n"
            "$o = [ordered]@{ cold = $cold; started = $r.started; pinCompile = (& $m { $null -ne $script:VenuePinNativeCompile }); jobCompile = (& $m { $null -ne $script:VenueBoundedJobCompile }) }\n"
            # A3: in time, a nonkernel listing; the pin compile is held off (a no-op) so the bounded opener refuses 'native-not-loaded' deterministically
            "& $m { $script:VenueBaselineClock = $null; function script:Start-VenuePinNativeCompile { } }\n"
            "$global:late = $false; $global:fakeMs = 0.0\n"
            "$r2 = Invoke-VenueBoundedProcess -FilePath $exe -ArgumentList @('-NoProfile', '-Command', 'exit 0') -TimeoutSec 5\n"
            "$o['a3Started'] = $r2.started; $o['a3PinError'] = (& $m { [string]$script:VenueBaselinePins.error }); $o['a3CacheStale'] = (& $m { $script:VenueBaselineRepin -eq $true })\n"
            "$o | ConvertTo-Json -Compress"], timeout=180)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        got = json.loads(proc.stdout.strip().splitlines()[-1])
        self.assertTrue(got["cold"], got)
        self.assertFalse(got["started"], f"control: a listing past the allowance starts no child: {got}")
        self.assertFalse(got["pinCompile"], f"no pin compile is dispatched past the allowance: {got}")
        self.assertFalse(got["jobCompile"], f"no job compile is dispatched past the allowance: {got}")
        self.assertTrue(got["a3Started"], got)
        self.assertIn("native-not-loaded", got["a3PinError"], got)
        self.assertTrue(got["a3CacheStale"], f"a not-loaded pin set is not kept as a fresh cache: {got}")

    def test_pin_r8_a2_the_token_privilege_read_rechecks_the_bound_before_each_native_read(self) -> None:
        """r8 (adversary A2 on e3b0392f, introduced, major): the compiled Names took no deadline, so once the caller's guard had passed it ran both GetTokenInformation calls and every
        LookupPrivilegeNameW even when the allowance ran out during the first one; the SID and role reads after the token was acquired had no check either. Names (type ProcessPinNative3) now
        takes the caller's spent check and reads it before EVERY native read and once at the end: a check that reads spent stops it there (no later check, so no later read) and returns
        null. Property over every stop point k on the real token: Names returns null and read the check exactly k times. Through the opener, a clock spent at ANY read before the last one
        leaves the token unknown ($null), and the clock is read inside the privilege read (at least privileges + 5 reads in all)."""
        got = self.snapshot_and_wait(
            "$null = Open-AttrCudaProcessBaselinePins -Baseline @{ ([int64]4) = [int64[]]@(1) } -Elevated $false\n"
            "$t3 = 'AttrCudaWin32.ProcessPinNative8' -as [type]\n"
            "$o = [ordered]@{ loaded = ($null -ne $t3) }\n"
            "if ($null -ne $t3) {\n"
            "  $tok = [Security.Principal.WindowsIdentity]::GetCurrent()\n"
            "  $global:c = 0; $full = $t3::Names($tok.Token, [Func[bool]]{ $global:c++; $false }); $o['full'] = @(@($full).Count, $global:c)\n"
            "  $stops = [ordered]@{}; foreach ($k in 1..($global:c)) { $global:c = 0; $global:k = $k; $r = $t3::Names($tok.Token, [Func[bool]]{ $global:c++; $global:c -ge $global:k }); $stops[[string]$k] = @(($null -eq $r), $global:c) }\n"
            "  $o['stops'] = $stops; $o['nullCheck'] = ($null -eq $t3::Names($tok.Token, $null))\n"
            "}\n"
            # the opener's token path over a kernel-only listing (it opens nothing): count the reads of a clock that never runs out, then spend it at each read in turn
            "$global:n = 0; $tk = Open-AttrCudaProcessBaselinePins -Baseline @{ ([int64]4) = [int64[]]@(1) } -BudgetMs 4000 -Clock { $global:n++; 0.0 }; $total = $global:n\n"
            "$o['total'] = $total; $o['controlElevated'] = ($tk.elevated -is [bool]); $flips = [ordered]@{}\n"
            "foreach ($k in 1..$total) { $global:n = 0; $global:k = $k; $tk = Open-AttrCudaProcessBaselinePins -Baseline @{ ([int64]4) = [int64[]]@(1) } -BudgetMs 4000 -Clock { $global:n++; if ($global:n -ge $global:k) { 4000.0 } else { 0.0 } }; $flips[[string]$k] = @($tk.ok, ($null -eq $tk.elevated)) }\n"
            "$o['flips'] = $flips\n"
            "$o | ConvertTo-Json -Compress -Depth 6", timeout=180)
        self.assertTrue(got["loaded"], f"the unbounded open compiles ProcessPinNative5 (since r11), whose Names takes the spent check: {got}")
        count, checks = got["full"]
        self.assertGreater(count, 0, got)
        # r17 (adversary pass 24 A3 / pass 25 A1): plus one right after each GetTokenInformation and each LookupPrivilegeNameW returns, before its answer is decoded
        self.assertEqual(checks, 2 * count + 5, f"one check before and one after each GetTokenInformation and each LookupPrivilegeNameW, one at the end: {got}")
        for k, (isNull, read) in got["stops"].items():
            self.assertTrue(isNull, f"a check that reads spent at read {k} returns no names: {got['stops']}")
            self.assertEqual(read, int(k), f"nothing is read (and no native read starts) after the check that read spent, at read {k}: {got['stops']}")
        self.assertTrue(got["nullCheck"], "no spent check at all reads nothing (fail closed)")
        self.assertTrue(got["controlElevated"], got)
        self.assertGreaterEqual(got["total"], count + 5, f"the opener reads its clock inside the privilege read, not only before it: {got}")
        # r17 (adversary pass 24 A1 sibling): the opener's per-pid bound read is now the first read of EVERY pid, the kernel one of this listing included, so the token path is reads 1 to
        # total-2: read total-1 is that per-pid read (the token was judged, the set is refused) and read total the completed set's check
        for k, (ok, elevatedIsNull) in got["flips"].items():
            self.assertFalse(ok, (k, got["flips"]))
            if int(k) < got["total"] - 1:
                self.assertTrue(elevatedIsNull, f"a clock spent at read {k} of {got['total']} leaves the token unknown: {got['flips']}")
        for k in (got["total"] - 1, got["total"]):
            self.assertFalse(got["flips"][str(k)][1], f"control: spent only after the token path (read {k}), the token was read inside the bound: {got['flips']}")
        text = ARTIFACTS_MODULE.read_text(encoding="utf-8")
        init = text[text.index("function Initialize-AttrCudaProcessPinNative"):text.index("function Initialize-AttrCudaProcessJobNative")]
        names = init[init.index("public static string[] Names("):]
        checked = False
        for line in names.splitlines():
            if SPENT_GUARD.search(line):
                checked = True
            if "GetTokenInformation(token" in line or "LookupPrivilegeNameW(null" in line:
                self.assertTrue(checked, f"every native read in Names is preceded by its own spent check: {line.strip()}")
                checked = False
        self.assertNotIn("ProcessPinNative2", text, "a changed native definition takes a new type name")

    def test_pin_r8_a2_a_pin_proof_reads_the_callers_bound_right_before_its_probe_or_reopen(self) -> None:
        """r8 (adversary A2 siblings on e3b0392f): the snapshot's and the wait's guards ran before Test-AttrCudaBaselinePin, which then dispatched the probe or the reopen with no check of its own.
        Test-AttrCudaBaselinePin -Spent is read right before either native read: anything but one boolean $false (spent, a throw, $null, a string, two values) starts nothing and is
        'deadline-exceeded'. Controls: $false proves as before. Both callers pass their own bound."""
        got = self.snapshot_and_wait(
            self.PIN_SEAM +
            "$global:probes = 0; $global:reopens = 0\n"
            "$sp = { param($Id, $Ticks) if ($Id -eq 600) { [pscustomobject]@{ state = 'pinned'; win32Error = 0; probe = { $global:probes++; 'alive' }; reopen = $null; handle = $null } } else { [pscustomobject]@{ state = 'refused'; win32Error = 5; probe = $null; reopen = { $global:reopens++; 'denied' }; handle = $null } } }\n"
            "$pins = Open-AttrCudaProcessBaselinePins -Baseline @{ 600 = [int64[]]@(1); 700 = [int64[]]@(1) } -OpenPin $sp -Elevated $false\n"
            "$o = [ordered]@{}\n"
            "$cases = [ordered]@{ spent = { $true }; throws = { throw 'x' }; null = { $null }; text = { 'no' }; two = { $false; $false }; none = { } }\n"
            "foreach ($c in @($cases.Keys)) { $a = Test-AttrCudaBaselinePin -Pins $pins -ProcessId 600 -Spent $cases[$c]; $b = Test-AttrCudaBaselinePin -Pins $pins -ProcessId 700 -RowSessionId 2 -ChildSessionId 1 -Spent $cases[$c]; $o[$c] = @($a.proof, $a.reason, $b.proof, $b.reason) }\n"
            "$o['readsWhileSpent'] = @($global:probes, $global:reopens)\n"
            "$a = Test-AttrCudaBaselinePin -Pins $pins -ProcessId 600 -Spent { $false }; $b = Test-AttrCudaBaselinePin -Pins $pins -ProcessId 700 -RowSessionId 2 -ChildSessionId 1 -Spent { $false }\n"
            "$o['inTime'] = @($a.proof, $a.reason, $b.proof, $b.reason, $global:probes, $global:reopens)\n"
            "$o | ConvertTo-Json -Compress -Depth 5", timeout=180)
        for case in ("spent", "throws", "null", "text", "two", "none"):
            self.assertEqual(got[case], [False, "deadline-exceeded", False, "deadline-exceeded"], f"{case}: {got}")
        self.assertEqual(got["readsWhileSpent"], [0, 0], f"no probe and no reopen starts once the caller's bound reads spent: {got}")
        self.assertEqual(got["inTime"], [True, "pinned-alive", True, "refused-cross-session", 1, 1], got)
        text = ARTIFACTS_MODULE.read_text(encoding="utf-8")
        test_body = text[text.index("function Test-AttrCudaBaselinePin"):text.index("function Get-AttrCudaProcessTreeSnapshot")]
        for read in ("$read = @(try { & $probe $spentCheck }", "$read = @(try { & $reopen $spentCheck }"):
            line_start = test_body.rindex("\n", 0, test_body.index(read))
            prev_line = test_body[test_body.rindex("\n", 0, line_start):line_start]
            self.assertIn("if (& $spentNow) { return (& $no 'deadline-exceeded') }", prev_line, f"the spent check sits on the line right before {read}")
        snap = text[text.index("function Get-AttrCudaProcessTreeSnapshot"):text.index("function Wait-AttrCudaProcessTreeGone")]
        wait = text[text.index("function Wait-AttrCudaProcessTreeGone"):]
        self.assertIn("-Spent $snapSpent", snap)
        self.assertIn("-Spent $waitSpent", wait)

    def test_pin_r8_a3_no_background_compile_is_dispatched_once_the_calls_allowance_is_spent(self) -> None:
        """r8 (adversary A3 on e3b0392f, introduced, major): Start-VenuePinNativeCompile and Start-VenueBoundedJobCompile took no deadline, so PowerShell.Create and AddScript could finish
        after the call's allowance and BeginInvoke still ran. Each now takes -InTime, read right before BeginInvoke: anything but one boolean $true dispatches nothing (the runspace is
        disposed and the compile stays not started, so a later call in time starts it). Controls: in time, each dispatches once. Invoke-VenueBoundedProcess passes its call clock to both."""
        module = DV / "VenueChain.psm1"
        proc = run_pwsh(["-Command",
            "$ErrorActionPreference = 'Stop'\n"
            f"$m = Import-Module '{module}' -Force -DisableNameChecking -PassThru\n"
            "$o = [ordered]@{ cold = ($null -eq ('AttrCudaWin32.ProcessPinNative8' -as [type])) -and ($null -eq ('MlvVenueBoundedJob2' -as [type])) }\n"
            "$cases = [ordered]@{ spent = { $false }; throws = { throw 'x' }; null = { $null }; text = { 'yes' }; two = { $true; $true } }\n"
            "foreach ($c in @($cases.Keys)) { $ic = $cases[$c]; $o[$c] = & $m { param($InTime) $p = Start-VenuePinNativeCompile -InTime $InTime; $j = Start-VenueBoundedJobCompile -InTime $InTime; @(($null -eq $script:VenuePinNativeCompile), ($null -eq $script:VenueBoundedJobCompile), [bool]$j) } $ic }\n"
            "$o['inTime'] = & $m { $null = Start-VenuePinNativeCompile -InTime { $true }; $null = Start-VenueBoundedJobCompile -InTime { $true }; @(($null -ne $script:VenuePinNativeCompile -and $script:VenuePinNativeCompile -ne $false), ($null -ne $script:VenueBoundedJobCompile)) }\n"
            "$o | ConvertTo-Json -Compress -Depth 5"], timeout=180)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        got = json.loads(proc.stdout.strip().splitlines()[-1])
        self.assertTrue(got["cold"], got)
        for case in ("spent", "throws", "null", "text", "two"):
            self.assertEqual(got[case], [True, True, False], f"{case}: nothing is dispatched past the allowance: {got}")
        self.assertEqual(got["inTime"], [True, True], f"control: in time, both compiles are dispatched: {got}")
        text = module.read_text(encoding="utf-8")
        for fn, nxt in (("function Start-VenueBoundedJobCompile", "function Initialize-VenueBoundedJobType"), ("function Start-VenuePinNativeCompile", "# Test seam (module-private")):
            body = text[text.index(fn):text.index(nxt)]
            add, gate, begin = body.index(".AddScript("), body.index("Test-VenueCompileInTime -InTime $InTime"), body.index(".BeginInvoke()")
            self.assertLess(add, gate, f"{fn}: the allowance is read after the runspace is prepared")
            self.assertLess(gate, begin, f"{fn}: and before BeginInvoke")
        call = text[text.index("function Invoke-VenueBoundedProcess"):text.index("function Get-VenueDriverScriptMissing")]
        self.assertIn("Start-VenuePinNativeCompile -InTime $callInTime", call)
        self.assertIn("Test-VenueBoundedJobReady -InTime $callInTime", call)

    def test_pin_r8_pass2_a_pin_set_refused_for_lack_of_time_is_never_kept_as_a_fresh_cache(self) -> None:
        """r8 pass on d90e6920. A2 (introduced, major): a pin set refused 'deadline-exceeded' (the pinning spent the allowance) was stamped as a fresh 30 s cache, so the next call in time
        skipped the refresh and its fallback read baseline-pins-unavailable (a fully terminated tree reported killConfirmed=false). Such a set, a missing set, and any set not ok once
        the call's allowance is spent leave the cache stale. Control: a set refused for an unknown listing inside the allowance stays cached (the 30 s unknown, as designed).
        A1 (introduced, major): the token's SID read (.User, a GetTokenInformation of its own) ran after GetCurrent with no check between them."""
        module = DV / "VenueChain.psm1"
        proc = run_pwsh(["-Command",
            "$ErrorActionPreference = 'Stop'\n"
            f"$m = Import-Module '{module}' -Force -DisableNameChecking -PassThru\n"
            "$exe = (Get-Process -Id $PID).Path; $global:fakeMs = 0.0; $global:pinErr = ''; $global:pinLate = $false\n"
            "& $m { function script:New-VenueBoundedClock { $c = [pscustomobject]@{}; Add-Member -InputObject $c -MemberType ScriptProperty -Name Elapsed -Value { [pscustomobject]@{ TotalMilliseconds = [double]$global:fakeMs } }; $c }\n"
            "  function script:Get-AttrCudaProcessTreeSnapshot { param($RootProcessId, $OperationTimeoutSec, $Baseline, $Pins, [double]$BudgetMs, $Clock, [switch]$BaselineOnly) if ($BaselineOnly) { return @{ ([int64]600) = [int64[]]@(1) } }; $null }\n"
            "  function script:Start-VenuePinNativeCompile { }\n"
            "  function script:Open-AttrCudaProcessBaselinePins { if ($global:pinLate) { $global:fakeMs = 5001.0 }; [pscustomobject]@{ ok = $false; error = $global:pinErr; closed = $false; pins = @{}; census = @{}; elevated = $null } } }\n"
            "$o = [ordered]@{}\n"
            "foreach ($c in @(@('deadline', 'pin-open-failed: deadline-exceeded', $false), @('lateOther', 'pin-open-failed: duplicate baseline pid=600', $true), @('unknownInTime', 'baseline-unknown', $false))) {\n"
            "  & $m { $script:VenueBaselineClock = $null }; $global:fakeMs = 0.0; $global:pinErr = $c[1]; $global:pinLate = $c[2]\n"
            "  $null = Invoke-VenueBoundedProcess -FilePath $exe -ArgumentList @('-NoProfile', '-Command', 'exit 0') -TimeoutSec 5\n"
            "  $o[$c[0]] = (& $m { $script:VenueBaselineRepin -eq $true }) }\n"
            "$o | ConvertTo-Json -Compress"], timeout=180)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        got = json.loads(proc.stdout.strip().splitlines()[-1])
        self.assertTrue(got["deadline"], f"a set refused deadline-exceeded is not a fresh cache: {got}")
        self.assertTrue(got["lateOther"], f"a set not ok once the allowance is spent is not a fresh cache: {got}")
        # r10 (CoS G6, ACKed "every not-ok"): an unknown listing in time flags a re-pin too (it was the one not-ok set kept as a cache)
        self.assertTrue(got["unknownInTime"], f"every not-ok set flags a re-pin on the next long grant: {got}")
        text = ARTIFACTS_MODULE.read_text(encoding="utf-8")
        # r11 (adversary pass 16 A1): the SID is read by the pin native (UserSid), whose own spent check sits inside C#; the PowerShell guard stays on the line right before it
        sid_at = text.index("$factSid = [AttrCudaWin32.ProcessPinNative8]::UserSid([Func[bool]]$pinBudgetSpent)")
        prev_line = text[text.rindex("\n", 0, text.rindex("\n", 0, sid_at)):text.rindex("\n", 0, sid_at)]
        self.assertIn("if (& $pinBudgetSpent) { throw", prev_line, "the bound is read right before the SID read")

    def test_pin_r9_a1_every_native_fill_read_checks_the_bound_after_its_buffer_is_allocated(self) -> None:
        """r9 (adversary pass 13 A1 / pass 14 A1 on 97351d0a, introduced, major): Names read its spent check BEFORE AllocHGlobal, so an allocation that crossed the bound still started the
        filling GetTokenInformation; the job list (ListedPids) took no check at all between its allocation and QueryInformationJobObject. Both now read the check right before the filling
        read (after the allocation), under new type names (ProcessPinNative4, ProcessJobNative2). Property over every stop point k: nothing is read after the check that read spent."""
        got = self.snapshot_and_wait(
            "$null = Open-AttrCudaProcessBaselinePins -Baseline @{ ([int64]4) = [int64[]]@(1) } -Elevated $false\n"
            "$t4 = 'AttrCudaWin32.ProcessPinNative8' -as [type]; $j2 = $null; & (Get-Module AttrCudaArtifacts) { Initialize-AttrCudaProcessJobNative }; $j2 ='AttrCudaWin32.ProcessJobNative4' -as [type]\n"
            "$o = [ordered]@{ pin = ($null -ne $t4); job = ($null -ne $j2) }\n"
            "if ($null -ne $j2) { $e = 0; $h = $j2::Create([ref]$e)\n"
            "  $global:c = 0; $o['jobNull'] = ($null -eq $j2::ListedPids($h, $null)); $o['jobSpent'] = @(($null -eq $j2::ListedPids($h, [Func[bool]]{ $global:c++; $true })), $global:c)\n"
            "  $global:c = 0; $r = $j2::ListedPids($h, [Func[bool]]{ $global:c++; $false }); $o['jobInTime'] = @(($null -ne $r), $global:c); $h.Dispose() }\n"
            "$o | ConvertTo-Json -Compress -Depth 5", timeout=180)
        self.assertTrue(got["pin"], f"the changed Names is a new type (ProcessPinNative4 in r10, ProcessPinNative5 since r11): {got}")
        self.assertTrue(got["job"], f"the changed ListedPids is a new type (ProcessJobNative2 in r10, ProcessJobNative3 since r11 A2): {got}")
        self.assertTrue(got["jobNull"], "no spent check at all reads nothing (fail closed)")
        self.assertEqual(got["jobSpent"], [True, 1], f"a check that reads spent starts no QueryInformationJobObject: {got}")
        # r17 (adversary pass 24 A3): two checks, the one before QueryInformationJobObject and the one right after it returns
        self.assertEqual(got["jobInTime"], [True, 2], f"control: in time the empty job is read, between two checks: {got}")
        text = ARTIFACTS_MODULE.read_text(encoding="utf-8")
        self.assertNotIn("ProcessPinNative3", text, "a changed native definition takes a new type name")
        self.assertNotIn("ProcessJobNative1", text, "a changed native definition takes a new type name")
        for start, end, fill in (("public static string[] Names(", "'}') -join", "GetTokenInformation(token, 3, buf"),
                                 ("public static long[] ListedPids(", "'}') -join", "QueryInformationJobObject(h, 3, buf")):
            body = text[text.index(start):]
            body = body[:body.index(end)]
            alloc, fill_at = body.index("AllocHGlobal("), body.index(fill)
            gap = body[alloc:fill_at]
            self.assertRegex(gap, SPENT_GUARD, f"{start}: the bound is read after the allocation and before {fill}")

    def test_pin_r9_g6_every_not_ok_pin_set_flags_a_repin_and_keeps_the_30s_clock(self) -> None:
        """r9 (CoS G6 + G8, adversary pass 13 A2): a failed pin set used to be signalled by nulling $script:VenueBaselineClock, which also switched off the short-grant 30 s expiry (it runs
        only on a clock). ONE flag, "re-pin on the next long grant" ($script:VenueBaselineRepin), is now set for EVERY not-ok pin result (native-not-loaded, deadline-exceeded, any other) and the
        clock is kept. Both outcomes set the flag; the next long grant lists and pins again; and after a failed set a 4 s grant 31 s later clears the listing (G8)."""
        module = DV / "VenueChain.psm1"
        proc = run_pwsh(["-Command",
            "$ErrorActionPreference = 'Stop'\n"
            f"$m = Import-Module '{module}' -Force -DisableNameChecking -PassThru\n"
            "$exe = (Get-Process -Id $PID).Path; $global:fakeMs = 0.0; $global:pinErr = ''; $global:pinOk = $false; $global:lists = 0\n"
            "& $m { function script:New-VenueBoundedClock { $c = [pscustomobject]@{}; Add-Member -InputObject $c -MemberType ScriptProperty -Name Elapsed -Value { [pscustomobject]@{ TotalMilliseconds = [double]$global:fakeMs } }; $c }\n"
            "  function script:Get-AttrCudaProcessTreeSnapshot { param($RootProcessId, $OperationTimeoutSec, $Baseline, $Pins, [double]$BudgetMs, $Clock, [switch]$BaselineOnly) if ($BaselineOnly) { $global:lists++; return @{ ([int64]600) = [int64[]]@(1) } }; $null }\n"
            "  function script:Start-VenuePinNativeCompile { }\n"
            "  function script:Open-AttrCudaProcessBaselinePins { [pscustomobject]@{ ok = $global:pinOk; error = $global:pinErr; closed = $false; pins = @{}; census = @{}; elevated = $null } } }\n"
            "$o = [ordered]@{}\n"
            "foreach ($c in @(@('notLoaded', 'pin-open-failed: native-not-loaded'), @('deadline', 'pin-open-failed: deadline-exceeded'), @('unknown', 'baseline-unknown'))) {\n"
            "  & $m { $script:VenueBaselineClock = $null }; $global:fakeMs = 0.0; $global:pinErr = $c[1]; $global:pinOk = $false\n"
            "  $null = Invoke-VenueBoundedProcess -FilePath $exe -ArgumentList @('-NoProfile', '-Command', 'exit 0') -TimeoutSec 5\n"
            "  $o[$c[0]] = @((& $m { $script:VenueBaselineRepin -eq $true }), (& $m { $null -ne $script:VenueBaselineClock })) }\n"
            # the next long grant in time lists and pins again, and an ok set clears the flag
            "$global:lists = 0; $global:pinOk = $true; $global:pinErr = $null\n"
            "$null = Invoke-VenueBoundedProcess -FilePath $exe -ArgumentList @('-NoProfile', '-Command', 'exit 0') -TimeoutSec 5\n"
            "$o['repinned'] = @($global:lists, (& $m { $script:VenueBaselineRepin -eq $true }))\n"
            # G8: a failed set, then a 4 s grant once the listing is 31 s old: the listing is cleared
            "$global:pinOk = $false; $global:pinErr = 'pin-open-failed: deadline-exceeded'; & $m { $script:VenueBaselineClock = $null }\n"
            "$null = Invoke-VenueBoundedProcess -FilePath $exe -ArgumentList @('-NoProfile', '-Command', 'exit 0') -TimeoutSec 5\n"
            "& $m { $script:VenueBaselineClock = [pscustomobject]@{ Elapsed = [pscustomobject]@{ TotalSeconds = 31.0 } } }\n"
            "$null = Invoke-VenueBoundedProcess -FilePath $exe -ArgumentList @('-NoProfile', '-Command', 'exit 0') -TimeoutSec 4\n"
            "$o['shortExpiry'] = @((& $m { $null -eq $script:VenueBaseline }), (& $m { $null -eq $script:VenueBaselinePins }))\n"
            "$o | ConvertTo-Json -Compress"], timeout=180)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        got = json.loads(proc.stdout.strip().splitlines()[-1])
        for case in ("notLoaded", "deadline", "unknown"):
            self.assertEqual(got[case], [True, True], f"{case}: a not-ok set flags a re-pin and keeps the clock: {got}")
        self.assertEqual(got["repinned"], [1, False], f"the next long grant lists and pins again, and an ok set clears the flag: {got}")
        self.assertEqual(got["shortExpiry"], [True, True], f"G8: after a failed set, a short grant past 30 s clears the listing: {got}")
        text = module.read_text(encoding="utf-8")
        call = text[text.index("function Invoke-VenueBoundedProcess"):text.index("function Get-VenueDriverScriptMissing")]
        self.assertNotIn("$script:VenueBaselineClock = $null }", call.split("} elseif ($TimeoutSec -lt 5")[0], "the refresh branch never nulls the clock")

    BUDGET_ORACLE_BUDGETS = (0.0, -0.0, -1.0, 5.0, 1000.0, float("nan"), float("inf"), float("-inf"))
    BUDGET_ORACLE_ELAPSED = (0.0, 4.999, 5.0, 5.001, 999.0, 1000.0, float("nan"), float("inf"), None, "x")

    @staticmethod
    def budget_oracle(budget: float, elapsed: object, need: float) -> bool:
        if budget == 0.0 and not math.isnan(budget):
            return False
        if math.isnan(budget) or math.isinf(budget) or budget < 0:
            return True
        if not isinstance(elapsed, float) or math.isnan(elapsed) or math.isinf(elapsed):
            return True
        if need > 0:
            return (Fraction(budget) - Fraction(elapsed)) < Fraction(need)
        return not (Fraction(elapsed) < Fraction(budget))

    def test_pin_r9_g7_one_bound_predicate_is_the_only_reader_of_budget_ms(self) -> None:
        """r9 (CoS G7, adversary pass 13 A4 / pass 14 A5): three predicates read -BudgetMs with three rules ($pinBudgetSpent and $overBudget took a negative budget as unbounded, $snapSpent
        as spent, NaN went both ways), so one snapshot refused the pin proof while it ran the scan. Test-AttrCudaBudgetSpent is now the ONLY reader: 0 is no bound, any other budget that is
        not one finite positive number is spent, an elapsed read that is not one finite number is spent, and a read at the bound has no allowance left. Differential over a generated grid
        against an exact oracle (fractions.Fraction); the opener and the listing refuse a negative and a NaN budget alike; and a scan allow-list fails on any inline $BudgetMs comparison."""
        cases = []
        for b in self.BUDGET_ORACLE_BUDGETS:
            for e in self.BUDGET_ORACLE_ELAPSED:
                for n in (0.0, 1000.0):
                    cases.append((b, e, n))
        def ps(v: object) -> str:
            if v is None:
                return "$null"
            if isinstance(v, str):
                return "'" + v + "'"
            if math.isnan(v):
                return "[double]::NaN"
            if math.isinf(v):
                return "[double]::PositiveInfinity" if v > 0 else "[double]::NegativeInfinity"
            return "([double]'" + repr(v) + "')"
        rows = "\n".join(f"$r.Add([bool](Test-AttrCudaBudgetSpent -BudgetMs {ps(b)} -ElapsedMs {ps(e)} -NeedMs {ps(n)}))" for b, e, n in cases)
        got = self.snapshot_and_wait(
            "$r = [System.Collections.Generic.List[bool]]::new()\n" + rows + "\n"
            "$o = [ordered]@{ grid = @($r) }\n"
            "$o['unbounded'] = @((Test-AttrCudaBudgetSpent -BudgetMs 0.0 -Unbounded), (Test-AttrCudaBudgetSpent -BudgetMs -1.0 -Unbounded), (Test-AttrCudaBudgetSpent -BudgetMs ([double]::NaN) -Unbounded), (Test-AttrCudaBudgetSpent -BudgetMs 5.0 -Unbounded))\n"
            "$sp = { param($Id, $Ticks) [pscustomobject]@{ state = 'pinned'; win32Error = 0; probe = { 'alive' }; reopen = $null; handle = $null } }\n"
            "foreach ($c in @(@('neg', -5.0), @('nan', [double]::NaN))) {\n"
            "  $p = Open-AttrCudaProcessBaselinePins -Baseline @{ ([int64]600) = [int64[]]@(1) } -OpenPin $sp -Elevated $false -BudgetMs $c[1] -Clock { 0.0 }\n"
            "  $l = Get-AttrCudaProcessTreeSnapshot -BaselineOnly -Processes @((Row 600 4 $t)) -BudgetMs $c[1] -Clock { 0.0 }\n"
            "  $o[$c[0]] = @($p.ok, [string]$p.error, ($null -eq $l)) }\n"
            "$p = Open-AttrCudaProcessBaselinePins -Baseline @{ ([int64]600) = [int64[]]@(1) } -OpenPin $sp -Elevated $false -BudgetMs 4000.0 -Clock { 0.0 }\n"
            "$l = Get-AttrCudaProcessTreeSnapshot -BaselineOnly -Processes @((Row 600 4 $t)) -BudgetMs 4000.0 -Clock { 0.0 }\n"
            "$o['inTime'] = @($p.ok, ($null -ne $l))\n"
            "$o | ConvertTo-Json -Compress -Depth 5", timeout=300)
        want = [self.budget_oracle(b, e, n) for b, e, n in cases]
        mismatches = [(cases[i], got["grid"][i], want[i]) for i in range(len(cases)) if got["grid"][i] != want[i]]
        self.assertEqual(mismatches, [], "the predicate agrees with the exact oracle on every generated case")
        self.assertEqual(got["unbounded"], [True, False, False, False], f"only a budget of 0 is no bound: {got}")
        for case in ("neg", "nan"):
            ok, err, listing_none = got[case]
            self.assertFalse(ok, f"{case}: the opener refuses an unusable bound: {got}")
            self.assertIn("deadline-exceeded", err, f"{case}: {got}")
            self.assertTrue(listing_none, f"{case}: the listing refuses the same bound by the same rule: {got}")
        self.assertEqual(got["inTime"], [True, True], f"control: a usable bound in time pins and lists: {got}")
        text = ARTIFACTS_MODULE.read_text(encoding="utf-8")
        pred_start = text.index("function Test-AttrCudaBudgetSpent")
        pred_end = text.index("\n}\n", pred_start)
        outside = text[:pred_start] + text[pred_end:]
        # r11 (adversary pass 15 advisory A4): the declaration takes the value as given ([object], was [double])
        allowed = ("-BudgetMs $BudgetMs", "[AllowNull()][object]$BudgetMs = 0.0")
        stray = []
        for i, line in enumerate(outside.splitlines(), 1):
            if line.lstrip().startswith("#"):
                continue
            rest = line
            for a in allowed:
                rest = rest.replace(a, "")
            if "$BudgetMs" in rest:
                stray.append((i, line.strip()[:160]))
        self.assertEqual(stray, [], "Test-AttrCudaBudgetSpent is the only reader of $BudgetMs (allow-list: -BudgetMs $BudgetMs, the param declaration)")

    def test_pin_r9_pass14_a2_an_assigned_job_that_cannot_be_read_is_typed_never_the_listing_fallback(self) -> None:
        """r9 (adversary pass 14 A2 on 97351d0a, introduced, major): once AssignSelf succeeds this process stays in the job, but a first list that could not be read returned ok=$false like
        a job that was never entered, so the export fell back to the listing proof (and could emit EXPORT_TIMEOUT/40). It now returns assigned=$true with 'job-assigned-unreadable', and
        the export job reads that as an unconfirmed kill (exit 48), never as the listing fallback."""
        got = self.snapshot_and_wait(
            "$j = Enter-AttrCudaProcessJob -ReadPids { $null }\n"
            "$o = [ordered]@{ bad = @($j.ok, $j.assigned, [string]$j.error, ($null -eq $j.handle)) }\n"
            "$j2 = Enter-AttrCudaProcessJob; $o['good'] = @($j2.ok, $j2.assigned); Close-AttrCudaProcessJob -Job $j2\n"
            "$o | ConvertTo-Json -Compress -Depth 5", timeout=180)
        ok, assigned, err, no_handle = got["bad"]
        self.assertFalse(ok, got)
        self.assertTrue(assigned, f"the process is in the job once AssignSelf succeeded: {got}")
        self.assertTrue(err.startswith("job-assigned-unreadable"), got)
        self.assertTrue(no_handle, got)
        self.assertEqual(got["good"], [True, True], got)
        job = (ROOT / "tools" / "profiling" / "bachelor" / "export-stage-job.ps1").read_text(encoding="utf-8")
        self.assertIn("if (-not $exportInJob -and -not $exportJobAssigned) { $exportTree =", job, "an assigned job never takes the listing record")
        self.assertIn("error = 'job-assigned-unreadable'", job, "an assigned job that cannot be read is an unconfirmed kill")

    def test_pin_r9_pass14_a3_a_throw_after_the_native_open_disposes_the_handle(self) -> None:
        """r9 (adversary pass 14 A3 on 97351d0a, introduced, major): in the native opener a throw after Open (GetNewClosure, a conversion) and before the record is emitted left the acquired
        handle undisposed (it had not reached the cleanup list). Everything after the open now runs in a try whose catch disposes the handle and rethrows (the set is then refused)."""
        text = ARTIFACTS_MODULE.read_text(encoding="utf-8")
        opener = text[text.index("function Open-AttrCudaProcessBaselinePins"):text.index("function Close-AttrCudaProcessBaselinePins")]
        native = opener[opener.index("$OpenPin = {"):opener.index("foreach ($bk in $Baseline.PSBase.Keys)")]
        after_open = native[native.index("$pinH = [AttrCudaWin32.ProcessPinNative8]::Open("):]
        self.assertTrue(after_open.splitlines()[1].strip().startswith("try {"), f"the statement after the open starts the guarded block: {after_open.splitlines()[1]}")
        self.assertIn("} catch { if ($null -ne $pinH) { try { $pinH.Dispose() } catch { } }; throw }", after_open, "a throw before the record is emitted disposes the handle")
        got = self.snapshot_and_wait(
            "$o = [ordered]@{}\n"
            # control: the guarded block changes nothing on the success path (a real open of this process through the native opener)
            "$p = Open-AttrCudaProcessBaselinePins -Baseline @{ ([int64]$PID) = [int64[]]@((Get-Process -Id $PID).StartTime.ToUniversalTime().Ticks) } -Elevated $false\n"
            "$o['control'] = @($p.ok, $p.census['pinned'] + $p.census['mismatch']); Close-AttrCudaProcessBaselinePins -Pins $p\n"
            "$o | ConvertTo-Json -Compress -Depth 5", timeout=180)
        self.assertTrue(got["control"][0], f"control: the native opener pins this process: {got}")

    def test_pin_r10_pass13_a5_a7_pass14_a8_sid_parse_bound_equality_and_closed_pin_set(self) -> None:
        """r10 (adversary pass 13 A5, pass 13 A7 = pass 14 A4, pass 14 A8 on 97351d0a).
        A5: the token SID was compared as a raw string, so a malformed SID still produced a boolean elevated, and a SYSTEM SID spelled another way ('s-1-5-18') read as not SYSTEM. The SID is
        now parsed (SecurityIdentifier) inside the token try: a malformed one leaves elevated unknown ($null), and the parsed form is what is compared.
        A7: VenueChain judged the early tree record and the root's exit late only when the clock read PAST the bound (-gt); a read at exactly the bound has no allowance left (-ge), as everywhere else.
        A8: Wait-AttrCudaProcessTreeGone accepted a snapshot whose pin set was closed (or not ok) and went on to scan; such a set is no proof, so the tree is unknown before any scan."""
        got = self.snapshot_and_wait(
            "$o = [ordered]@{}\n"
            "foreach ($c in @(@('bad', 'not-a-sid'), @('user', 'S-1-5-21-1-2-3-1001'), @('system', 'S-1-5-18'), @('systemLower', 's-1-5-18'))) {\n"
            "  $p = Open-AttrCudaProcessBaselinePins -Baseline @{ ([int64]4) = [int64[]]@(1) } -TokenFacts @{ sid = $c[1]; admin = $false; privileges = [string[]]@('SeChangeNotifyPrivilege') }\n"
            "  $o[$c[0]] = @($p.ok, $(if ($null -eq $p.elevated) { 'null' } else { [string]$p.elevated })) }\n"
            "foreach ($c in @(@('closed', $true, $true), @('notOk', $false, $false), @('open', $false, $true))) {\n"
            "  $snap = [pscustomobject]@{ ok = $true; rootProcessId = [int64]700; rootCreationTicks = [int64]5; rootSessionId = 1; members = @(); others = @{}; baseline = @{}; pins = [pscustomobject]@{ ok = $c[2]; closed = $c[1]; pins = @{}; census = @{} }; error = $null }\n"
            "  $global:scans = 0; $w = Wait-AttrCudaProcessTreeGone -Snapshot $snap -WaitMs 3000 -Scan { $global:scans++; @() }\n"
            "  $o[$c[0]] = @($w.confirmed, [string]$w.error, $global:scans) }\n"
            "$o | ConvertTo-Json -Compress -Depth 5", timeout=180)
        self.assertEqual(got["bad"], [True, "null"], f"A5: a malformed SID leaves the token unknown: {got}")
        self.assertEqual(got["user"], [True, "False"], f"control: a standard user SID: {got}")
        self.assertEqual(got["system"], [True, "True"], f"control: the SYSTEM SID: {got}")
        self.assertEqual(got["systemLower"], [True, "True"], f"A5: the parsed SID is compared, so SYSTEM spelled in lower case is SYSTEM: {got}")
        for case in ("closed", "notOk"):
            confirmed, err, scans = got[case]
            self.assertFalse(confirmed, f"A8 {case}: {got}")
            self.assertEqual(err, "tree-unknown: unreadable snapshot identity", f"A8 {case}: a closed or not-ok pin set is no proof: {got}")
            self.assertEqual(scans, 0, f"A8 {case}: nothing is scanned: {got}")
        self.assertGreaterEqual(got["open"][2], 1, f"control: an open, ok pin set is scanned: {got}")
        text = (DV / "VenueChain.psm1").read_text(encoding="utf-8")
        call = text[text.index("function Invoke-VenueBoundedProcess"):text.index("function Get-VenueDriverScriptMissing")]
        self.assertIn("if ($censusClock.Elapsed.TotalMilliseconds -ge $TimeoutSec * 1000.0) { $tree = $null }", call, "A7: an early record read at the bound is late")
        self.assertIn("$timedOut = (-not $exited) -or ($censusClock.Elapsed.TotalMilliseconds -ge $TimeoutSec * 1000.0)", call, "A7: a root seen exiting at the bound timed out")
        self.assertNotIn("$censusClock.Elapsed.TotalMilliseconds -gt $TimeoutSec", call, "A7: no comparison of the call clock admits a read at the bound")

    def test_pin_r11_a1_the_30s_cache_clock_starts_before_the_listing(self) -> None:
        """r11 (adversary pass 15 A1 on 5f2be8bb, introduced, major): the 30 s cache clock started AFTER the listing and the pin set, so time spent listing and pinning was not counted
        as age. A 10 s call whose listing ended at 1 s and whose pins ended at 3 s let a 4 s call at 31.5 s reuse a 30.5 s old listing. The clock now starts before the listing. The
        listing stub starts its own stopwatch when it is called and the pin stub then spends 1.5 s: the cache clock must be at least as old as the listing's stopwatch."""
        module = DV / "VenueChain.psm1"
        proc = run_pwsh(["-Command",
            "$ErrorActionPreference = 'Stop'\n"
            f"$m = Import-Module '{module}' -Force -DisableNameChecking -PassThru\n"
            "$exe = (Get-Process -Id $PID).Path; $global:fakeMs = 0.0; $global:listAt = $null\n"
            "& $m { function script:New-VenueBoundedClock { $c = [pscustomobject]@{}; Add-Member -InputObject $c -MemberType ScriptProperty -Name Elapsed -Value { [pscustomobject]@{ TotalMilliseconds = [double]$global:fakeMs } }; $c }\n"
            "  function script:Get-AttrCudaProcessTreeSnapshot { param($RootProcessId, $OperationTimeoutSec, $Baseline, $Pins, [double]$BudgetMs, $Clock, [switch]$BaselineOnly) if ($BaselineOnly) { $global:listAt = [Diagnostics.Stopwatch]::StartNew(); return @{ ([int64]600) = [int64[]]@(1) } }; $null }\n"
            "  function script:Start-VenuePinNativeCompile { }\n"
            "  function script:Open-AttrCudaProcessBaselinePins { [Threading.Thread]::Sleep(1500); [pscustomobject]@{ ok = $true; error = $null; closed = $false; pins = @{}; census = @{}; elevated = $false } } }\n"
            "& $m { $script:VenueBaselineClock = $null; $script:VenueBaselineRepin = $false }\n"
            "$null = Invoke-VenueBoundedProcess -FilePath $exe -ArgumentList @('-NoProfile', '-Command', 'exit 0') -TimeoutSec 5\n"
            "$listMs = $global:listAt.Elapsed.TotalMilliseconds; $cacheMs = (& $m { $script:VenueBaselineClock.Elapsed.TotalMilliseconds })\n"
            "[ordered]@{ listMs = $listMs; cacheMs = $cacheMs } | ConvertTo-Json -Compress"], timeout=180)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        got = json.loads(proc.stdout.strip().splitlines()[-1])
        self.assertGreaterEqual(got["cacheMs"], got["listMs"], f"A1: the cache clock counts the listing and pinning time as age: {got}")
        text = module.read_text(encoding="utf-8")
        call = text[text.index("function Invoke-VenueBoundedProcess"):text.index("function Get-VenueDriverScriptMissing")]
        refresh = call[:call.index("} elseif ($TimeoutSec -lt 5")]
        self.assertLess(refresh.index("$listingClock = [Diagnostics.Stopwatch]::StartNew()"), refresh.index("Get-AttrCudaProcessTreeSnapshot -BaselineOnly"),
                        "A1: the cache clock starts before the listing")
        self.assertIn("$script:VenueBaselineClock = $listingClock", refresh)

    def test_pin_r11_advisories_a4_a5_a6_null_budget_kernel_duplicate_and_one_dispose(self) -> None:
        """r11 (adversary pass 15 advisories on 5f2be8bb, introduced, minor, in this card's scope).
        A4: -BudgetMs was a [double], so an explicit $null, '' or ' ' bound to 0.0 before the predicate saw it and the opener ran unbounded. It is now passed to Test-AttrCudaBudgetSpent
        as given: only a numeric zero (or no -BudgetMs at all) is unbounded, anything else that is not one finite number is spent.
        A5: two baseline keys that name one kernel pid (4 and '4', 0 and '0') both took the kernel branch before the duplicate check, so the set read ok with census.kernel=2. The
        duplicate check now runs first, for every pid.
        A6: a handle disposed by the gone, mismatch or unverified branch stayed on the cleanup list, so a later throw disposed it a second time. It leaves the list when it is disposed."""
        got = self.snapshot_and_wait(
            "$o = [ordered]@{}; $global:opens = 0\n"
            "$count = { param($Id, $Ticks) $global:opens++; [pscustomobject]@{ state = 'refused'; win32Error = 5; probe = $null; reopen = $null; handle = $null } }\n"
            "foreach ($c in @(@('null', $null), @('empty', ''), @('space', ' '))) { $global:opens = 0\n"
            "  $r = Open-AttrCudaProcessBaselinePins -Baseline @{ 600 = [int64[]]@(1) } -BudgetMs $c[1] -OpenPin $count -Elevated $false\n"
            "  $o[$c[0]] = @($r.ok, [string]$r.error, $global:opens) }\n"
            "$global:opens = 0; $r = Open-AttrCudaProcessBaselinePins -Baseline @{ 600 = [int64[]]@(1) } -BudgetMs 0 -OpenPin $count -Elevated $false; $o['zero'] = @($r.ok, $global:opens)\n"
            "$global:opens = 0; $r = Open-AttrCudaProcessBaselinePins -Baseline @{ 600 = [int64[]]@(1) } -OpenPin $count -Elevated $false; $o['unbounded'] = @($r.ok, $global:opens)\n"
            "foreach ($c in @(@('dup4', 4, '4'), @('dup0', 0, '0'))) { $bl = @{}; $bl[$c[1]] = [int64[]]@(1); $bl[$c[2]] = [int64[]]@(2)\n"
            "  $r = Open-AttrCudaProcessBaselinePins -Baseline $bl -Elevated $false; $o[$c[0]] = @($r.ok, [string]$r.error) }\n"
            "$r = Open-AttrCudaProcessBaselinePins -Baseline @{ 4 = [int64[]]@(1); 0 = [int64[]]@(1) } -Elevated $false; $o['kernelControl'] = @($r.ok, $r.census['kernel'])\n"
            "foreach ($st in @('gone', 'mismatch', 'unverified')) { $global:disposed = 0; $global:calls = 0\n"
            "  $h = [pscustomobject]@{}; $h | Add-Member -MemberType ScriptMethod -Name Dispose -Value { $global:disposed++ }\n"
            "  $seam = { param($Id, $Ticks) $global:calls++; if ($global:calls -eq 2) { throw 'second open blew up' }; [pscustomobject]@{ state = $st; win32Error = 0; probe = $null; reopen = $null; handle = $h } }.GetNewClosure()\n"
            "  $bl = [hashtable]::new(); $bl[[int64]600] = [int64[]]@(1); $bl[[int64]601] = [int64[]]@(1)\n"
            "  $global:disposed = 0; $global:calls = 0; $r = Open-AttrCudaProcessBaselinePins -Baseline $bl -OpenPin $seam -Elevated $false\n"
            "  $o[$st] = @($r.ok, $global:disposed) }\n"
            "$o | ConvertTo-Json -Compress -Depth 5", timeout=180)
        for case in ("null", "empty", "space"):
            self.assertEqual(got[case], [False, "pin-open-failed: deadline-exceeded", 0], f"A4 {case}: an explicit -BudgetMs that is not a number is spent, nothing is opened: {got}")
        self.assertEqual(got["zero"], [True, 1], f"control: a numeric zero is unbounded: {got}")
        self.assertEqual(got["unbounded"], [True, 1], f"control: no -BudgetMs is unbounded: {got}")
        for case in ("dup4", "dup0"):
            self.assertFalse(got[case][0], f"A5 {case}: two keys naming one kernel pid are refused: {got}")
            self.assertTrue(got[case][1].startswith("pin-open-failed: duplicate baseline pid="), f"A5 {case}: {got}")
        self.assertEqual(got["kernelControl"], [True, 2], f"control: the two kernel pids, once each: {got}")
        for st in ("gone", "mismatch", "unverified"):
            self.assertEqual(got[st], [False, 1], f"A6 {st}: the handle the branch disposed is disposed once, not again by the catch: {got}")

    def test_pin_r11_pass16_a1_the_token_reads_check_the_bound_inside_the_native_call(self) -> None:
        """r11 (adversary pass 16 A1 on 036c12cb, introduced, major; siblings :5379 GetCurrent and :5384 IsInRole): the opener read the token through managed calls (WindowsIdentity::GetCurrent,
        .User, WindowsPrincipal.IsInRole) behind a PowerShell guard, so the managed gap let a token read start past the bound with no check inside it. The three facts are now read by the
        pin native (UserSid, AdminMember, PrivilegeNames), each taking the caller's spent check and reading it right before every native call (OpenProcessToken, GetTokenInformation,
        CheckTokenMembership). Spent (or no check at all) reads nothing: UserSid and PrivilegeNames answer null, AdminMember -1. In time they answer what the managed reads answered."""
        got = self.snapshot_and_wait(
            "$null = Open-AttrCudaProcessBaselinePins -Baseline @{ ([int64]4) = [int64[]]@(1) } -Elevated $false\n"
            "$t5 = 'AttrCudaWin32.ProcessPinNative8' -as [type]; $id = [Security.Principal.WindowsIdentity]::GetCurrent()\n"
            "$o = [ordered]@{ hasSid = ($null -ne $t5.GetMethod('UserSid')); hasAdmin = ($null -ne $t5.GetMethod('AdminMember')); hasPrivs = ($null -ne $t5.GetMethod('PrivilegeNames')) }\n"
            "if ($o.hasSid -and $o.hasAdmin -and $o.hasPrivs) {\n"
            "  $o['sidNull'] = ($null -eq $t5::UserSid($null)); $o['adminNull'] = $t5::AdminMember($null); $o['privsNull'] = ($null -eq $t5::PrivilegeNames($null))\n"
            "  $global:c = 0; $o['sidSpent'] = @(($null -eq $t5::UserSid([Func[bool]]{ $global:c++; $true })), $global:c)\n"
            "  $global:c = 0; $o['adminSpent'] = @($t5::AdminMember([Func[bool]]{ $global:c++; $true }), $global:c)\n"
            "  $global:c = 0; $o['privsSpent'] = @(($null -eq $t5::PrivilegeNames([Func[bool]]{ $global:c++; $true })), $global:c)\n"
            "  $o['sidInTime'] = ([string]$t5::UserSid([Func[bool]]{ $false }) -ceq [string]$id.User.Value)\n"
            "  $adm = [bool]([Security.Principal.WindowsPrincipal]::new($id)).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)\n"
            "  $o['adminInTime'] = ($t5::AdminMember([Func[bool]]{ $false }) -eq $(if ($adm) { 1 } else { 0 }))\n"
            "  $pv = $t5::PrivilegeNames([Func[bool]]{ $false }); $o['privsInTime'] = (($pv -is [array]) -and $pv.Count -gt 0) }\n"
            "$o | ConvertTo-Json -Compress -Depth 5", timeout=180)
        self.assertTrue(got["hasSid"] and got["hasAdmin"] and got["hasPrivs"], f"the token facts are read by the pin native: {got}")
        self.assertEqual([got["sidNull"], got["adminNull"], got["privsNull"]], [True, -1, True], f"no spent check at all reads nothing: {got}")
        self.assertEqual(got["sidSpent"], [True, 1], f"a check that reads spent starts no token read: {got}")
        self.assertEqual(got["adminSpent"], [-1, 1], f"a check that reads spent starts no membership read: {got}")
        self.assertEqual(got["privsSpent"], [True, 1], f"a check that reads spent opens no token: {got}")
        self.assertTrue(got["sidInTime"] and got["adminInTime"] and got["privsInTime"], f"control: in time the facts match the managed reads: {got}")
        text = ARTIFACTS_MODULE.read_text(encoding="utf-8")
        opener = text[text.index("function Open-AttrCudaProcessBaselinePins"):text.index("function Close-AttrCudaProcessBaselinePins")]
        code = "\n".join(line for line in opener.splitlines() if not line.lstrip().startswith("#"))
        for managed in ("WindowsIdentity]::GetCurrent()", "$tokenId.User", ".IsInRole("):
            self.assertNotIn(managed, code, f"the opener makes no managed token read ({managed})")
        for call in ("[AttrCudaWin32.ProcessPinNative8]::UserSid([Func[bool]]$pinBudgetSpent)", "[AttrCudaWin32.ProcessPinNative8]::AdminMember([Func[bool]]$pinBudgetSpent)",
                     "[AttrCudaWin32.ProcessPinNative8]::PrivilegeNames([Func[bool]]$pinBudgetSpent)"):
            self.assertIn(call, code)

    def test_pin_r11_pass17_a1_every_token_helper_native_call_follows_a_spent_check(self) -> None:
        """r11 (adversary pass 17 A1 on bfeb6c69, introduced, major): AdminMember read its spent check, then allocated the SID buffer and called CreateWellKnownSid with no check between, so
        an allocation that crossed the bound still started the call. Property over every native call of the token helpers (OwnToken, UserSid, AdminMember): the statement right before it
        is a spent check (releases in finally blocks are not reads)."""
        text = ARTIFACTS_MODULE.read_text(encoding="utf-8")
        start = text.index("'private static IntPtr OwnToken(Func<bool> spent) {',")
        end = text.index("'public static string[] PrivilegeNames(Func<bool> spent) {',")
        lines = [ln.strip() for ln in text[start:end].splitlines() if ln.strip()]
        calls = ("OpenProcessToken(", "GetTokenInformation(", "ConvertSidToStringSidW(", "CreateWellKnownSid(", "CheckTokenMembership(")
        seen = 0
        for i, line in enumerate(lines):
            if any(c in line for c in calls):
                seen += 1
                self.assertRegex(lines[i - 1], SPENT_GUARD, f"the statement before {line!r} is a spent check (was {lines[i - 1]!r})")
        self.assertEqual(seen, 6, f"every native read of the token helpers is checked: {seen}")

    @staticmethod
    def _native_type_sources(texts: dict | None = None) -> dict:
        """r12: the C# of every native type the export kill compiles, by type name -> (repo path, list of C# lines). The AttrCudaWin32 member definitions are single-quoted PowerShell
        lines (PowerShell comment lines between them are dropped); VenueChain's job type is a here-string. `texts` maps a repo path to its text (a historical revision); default: the tree."""
        artifacts, venue = "tools/profiling/bachelor/AttrCudaArtifacts.psm1", "tools/profiling/dual-venue/VenueChain.psm1"
        if texts is None:
            texts = {p: (ROOT / p).read_text(encoding="utf-8") for p in (artifacts, venue)}
        out: dict = {}
        for m in re.finditer(r"Add-Type -Namespace AttrCudaWin32 -Name (\w+) -ErrorAction Stop -MemberDefinition \(@\((.*?)\) -join", texts.get(artifacts) or "", re.S):
            lines = []
            for raw in m.group(2).splitlines():
                s = raw.strip()
                if not s or s.startswith("#"):
                    continue
                s = s.rstrip(",").strip()
                if s.startswith("'") and s.endswith("'"):
                    s = s[1:-1].replace("''", "'")
                lines.append(" ".join(s.split()))
            out[m.group(1)] = (artifacts, lines)
        vm = re.search(r"\$script:VenueBoundedJobSource = @'\r?\n(.*?)\r?\n'@", texts.get(venue) or "", re.S)
        if vm:
            cm = re.search(r"public static class (\w+)", vm.group(1))
            if cm:
                out[cm.group(1)] = (venue, [" ".join(s.split()) for s in vm.group(1).splitlines() if s.strip()])
        return out

    @staticmethod
    def _bounded_native_call_violations(lines: list) -> tuple:
        """r12: every call of a DllImport extern (releases excepted) inside a method that takes the caller's `Func<bool> spent` must (1) come right after a line that reads spent() and
        (2) evaluate no call in its own argument list (an argument call runs AFTER the check, so it can carry the native read past the bound). Returns (violations, calls checked)."""
        externs = set(re.findall(r"extern [\w\[\]<>.?]+ (\w+)\(", "\n".join(lines))) - {"CloseHandle", "LocalFree"}
        violations, seen, method, bounded = [], 0, "?", False
        for i, ln in enumerate(lines):
            if "extern " in ln:
                continue
            mh = re.search(r"(?:public|private) static [^=;]*?\b(\w+)\(([^)]*)\)\s*\{", ln)
            if mh:
                method, bounded = mh.group(1), "Func<bool> spent" in mh.group(2)
            if not bounded:
                continue
            for name in sorted(externs):
                for cm in re.finditer(rf"\b{name}\(", ln):
                    seen += 1
                    depth, j = 0, cm.end() - 1
                    while j < len(ln):
                        depth += {"(": 1, ")": -1}.get(ln[j], 0)
                        if depth == 0:
                            break
                        j += 1
                    args = ln[cm.end():j]
                    if re.search(r"[A-Za-z_][\w.]*\s*\(", args):
                        violations.append(f"{method}: {name} evaluates a call in its arguments after the check: ({args})")
                    if i == 0 or not SPENT_GUARD.search(lines[i - 1]) or (mh and mh.start() < cm.start()):
                        violations.append(f"{method}: the statement before {name} is not a spent check: {lines[i - 1] if i else ''!r}")
        return violations, seen

    def test_r12_pass18_a1_no_bounded_native_call_evaluates_a_call_after_its_spent_check(self) -> None:
        """r12 (adversary pass 18 A1 on 93df437d, introduced, major; siblings AttrCudaArtifacts.psm1 :5162 :5176 :5196 and VenueChain.psm1 :2646 :2718): OwnToken read its spent check
        and then called OpenProcessToken(GetCurrentProcess(), ...): C# evaluates the argument GetCurrentProcess() first, so a check that read 3999.9 ms let the token open start at 4000.1 ms
        with no check between. UserSid's ConvertSidToStringSidW(Marshal.ReadIntPtr(buf, 0), ...) is the same shape, and VenueChain's MlvVenueBoundedJob.Active took no check at all
        (QueryInformationJobObject(..., Marshal.SizeOf(...), ...) after the PowerShell guard). Property over EVERY native type the export kill compiles: each extern call of a method that
        takes the caller's spent check comes right after a spent() read and evaluates no call in its arguments, and the venue job's Active takes that check."""
        sources = self._native_type_sources()
        pin = [n for n in sources if n.startswith("ProcessPinNative")]
        job = [n for n in sources if n.startswith("ProcessJobNative")]
        venue = [n for n in sources if n.startswith("MlvVenueBoundedJob")]
        self.assertEqual((len(pin), len(job), len(venue)), (1, 1, 1), f"one pin, one job and one venue job type are compiled: {sorted(sources)}")
        everything = []
        for name, minimum in ((pin[0], 12), (job[0], 2), (venue[0], 1)):
            bad, seen = self._bounded_native_call_violations(sources[name][1])
            everything += [f"{name}.{b}" for b in bad]
            self.assertGreaterEqual(seen, minimum, f"{name}: every bounded native read is found ({seen} of at least {minimum}); a venue Active with no spent check counts none")
        self.assertEqual(everything, [], "a native read starts after the bound")
        active = [ln for ln in sources[venue[0]][1] if re.search(r"public static long Active\(", ln)]
        self.assertTrue(active and "Func<bool> spent" in active[0], f"the venue job's Active takes the caller's spent check: {active}")
        # the oracle rows: the cited shapes are refused by the checker, and the fixed shapes pass
        for shape in (["private static IntPtr OwnToken(Func<bool> spent) {", "if (spent()) { return IntPtr.Zero; }", "if (!OpenProcessToken(GetCurrentProcess(), 8u, out t)) { return IntPtr.Zero; }"],
                      ["public static string UserSid(Func<bool> spent) {", "if (spent()) { return null; }", "if (!ConvertSidToStringSidW(Marshal.ReadIntPtr(buf, 0), out text)) { return null; }"],
                      ["public static long Active(IntPtr job, Func<bool> spent) {", "Accounting a;", "if (!QueryInformationJobObject(job, 1, out a, size, IntPtr.Zero)) { return -1; }"]):
            decl = ["[DllImport(\"x.dll\")] private static extern bool OpenProcessToken(IntPtr p, uint a, out IntPtr t);", "[DllImport(\"x.dll\")] private static extern IntPtr GetCurrentProcess();",
                    "[DllImport(\"x.dll\")] private static extern bool ConvertSidToStringSidW(IntPtr s, out IntPtr t);", "[DllImport(\"x.dll\")] static extern bool QueryInformationJobObject(IntPtr j, int c, out Accounting a, int l, IntPtr r);"]
            self.assertNotEqual(self._bounded_native_call_violations(decl + shape)[0], [], f"the checker refuses the cited shape: {shape}")
        fixed = ["[DllImport(\"x.dll\")] private static extern bool OpenProcessToken(IntPtr p, uint a, out IntPtr t);", "private static IntPtr OwnToken(Func<bool> spent) {",
                 "IntPtr me = new IntPtr(-1);", "if (spent()) { return IntPtr.Zero; }", "if (!OpenProcessToken(me, 8u, out t)) { return IntPtr.Zero; }"]
        self.assertEqual(self._bounded_native_call_violations(fixed), ([], 1), "control: a call right after the check with plain arguments passes")

    def test_r12_pass18_a3_timing_sweep_the_venue_job_query_never_starts_past_the_bound(self) -> None:
        """r12 (adversary pass 18 A3 = A1 sibling VenueChain.psm1 :2646 :2718): Wait-VenueBoundedJobEmpty read its clock in PowerShell and then called Active, which queried the job with no
        check of its own, so a guard read at 99.8 ms let the query start at 100.2 ms. Sweep (fake clock, no sleep): the guard read g in {0, 50, 99.8} and the next read s (the one Active
        makes, right before QueryInformationJobObject) from 0 to 200 ms in 5 ms steps against a 100 ms bound, on an empty real job whose query is hooked to count. A query starts iff
        s < 100, and the wait confirms iff s < 100. The hook wraps the extern call itself, so the sweep runs unchanged on the code before the fix (which queries at every point)."""
        venue = ROOT / "tools" / "profiling" / "dual-venue" / "VenueChain.psm1"
        script = (
            "$ErrorActionPreference = 'Stop'\n"
            f"$m = Import-Module '{str(venue).replace(chr(39), chr(39) * 2)}' -Force -DisableNameChecking -PassThru\n"
            "$src = & $m { $script:VenueBoundedJobSource }\n"
            "$call = 'if (!QueryInformationJobObject(job, 1, out a,'\n"
            "$create = 'public static IntPtr Create()'\n"
            "if (-not $src.Contains($call) -or -not $src.Contains($create)) { throw 'SEAM_ANCHOR_MISSING' }\n"
            "$hook = 'public static Func<long> Hook; static bool HookedQuery(IntPtr job, int c, out Accounting a, int l, IntPtr r) { if (Hook != null) { Hook(); } return QueryInformationJobObject(job, c, out a, l, r); } '\n"
            "Add-Type -TypeDefinition $src.Replace($call, 'if (!HookedQuery(job, 1, out a,').Replace($create, $hook + $create)\n"
            "$type = ([regex]::Match($src, 'public static class (\\w+)')).Groups[1].Value -as [type]\n"
            "$global:q = 0; $type::Hook = [Func[long]]{ $global:q++; 0 }\n"
            "$job = $type::Create(); $rows = [Collections.Generic.List[object]]::new()\n"
            # r13 (adversary pass 20 A1 sibling): Active's spent check keeps the 100 ms dispatch margin, so the bound is 300 ms here and a query starts iff s + 100 < 300
            "foreach ($g in 0.0, 150.0, 299.8) { for ($s = 0.0; $s -le 400.0; $s += 10.0) {\n"
            "  $global:q = 0; $global:n = 0; $global:g = $g; $global:s = $s\n"
            "  $clock = { $global:n++; if ($global:n -eq 1) { $global:g } else { $global:s } }\n"
            "  $r = & $m { param($j, $c) Wait-VenueBoundedJobEmpty -Job $j -Clock $c -BoundMs 300 } $job $clock\n"
            "  $rows.Add(@($g, $s, $global:q, [bool]$r)) } }\n"
            "$type::Close($job)\n"
            "ConvertTo-Json -Compress -Depth 4 -InputObject @($rows)\n")
        p = run_pwsh(["-Command", script], timeout=180)
        self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
        rows = json.loads(p.stdout.strip().splitlines()[-1])
        self.assertEqual(len(rows), 3 * 41, f"every sweep point ran: {len(rows)}")
        late = [r for r in rows if r[1] >= 300.0 and r[2] != 0]
        self.assertEqual(late, [], "a job query started with the clock at or past the 300 ms bound (g, s, queries, confirmed)")
        inside = lambda r: 300.0 - r[1] >= self.DISPATCH_MARGIN_MS
        wrong = [r for r in rows if (r[2] == 1) != inside(r) or r[3] != inside(r)]
        self.assertEqual(wrong, [], "one query runs and the empty job confirms iff Active's read leaves the 100 ms dispatch margin; otherwise none runs and nothing is confirmed")

    def test_r12_pass18_a2_a_native_type_name_never_carries_two_definitions(self) -> None:
        """r12 (adversary pass 18 A2 on 93df437d, introduced, major; siblings AttrCudaArtifacts.psm1 :5421 :5435 :5437 :5442, VenueChain.psm1 :2704): bfeb6c69 and 93df437d changed the
        ProcessPinNative5 definition (token natives, then AdminMember's second check) and kept its name. Initialize returns once a type of that name is loaded, so a host that loaded the
        bfeb6c69 module first keeps the AdminMember with no check after its allocation. Property over every native type the export kill compiles and every commit since its name first
        appeared: the definition under the current name is the one it had then (a changed definition takes a new name). Skipped without full history (a shallow clone)."""
        if shutil.which("git") is None:
            self.skipTest("git is not on PATH")
        git = lambda *a: subprocess.run(["git", "-C", str(ROOT), *a], capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=120)
        if git("rev-parse", "--is-shallow-repository").stdout.strip() != "false":
            self.skipTest("a shallow clone has no history to compare")
        stale = []
        current = self._native_type_sources()
        self.assertGreaterEqual(len(current), 3, f"the pin, job and venue job types are found: {sorted(current)}")
        for name, (rel, lines) in sorted(current.items()):
            decl = f"-Name {name} -ErrorAction" if rel.endswith("AttrCudaArtifacts.psm1") else f"public static class {name} "
            intro = [s for s in git("log", "--format=%H", f"-G{re.escape(decl)}", "--", rel).stdout.split() if s]
            if not intro:
                continue   # a name new in this tree: no earlier definition to differ from
            revs = git("rev-list", f"{intro[-1]}^..HEAD", "--", rel)
            shas = revs.stdout.split() if revs.returncode == 0 else [intro[-1]]
            for sha in shas:
                old = git("show", f"{sha}:{rel}")
                if old.returncode != 0:
                    continue
                then = self._native_type_sources({rel: old.stdout}).get(name)
                if then is not None and then[1] != lines:
                    stale.append(f"{name} differs from its definition at {sha[:9]}")
                    break
        self.assertEqual(stale, [], "a changed native definition kept its type name: a host that loaded the older module keeps the older code")

    # r13 (adversary pass 19 A1 and A2 on 8322b174): the PowerShell work between a dispatch guard's clock sample and the dispatch itself (validating the guard's answer, binding the next
    # call, building the record, evaluating BeginInvoke or Get-CimInstance's arguments) runs on no clock, so a guard that reads the time strictly inside the bound is not enough. Each
    # guard now reserves a 100 ms dispatch margin (the margin Wait-AttrCudaProcessTreeGone already keeps for its scans): it dispatches only while the bound less the sample still holds the
    # margin (plus, for a CIM query, its own timeout). Only a thread suspended for 100 ms or more between the sample and the dispatch can still start one late.
    DISPATCH_MARGIN_MS = 100.0

    def test_r13_pass19_a1_timing_sweep_no_background_compile_is_dispatched_inside_the_dispatch_margin(self) -> None:
        """r13 (adversary pass 19 A1 on 8322b174, introduced, major; sibling VenueChain.psm1 :2717): a bounded call's -InTime read 4999.9 ms against a 5000 ms bound, and the
        validation of the answer plus the record construction carried BeginInvoke to 5000.2 ms. The sweep runs the call's own $callInTime (taken from the source of
        Invoke-VenueBoundedProcess, so it runs unchanged on the code before the fix) against a fake clock: the guard's sample e from 4800 to 5000 ms in 5 ms steps, and every later
        read e + d for a drift d in {0, 0.3, 50, 99.9} ms (the unclocked work up to the dispatch), for BOTH compiles (job and pin; their bodies are stubbed so nothing compiles).
        A compile is dispatched iff e + 100 < 5000, so no dispatch happens at e + d >= 5000 for any drift under the margin."""
        module = DV / "VenueChain.psm1"
        text = module.read_text(encoding="utf-8")
        call = text[text.index("function Invoke-VenueBoundedProcess"):text.index("function Get-VenueDriverScriptMissing")]
        m = re.search(r"\$callInTime = \{(.*?)\}\.GetNewClosure\(\)", call)
        self.assertIsNotNone(m, "Invoke-VenueBoundedProcess builds its compile guard $callInTime")
        guard = m.group(1).replace("'", "''")
        script = (
            "$ErrorActionPreference = 'Stop'\n"
            f"$m = Import-Module '{str(module).replace(chr(39), chr(39) * 2)}' -Force -DisableNameChecking -PassThru\n"
            f"$guardText = '{guard}'\n"
            "$rows = & $m { param($guardText)\n"
            "  $script:VenueBoundedJobCompileScript = 'param($s) 1'\n"
            "  function script:Initialize-AttrCudaProcessPinNative { 1 }\n"
            "  $out = [Collections.Generic.List[object]]::new()\n"
            "  foreach ($d in 0.0, 0.3, 50.0, 99.9) { for ($e = 4800.0; $e -le 5000.0; $e += 5.0) {\n"
            "    foreach ($rec in @($script:VenueBoundedJobCompile, $script:VenuePinNativeCompile)) { if ($null -ne $rec -and $rec -ne $false) { try { [void]$rec.ps.EndInvoke($rec.async) } catch { }; $rec.ps.Dispose() } }\n"
            "    $script:VenueBoundedJobCompile = $null; $script:VenuePinNativeCompile = $null\n"
            "    $global:n = 0; $global:e = $e; $global:d = $d\n"
            "    $callMs = { $global:n++; if ($global:n -eq 1) { $global:e } else { $global:e + $global:d } }\n"
            "    $TimeoutSec = 5\n"
            "    $callInTime = ([scriptblock]::Create($guardText)).GetNewClosure()\n"
            "    $null = Start-VenueBoundedJobCompile -InTime $callInTime\n"
            "    $global:n = 0\n"
            "    Start-VenuePinNativeCompile -InTime $callInTime\n"
            "    $out.Add(@($e, $d, ($null -ne $script:VenueBoundedJobCompile -and $script:VenueBoundedJobCompile -ne $false), ($null -ne $script:VenuePinNativeCompile -and $script:VenuePinNativeCompile -ne $false))) } }\n"
            "  foreach ($rec in @($script:VenueBoundedJobCompile, $script:VenuePinNativeCompile)) { if ($null -ne $rec -and $rec -ne $false) { try { [void]$rec.ps.EndInvoke($rec.async) } catch { }; $rec.ps.Dispose() } }\n"
            "  $script:VenueBoundedJobCompile = $null; $script:VenuePinNativeCompile = $null\n"
            "  , $out.ToArray() } $guardText\n"
            "ConvertTo-Json -Compress -Depth 4 -InputObject @($rows)\n")
        p = run_pwsh(["-Command", script], timeout=300)
        self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
        rows = json.loads(p.stdout.strip().splitlines()[-1])
        self.assertEqual(len(rows), 4 * 41, f"every sweep point ran: {len(rows)}")
        late = [r for r in rows if (r[2] or r[3]) and r[0] + r[1] >= 5000.0]
        self.assertEqual(late, [], "a background compile was dispatched with the clock at or past the 5000 ms bound (e, d, job, pin)")
        wrong = [r for r in rows if r[2] != (r[0] + self.DISPATCH_MARGIN_MS < 5000.0) or r[3] != (r[0] + self.DISPATCH_MARGIN_MS < 5000.0)]
        self.assertEqual(wrong, [], "each compile is dispatched iff the guard's sample leaves the 100 ms dispatch margin (e, d, job, pin)")

    def test_r13_pass19_a2_timing_sweep_no_cim_query_is_granted_a_timeout_that_no_longer_fits_at_dispatch(self) -> None:
        """r13 (adversary pass 19 A2 on 8322b174, introduced, major; siblings AttrCudaArtifacts.psm1 :5729, VenueChain.psm1 :2778 :2849 :2873): $dispatchSpent sampled the call clock at
        3999.9 ms against a 5000 ms bound and a 1 s CIM timeout; the predicate and the dispatch work brought the time to 4000.2 ms, and Get-CimInstance started with a 1000 ms timeout and
        999.8 ms left. Sweep (fake clock; Get-CimInstance is a counting stub, so no query runs): the dispatch sample e swept across the bound less the timeout (from bound - timeout - 300
        to bound - timeout + 200 ms in 10 ms steps), every later read e + d for d in {0, 0.3, 50, 99.9} ms, for -OperationTimeoutSec 1 and 2 against -BudgetMs 5000, on the cold listing
        (-BaselineOnly) and on the tree snapshot. A query is dispatched iff bound - e >= timeout + 100, so none starts with less than its own timeout left at e + d."""
        script = (
            "$ErrorActionPreference = 'Stop'\n"
            f"Import-Module '{str(ARTIFACTS_MODULE).replace(chr(39), chr(39) * 2)}' -Force -DisableNameChecking\n"
            "function global:Get-CimInstance { $global:q++; $global:at = $global:e + $global:d; @() }\n"
            "$rows = [Collections.Generic.List[object]]::new()\n"
            "foreach ($sec in 1, 2) { foreach ($d in 0.0, 0.3, 50.0, 99.9) { for ($e = 5000.0 - $sec * 1000.0 - 300.0; $e -le 5000.0 - $sec * 1000.0 + 200.0; $e += 10.0) { foreach ($path in 'baseline', 'tree') {\n"
            "  $global:q = 0; $global:n = 0; $global:e = $e; $global:d = $d; $global:at = $null\n"
            "  $clock = { $global:n++; if ($global:n -eq 1) { $global:e } else { $global:e + $global:d } }\n"
            "  if ($path -eq 'baseline') { $null = Get-AttrCudaProcessTreeSnapshot -BaselineOnly -OperationTimeoutSec $sec -BudgetMs 5000.0 -Clock $clock }\n"
            "  else { $null = Get-AttrCudaProcessTreeSnapshot -RootProcessId 100 -Baseline @{ 4 = 1L } -OperationTimeoutSec $sec -BudgetMs 5000.0 -Clock $clock }\n"
            "  $rows.Add(@($sec, $path, $e, $d, $global:q)) } } } }\n"
            "ConvertTo-Json -Compress -Depth 4 -InputObject @($rows)\n")
        p = run_pwsh(["-Command", script], timeout=300)
        self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
        rows = json.loads(p.stdout.strip().splitlines()[-1])
        self.assertEqual(len(rows), 2 * 4 * 51 * 2, f"every sweep point ran: {len(rows)}")
        late = [r for r in rows if r[4] and 5000.0 - (r[2] + r[3]) < r[0] * 1000.0]
        self.assertEqual(late, [], "a CIM query was dispatched with less than its own timeout left (sec, path, e, d, queries)")
        # r16 (adversary pass 23 A2 on 55559aa9): on the tree path the baseline copy reads the same dispatch guard once per key BEFORE the dispatch, so with this one-key baseline the
        # copy's read is the first (e) and the dispatch's own guard is the second (e + d): the query is dispatched iff THAT sample leaves the timeout plus the margin (the listing is unchanged)
        def sample(r: list) -> float:
            return r[2] + (r[3] if r[1] == "tree" else 0.0)
        wrong = [r for r in rows if (r[4] == 1) != (5000.0 - sample(r) >= r[0] * 1000.0 + self.DISPATCH_MARGIN_MS)]
        self.assertEqual(wrong, [], "a query is dispatched iff the dispatch guard's own sample leaves its timeout plus the 100 ms dispatch margin (sec, path, e, d, queries)")

    def test_r13_pass19_a3_a_blank_or_missing_clock_read_spends_the_venue_job_wait(self) -> None:
        """r13 (adversary pass 19 advisory A3 on 8322b174, introduced, minor; siblings VenueChain.psm1 :2730 :2732 :2734 :2616): Wait-VenueBoundedJobEmpty cast every clock read with
        [double], so a clock answering ' ' read 0 ms (the query started and the empty job confirmed), and a post-query read that returned nothing confirmed with no valid sample. Every read
        now goes through Read-VenueClockMs: one finite number of a numeric type, anything else NaN (no time left). Controls: a numeric clock inside the bound confirms the empty job.
        Property: generated reads against a Python oracle (a number type and finite, else NaN)."""
        venue = DV / "VenueChain.psm1"
        cases = {"blank": "{ ' ' }", "text": "{ '5' }", "none": "{ }", "nul": "{ $null }", "two": "{ 1.0; 2.0 }", "nan": "{ [double]::NaN }", "inf": "{ [double]::PositiveInfinity }",
                 "throws": "{ throw 'x' }", "int": "{ 7 }", "long": "{ 7L }", "dbl": "{ 7.5 }", "neg": "{ -3.25 }", "dec": "{ [decimal]2.5 }", "single": "{ [single]1.5 }"}
        oracle = {"blank": None, "text": None, "none": None, "nul": None, "two": None, "nan": None, "inf": None, "throws": None,
                  "int": 7.0, "long": 7.0, "dbl": 7.5, "neg": -3.25, "dec": 2.5, "single": 1.5}
        reads = "; ".join(f"'{k}' = (& $m {{ param($c) $r = Read-VenueClockMs -Clock $c; $(if ([double]::IsNaN($r)) {{ 'NaN' }} else {{ $r }}) }} {v})" for k, v in cases.items())
        script = (
            "$ErrorActionPreference = 'Stop'\n"
            f"$m = Import-Module '{str(venue).replace(chr(39), chr(39) * 2)}' -Force -DisableNameChecking -PassThru\n"
            "if (-not ('MlvVenueBoundedJob2' -as [type])) { Add-Type -TypeDefinition (& $m { $script:VenueBoundedJobSource }) }\n"
            "$job = [MlvVenueBoundedJob2]::Create()\n"
            "$w = { param($c) & $m { param($j, $cc) [bool](Wait-VenueBoundedJobEmpty -Job $j -Clock $cc -BoundMs 300) } $job $c }\n"
            "$o = [ordered]@{}\n"
            "$o['blank'] = & $w { ' ' }\n"
            "$global:n = 0; $o['lastMissing'] = & $w { $global:n++; if ($global:n -le 2) { 0.0 } }\n"
            "$global:n = 0; $o['lastBlank'] = & $w { $global:n++; if ($global:n -le 2) { 0.0 } else { ' ' } }\n"
            "$o['inTime'] = & $w { 10.0 }\n"
            "[MlvVenueBoundedJob2]::Close($job)\n"
            f"$o['reads'] = $(if (& $m {{ Get-Command Read-VenueClockMs -ErrorAction SilentlyContinue }}) {{ [ordered]@{{ {reads} }} }} else {{ 'reader-missing' }})\n"
            "$o | ConvertTo-Json -Compress -Depth 5\n")
        p = run_pwsh(["-Command", script], timeout=180)
        self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
        got = json.loads(p.stdout.strip().splitlines()[-1])
        self.assertFalse(got["blank"], f"a clock answering ' ' has no time left: no query, no confirmation: {got}")
        self.assertFalse(got["lastMissing"], f"a post-query read with no output confirms nothing: {got}")
        self.assertFalse(got["lastBlank"], f"a blank post-query read confirms nothing: {got}")
        self.assertTrue(got["inTime"], f"control: a numeric clock inside the bound confirms the empty job: {got}")
        self.assertIsInstance(got["reads"], dict, f"the one clock reader exists: {got}")
        for k, want in oracle.items():
            have = got["reads"][k]
            self.assertEqual(None if have == "NaN" else float(have), want, f"Read-VenueClockMs {k}: {got['reads']}")
        text = venue.read_text(encoding="utf-8")
        body = text[text.index("function Wait-VenueBoundedJobEmpty"):text.index("function Invoke-VenueBoundedProcess")]
        exit_fn = text[text.index("function Wait-VenueBoundedExit"):text.index("\n", text.index("function Wait-VenueBoundedExit"))]
        self.assertNotIn("[double](& $Clock)", body + exit_fn, "no bounded wait casts a raw clock read")

    def test_r13_pass20_a1_timing_sweep_every_callback_a_native_read_calls_keeps_the_dispatch_margin(self) -> None:
        """r13 (adversary pass 20 A1 on 53a9e769, introduced, major; siblings: every spent callback handed to a native read, AttrCudaArtifacts.psm1 $pinBudgetSpent, $snapSpent, $waitSpent,
        $jobSpent and VenueChain.psm1 Wait-VenueBoundedJobEmpty's $spent): a native read calls the caller's spent callback and starts after it returns, on no clock, so a callback that
        sampled 3999.8 ms against a 4000 ms bound let OpenProcess start at 4000.1 ms. Each callback is now spent once less than the 100 ms dispatch margin is left. Sweep (fake clock, no
        sleep): the sample e from 3700 to 4000 ms in 10 ms steps against -BudgetMs/-WaitMs 4000, for the snapshot's and the wait's pin-proof callback (captured by a module-scope stub of
        Test-AttrCudaBaselinePin that evaluates -Spent at every e while the call is live) and for the real pin opener on this process (warm native type): spent iff e + 100 >= 4000.
        $jobSpent runs on the wait's own stopwatch, so it is pinned by source."""
        got = self.snapshot_and_wait(
            "$global:sweep = @(for ($x = 3700.0; $x -le 4000.0; $x += 10.0) { $x }); $global:e = 0.0; $global:got = [Collections.Generic.List[object]]::new(); $global:tag = 'snap'\n"
            "& (Get-Module AttrCudaArtifacts) { function script:Test-AttrCudaBaselinePin { param($Pins, $ProcessId, $RowSessionId, $ChildSessionId, [switch]$Continuity, [scriptblock]$Spent)\n"
            "  foreach ($x in $global:sweep) { $global:e = $x; $global:got.Add(@($global:tag, $x, [bool](& $Spent))) }; $global:e = 0.0; [pscustomobject]@{ proof = $true; reason = 'stub' } } }\n"
            "$pins = [pscustomobject]@{ ok = $true; closed = $false; error = $null; pins = @{ [int64]600 = [pscustomobject]@{ state = 'pinned' } } }\n"
            "$rows = @((Row 4 0 $t.AddDays(-1)), (Row 600 999 $t.AddHours(-1)), (Row 100 4 $t), (Row 201 100 $t.AddSeconds(1)))\n"
            "$bl = @{ 4 = [int64[]]@($t.AddDays(-1).Ticks, 0); 600 = [int64[]]@($t.AddHours(-1).Ticks, 999) }\n"
            "$s = & $realSnapshot -RootProcessId 100 -Processes $rows -Baseline $bl -Pins $pins -BudgetMs 4000.0 -Clock { $global:e }\n"
            "$global:tag = 'wait'\n"
            "$w = Wait-AttrCudaProcessTreeGone -Snapshot $s -WaitMs 4000 -Clock { $global:e } -Scan { @((Row 4 0 $t.AddDays(-1)), (Row 600 999 $t.AddHours(-1)), (Row 700 600 $t.AddSeconds(5))) }\n"
            "& (Get-Module AttrCudaArtifacts) { Initialize-AttrCudaProcessPinNative }\n"
            "$me = Get-Process -Id $PID; $mine = @{ [int64]$PID = [int64[]]@($me.StartTime.ToUniversalTime().Ticks) }\n"
            "$open = foreach ($x in $global:sweep) { $global:e = $x; $o = Open-AttrCudaProcessBaselinePins -Baseline $mine -BudgetMs 4000.0 -Clock { $global:e } -Elevated $false -TokenFacts @{}; Close-AttrCudaProcessBaselinePins -Pins $o; ,@($x, [string]$o.error, [bool]$o.ok) }\n"
            "[ordered]@{ snapOk = $s.ok; snapWhy = $s.error; waitWhy = $w.error; rows = @($global:got); open = @($open) } | ConvertTo-Json -Compress -Depth 6", timeout=300)
        rows = got["rows"]
        for tag in ("snap", "wait"):
            mine = [r for r in rows if r[0] == tag]
            # the wait re-scans while the fake clock stands still (until it gives up: clock-not-advancing), so its proof is swept once per scan: a whole number of full sweeps
            self.assertTrue(mine and len(mine) % 31 == 0, f"the {tag} pin-proof callback was swept at every point: {len(mine)} rows")
            wrong = [r for r in mine if r[2] != (4000.0 - r[1] < self.DISPATCH_MARGIN_MS)]
            self.assertEqual(wrong, [], f"the {tag} callback is spent iff the sample leaves less than the 100 ms dispatch margin (tag, e, spent)")
        self.assertEqual(len(got["open"]), 31, f"the opener ran at every point: {got['open']}")
        wrong = [r for r in got["open"] if ("deadline-exceeded" in r[1]) != (4000.0 - r[0] < self.DISPATCH_MARGIN_MS) or r[2] != (4000.0 - r[0] >= self.DISPATCH_MARGIN_MS)]
        self.assertEqual(wrong, [], "the pin opener's callback refuses ('deadline-exceeded') iff the sample leaves less than the 100 ms dispatch margin (e, error, ok)")
        text = ARTIFACTS_MODULE.read_text(encoding="utf-8")
        # r14 (adversary pass 21 A5): the job wait reads its clock through its -Clock seam ($now)
        self.assertIn("$jobSpent = [Func[bool]]{ -not (($WaitMs - (& $now)) -ge 100.0) }", text, "the job wait's native callback keeps the margin")

    def test_r13_pass19_a6_the_spent_check_property_refuses_an_inverted_guard(self) -> None:
        """r13 (adversary pass 19 advisory A6 on 8322b174, introduced, minor; siblings at the other "spent()" substring checks of this file): the r12 property accepted
        `if (!spent()) { return -1; }` before a native call, because it only looked for the substring. Oracle rows: the inverted, the unguarded-expression and the no-return shapes are refused;
        the two guard shapes the natives use pass. The real AdminMember with its guard inverted in memory is refused by the checker."""
        ext = '[DllImport("x.dll")] static extern bool CheckTokenMembership(IntPtr t, IntPtr s, out bool m);'
        head = "public static int AdminMember(Func<bool> spent) {"
        call = "if (!CheckTokenMembership(IntPtr.Zero, sid, out member)) { return -1; }"
        for bad in ("if (!spent()) { return -1; }", "bool late = spent();", "if (spent()) { member = false; }", "if (spent() || true) { return -1; }"):
            self.assertNotEqual(self._bounded_native_call_violations([ext, head, bad, call])[0], [], f"refused: {bad}")
        for good in ("if (spent()) { return -1; }", "if (spent == null || spent()) { err = -1; return -1; }"):
            self.assertEqual(self._bounded_native_call_violations([ext, head, good, call]), ([], 1), f"passes: {good}")
        name = next(n for n in self._native_type_sources() if n.startswith("ProcessPinNative"))
        rel, lines = self._native_type_sources()[name]
        at = next(i for i, ln in enumerate(lines) if "CheckTokenMembership(" in ln and "extern" not in ln)
        self.assertRegex(lines[at - 1], SPENT_GUARD, "the real AdminMember guards CheckTokenMembership")
        mutated = list(lines)
        mutated[at - 1] = mutated[at - 1].replace("if (spent())", "if (!spent())", 1)
        self.assertNotEqual(mutated[at - 1], lines[at - 1], "the mutation applies")
        self.assertNotEqual(self._bounded_native_call_violations(mutated)[0], [], "the real AdminMember with an inverted guard is refused")

    def test_pin_r11_a4_sibling_the_snapshot_budget_is_taken_as_given(self) -> None:
        """r11 (adversary pass 15 advisory A4 siblings on 5f2be8bb): Get-AttrCudaProcessTreeSnapshot declared -BudgetMs [double] as well, so an explicit $null bound to 0.0 and the
        listing ran unbounded. It is taken as given, like the opener's: an explicit $null is spent and the listing is not taken (no baseline). Control: a numeric zero lists."""
        got = self.snapshot_and_wait(
            "$a = & $realSnapshot -BaselineOnly -OperationTimeoutSec 5 -BudgetMs $null -Clock { 0.0 }\n"
            "$b = & $realSnapshot -BaselineOnly -OperationTimeoutSec 5 -BudgetMs 0 -Clock { 0.0 }\n"
            "[ordered]@{ nullListed = (($a -is [hashtable]) -and $a.Count -gt 0); zeroListed = (($b -is [hashtable]) -and $b.Count -gt 0) } | ConvertTo-Json -Compress", timeout=180)
        self.assertFalse(got["nullListed"], f"an explicit -BudgetMs $null is spent: no listing is taken: {got}")
        self.assertTrue(got["zeroListed"], f"control: a numeric zero is unbounded and lists: {got}")
        text = ARTIFACTS_MODULE.read_text(encoding="utf-8")
        self.assertNotIn("[double]$BudgetMs = 0", text, "no -BudgetMs parameter is coerced to a number before the one bound predicate reads it")

    def test_job_r11_a2_the_root_membership_read_checks_the_bound_inside_the_native_call(self) -> None:
        """r11 (adversary pass 15 A2 on 5f2be8bb, introduced, major): Wait-AttrCudaProcessJobEmpty read its bound in PowerShell and then called Contains, so the managed binding gap let
        IsProcessInJob start with no allowance left (the guard reads 14999.8 ms, the read starts at 15000.2 ms). Contains now takes the caller's spent check and reads it inside C#, right
        before IsProcessInJob, as ListedPids does. No check at all (null) or one that reads spent returns null and starts no read. A changed definition takes a new type name
        (ProcessJobNative3). The wait treats a null membership answer read past the bound as the deadline, not as root-not-in-job."""
        got = self.snapshot_and_wait(
            "& (Get-Module AttrCudaArtifacts) { Initialize-AttrCudaProcessJobNative }; $j3 = 'AttrCudaWin32.ProcessJobNative4' -as [type]\n"
            "$o = [ordered]@{ job = ($null -ne $j3) }\n"
            "if ($null -ne $j3) { $e = 0; $h = $j3::Create([ref]$e); $ph = (Get-Process -Id $PID).SafeHandle\n"
            "  $o['nullCheck'] = ($null -eq $j3::Contains($h, $ph, $null))\n"
            "  $global:c = 0; $r = $j3::Contains($h, $ph, [Func[bool]]{ $global:c++; $true }); $o['spent'] = @(($null -eq $r), $global:c)\n"
            "  $global:c = 0; $r = $j3::Contains($h, $ph, [Func[bool]]{ $global:c++; $false }); $o['inTime'] = @([string]$r, $global:c); $h.Dispose() }\n"
            "$good = [pscustomobject]@{ ok = $true; error = $null; closed = $false; selfPid = [int64]$PID; handle = 'h' }\n"
            "$r = Wait-AttrCudaProcessJobEmpty -Job $good -RootHandle 'r' -WaitMs 50 -ReadPids { [int64]$PID } -RootInJob { [Threading.Thread]::Sleep(200); $null }\n"
            "$o['nullLate'] = \"$($r.confirmed)|$($r.error)\"\n"
            "$r = Wait-AttrCudaProcessJobEmpty -Job $good -RootHandle 'r' -WaitMs 2000 -ReadPids { [int64]$PID } -RootInJob { $null }\n"
            "$o['nullInTime'] = \"$($r.confirmed)|$($r.error)\"\n"
            "$o | ConvertTo-Json -Compress -Depth 5", timeout=180)
        self.assertTrue(got["job"], f"the changed Contains is a new type, ProcessJobNative3: {got}")
        self.assertTrue(got["nullCheck"], f"no spent check at all reads nothing (fail closed): {got}")
        self.assertEqual(got["spent"], [True, 1], f"a check that reads spent starts no IsProcessInJob: {got}")
        self.assertEqual(got["inTime"], ["False", 1], f"control: in time this process is read, not in the new job, after one check: {got}")
        self.assertEqual(got["nullLate"], "False|deadline-exceeded", f"a membership answer refused by the bound is the deadline: {got}")
        self.assertEqual(got["nullInTime"], "False|root-not-in-job", f"control: a null answer in time is not membership: {got}")
        text = ARTIFACTS_MODULE.read_text(encoding="utf-8")
        self.assertNotIn("ProcessJobNative2", text, "a changed native definition takes a new type name")
        body = text[text.index("public static bool? Contains("):]
        body = body[:body.index("'}',")]
        self.assertLess(SPENT_GUARD.search(body).start(), body.index("IsProcessInJob(process"), "the bound is read inside C#, right before IsProcessInJob")
        wait = text[text.index("function Wait-AttrCudaProcessJobEmpty"):text.index("function Close-AttrCudaProcessJob")]
        self.assertIn("[AttrCudaWin32.ProcessJobNative4]::Contains($jobHandle, $RootHandle, $jobSpent)", wait)

    def test_pin_r11_a2_siblings_every_pin_native_read_checks_the_bound_inside_the_native_call(self) -> None:
        """r11 (adversary pass 15 A2 siblings on 5f2be8bb: AttrCudaArtifacts.psm1 Open :5096, CreationFileTime :5105, Probe :5112 and their callers): the pin opener and
        Test-AttrCudaBaselinePin read the bound in PowerShell and then called the native read, so the managed gap let OpenProcess, GetProcessTimes or WaitForSingleObject start past the
        bound. Each now takes the caller's spent check and reads it inside C#, right before the read (no check at all reads nothing). Open answers null with err -1, CreationFileTime
        false with err -1, Probe 0xFFFFFFFE. The probe and reopen closures take the check as an argument and answer 'spent', which Test-AttrCudaBaselinePin reports as
        'deadline-exceeded'. Property over the stop point: a -Spent that reads in time at the PowerShell guard and spent on its next read starts no probe. A changed definition takes a
        new type name (ProcessPinNative5)."""
        got = self.snapshot_and_wait(
            "$self = [int64]$PID; $ticks = (Get-Process -Id $PID).StartTime.ToUniversalTime().Ticks\n"
            "$p = Open-AttrCudaProcessBaselinePins -Baseline @{ $self = [int64[]]@($ticks) } -Elevated $false\n"
            "$t5 = 'AttrCudaWin32.ProcessPinNative8' -as [type]; $o = [ordered]@{ pin = ($null -ne $t5); pinned = $p.census['pinned'] + $p.census['mismatch'] }\n"
            "if ($null -ne $t5) { $e = 0\n"
            "  $o['openNull'] = @(($null -eq $t5::Open([int]$PID, $null, [ref]$e)), $e)\n"
            "  $global:c = 0; $e = 0; $o['openSpent'] = @(($null -eq $t5::Open([int]$PID, [Func[bool]]{ $global:c++; $true }, [ref]$e)), $e, $global:c)\n"
            "  $global:c = 0; $e = 0; $h = $t5::Open([int]$PID, [Func[bool]]{ $global:c++; $false }, [ref]$e); $o['openInTime'] = @(($null -ne $h), $global:c)\n"
            "  $ft = [int64]0; $fe = 0; $global:c = 0; $o['ftSpent'] = @($t5::CreationFileTime($h, [Func[bool]]{ $global:c++; $true }, [ref]$ft, [ref]$fe), $fe, $global:c)\n"
            "  $global:c = 0; $o['ftInTime'] = @($t5::CreationFileTime($h, [Func[bool]]{ $global:c++; $false }, [ref]$ft, [ref]$fe), $global:c)\n"
            "  $global:c = 0; $o['probeSpent'] = @([string]$t5::Probe($h, [Func[bool]]{ $global:c++; $true }), $global:c)\n"
            "  $o['probeNull'] = [string]$t5::Probe($h, $null)\n"
            "  $global:c = 0; $o['probeInTime'] = @([string]$t5::Probe($h, [Func[bool]]{ $global:c++; $false }), $global:c); $h.Dispose() }\n"
            "$global:k = 0; $r = Test-AttrCudaBaselinePin -Pins $p -ProcessId $self -Spent { $global:k++; $global:k -gt 1 }; $o['flip'] = @([bool]$r.proof, [string]$r.reason, $global:k)\n"
            "$r = Test-AttrCudaBaselinePin -Pins $p -ProcessId $self -Spent { $false }; $o['control'] = @([bool]$r.proof, [string]$r.reason)\n"
            "Close-AttrCudaProcessBaselinePins -Pins $p\n"
            "$o | ConvertTo-Json -Compress -Depth 5", timeout=180)
        self.assertTrue(got["pin"], f"the changed pin reads are a new type, ProcessPinNative5: {got}")
        self.assertEqual(got["pinned"], 1, f"control: the unbounded opener pins this process: {got}")
        self.assertEqual(got["openNull"], [True, -1], f"no spent check at all opens nothing: {got}")
        self.assertEqual(got["openSpent"], [True, -1, 1], f"a check that reads spent starts no OpenProcess: {got}")
        self.assertEqual(got["openInTime"], [True, 1], f"control: in time this process is opened after one check: {got}")
        self.assertEqual(got["ftSpent"], [False, -1, 1], f"a check that reads spent starts no GetProcessTimes: {got}")
        self.assertEqual(got["ftInTime"], [True, 1], f"control: in time the creation time is read after one check: {got}")
        self.assertEqual(got["probeSpent"], [str(0xFFFFFFFE), 1], f"a check that reads spent starts no WaitForSingleObject: {got}")
        self.assertEqual(got["probeNull"], str(0xFFFFFFFE), f"no spent check at all probes nothing: {got}")
        self.assertEqual(got["probeInTime"], [str(0x102), 1], f"control: in time this live process probes alive after one check: {got}")
        self.assertEqual(got["flip"], [False, "deadline-exceeded", 2], f"the bound read inside the probe stops it after the PowerShell guard read in time: {got}")
        self.assertEqual(got["control"], [True, "pinned-alive"], f"control: in time a pinned live pid is proof: {got}")
        text = ARTIFACTS_MODULE.read_text(encoding="utf-8")
        self.assertNotIn("ProcessPinNative4", text, "a changed native definition takes a new type name")
        for start, call in (("public static PinHandle Open(", "OpenProcess(0x00101000u"), ("public static bool CreationFileTime(", "GetProcessTimes(h,"), ("public static uint Probe(", "WaitForSingleObject(h,")):
            body = text[text.index(start):]
            body = body[:body.index("'}',")]
            self.assertLess(SPENT_GUARD.search(body).start(), body.index(call), f"{start}: the bound is read inside C#, right before {call}")
        opener = text[text.index("function Open-AttrCudaProcessBaselinePins"):text.index("function Close-AttrCudaProcessBaselinePins")]
        self.assertIn("[AttrCudaWin32.ProcessPinNative8]::Open([int]$Id, [Func[bool]]$pinBudgetSpent, [ref]$err)", opener)
        self.assertIn("[AttrCudaWin32.ProcessPinNative8]::CreationFileTime($pinH, [Func[bool]]$pinBudgetSpent, [ref]$ft, [ref]$ftErr)", opener)
        self.assertIn("[AttrCudaWin32.ProcessPinNative8]::Open($pinPid, $SpentCheck, [ref]$e)", opener)
        self.assertIn("[AttrCudaWin32.ProcessPinNative8]::Probe($pinH, $SpentCheck)", opener)
        judge = text[text.index("function Test-AttrCudaBaselinePin"):]
        self.assertIn("& $probe $spentCheck", judge)
        self.assertIn("& $reopen $spentCheck", judge)

    def test_job_r4_real_host_an_orphan_stays_listed_and_an_outside_process_never_is(self) -> None:
        """r4, real job, no app and no clip: the harness enters its job, starts a root whose child starts an orphan (its parent exits), and reads the job. The orphan is listed and the kill is
        unconfirmed until it is gone; a process started before the job was entered is never listed, and as a root it is 'root-not-in-job'; Close is idempotent. r5: every process is held as an
        open process object and stopped through it, never by number."""
        got = self.snapshot_and_wait(
            "$exe = (Get-Process -Id $PID).Path; $mk = { param($Cmd) $psi = [Diagnostics.ProcessStartInfo]::new($exe); foreach ($a in '-NoProfile', '-Command', $Cmd) { [void]$psi.ArgumentList.Add($a) }; $psi.UseShellExecute = $false; $psi.CreateNoWindow = $true; [Diagnostics.Process]::Start($psi) }\n"
            "$before = & $mk 'Start-Sleep 60'; $outside = & $mk 'Start-Sleep 60'; $root = $null; $orphans = @()\n"
            "try {\n"
            "  $job = Enter-AttrCudaProcessJob\n"
            "  $wrong = Wait-AttrCudaProcessJobEmpty -Job $job -RootHandle $before.SafeHandle -WaitMs 200\n"
            "  $alone = [bool]$job.ok -and (@([AttrCudaWin32.ProcessJobNative4]::ListedPids($job.handle, [Func[bool]]{ $false })).Count -eq 1)\n"
            "  $root = & $mk 'cmd.exe /c start /b ping.exe -n 60 127.0.0.1 | Out-Null; Start-Sleep 60'\n"
            # the handle is opened first and the job is read again after it: a pid still listed then is this very process, and it cannot be reused while the object lives
            "  $sw = [Diagnostics.Stopwatch]::StartNew(); while ($sw.Elapsed.TotalSeconds -lt 30) { $orphans = @(foreach ($q in [AttrCudaWin32.ProcessJobNative4]::ListedPids($job.handle, [Func[bool]]{ $false })) { $p = Get-Process -Id ([int]$q) -ErrorAction SilentlyContinue; if ($null -ne $p -and $p.ProcessName -eq 'PING') { try { $null = $p.Handle; if (@([AttrCudaWin32.ProcessJobNative4]::ListedPids($job.handle, [Func[bool]]{ $false })) -contains $q) { $p } } catch { } } }); if ($orphans.Count -gt 0) { break }; Start-Sleep -Milliseconds 100 }\n"
            "  $live = @([AttrCudaWin32.ProcessJobNative4]::ListedPids($job.handle, [Func[bool]]{ $false })); $outsideAlive = -not $outside.HasExited\n"
            "  $root.Kill(); [void]$root.WaitForExit(5000)\n"
            "  $held = Wait-AttrCudaProcessJobEmpty -Job $job -RootHandle $root.SafeHandle -WaitMs 1500\n"
            "  foreach ($orphan in $orphans) { $orphan.Kill() }\n"
            "  $gone = Wait-AttrCudaProcessJobEmpty -Job $job -RootHandle $root.SafeHandle -WaitMs 15000\n"
            "  Close-AttrCudaProcessJob -Job $job; Close-AttrCudaProcessJob -Job $job; Close-AttrCudaProcessJob -Job $null\n"
            "  $after = Wait-AttrCudaProcessJobEmpty -Job $job -RootHandle $root.SafeHandle -WaitMs 200\n"
            "} finally { foreach ($p in @($before, $outside, $root) + $orphans) { if ($null -ne $p -and -not $p.HasExited) { try { $p.Kill($true) } catch { } } } }\n"
            "[ordered]@{ ok = $job.ok; error = $job.error; alone = $alone; wrong = $wrong.error; orphans = $orphans.Count; orphanHeld = ((-not $held.confirmed) -and ($orphans.Count -gt 0) -and ($held.survivors -contains [int64]$orphans[0].Id));\n"
            "            outsideAlive = $outsideAlive; outsideListed = ($live -contains [int64]$outside.Id); gone = $gone.confirmed; closed = $job.closed; after = $after.error } | ConvertTo-Json -Compress", timeout=180)
        self.assertTrue(got["ok"], got)
        self.assertTrue(got["alone"], got)
        self.assertEqual(got["wrong"], "root-not-in-job", got)
        self.assertEqual(got["orphans"], 1, got)
        self.assertTrue(got["orphanHeld"], f"an orphan the tree walk cannot reach is a survivor: {got}")
        self.assertTrue(got["outsideAlive"], f"the outside process was running when the job was read: {got}")
        self.assertFalse(got["outsideListed"], got)
        self.assertTrue(got["gone"], got)
        self.assertTrue(got["closed"], got)
        self.assertEqual(got["after"], "job-unavailable", got)

    def test_job_r4_the_job_enters_before_the_root_and_decides_alone(self) -> None:
        """Static. The job is entered after the pins and before Process.Start; on a timeout it decides alone when it was entered (the listing proof is the fallback only); it is closed after the
        wait and in the outer finally; the ATTR-3 scan's literal list names the four functions."""
        job = EXPORT_JOB.read_text(encoding="utf-8")
        enter = job.index("$exportJob = Enter-AttrCudaProcessJob")
        self.assertLess(job.index("$exportPins = Open-AttrCudaProcessBaselinePins"), enter)
        self.assertLess(enter, job.index("$exportWatch = [Diagnostics.Stopwatch]::StartNew()\n"))
        wait = job.index("Wait-AttrCudaProcessJobEmpty -Job $exportJob -RootHandle $app.SafeHandle -WaitMs 15000")
        self.assertLess(job.index("if (-not $app.WaitForExit(30000)) { $killConfirmed = $false }"), wait)
        # r10 (adversary pass 14 A2): the listing fallback runs only when the job was neither entered nor assigned
        self.assertIn("if (-not $exportInJob -and -not $exportJobAssigned) { $exportTree = try { Get-AttrCudaProcessTreeSnapshot", job)
        self.assertIn("if (-not $exportInJob -and -not $exportJobAssigned) { $exportTreeGone = try { Wait-AttrCudaProcessTreeGone", job)
        self.assertEqual(job.count("try { Close-AttrCudaProcessJob -Job $exportJob } catch { }"), 2)
        runner = (DV / "DualVenueRunner.psm1").read_text(encoding="utf-8")
        for name in ("Initialize-AttrCudaProcessJobNative", "Enter-AttrCudaProcessJob", "Wait-AttrCudaProcessJobEmpty", "Close-AttrCudaProcessJob"):
            self.assertIn(f"'{name}'", runner, name)

    def test_job_r4_an_orphan_the_tree_kill_misses_is_exit_48_and_the_fallback_keeps_a_survivor_at_48(self) -> None:
        """r4: the job's own block, whole tree kill: root -> cmd -> ping, cmd exits, so Kill($true) never reaches ping and it outlives the kill. With the job: exit 48, ping named. With the job
        refused (an outer job that forbids it): the listing fallback runs, and a survivor of a root-only kill stays 48."""
        got = self.export_kill_block(survivor=False, root_command=ORPHAN_ROOT_COMMAND)
        self.assertTrue(got["childAlive"], f"the orphan outlived the tree kill: {got}")
        self.assertEqual((got["result"], got["exit"], got["outputs"]), ("EXPORT_KILL_UNCONFIRMED", 48, 0), got)
        self.assertTrue(any("export kill descendants unconfirmed reason=survivors" in line for line in got["trace"]), got)
        off = self.export_kill_block(survivor=True, job=False)
        self.assertEqual((off["result"], off["exit"], off["outputs"]), ("EXPORT_KILL_UNCONFIRMED", 48, 0), off)
        self.assertTrue(any("step export job ok=False" in line for line in off["trace"]), off)

    def test_pin_real_host_own_process_and_a_killed_child(self) -> None:
        """Real handles (PowerShell 7). The listing's own $PID is 'pinned' (the microsecond and local-time comparison holds against CIM's CreationDate) and probes 'alive'. A child
        listed and pinned, then stopped, probes 'exited' within 5 s (the handle keeps its pid from reuse). The census is printed for the PR body."""
        got = self.snapshot_and_wait(
            "$b = Get-AttrCudaProcessTreeSnapshot -BaselineOnly\n"
            "$p = Open-AttrCudaProcessBaselinePins -Baseline $b\n"
            "$self = $p.pins[[int64]$PID]\n"
            "$selfState = $(if ($null -ne $self) { $self.state } else { 'absent' }); $selfProbe = $(if ($null -ne $self -and $null -ne $self.probe) { & $self.probe ([Func[bool]]{ $false }) } else { 'none' })\n"
            "$c = Start-Process -FilePath (Get-Process -Id $PID).Path -ArgumentList '-NoProfile','-Command','Start-Sleep 60' -NoNewWindow -PassThru\n"
            "try {\n"
            "  $b2 = $null; $p2 = $null; $sw = [Diagnostics.Stopwatch]::StartNew()\n"
            "  while ($sw.Elapsed.TotalSeconds -lt 15) { $b2 = Get-AttrCudaProcessTreeSnapshot -BaselineOnly; if ($null -ne $b2 -and $b2.ContainsKey([int64]$c.Id)) { break }; Start-Sleep -Milliseconds 200 }\n"
            "  $p2 = Open-AttrCudaProcessBaselinePins -Baseline $b2\n"
            "  $child = $p2.pins[[int64]$c.Id]; $childState = $(if ($null -ne $child) { $child.state } else { 'absent' }); $childBefore = $(if ($null -ne $child) { & $child.probe ([Func[bool]]{ $false }) } else { 'none' })\n"
            "  $c.Kill()\n"
            "  $childAfter = 'none'; $sw.Restart(); while ($null -ne $child -and $sw.Elapsed.TotalSeconds -lt 5) { $childAfter = & $child.probe ([Func[bool]]{ $false }); if ($childAfter -eq 'exited') { break }; Start-Sleep -Milliseconds 100 }\n"
            "  $proof = Test-AttrCudaBaselinePin -Pins $p2 -ProcessId $c.Id\n"
            "} finally { if (-not $c.HasExited) { try { $c.Kill() } catch { } }; Close-AttrCudaProcessBaselinePins -Pins $p2; Close-AttrCudaProcessBaselinePins -Pins $p }\n"
            "[ordered]@{ ok = $p.ok; census = $p.census; selfState = $selfState; selfProbe = $selfProbe; childState = $childState; childBefore = $childBefore; childAfter = $childAfter;\n"
            "            proof = $proof.proof; reason = $proof.reason; closed = ($p.closed -and $p2.closed) } | ConvertTo-Json -Compress -Depth 5",
            timeout=60)
        print(f"\nPIN_CENSUS_REAL_HOST {json.dumps(got['census'])}")
        self.assertTrue(got["ok"], got)
        self.assertEqual(got["selfState"], "pinned", f"own pid pinned: the microsecond/time-zone comparison matches CIM: {got}")
        self.assertEqual(got["selfProbe"], "alive", got)
        self.assertEqual(got["census"]["mismatch"], 0, f"no listed process reads another creation time: {got}")
        self.assertEqual((got["childState"], got["childBefore"]), ("pinned", "alive"), got)
        self.assertEqual(got["childAfter"], "exited", got)
        self.assertEqual((got["proof"], got["reason"]), (False, "exited"), got)
        self.assertTrue(got["closed"], got)

    def test_pin_native_compiles_and_pins_under_windows_powershell_5_1(self) -> None:
        """The four helpers, extracted by the column-0 contract VenueChain uses, compile (C# 5 under csc) and pin the process's own pid in Windows PowerShell 5.1. r4: so do the four job helpers,
        and the process enters its job and reads as alone in it."""
        exe = shutil.which("powershell.exe")
        if exe is None:
            self.skipTest("powershell.exe is absent")
        src = ARTIFACTS_MODULE.read_text(encoding="utf-8")
        parts = []
        for name in ("Initialize-AttrCudaProcessPinNative", "Open-AttrCudaProcessBaselinePins", "Close-AttrCudaProcessBaselinePins", "Test-AttrCudaBaselinePin", "Test-AttrCudaBudgetSpent",
                     "Initialize-AttrCudaProcessJobNative", "Enter-AttrCudaProcessJob", "Wait-AttrCudaProcessJobEmpty", "Close-AttrCudaProcessJob"):
            m = re.search(r"(?ms)^function\s+" + re.escape(name) + r"\s*\{.*?^\}", src)
            self.assertIsNotNone(m, name)
            parts.append(m.group(0))
        with tempfile.TemporaryDirectory() as d:
            script = Path(d) / "pin51.ps1"
            script.write_text("$ErrorActionPreference = 'Stop'\n" + "\n\n".join(parts) + "\n"
                              "$me = Get-CimInstance -ClassName Win32_Process -Filter \"ProcessId=$PID\"\n"
                              "$bl = @{ ([int64]$PID) = [int64[]]@(([datetime]$me.CreationDate).ToUniversalTime().Ticks, [int64]$me.ParentProcessId); ([int64]4) = [int64[]]@(1) }\n"
                              "$p = Open-AttrCudaProcessBaselinePins -Baseline $bl\n"
                              "$r = Test-AttrCudaBaselinePin -Pins $p -ProcessId $PID\n"
                              "$state = $p.pins[[int64]$PID].state\n"
                              "Close-AttrCudaProcessBaselinePins -Pins $p; Close-AttrCudaProcessBaselinePins -Pins $p\n"
                              "$job = Enter-AttrCudaProcessJob; $alone = Wait-AttrCudaProcessJobEmpty -Job $job -RootHandle ([Diagnostics.Process]::GetCurrentProcess().SafeHandle) -WaitMs 2000; Close-AttrCudaProcessJob -Job $job\n"
                              "New-Object psobject -Property @{ ok = $p.ok; error = $p.error; state = $state; proof = $r.proof; reason = $r.reason; closed = $p.closed; jobOk = $job.ok; jobError = $job.error; jobAlone = $alone.confirmed; jobClosed = $job.closed; version = $PSVersionTable.PSVersion.Major } | ConvertTo-Json -Compress\n",
                              encoding="ascii")
            proc = subprocess.run([exe, "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-File", str(script)], capture_output=True, text=True, timeout=60)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        got = json.loads(proc.stdout.strip().splitlines()[-1])
        self.assertEqual(got["version"], 5, got)
        self.assertTrue(got["ok"], got)
        self.assertEqual(got["state"], "pinned", got)
        self.assertEqual((got["proof"], got["reason"]), (True, "pinned-alive"), got)
        self.assertTrue(got["closed"], got)
        self.assertTrue(got["jobOk"], got)
        self.assertTrue(got["jobAlone"], got)
        self.assertTrue(got["jobClosed"], got)

    def test_pin_both_call_sites_pin_after_the_listing_and_close_after_the_wait(self) -> None:
        """Static. The job opens its pins after the listing and before Process.Start, passes them to the snapshot, closes them after the tree wait and again in the outer finally.
        VenueChain passes -Pins at both snapshot calls, opens them inside the listing refresh, and closes them on refresh, on the short-grant expiry and on module removal. Every helper
        name list carries the four new functions."""
        job = EXPORT_JOB.read_text(encoding="utf-8")
        listing = job.index("try { $exportBaseline = Get-AttrCudaProcessTreeSnapshot -BaselineOnly")
        opened = job.index("try { $exportPins = Open-AttrCudaProcessBaselinePins -Baseline $exportBaseline }")
        start = job.index("$app = [Diagnostics.Process]::Start($psi)")
        self.assertLess(listing, opened)
        self.assertLess(opened, start)
        self.assertIn("Get-AttrCudaProcessTreeSnapshot -RootProcessId $app.Id -Baseline $exportBaseline -Pins $exportPins -OperationTimeoutSec 5", job)
        tree_wait = job.index("$exportTreeGone = try { Wait-AttrCudaProcessTreeGone -Snapshot $exportTree")
        close = job.index("try { Close-AttrCudaProcessBaselinePins -Pins $exportPins } catch { }")
        self.assertLess(tree_wait, close)
        self.assertLess(close, job.index("$exportWatch.Stop()"))
        fin = job.index("} finally {", close)
        self.assertEqual(job[fin:].count("Close-AttrCudaProcessBaselinePins -Pins $exportPins"), 1, "closed again in the outer finally")
        self.assertIn("step export baseline pins ok=", job)
        self.assertIn("pinFailed=", job)
        venue = (DV / "VenueChain.psm1").read_text(encoding="utf-8")
        body = venue[venue.index("function Invoke-VenueBoundedProcess"):venue.index("function Get-VenueDriverScriptMissing")]
        self.assertEqual(body.count("-Baseline $script:VenueBaseline -Pins $script:VenueBaselinePins"), 2, "both snapshot calls pass the pins")
        refresh = body.index("Get-AttrCudaProcessTreeSnapshot -BaselineOnly")
        self.assertLess(body.rindex("Close-AttrCudaProcessBaselinePins -Pins $script:VenueBaselinePins", 0, refresh), refresh, "the old set is closed before the new listing")
        self.assertLess(refresh, body.index("$script:VenueBaselinePins = Open-AttrCudaProcessBaselinePins -Baseline $script:VenueBaseline"))
        expiry = body.index("} elseif ($TimeoutSec -lt 5")
        self.assertIn("Close-AttrCudaProcessBaselinePins -Pins $script:VenueBaselinePins", body[expiry:body.index("if ($censusClock.Elapsed.TotalMilliseconds -ge $TimeoutSec * 1000.0)")])
        self.assertLess(body.index("$script:VenueBaselinePins = Open-AttrCudaProcessBaselinePins"), body.index("[Diagnostics.Process]::Start($psi)"))
        self.assertIn("$ExecutionContext.SessionState.Module.OnRemove = { try { Close-AttrCudaProcessBaselinePins -Pins $script:VenueBaselinePins } catch { } }", venue)
        self.assertIn("$script:VenueBaselinePins = $null", venue)
        names = ("Initialize-AttrCudaProcessPinNative", "Open-AttrCudaProcessBaselinePins", "Close-AttrCudaProcessBaselinePins", "Test-AttrCudaBaselinePin")
        helper = venue[venue.index("function Get-VenueProcessTreeHelperSource"):venue.index("$script:VenueProcessTreeHelpersLoaded = $false")]
        runner = (DV / "DualVenueRunner.psm1").read_text(encoding="utf-8")
        attr3 = runner[runner.index("Get-AttrCudaEmbeddedFunctionSource -Name @('Get-AttrCudaProcessTreeSnapshot'"):]
        attr3 = attr3[:attr3.index("}")]
        for n in names:
            self.assertIn(f"'{n}'", helper, n)
            self.assertIn(f"'{n}'", attr3, n)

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
        self.assertIn("$timedOut = (-not $exited) -or ($censusClock.Elapsed.TotalMilliseconds -ge $TimeoutSec * 1000.0)", body)   # R2-RESIDUE-2 r1: the clock is read again when the wait returns

    def test_r2_residue_a3_no_early_record_scan_starts_past_the_bound_and_a2_no_one_ms_wait_floor(self) -> None:
        """R2-RESIDUE r1 (sol A3, A2 on 96cbe079). A3: a 5 s call whose cold listing returns at about 4.85 s resumes with under 150 ms left; the early record is a scan with a 1 s CIM timeout, so
        it must not start (the tree is unknown, an unconfirmed kill, and the kill is not held behind a scan that ends after the deadline). A2: the child's wait is never granted a 1 ms floor
        once the allowance is spent (a root seen exiting 0.7 ms past the bound would read as a success): the grant is the whole milliseconds left, 0 being a poll."""
        module = DV / "VenueChain.psm1"
        proc = run_pwsh(["-Command",
            "$ErrorActionPreference = 'Stop'\n"
            f"$m = Import-Module '{module}' -Force -DisableNameChecking -PassThru\n"
            "& $m { function script:Get-AttrCudaProcessTreeSnapshot { param($RootProcessId, $OperationTimeoutSec, $Baseline, $Pins, $BudgetMs, $Clock, [switch]$BaselineOnly) if ($BaselineOnly) { Start-Sleep -Milliseconds 4850; return @{ ([int64]4) = [int64]1 } }; "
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
        # EXPORT-KILL-BASELINE-HANDLE-PIN-1 r13 (adversary pass 19 advisory A3 sibling :2616): the one read goes through Read-VenueClockMs, and an unreadable clock (NaN) grants no wait
        # r14 (adversary pass 22 A1): the root keeps its whole allowance (no dispatch margin on this grant; swept in test_r14_pass22_a1)
        self.assertIn("$leftMs = $BoundMs - (Read-VenueClockMs -Clock $Clock); if ([double]::IsNaN($leftMs) -or $leftMs -le 0.0) { return $false }; [bool]$Process.WaitForExit([int][Math]::Ceiling($leftMs))", venue)
        self.assertIn("Wait-VenueBoundedExit -Process $p -Clock $callMs -BoundMs ($TimeoutSec * 1000.0)", body)
        self.assertIn("$timedOut = (-not $exited) -or ($censusClock.Elapsed.TotalMilliseconds -ge $TimeoutSec * 1000.0)", body)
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
            "& $m { function script:Get-AttrCudaProcessTreeSnapshot { param($RootProcessId, $OperationTimeoutSec, $Baseline, $Pins, [double]$BudgetMs, $Clock, [switch]$BaselineOnly) if ($BaselineOnly) { return @{ ([int64]4) = [int64]1 } }; "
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
            "& $m { function script:Get-AttrCudaProcessTreeSnapshot { param($RootProcessId, $OperationTimeoutSec, $Baseline, $Pins, [double]$BudgetMs, $Clock, [switch]$BaselineOnly) if ($BaselineOnly) { return @{ ([int64]4) = [int64]1 } }; $null } }\n"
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
            "  function script:Get-AttrCudaProcessTreeSnapshot { param($RootProcessId, $OperationTimeoutSec, $Baseline, $Pins, [double]$BudgetMs, $Clock, [switch]$BaselineOnly)\n"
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
            "& $m { $script:VenueBaseline = @{ ([int64]4) = [int64[]]@(1) }; $script:VenueBaselinePins = Open-AttrCudaProcessBaselinePins -Baseline $script:VenueBaseline; $script:VenueBaselineClock = [Diagnostics.Stopwatch]::StartNew()\n"
            "  function script:Wait-VenueBoundedExit { param($Process, $Clock, [double]$BoundMs) $global:waitGrants.Add([int]$BoundMs); $false }\n"
            "  function script:Get-AttrCudaProcessTreeSnapshot { param($RootProcessId, $OperationTimeoutSec, $Baseline, $Pins, [double]$BudgetMs, $Clock, [switch]$BaselineOnly)\n"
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
            "& $m { $script:VenueBaseline = @{ ([int64]4) = [int64[]]@(1) }; $script:VenueBaselinePins = Open-AttrCudaProcessBaselinePins -Baseline $script:VenueBaseline; $script:VenueBaselineClock = [Diagnostics.Stopwatch]::StartNew()\n"
            "  function script:Wait-VenueBoundedExit { param($Process, $Clock, [double]$BoundMs) $global:waitGrants.Add([int]$BoundMs); $false }\n"
            "  function script:Get-AttrCudaProcessTreeSnapshot { param($RootProcessId, $OperationTimeoutSec, $Baseline, $Pins, [double]$BudgetMs, $Clock, [switch]$BaselineOnly)\n"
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

    def test_r14_pass22_a1_timing_sweep_the_root_is_granted_its_whole_allowance(self) -> None:
        """r14 (adversary pass 22 A1 on d6c3cc41, introduced, major; supersedes the pass 21 A4 margin). d6c3cc41 took the 100 ms dispatch margin off the root's wait, so a child due to exit 0
        at 4950 ms of a 5000 ms allowance was declared timed out at 4900 ms and killed. The root is owed its whole allowance: for every sample under the bound the grant is the whole
        milliseconds left, rounded UP (an exit due inside the allowance is waited for), and a sample at or past the bound (or an unreadable clock) grants no wait. A wait dispatched late is
        judged by the clock read when it returns (test_r2_residue_2_b1: an exit seen at or past the bound is a timeout), so a dispatch delay never turns into a late success. Fake clock and
        fake process (no real sleep): the sample e over 4700..5000 ms in 5 ms steps plus 4000, 4899.8, 4899.9, 4900.1, 4999.4, 4999.8, 5000.1, against the exit time x = e + {0.5, 50, 99.9}
        ms: an exit due before the bound is always inside the grant (e + grant >= x)."""
        module = DV / "VenueChain.psm1"
        es = sorted(set([4700.0 + 5.0 * k for k in range(61)] + [4899.8, 4899.9, 4900.1, 4999.4, 4999.8, 4000.0, 5000.1]))
        lit = ", ".join(repr(e) for e in es)
        proc = run_pwsh(["-Command",
            "$ErrorActionPreference = 'Stop'\n"
            f"$m = Import-Module '{module}' -Force -DisableNameChecking -PassThru\n"
            "$fp = [pscustomobject]@{}; $fp | Add-Member -MemberType ScriptMethod -Name WaitForExit -Value { param($Ms) $global:grants.Add([int]$Ms); $false }\n"
            "$o = [Collections.Generic.List[string]]::new()\n"
            f"foreach ($e in @({lit})) {{\n"
            "  $global:grants = [Collections.Generic.List[int]]::new(); $global:e = [double]$e\n"
            "  $r = & $m { param($p) Wait-VenueBoundedExit -Process $p -Clock { $global:e } -BoundMs 5000.0 } $fp\n"
            "  $o.Add(\"$e|$r|$(@($global:grants) -join ',')\") }\n"
            "$global:grants = [Collections.Generic.List[int]]::new(); $blind = & $m { param($p) Wait-VenueBoundedExit -Process $p -Clock { } -BoundMs 5000.0 } $fp\n"
            "@{ rows = @($o); blind = \"$blind|$(@($global:grants) -join ',')\" } | ConvertTo-Json -Compress"], timeout=300)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        got = json.loads(proc.stdout.strip().splitlines()[-1])
        self.assertEqual(got["blind"], "False|", got)
        bad = []
        for row in got["rows"]:
            e, verdict, grants = row.split("|")
            e = float(e)
            left = 5000.0 - e
            g = [int(x) for x in grants.split(",") if x != ""]
            if verdict != "False" or len(g) > 1:
                bad.append(row)
                continue
            if left <= 0.0:
                if g:
                    bad.append(row)
                continue
            if g != [math.ceil(left)]:
                bad.append(row)
                continue
            for dx in (0.5, 50.0, 99.9):
                x = e + dx
                if x < 5000.0 and e + g[0] < x:
                    bad.append(f"{row} exit={x}")
        self.assertEqual(bad, [], f"the root's wait was not granted its whole allowance (an in-time exit would be killed), or a spent allowance granted a wait: {bad}")
        self.assertIn("4000|False|1000", got["rows"], f"control: 1000 ms left grants 1000 ms: {got}")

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
        self.assertIn("if ($censusClock.Elapsed.TotalMilliseconds -ge $TimeoutSec * 1000.0) { $tree = $null }", body)
        self.assertIn("if ($cleanup.Elapsed.TotalMilliseconds -ge $CleanupWaitMs) { $treeGone = $false }", body)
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
            "& $m { function script:Get-AttrCudaProcessTreeSnapshot { param($RootProcessId, $OperationTimeoutSec, $Baseline, $Pins, $BudgetMs, $Clock, [switch]$BaselineOnly) if ($BaselineOnly) { return @{ ([int64]4) = [int64]1 } }; "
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
        self.assertIn("$exportTree = try { Get-AttrCudaProcessTreeSnapshot -RootProcessId $app.Id -Baseline $exportBaseline -Pins $exportPins -OperationTimeoutSec 5 } catch { $null }", job)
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


# r16 (adversary pass 23 A2 on 55559aa9): a Hashtable that counts the work done on it. Its indexer and ContainsKey are virtual, so the module's own `$t[$k]` and `.ContainsKey()` reach
# the counters; Flip is set by the first ContainsKey, so a clock can turn spent the moment a filter starts.
R16_COUNTING_TABLE = (
    "Add-Type -TypeDefinition @'\n"
    "public class R16CountingTable : System.Collections.Hashtable {\n"
    "    public static int Gets; public static int Probes; public static bool Flip;\n"
    "    public override object this[object key] { get { Gets++; return base[key]; } set { base[key] = value; } }\n"
    "    public override bool ContainsKey(object key) { Probes++; Flip = true; return base.ContainsKey(key); }\n"
    "}\n"
    "'@\n")


@requires_windows_pwsh
class R16BoundBeforeEveryDecodeTests(unittest.TestCase):
    """EXPORT-KILL-BASELINE-HANDLE-PIN-1 r16 (adversary pass 23 on 55559aa9). A1: the token's SID parse (SecurityIdentifier -> ConvertStringSidToSidW) is a native read that started
    after the allowance was spent. A2: the snapshot's baseline copy and pin filter, and the tree wait's members / outsiders / baseline decode, ran over every entry before any read of
    the bound. Each is now a read of the bound per entry; the tests count the work done after the bound was spent, at n, 4n and 16n entries (it must stay 0, not grow with n)."""

    def pwsh_lines(self, body: str) -> list:
        proc = run_pwsh(["-Command", f"$ErrorActionPreference = 'Stop'; Import-Module '{ARTIFACTS_MODULE}' -Force -DisableNameChecking\n" + R16_COUNTING_TABLE + body], timeout=600)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        return [line.strip() for line in proc.stdout.strip().splitlines() if line.strip()]

    def test_a1_the_sid_parse_starts_only_while_the_bound_is_not_spent(self) -> None:
        # read 1 is the opener's first bound check; read 2 is the check right before the SID parse; reads 3 and on come after it. spendAt = the first read that answers spent.
        lines = self.pwsh_lines(
            "foreach ($k in 1..4) {\n"
            "    $global:r16Reads = 0; $global:r16SpendAt = $k\n"
            "    $r = Open-AttrCudaProcessBaselinePins -Baseline @{ [int64]4242 = [int64[]]@(1) } -BudgetMs 5000 "
            "-Clock { $global:r16Reads++; if ($global:r16Reads -ge $global:r16SpendAt) { 5000.0 } else { 0.0 } } "
            "-OpenPin { param($Id, $T) [pscustomobject]@{ state = 'pinned'; win32Error = 0; probe = $null; reopen = $null; handle = $null } } "
            "-TokenFacts @{ sid = 'S-1-5-21-1-2-3-1001'; admin = $false; privileges = @('SeChangeNotifyPrivilege') }\n"
            "    \"$k $(if ($null -eq $r.elevated) { 'null' } else { [string]$r.elevated })\"\n"
            "}\n")
        got = dict(line.split() for line in lines)
        self.assertEqual(got, {"1": "null", "2": "null", "3": "False", "4": "False"},
                         f"a SID is parsed (and the token judged) only when the read right before the parse is in time: {got}")

    def test_a1_sibling_the_local_time_round_trip_reads_the_bound_first(self) -> None:
        text = ARTIFACTS_MODULE.read_text(encoding="utf-8")
        body = text[text.index("function Open-AttrCudaProcessBaselinePins"):text.index("function Get-AttrCudaProcessTreeSnapshot")]
        ft = body.index("if (-not $ftOk) { return [pscustomobject]@{ state = 'unverified'")
        conv = body.index("[DateTime]::FromFileTimeUtc($ft).ToLocalTime()")
        guard = "if (& $pinBudgetSpent) { $spentHit.Value = $true; return [pscustomobject]@{ state = 'unverified'; win32Error = 0; probe = $probe; reopen = $reopen; handle = $pinH } }"
        self.assertIn(guard, body[ft:conv], "the time-zone conversion starts only while the bound is not spent")
        sid = body.index("$factSid = [string]([Security.Principal.SecurityIdentifier]::new($factSid)).Value")
        self.assertIn("if (($factSid -is [string]) -and (& $pinBudgetSpent)) { throw [System.InvalidOperationException]::new('deadline-exceeded') }", body[sid - 400:sid])

    def test_a2_the_snapshot_copies_and_filters_nothing_after_the_bound(self) -> None:
        lines = self.pwsh_lines(
            "foreach ($n in 100, 400, 1600) {\n"
            "    $b = [R16CountingTable]::new(); $p = [R16CountingTable]::new()\n"
            "    foreach ($i in 1..$n) { $b.Add([int64](10000 + $i), [int64[]]@(5, 9)); $p.Add([int64](10000 + $i), $true) }\n"
            "    $pins = [pscustomobject]@{ ok = $true; closed = $false; pins = $p }\n"
            # (1) spent from the start: the copy stops at its first key
            "    [R16CountingTable]::Gets = 0; [R16CountingTable]::Probes = 0; [R16CountingTable]::Flip = $false\n"
            "    $s = Get-AttrCudaProcessTreeSnapshot -RootProcessId 201 -Baseline $b -Pins $pins -OperationTimeoutSec 1 -BudgetMs 5000 -Clock { 5000.0 }\n"
            "    $copyGets = [R16CountingTable]::Gets; $copyErr = $s.error\n"
            # (2) in time through the copy, spent the moment the filter starts: the filter stops after its first key
            "    [R16CountingTable]::Gets = 0; [R16CountingTable]::Probes = 0; [R16CountingTable]::Flip = $false\n"
            "    $s = Get-AttrCudaProcessTreeSnapshot -RootProcessId 201 -Baseline $b -Pins $pins -OperationTimeoutSec 1 -BudgetMs 5000 -Clock { if ([R16CountingTable]::Flip) { 5000.0 } else { 0.0 } }\n"
            "    \"$n $copyGets $copyErr $([R16CountingTable]::Probes) $($s.error)\"\n"
            "}\n")
        for line in lines:
            n, copy_gets, copy_err, contains, filter_err = line.split()
            with self.subTest(n=n):
                self.assertEqual((copy_gets, copy_err), ("0", "deadline-exceeded"), f"no baseline key is read once the bound is spent: {line}")
                self.assertEqual((contains, filter_err), ("1", "deadline-exceeded"), f"the pin filter stops at its first key once the bound is spent: {line}")
        self.assertEqual(len(lines), 3, lines)

    def test_a2_siblings_the_tree_wait_decodes_nothing_after_the_bound(self) -> None:
        lines = self.pwsh_lines(
            "foreach ($n in 50, 200, 800) {\n"
            "    $global:r16MemberReads = 0\n"
            "    $members = foreach ($i in 1..$n) { $o = [pscustomobject]@{ creationTicks = [int64]7 }; $o | Add-Member -MemberType ScriptProperty -Name processId -Value { $global:r16MemberReads++; [int64]7001 }; $o }\n"
            "    $others = [R16CountingTable]::new(); $base = [R16CountingTable]::new()\n"
            "    foreach ($i in 1..$n) { $others.Add([int64](20000 + $i), [int64[]]@(5, 9)); $base.Add([int64](30000 + $i), [int64[]]@(5, 9)) }\n"
            "    $snap = [pscustomobject]@{ ok = $true; rootProcessId = [int64]201; rootCreationTicks = [int64]638900000000000000; members = @($members); others = $others; baseline = $base }\n"
            "    [R16CountingTable]::Gets = 0\n"
            "    $w = Wait-AttrCudaProcessTreeGone -Snapshot $snap -WaitMs 5000 -Clock { 5000.0 } -Scan { @() }\n"
            "    \"$n $($global:r16MemberReads) $([R16CountingTable]::Gets) $($w.confirmed) $($w.error)\"\n"
            "}\n")
        for line in lines:
            n, member_reads, gets, confirmed, error = line.split(maxsplit=4)
            with self.subTest(n=n):
                self.assertEqual((member_reads, gets, confirmed), ("0", "0", "False"), f"nothing of the snapshot is decoded once no scan could confirm: {line}")
                self.assertEqual(error, "no-time-to-confirm", line)
        self.assertEqual(len(lines), 3, lines)


# EXPORT-KILL-BASELINE-HANDLE-PIN-1 r17 (adversary pass 24 on 7c5cfc15). R17CountingTable counts every enumeration step of its entries (GetEnumerator) and of its key collection
# (Keys: MoveNext and CopyTo), so a key list materialised with @(...) is seen as n steps; R17CountingList does the same for a member list; R17Row counts every property read of a scan row.
R17_COUNTERS = (
    "Add-Type -TypeDefinition @'\n"
    "public static class R17Steps { public static int Moves; public static int Reads; }\n"
    "public class R17Enum : System.Collections.IEnumerator {\n"
    "    private System.Collections.IEnumerator inner;\n"
    "    public R17Enum(System.Collections.IEnumerator e) { inner = e; }\n"
    "    public bool MoveNext() { R17Steps.Moves++; return inner.MoveNext(); }\n"
    "    public void Reset() { inner.Reset(); }\n"
    "    public object Current { get { return inner.Current; } }\n"
    "}\n"
    "public class R17DictEnum : System.Collections.IDictionaryEnumerator {\n"
    "    private System.Collections.IDictionaryEnumerator inner;\n"
    "    public R17DictEnum(System.Collections.IDictionaryEnumerator e) { inner = e; }\n"
    "    public bool MoveNext() { R17Steps.Moves++; return inner.MoveNext(); }\n"
    "    public void Reset() { inner.Reset(); }\n"
    "    public object Current { get { return inner.Current; } }\n"
    "    public object Key { get { return inner.Key; } }\n"
    "    public object Value { get { return inner.Value; } }\n"
    "    public System.Collections.DictionaryEntry Entry { get { return inner.Entry; } }\n"
    "}\n"
    "public class R17Keys : System.Collections.ICollection {\n"
    "    private System.Collections.ICollection inner;\n"
    "    public R17Keys(System.Collections.ICollection c) { inner = c; }\n"
    "    public int Count { get { return inner.Count; } }\n"
    "    public bool IsSynchronized { get { return false; } }\n"
    "    public object SyncRoot { get { return inner.SyncRoot; } }\n"
    "    public void CopyTo(System.Array a, int i) { R17Steps.Moves += inner.Count; inner.CopyTo(a, i); }\n"
    "    public System.Collections.IEnumerator GetEnumerator() { return new R17Enum(inner.GetEnumerator()); }\n"
    "}\n"
    "public class R17CountingTable : System.Collections.Hashtable {\n"
    "    public override System.Collections.IDictionaryEnumerator GetEnumerator() { return new R17DictEnum(base.GetEnumerator()); }\n"
    "    public override System.Collections.ICollection Keys { get { return new R17Keys(base.Keys); } }\n"
    "}\n"
    "public class R17CountingList : System.Collections.IEnumerable {\n"
    "    private System.Collections.IList items;\n"
    "    public R17CountingList(System.Collections.IList l) { items = l; }\n"
    "    public System.Collections.IEnumerator GetEnumerator() { return new R17Enum(items.GetEnumerator()); }\n"
    "}\n"
    "public class R17Row {\n"
    "    private object p; private object pp; private object s; private object c;\n"
    "    public R17Row(object pid, object ppid, object sess, object cd) { p = pid; pp = ppid; s = sess; c = cd; }\n"
    "    public object ProcessId { get { R17Steps.Reads++; return p; } }\n"
    "    public object ParentProcessId { get { R17Steps.Reads++; return pp; } }\n"
    "    public object SessionId { get { R17Steps.Reads++; return s; } }\n"
    "    public object CreationDate { get { R17Steps.Reads++; return c; } }\n"
    "}\n"
    "'@\n")


@requires_windows_pwsh
class R17NoWorkAfterTheBoundTests(unittest.TestCase):
    """EXPORT-KILL-BASELINE-HANDLE-PIN-1 r17 (adversary pass 24 on 7c5cfc15). A1: the snapshot's baseline copy and pin filter, and the tree wait's members / outsiders / baseline decode,
    copied every key (@(...Keys), @($(...))) before the per-entry bound read, and a later loop copied its keys again after an earlier one was cut. A2: a wait scan that came back past
    -WaitMs had every row decoded (future-row loop, the row tables, SessionId, the walk, the ancestry and the survivor sort) before the first bound read. Each test counts the work done
    after the bound was spent at n, 4n and 16n entries: it must stay at most one step (the enumerator step that reaches the bound read), never grow with n."""

    def pwsh_lines(self, body: str) -> list:
        proc = run_pwsh(["-Command", f"$ErrorActionPreference = 'Stop'; Import-Module '{ARTIFACTS_MODULE}' -Force -DisableNameChecking\n" + R17_COUNTERS + body], timeout=600)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        return [line.strip() for line in proc.stdout.strip().splitlines() if line.strip()]

    def test_a1_the_snapshot_copies_no_key_list_after_the_bound(self) -> None:
        # spend points: (start) spent from the first read; (filter) spent the moment the first pin lookup ran
        lines = self.pwsh_lines(
            "foreach ($n in 100, 400, 1600) {\n"
            "    $b = [R17CountingTable]::new(); $p = [R17CountingTable]::new()\n"
            "    foreach ($i in 1..$n) { $b.Add([int64](10000 + $i), [int64[]]@(5, 9)); $p.Add([int64](10000 + $i), $true) }\n"
            "    $pins = [pscustomobject]@{ ok = $true; closed = $false; pins = $p }\n"
            "    [R17Steps]::Moves = 0\n"
            "    $s = Get-AttrCudaProcessTreeSnapshot -RootProcessId 201 -Baseline $b -Pins $pins -OperationTimeoutSec 1 -BudgetMs 5000 -Clock { 5000.0 }\n"
            "    \"$n start $([R17Steps]::Moves) $($s.error)\"\n"
            "    [R17Steps]::Moves = 0; $global:r17FlipAt = $null\n"
            "    $s = Get-AttrCudaProcessTreeSnapshot -RootProcessId 201 -Baseline $b -Pins $pins -OperationTimeoutSec 1 -BudgetMs 5000 "
            "-Clock { if ($null -eq $global:r17FlipAt -and [R17Steps]::Moves -ge 2) { $global:r17FlipAt = [R17Steps]::Moves }; if ($null -ne $global:r17FlipAt) { 5000.0 } else { 0.0 } }\n"
            "    \"$n filter $([R17Steps]::Moves - [int]$global:r17FlipAt) $($s.error)\"\n"
            "}\n")
        for line in lines:
            n, point, steps, error = line.split()
            with self.subTest(n=n, point=point):
                self.assertLessEqual(int(steps), 1, f"no key list is copied once the bound is spent: {line}")
                self.assertEqual(error, "deadline-exceeded", line)
        self.assertEqual(len(lines), 6, lines)

    def test_a1_the_tree_wait_copies_no_key_list_after_the_bound(self) -> None:
        # spend points: (start) spent before the members; (members) spent the moment the members were all decoded (the outsiders and the baseline then copy nothing)
        lines = self.pwsh_lines(
            "foreach ($n in 50, 200, 800) {\n"
            "    $list = [System.Collections.ArrayList]::new(); foreach ($i in 1..$n) { [void]$list.Add([pscustomobject]@{ processId = [int64](7000 + $i); creationTicks = [int64]7 }) }\n"
            "    $others = [R17CountingTable]::new(); $base = [R17CountingTable]::new()\n"
            "    foreach ($i in 1..$n) { $others.Add([int64](20000 + $i), [int64[]]@(5, 9)); $base.Add([int64](30000 + $i), [int64[]]@(5, 9)) }\n"
            "    $snap = [pscustomobject]@{ ok = $true; rootProcessId = [int64]201; rootCreationTicks = [int64]638900000000000000; members = [R17CountingList]::new($list); others = $others; baseline = $base }\n"
            "    [R17Steps]::Moves = 0\n"
            "    $w = Wait-AttrCudaProcessTreeGone -Snapshot $snap -WaitMs 5000 -Clock { 5000.0 } -Scan { @() }\n"
            "    \"$n start $([R17Steps]::Moves) $($w.confirmed) $($w.error)\"\n"
            "    [R17Steps]::Moves = 0; $global:r17FlipAt = $null; $global:r17N = $n\n"
            "    $w = Wait-AttrCudaProcessTreeGone -Snapshot $snap -WaitMs 5000 -Scan { @() } "
            "-Clock { if ($null -eq $global:r17FlipAt -and [R17Steps]::Moves -gt $global:r17N) { $global:r17FlipAt = [R17Steps]::Moves }; if ($null -ne $global:r17FlipAt) { 5000.0 } else { 0.0 } }\n"
            "    \"$n members $([R17Steps]::Moves - [int]$global:r17FlipAt) $($w.confirmed) $($w.error)\"\n"
            "}\n")
        for line in lines:
            n, point, steps, confirmed, error = line.split(maxsplit=4)
            with self.subTest(n=n, point=point):
                self.assertLessEqual(int(steps), 1, f"no member list or key list is copied once the bound is spent: {line}")
                self.assertEqual((confirmed, error), ("False", "no-time-to-confirm"), line)
        self.assertEqual(len(lines), 6, lines)

    def test_a2_a_late_wait_scan_decodes_no_row(self) -> None:
        # the scan is dispatched at 100 ms and returns at each swept time (ms) of a 5000 ms bound; a return at or past the bound decodes no row, one inside it decodes them (the control)
        lines = self.pwsh_lines(
            "foreach ($n in 100, 400, 1600) {\n"
            "    $global:r17Rows = @(foreach ($i in 1..$n) { [R17Row]::new([uint32](10000 + $i), [uint32]4, [uint32]1, [datetime]::new([int64]638900000000000000, [DateTimeKind]::Utc)) })\n"
            "    foreach ($ret in 4000.0, 4999.9, 5000.0, 5000.1, 5001.0, 6000.0) {\n"
            "        $snap = [pscustomobject]@{ ok = $true; rootProcessId = [int64]201; rootCreationTicks = [int64]638900000600000000; members = @(); others = @{}; baseline = @{} }\n"
            "        $global:r17T = 100.0; $global:r17Ret = $ret; [R17Steps]::Reads = 0\n"
            "        $w = Wait-AttrCudaProcessTreeGone -Snapshot $snap -WaitMs 5000 -NowTicks 638900001000000000 -Clock { $global:r17T } "
            "-Scan { $global:r17T = $global:r17Ret; [R17Steps]::Reads = 0; $global:r17Rows }\n"
            "        \"$n $ret $([R17Steps]::Reads) $($w.confirmed) $($w.error)\"\n"
            "    }\n"
            "}\n")
        for line in lines:
            n, ret, reads, confirmed, error = line.split(maxsplit=4)
            with self.subTest(n=n, ret=ret):
                self.assertEqual(confirmed, "False", line)
                if float(ret) >= 5000.0:
                    self.assertEqual((reads, error), ("0", "scan-ended-past-the-bound"), f"a scan that came back at or past the bound decodes no row: {line}")
                else:
                    self.assertGreater(int(reads), 0, f"control: a scan back inside the bound is decoded: {line}")
        self.assertEqual(len(lines), 18, lines)

    def test_a1_a2_no_key_list_copy_and_a_bound_read_after_the_wait_scan(self) -> None:
        text = ARTIFACTS_MODULE.read_text(encoding="utf-8")
        snap = text[text.index("function Get-AttrCudaProcessTreeSnapshot"):text.index("function Wait-AttrCudaProcessTreeGone")]
        tree = snap[snap.index("$unknown = { param([string]$Why)"):]
        wait = text[text.index("function Wait-AttrCudaProcessTreeGone"):text.index("function Get-AttrCudaProcessCpuSnapshot")]
        opener = text[text.index("function Open-AttrCudaProcessBaselinePins"):text.index("function Get-AttrCudaProcessTreeSnapshot")]
        for name, body in (("snapshot", tree), ("wait", wait)):
            with self.subTest(body=name):
                self.assertIsNone(re.search(r"@\(\$[A-Za-z]+(\.PSBase)?\.Keys\)", body), f"{name}: a key list copied before the per-entry bound read")
                self.assertNotIn("@($(", body, f"{name}: a member list copied before the per-entry bound read")
        # (the opener's other key copy, @($dr.PSBase.Keys), walks ONE pin record's own dictionary, a few keys, not the baseline)
        self.assertNotIn("@($Baseline.PSBase.Keys)", opener, "opener: the baseline's key list copied before the per-pid bound read")
        loop = opener.index("foreach ($bk in $Baseline.PSBase.Keys) {")
        self.assertTrue(opener[loop:loop + 200].split("\n")[1].strip().startswith("if (& $pinBudgetSpent) { throw"), "the opener's first read of every pid is the bound")
        scan = wait.index("$rows = if ($null -ne $Scan) { @(& $Scan) }")
        after = wait[scan:wait.index("\n", wait.index("\n", scan) + 1)]
        self.assertIn("if (& $scanLate) { $lastError = 'scan-ended-past-the-bound'; break }", after, "the statement right after the wait's scan reads the bound")
        # r17 fix iteration 1 (adversary pass 25 A3 on 5a4c7b38, pre-existing): the walk's queue reads the bound on every dequeue, not only per child (20001 queued pids with no children
        # each ran Dequeue and the no-children continue after the bound)
        walk = wait.index("            while ($queue.Count -gt 0) {")
        self.assertEqual(wait[walk:].split("\n")[1].strip(), "if (& $scanLate) { $lastError = 'scan-ended-past-the-bound'; break scanLoop }", "the wait's walk reads the bound first on every dequeue")


@requires_windows_pwsh
class R17NativeReturnReadsTheBoundTests(unittest.TestCase):
    """EXPORT-KILL-BASELINE-HANDLE-PIN-1 r17 (adversary pass 24 A3 on 7c5cfc15): the job list (QueryInformationJobObject), the token's privilege list (GetTokenInformation) and its SID
    (ConvertSidToStringSidW) decoded a result that came back past the bound before the next bound read. Each native wrapper now reads its spent check right after the call returns, before
    any decode; spent: the typed no-answer (null). The type names are read from the module source, so the test runs against whichever definition the module compiles.
    Also the pass 1 advisories on the job wait: A5 (a -Clock that writes a number and then throws read as that number) and A6 (the -Sleep seam's output leaked into the result)."""

    def pwsh_json(self, body: str) -> dict:
        text = ARTIFACTS_MODULE.read_text(encoding="utf-8")
        job = re.search(r"-Name (ProcessJobNative\d+) ", text).group(1)
        pin = re.search(r"-Name (ProcessPinNative\d+) ", text).group(1)
        proc = run_pwsh(["-Command", f"$ErrorActionPreference = 'Stop'; Import-Module '{ARTIFACTS_MODULE}' -Force -DisableNameChecking\n"
                         f"$jobType = 'AttrCudaWin32.{job}'; $pinType = 'AttrCudaWin32.{pin}'\n" + body], timeout=300)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        return json.loads(proc.stdout.strip().splitlines()[-1])

    def test_a3_a_native_answer_that_came_back_past_the_bound_is_not_decoded(self) -> None:
        # each spent callback answers in time on its first k reads and spent from read k+1; k = the reads up to and including the one right before the native call
        got = self.pwsh_json(
            "$o = [ordered]@{}\n"
            "$job = Enter-AttrCudaProcessJob; $o['jobOk'] = [bool]$job.ok\n"
            "foreach ($k in 1, 2) { $global:c = 0; $r = ($jobType -as [type])::ListedPids($job.handle, [Func[bool]]{ $global:c++; $global:c -gt $k }); $o[\"list$k\"] = @($r).Count; $o[\"listNull$k\"] = ($null -eq $r) }\n"
            "& (Get-Module AttrCudaArtifacts) { Initialize-AttrCudaProcessPinNative }\n"
            # (UserSid reads: the token open, before and after the sizing read, before and after the filling read, before ConvertSidToStringSidW (6), and right after it (7))
            "foreach ($k in 6, 7) { $global:c = 0; $r = ($pinType -as [type])::UserSid([Func[bool]]{ $global:c++; $global:c -gt $k }); $o[\"sidNull$k\"] = ($null -eq $r) }\n"
            "$o | ConvertTo-Json -Compress\n")
        self.assertTrue(got["jobOk"], got)
        self.assertTrue(got["listNull1"], f"a job list whose callback read spent right after the query is not decoded: {got}")
        self.assertFalse(got["listNull2"], f"control: a list read in time is decoded: {got}")
        self.assertTrue(got["sidNull6"], f"a SID whose callback read spent right after ConvertSidToStringSidW is not decoded: {got}")
        self.assertFalse(got["sidNull7"], f"control: a SID read in time is decoded: {got}")

    def test_a3_every_native_call_is_followed_by_a_spent_read(self) -> None:
        text = ARTIFACTS_MODULE.read_text(encoding="utf-8")
        for call, guard in (
                ("'        if (!QueryInformationJobObject(h, 3, buf, len, IntPtr.Zero)) { return null; }',", "'        if (spent()) { return null; }',"),
                ("'        if (!GetTokenInformation(token, 3, buf, need, out got)) { return null; }',", "'        if (spent()) { return null; }',"),
                ("'            if (!ConvertSidToStringSidW(sid, out text)) { return null; }',", "'            try { if (spent()) { return null; } return Marshal.PtrToStringUni(text); } finally { LocalFree(text); }',"),
                ("'        if (!CheckTokenMembership(IntPtr.Zero, sid, out member)) { return -1; }',", "'        if (spent()) { return -1; }',"),
                # r17 fix iteration 1 (adversary pass 25 A1 on 5a4c7b38): the sizing reads and each privilege lookup, too (a late size was validated and allocated, a late name decoded)
                ("'    GetTokenInformation(token, 3, IntPtr.Zero, 0, out need);',", "'    if (spent()) { return null; }',"),
                ("'            if (!LookupPrivilegeNameW(null, ref luid, sb, ref len)) { return null; }',", "'            if (spent()) { return null; }',"),
                ("'        GetTokenInformation(token, 1, IntPtr.Zero, 0, out need);',", "'        if (spent()) { return null; }',"),
                ("'            if (!GetTokenInformation(token, 1, buf, need, out got)) { return null; }',", "'            if (spent()) { return null; }',")):
            with self.subTest(call=call):
                at = text.index(call) + len(call)
                nxt = text[at:].lstrip("\r\n ").split("\n")[0].strip()
                if nxt.startswith("#"):
                    nxt = text[at:].lstrip("\r\n ").split("\n")[1].strip()
                self.assertEqual(nxt, guard, f"the line right after the native call reads the spent check: {call}")

    def test_a5_a6_the_job_wait_clock_and_sleep_seams(self) -> None:
        got = self.pwsh_json(
            "$o = [ordered]@{}\n"
            "$jobRec = [pscustomobject]@{ ok = $true; closed = $false; handle = [object]::new(); selfPid = [int64]$PID }\n"
            "$w = @(Wait-AttrCudaProcessJobEmpty -Job $jobRec -WaitMs 5000 -RootInJob { $true } -ReadPids { @([int64]$PID) } -Clock { 0.0; throw 'clock broke' })\n"
            "$o['throwConfirmed'] = $w[-1].confirmed; $o['throwError'] = $w[-1].error\n"
            "$global:reads = 0\n"
            "$w = @(Wait-AttrCudaProcessJobEmpty -Job $jobRec -WaitMs 5000 -RootInJob { $true } -ReadPids { $global:reads++; if ($global:reads -eq 1) { @([int64]$PID, [int64]999999) } else { @([int64]$PID) } } -Clock { 0.0 } -Sleep { param($Ms) 'leaked' })\n"
            "$o['sleepCount'] = $w.Count; $o['sleepConfirmed'] = $w[-1].confirmed\n"
            "$o | ConvertTo-Json -Compress\n")
        self.assertEqual((got["throwConfirmed"], got["throwError"]), (False, "deadline-exceeded"), f"A5: a clock that wrote a number and then threw is unreadable (NaN: spent): {got}")
        self.assertEqual((got["sleepCount"], got["sleepConfirmed"]), (1, True), f"A6: the -Sleep seam's output never joins the result: {got}")

    def test_pass26_a3_a_late_read_leaves_the_last_in_time_survivors_standing(self) -> None:
        # r17 fix iteration 2 (adversary pass 26 A3 on 33a1eb6b, introduced, major). The clock turns late at the k-th read after the last read (or scan) returns, swept k = 0..24: a
        # wait that ends 'scan-ended-past-the-bound' (tree) or past the bound (job) reports the survivors of the last read that ENDED in time, never those of the late one.
        got = self.pwsh_json(
            "$o = [ordered]@{}\n"
            "$t0 = [datetime]::new([int64]638900000000000000, [DateTimeKind]::Utc)\n"
            "$tree = foreach ($k in 0..24) {\n"
            "    $snap = [pscustomobject]@{ ok = $true; rootProcessId = [int64]201; rootCreationTicks = [int64]$t0.Ticks; members = @(); others = @{}; baseline = @{} }\n"
            "    $global:after = $null; $global:k = $k\n"
            "    $w = Wait-AttrCudaProcessTreeGone -Snapshot $snap -WaitMs 5000 -NowTicks ($t0.Ticks + 100000000) "
            "-Clock { if ($null -eq $global:after) { 100.0 } else { $global:after++; if ($global:after -gt $global:k) { 5000.1 } else { 4000.0 } } } "
            "-Scan { $global:after = 0; @([pscustomobject]@{ ProcessId = [uint32]202; ParentProcessId = [uint32]201; SessionId = [uint32]1; CreationDate = $t0.AddSeconds(1) }) }\n"
            "    \"$k|$($w.error)|$(@($w.survivors) -join ',')\"\n"
            "}\n"
            "$o['tree'] = @($tree)\n"
            "$jobRec = [pscustomobject]@{ ok = $true; closed = $false; handle = [object]::new(); selfPid = [int64]$PID }\n"
            "$job = foreach ($k in 0..4) {\n"
            "    $global:reads = 0; $global:after = $null; $global:k = $k\n"
            "    $w = Wait-AttrCudaProcessJobEmpty -Job $jobRec -WaitMs 15000 -RootInJob { $true } -Sleep { param($Ms) } "
            "-ReadPids { $global:reads++; if ($global:reads -eq 1) { @([int64]$PID, [int64]700) } else { $global:after = 0; @([int64]$PID) } } "
            "-Clock { if ($null -eq $global:after) { 0.0 } else { $global:after++; if ($global:after -gt $global:k) { 15000.0 } else { 0.0 } } }\n"
            "    \"$k|$($w.confirmed)|$($w.error)|$(@($w.survivors) -join ',')\"\n"
            "}\n"
            "$o['job'] = @($job)\n"
            "$o | ConvertTo-Json -Compress\n")
        bad = []
        for row in got["tree"]:
            k, error, survivors = row.split("|")
            if error == "scan-ended-past-the-bound" and survivors != "":
                bad.append(("tree", row))
            elif error == "survivors" and survivors != "202":
                bad.append(("tree", row))
        for row in got["job"]:
            k, confirmed, error, survivors = row.split("|")
            if confirmed == "False" and survivors != "700":
                bad.append(("job", row))
        self.assertEqual(bad, [], f"a late read or scan replaced the survivors of the last in-time one: {got}")
        self.assertIn("survivors", {r.split("|")[1] for r in got["tree"]}, f"control: an in-time scan reports its survivor: {got}")
        self.assertIn("True", {r.split("|")[1] for r in got["job"]}, f"control: an in-time empty list confirms: {got}")


if __name__ == "__main__":
    unittest.main()
