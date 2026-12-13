"""Unit tests for the Ultra-Magnus auto-smoke & multi-flavor analyzer suite."""

from __future__ import annotations

import importlib.util
import json
import os
import re
import shutil
import struct
import subprocess
import tempfile
import unittest
import zlib
from pathlib import Path
from typing import Iterable, Tuple

from tools.repo_hygiene.synthetic_mlv import MLV_EXTENSION, write_synthetic_mlv

ROOT = Path(__file__).resolve().parents[2]
ANALYZER_PATH = ROOT / "tools" / "profiling" / "analyze-multiflavor-matrix.py"
RUNNER_PATH = ROOT / "tools" / "profiling" / "run-um-auto-smoke.ps1"
EXAMPLE_MANIFEST_PATH = ROOT / "tools" / "profiling" / "um-auto-smoke-manifest.example.json"
SELF_PATH = Path(__file__).resolve()


def _load_analyzer():
    spec = importlib.util.spec_from_file_location("analyze_multiflavor_matrix", ANALYZER_PATH)
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def _png_chunk(ctype: bytes, data: bytes) -> bytes:
    crc = zlib.crc32(ctype + data) & 0xFFFFFFFF
    return struct.pack(">I4s", len(data), ctype) + data + struct.pack(">I", crc)


def _encode_png(
    w: int,
    h: int,
    rows: Iterable[bytes],
    color_type: int = 2,
    bit_depth: int = 8,
    filter_type: int = 0,
    interlace: int = 0,
) -> bytes:
    bpp = {0: 1, 2: 3, 4: 2, 6: 4}[color_type] * (bit_depth // 8)
    stride = w * bpp
    raw = bytearray()
    prev = bytes(stride)
    for row in rows:
        assert len(row) == stride
        raw.append(filter_type)
        if filter_type == 0:
            raw.extend(row)
        elif filter_type == 1:
            for i in range(stride):
                a = row[i - bpp] if i >= bpp else 0
                raw.append((row[i] - a) & 0xFF)
        elif filter_type == 2:
            for i in range(stride):
                raw.append((row[i] - prev[i]) & 0xFF)
        elif filter_type == 3:
            for i in range(stride):
                a = row[i - bpp] if i >= bpp else 0
                raw.append((row[i] - ((a + prev[i]) >> 1)) & 0xFF)
        elif filter_type == 4:
            for i in range(stride):
                a = row[i - bpp] if i >= bpp else 0
                b = prev[i]
                c = prev[i - bpp] if i >= bpp else 0
                p = a + b - c
                pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
                pr = a if (pa <= pb and pa <= pc) else (b if pb <= pc else c)
                raw.append((row[i] - pr) & 0xFF)
        prev = row

    ihdr = struct.pack(">IIBBBBB", w, h, bit_depth, color_type, 0, 0, interlace)
    return (
        b"\x89PNG\r\n\x1a\n"
        + _png_chunk(b"IHDR", ihdr)
        + _png_chunk(b"IDAT", zlib.compress(bytes(raw), 1))
        + _png_chunk(b"IEND", b"")
    )


def _make_windowed_frame(
    w: int,
    h: int,
    video_rgb: Tuple[int, int, int],
    left_dock: int = 40,
    right_dock: int = 50,
    top_bar: int = 16,
    bottom_bar: int = 24,
    letterbox: int = 20,
    right_black_widget: bool = True,
) -> bytes:
    """Synthesize a windowed MLVApp-like screenshot with gray docks, timeline,
    pure-black letterbox, and an optional black Gradation Curves widget in the right dock."""
    rows = []
    vx0 = left_dock
    vx1 = w - right_dock
    vy0 = top_bar + letterbox
    vy1 = h - bottom_bar - letterbox
    chrome = bytes((42, 42, 42))
    black = bytes((0, 0, 0))
    timeline = bytes((38, 120, 210))
    vr, vg, vb = video_rgb
    for y in range(h):
        row = bytearray(w * 3)
        for x in range(w):
            off = x * 3
            if y < top_bar:
                row[off : off + 3] = chrome
            elif y >= h - bottom_bar:
                row[off : off + 3] = timeline if y == h - bottom_bar + 4 else chrome
            elif x < vx0:
                row[off : off + 3] = chrome
            elif x >= vx1:
                if right_black_widget and int(h * 0.78) <= y <= int(h * 0.90):
                    row[off : off + 3] = black
                else:
                    row[off : off + 3] = chrome
            elif vy0 <= y < vy1:
                dx = (x - vx0) * 16 // max(1, vx1 - vx0)
                row[off] = max(0, min(255, vr + dx - 8))
                row[off + 1] = max(0, min(255, vg + dx - 8))
                row[off + 2] = max(0, min(255, vb + dx - 8))
            else:
                row[off : off + 3] = black
        rows.append(bytes(row))
    return _encode_png(w, h, rows, color_type=2, bit_depth=8, filter_type=1)


class UmAutoSmokeSuiteTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.mod = _load_analyzer()

    def test_png_decoder_all_filters_16bit_and_interlace_rejection(self) -> None:
        w, h = 24, 16
        flat_rows = []
        for y in range(h):
            r = bytearray()
            for x in range(w):
                r.extend(((x * 9 + y * 5) & 0xFF, (x * 3 + y * 11) & 0xFF, (x * 7 + y * 13) & 0xFF))
            flat_rows.append(bytes(r))
        expected = b"".join(flat_rows)

        with tempfile.TemporaryDirectory() as tmp:
            for flt in range(5):
                p = Path(tmp) / f"rgb_f{flt}.png"
                p.write_bytes(_encode_png(w, h, flat_rows, color_type=2, bit_depth=8, filter_type=flt))
                dw, dh, out = self.mod.decode_png_rgb8(p)
                self.assertEqual((dw, dh), (w, h))
                self.assertEqual(bytes(out), expected, f"Mismatch on PNG filter {flt}")

            # RGBA8
            rgba_rows = []
            for row in flat_rows:
                rr = bytearray()
                for i in range(0, len(row), 3):
                    rr.extend((row[i], row[i + 1], row[i + 2], 255))
                rgba_rows.append(bytes(rr))
            p_rgba = Path(tmp) / "rgba.png"
            p_rgba.write_bytes(_encode_png(w, h, rgba_rows, color_type=6, bit_depth=8, filter_type=4))
            dw, dh, out = self.mod.decode_png_rgb8(p_rgba)
            self.assertEqual((dw, dh), (w, h))
            self.assertEqual(bytes(out), expected)

            # RGB16 (big-endian 16-bit -> high byte preserved as RGB8)
            rgb16_rows = []
            for row in flat_rows:
                r16 = bytearray()
                for byte_val in row:
                    r16.extend((byte_val, 0x7F))
                rgb16_rows.append(bytes(r16))
            p16 = Path(tmp) / "rgb16.png"
            p16.write_bytes(_encode_png(w, h, rgb16_rows, color_type=2, bit_depth=16, filter_type=1))
            dw, dh, out = self.mod.decode_png_rgb8(p16)
            self.assertEqual((dw, dh), (w, h))
            self.assertEqual(bytes(out), expected)

            # Gray8
            gray_rows = [bytes((x * 10 + y) & 0xFF for x in range(w)) for y in range(h)]
            p_gray = Path(tmp) / "gray.png"
            p_gray.write_bytes(_encode_png(w, h, gray_rows, color_type=0, bit_depth=8, filter_type=2))
            dw, dh, out = self.mod.decode_png_rgb8(p_gray)
            self.assertEqual((dw, dh), (w, h))
            self.assertEqual(out[0], gray_rows[0][0])
            self.assertEqual(out[1], gray_rows[0][0])
            self.assertEqual(out[2], gray_rows[0][0])

            # Interlaced PNG must be rejected cleanly
            p_ilace = Path(tmp) / "interlaced.png"
            p_ilace.write_bytes(_encode_png(w, h, flat_rows, color_type=2, bit_depth=8, filter_type=0, interlace=1))
            with self.assertRaises(ValueError):
                self.mod.decode_png_rgb8(p_ilace)

    def test_detect_video_box_consensus_crop_and_tiny_box_clamping(self) -> None:
        w, h = 400, 240
        png = _make_windowed_frame(
            w, h, (110, 95, 85), left_dock=40, right_dock=50, top_bar=16, bottom_bar=24, letterbox=24
        )
        with tempfile.TemporaryDirectory() as tmp:
            p = Path(tmp) / "win.png"
            p.write_bytes(png)
            dw, dh, rgb = self.mod.decode_png_rgb8(p)
            vx0, vy0, vx1, vy1, layout = self.mod.detect_video_box(dw, dh, rgb)
            self.assertEqual(layout, "windowed")
            self.assertAlmostEqual(vx0, 40, delta=2)
            self.assertAlmostEqual(vx1, 350, delta=2)
            self.assertAlmostEqual(vy0, 40, delta=2)
            self.assertAlmostEqual(vy1, 192, delta=2)

            # Tiny box clamping (down to 2x2 and out-of-range coordinates) must never fail
            tiny_grid = self.mod.sample_video_grid(dw, dh, rgb, (0, 0, 2, 2))
            self.assertEqual(len(tiny_grid), self.mod.GRID_W * self.mod.GRID_H)
            edge_grid = self.mod.sample_video_grid(dw, dh, rgb, (dw - 1, dh - 1, dw + 50, dh + 50))
            self.assertEqual(len(edge_grid), self.mod.GRID_W * self.mod.GRID_H)

        # Consensus crop: an over-cropped dark flavor inherits the shared median box
        detected = {
            "classic": (400, 240, (40, 40, 350, 192), "windowed"),
            "cinematic": (400, 240, (40, 41, 350, 191), "windowed"),
            "film": (400, 240, (40, 40, 350, 192), "windowed"),
            "vision50d": (400, 240, (40, 90, 350, 130), "windowed"),  # dark over-crop
            "alexa": (400, 240, (40, 40, 350, 192), "windowed"),
        }
        consensus = self.mod.compute_consensus_boxes(detected)
        for fl in detected:
            self.assertEqual(consensus[fl], (40, 40, 350, 192))

    def test_analyze_directory_passes_distinct_flavors_and_catches_all_failures(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            png_dir = root / "pngs"
            out_dir = root / "out"
            png_dir.mkdir()

            flavor_colors = {
                "classic": (120, 110, 100),
                "cinematic": (105, 92, 82),
                "film": (118, 122, 116),
                "vision50d": (140, 115, 85),
                "alexa": (108, 110, 104),
            }
            for fl, col in flavor_colors.items():
                (png_dir / f"sample clip#1-{fl}.png").write_bytes(
                    _make_windowed_frame(320, 200, col, right_dock=40)
                )

            # Drop an unrelated stale PNG into png_dir; when results.json is provided it must be ignored
            (png_dir / "stale_clip-classic.png").write_bytes(_make_windowed_frame(320, 200, (5, 5, 5)))

            results = {
                "planned_perf_legs": [{"name": "GPU_WIN_S1", "clip_base": "sample clip#1"}],
                "planned_flavor_legs": [
                    {"name": f"sample clip#1-{fl}", "clip_base": "sample clip#1", "flavor": fl, "scene_type": "daytime"}
                    for fl in flavor_colors
                ],
                "perf_legs": [
                    {
                        "name": "GPU_WIN_S1",
                        "mode": "GPU_WIN",
                        "scale": 1,
                        "exit_code": 0,
                        "timed_out": False,
                        "presented_fps": 23.97,
                        "presented_frames": 480,
                        "avg_render_work_ms": 0.55,
                        "gpu_nr": 480,
                        "gpu_rb": 0,
                        "passed": True,
                        "fail_reason": "",
                    }
                ],
                "flavor_legs": [
                    {
                        "clip_base": "sample clip#1",
                        "flavor": fl,
                        "scene_type": "daytime",
                        "png_path": str(png_dir / f"sample clip#1-{fl}.png"),
                        "exit_code": 0,
                        "timed_out": False,
                        "passed": True,
                        "presented_fps": 23.95,
                        "presented_frames": 480,
                        "gpu_nr": 480,
                        "gpu_rb": 0,
                        "look_assist_safety_fallback": False,
                    }
                    for fl in flavor_colors
                ],
            }
            res_path = root / "results.json"
            res_path.write_text(json.dumps(results), encoding="utf-8")

            rep = self.mod.analyze_directory(png_dir, out_dir, results_json=res_path, min_pair_mae=3.0)
            self.assertTrue(rep["passed"], rep["failures"])
            self.assertNotIn("stale_clip", rep["clips"])
            gallery = (out_dir / "gallery.html").read_text(encoding="utf-8")
            self.assertIn("ARRI Alexa", gallery)
            # URL-encoded space and '#' in gallery img src
            self.assertIn("sample%20clip%231-alexa.png", gallery)

            # Mutation 1: collapse alexa onto film -> must FAIL flavor collapse gate
            (png_dir / "sample clip#1-alexa.png").write_bytes(
                _make_windowed_frame(320, 200, flavor_colors["film"], right_dock=40)
            )
            rep_collapse = self.mod.analyze_directory(png_dir, out_dir, results_json=res_path, min_pair_mae=3.0)
            self.assertFalse(rep_collapse["passed"])
            self.assertTrue(any("flavor collapse" in f for f in rep_collapse["failures"]))

            # Mutation 2: inconsistent capture geometry across flavors -> must FAIL geometry gate
            (png_dir / "sample clip#1-alexa.png").write_bytes(
                _make_windowed_frame(400, 240, flavor_colors["alexa"], right_dock=40)
            )
            rep_geom = self.mod.analyze_directory(png_dir, out_dir, results_json=res_path, min_pair_mae=3.0)
            self.assertFalse(rep_geom["passed"])
            self.assertTrue(any("inconsistent capture geometry/layout" in f for f in rep_geom["failures"]))

            # Restore alexa; Mutation 3: 99% GPU Tex NR (479/480) -> must FAIL strict 100% gate
            (png_dir / "sample clip#1-alexa.png").write_bytes(
                _make_windowed_frame(320, 200, flavor_colors["alexa"], right_dock=40)
            )
            results["flavor_legs"][0]["gpu_nr"] = 479
            res_path.write_text(json.dumps(results), encoding="utf-8")
            rep_nr = self.mod.analyze_directory(png_dir, out_dir, results_json=res_path, min_pair_mae=3.0)
            self.assertFalse(rep_nr["passed"])
            self.assertTrue(any("GPU Tex NR not 100%" in f for f in rep_nr["failures"]))

            # Mutation 4: passed=None (not strictly True) -> must FAIL closed
            results["flavor_legs"][0]["gpu_nr"] = 480
            results["flavor_legs"][0]["passed"] = None
            res_path.write_text(json.dumps(results), encoding="utf-8")
            rep_null_pass = self.mod.analyze_directory(png_dir, out_dir, results_json=res_path, min_pair_mae=3.0)
            self.assertFalse(rep_null_pass["passed"])
            self.assertTrue(any("capture gate not passed" in f for f in rep_null_pass["failures"]))

            # Mutation 5: missing planned perf leg + missing planned flavor leg -> must FAIL closed
            results["flavor_legs"][0]["passed"] = True
            results["planned_perf_legs"].append({"name": "GPU_60P_S1", "clip_base": "sample clip#1"})
            saved_last_flavor = results["flavor_legs"].pop()
            res_path.write_text(json.dumps(results), encoding="utf-8")
            rep_missing_plan = self.mod.analyze_directory(png_dir, out_dir, results_json=res_path, min_pair_mae=3.0)
            self.assertFalse(rep_missing_plan["passed"])
            self.assertTrue(any("GPU_60P_S1: planned leg missing" in f for f in rep_missing_plan["failures"]))
            self.assertTrue(any("planned flavor leg missing" in f for f in rep_missing_plan["failures"]))

            # Restore planned perf & flavor legs; Mutation 6: missing PNG for an expected flavor -> non-zero CLI exit
            results["planned_perf_legs"].pop()
            results["flavor_legs"].append(saved_last_flavor)
            res_path.write_text(json.dumps(results), encoding="utf-8")
            (png_dir / "sample clip#1-film.png").unlink()
            rc = self.mod.main(["--png-dir", str(png_dir), "--out-dir", str(out_dir), "--results-json", str(res_path)])
            self.assertNotEqual(rc, 0)

            # Mutation 7: recorded png_path missing/invalid must NEVER fall back to a stale PNG in png_dir
            stale_res = root / "stale_png_path_results.json"
            stale_res.write_text(
                json.dumps(
                    {
                        "planned_flavor_legs": [
                            {"clip_base": "sample clip#1", "flavor": "classic"},
                            {"clip_base": "sample clip#1", "flavor": "alexa"},
                        ],
                        "flavor_legs": [
                            {
                                "clip_base": "sample clip#1",
                                "flavor": "classic",
                                "png_path": str(png_dir / "sample clip#1-classic.png"),
                                "exit_code": 0,
                                "timed_out": False,
                                "passed": True,
                                "presented_frames": 480,
                                "gpu_nr": 480,
                                "gpu_rb": 0,
                            },
                            {
                                "clip_base": "sample clip#1",
                                "flavor": "alexa",
                                "png_path": str(root / "nonexistent-alexa.png"),
                                "exit_code": 0,
                                "timed_out": False,
                                "passed": True,
                                "presented_frames": 480,
                                "gpu_nr": 480,
                                "gpu_rb": 0,
                            },
                        ],
                    }
                ),
                encoding="utf-8",
            )
            rep_stale = self.mod.analyze_directory(png_dir, out_dir, results_json=stale_res)
            self.assertFalse(rep_stale["passed"])
            self.assertTrue(any("recorded png_path missing or invalid" in f for f in rep_stale["failures"]))

            # Mutation 7b: omitted png_path key on a captured row with a leftover PNG in png_dir -> MUST FAIL closed
            omitted_res = root / "omitted_png_path_results.json"
            omitted_res.write_text(
                json.dumps(
                    {
                        "planned_flavor_legs": [
                            {"clip_base": "sample clip#1", "flavor": "classic", "png_name": "sample clip#1-classic.png"},
                            {"clip_base": "sample clip#1", "flavor": "alexa", "png_name": "sample clip#1-alexa.png"},
                        ],
                        "flavor_legs": [
                            {
                                "clip_base": "sample clip#1",
                                "flavor": "classic",
                                "png_path": str(png_dir / "sample clip#1-classic.png"),
                                "exit_code": 0,
                                "timed_out": False,
                                "passed": True,
                                "presented_frames": 480,
                                "gpu_nr": 480,
                                "gpu_rb": 0,
                            },
                            {
                                "clip_base": "sample clip#1",
                                "flavor": "alexa",
                                # png_path intentionally omitted even though sample clip#1-alexa.png exists in png_dir
                                "exit_code": 0,
                                "timed_out": False,
                                "passed": True,
                                "presented_frames": 480,
                                "gpu_nr": 480,
                                "gpu_rb": 0,
                            },
                        ],
                    }
                ),
                encoding="utf-8",
            )
            rep_omitted = self.mod.analyze_directory(png_dir, out_dir, results_json=omitted_res)
            self.assertFalse(rep_omitted["passed"])
            self.assertTrue(any("recorded png_path missing or invalid" in f for f in rep_omitted["failures"]))

            # Mutation 8: < 2 valid flavors MUST fail closed even if results.json only declared 1 flavor
            one_dir = root / "one_png"
            one_dir.mkdir()
            (one_dir / "clipA-classic.png").write_bytes(_make_windowed_frame(320, 200, (120, 110, 100), right_dock=40))
            one_res = root / "one_results.json"
            one_res.write_text(
                json.dumps(
                    {
                        "planned_flavor_legs": [
                            {"clip_base": "clipA", "flavor": "classic"},
                        ],
                        "flavor_legs": [
                            {
                                "clip_base": "clipA",
                                "flavor": "classic",
                                "png_path": str(one_dir / "clipA-classic.png"),
                                "exit_code": 0,
                                "timed_out": False,
                                "passed": True,
                                "presented_frames": 480,
                                "gpu_nr": 480,
                                "gpu_rb": 0,
                            }
                        ],
                    }
                ),
                encoding="utf-8",
            )
            rep_one = self.mod.analyze_directory(one_dir, out_dir, results_json=one_res)
            self.assertFalse(rep_one["passed"])
            self.assertTrue(any("fewer than 2 valid flavors" in f for f in rep_one["failures"]))

            # Mutation 9: JSON null arrays + empty PNG directory -> resilient load & fail-closed
            empty_dir = root / "empty_pngs"
            empty_dir.mkdir()
            null_res = root / "null_results.json"
            null_res.write_text(json.dumps({"perf_legs": None, "flavor_legs": None}), encoding="utf-8")
            rc_empty = self.mod.main(["--png-dir", str(empty_dir), "--out-dir", str(out_dir), "--results-json", str(null_res)])
            self.assertNotEqual(rc_empty, 0)

    def test_runner_telemetry_regexes_and_guardrails(self) -> None:
        ps = RUNNER_PATH.read_text(encoding="utf-8")
        # Write-ProgressLog must use Write-Host (never Write-Output) to avoid pipeline pollution
        self.assertIn("Write-Host $line", ps)
        self.assertNotIn("Write-Output $line", ps)
        # Stale log-seek fix: only read when $fs.Length -gt $logBefore
        self.assertIn("if ($fs.Length -gt $logBefore)", ps)
        self.assertIn("[void]$fs.Seek([int64]$logBefore, [IO.SeekOrigin]::Begin)", ps)
        # Per-leg isolated log dir + MLVAPP_RUN_NONCE correlation + exact MLVApp telemetry markers
        self.assertIn("MLVAPP_CRASH_FORENSICS_LOG_DIR", ps)
        self.assertIn("MLVAPP_RUN_NONCE", ps)
        self.assertIn("[switch]$RequireAmazeSlotRoute", ps)
        self.assertIn("debayered16_own_recon_frames", ps)
        self.assertNotIn("debayered16_recon_own_recon_frames", ps)
        self.assertIn("fullscreen_lost_count=([1-9]\\d*)", ps)
        self.assertIn("fullscreen_lost_mid_session", ps)
        self.assertIn("playback_smoke\\.texture_present_split\\b", ps)
        self.assertIn("amaze_route_slot", ps)
        self.assertIn("amaze_route_slot_fallback", ps)
        self.assertIn("amaze_route_warm_reuse", ps)
        self.assertIn("amaze_route_bridge", ps)
        self.assertIn("look_assist\\.apply\\.result\\b", ps)
        self.assertIn("look_assist\\.apply\\.safety_fallback\\b", ps)
        self.assertIn("require_look_assist_flavor", ps)
        # Strict 100% GPU Tex NR gate
        self.assertIn("$Row.gpu_nr -ne $Row.presented_frames", ps)
        # Completeness, >=2 flavors, duplicate basename rejection, explicit 60p check, PATH restore, orphan kill, strict deadline
        self.assertIn("planned_perf_legs", ps)
        self.assertIn("planned_flavor_legs", ps)
        self.assertIn("INSUFFICIENT_FLAVORS", ps)
        self.assertIn("DUPLICATE_CLIP_BASENAME", ps)
        self.assertIn("MISSING_PERF_60P_CLIP", ps)
        self.assertIn("CHILD_TERMINATE_FAILED", ps)
        self.assertIn("$LegDeadlineMs", ps)
        self.assertIn("deadline_exceeded_before_foreground", ps)
        self.assertIn("deadline_exceeded_before_alt_unlock", ps)
        self.assertIn("$env:PATH = $origPath", ps)
        self.assertIn("$perfPreflightDone", ps)
        self.assertIn("$flavorPreflightDone", ps)
        self.assertIn("MLVAPP_LOOK_ASSIST_FLAVOR", ps)
        self.assertIn("$p.Kill($true)", ps)
        self.assertIn("$p.Dispose()", ps)
        # Hub-VM guard, clip-length gate, run-binding, and receipt oracle (ENFORCE-1..4)
        self.assertIn("HUB-VM-NO-LOCAL-PLAYBACK-1 guard", ps)
        self.assertIn("gui-smoke-length-gate.ps1", ps)
        self.assertIn("Test-GuiSmokeParentEnvironment", ps)
        self.assertIn("Test-GuiSmokeClipLength", ps)
        self.assertIn("Move-GuiSmokeStaleReceiptAside", ps)
        self.assertIn("New-GuiSmokeRunNonce", ps)
        self.assertIn("Get-GuiSmokeEvidencePlayVerdict", ps)
        self.assertIn("-ExpectedRunNonce", ps)
        self.assertIn("-KilledByLauncher", ps)

    def test_runner_display_wake_mouse_nudge_foreground_and_finally_cleanup(self) -> None:
        ps = RUNNER_PATH.read_text(encoding="utf-8")
        # -SkipDisplayWake switch
        self.assertIn("[switch]$SkipDisplayWake", ps)
        # Bachelor AttrCudaArtifacts.psm1 integration + live health checks + fail-closed checks + finally cleanup
        self.assertIn("bachelor\\AttrCudaArtifacts.psm1", ps)
        self.assertIn("Start-AttrCudaDisplayWake", ps)
        self.assertIn("Start-AttrCudaDisplayWakeKeepAlive", ps)
        self.assertIn("Get-AttrCudaDisplayWakeKeepAliveHealth", ps)
        self.assertIn("Stop-AttrCudaDisplayWakeKeepAlive", ps)
        self.assertIn("Stop-AttrCudaDisplayWake", ps)
        self.assertIn("SESSION_LOCKED_OWNER_ONLY", ps)
        self.assertIn("SCREENSAVER_SECURE_OWNER_ONLY", ps)
        self.assertIn("DISPLAY_WAKE_DISMISS_FAILED", ps)
        self.assertIn("DISPLAY_WAKE_KEEPALIVE_FAILED", ps)
        self.assertIn("DISPLAY_WAKE_KEEPALIVE_UNHEALTHY", ps)
        self.assertIn("DISPLAY_WAKE_EXECUTION_STATE_FAILED", ps)
        # Self-contained Win32 fallback + desktop safety probe + mouse nudge + foreground bring-up
        self.assertIn("SPI_GETSCREENSAVESECURE", ps)
        self.assertIn("OpenInputDesktop", ps)
        self.assertIn("ProbeInputDesktopSafe", ps)
        self.assertIn("Test-MlvInputDesktopSafe", ps)
        self.assertIn("SetThreadExecutionState", ps)
        self.assertIn("SendInput", ps)
        self.assertIn("MOUSEEVENTF_MOVE", ps)
        self.assertIn("SendRelativeMouseNudge", ps)
        self.assertIn("Invoke-MlvMouseNudge", ps)
        self.assertIn("Set-MlvWindowForeground", ps)
        self.assertIn("MainWindowHandle", ps)
        self.assertIn("IsIconic", ps)
        self.assertIn("ShowWindow", ps)
        self.assertIn("SetForegroundWindow", ps)
        self.assertIn("SendAltUnlockTap", ps)
        # Finally block must restore PATH and release both bachelor keep-alive/wake and fallback execution state
        finally_idx = ps.rfind("} finally {")
        self.assertNotEqual(finally_idx, -1, "Missing outer finally block for display-wake cleanup")
        finally_tail = ps[finally_idx:]
        self.assertIn("$env:PATH = $origPath", finally_tail)
        self.assertIn("Stop-AttrCudaDisplayWakeKeepAlive", finally_tail)
        self.assertIn("Stop-AttrCudaDisplayWake", finally_tail)
        self.assertIn("SetThreadExecutionState([uint32]2147483648)", finally_tail)

        # If PowerShell is available, verify AST parses cleanly with zero syntax errors
        pwsh = shutil.which("pwsh") or shutil.which("powershell")
        if pwsh:
            cmd = [
                pwsh,
                "-NoProfile",
                "-Command",
                (
                    "$errors = $null; "
                    f"[void][System.Management.Automation.Language.Parser]::ParseFile('{RUNNER_PATH}', [ref]$null, [ref]$errors); "
                    "if ($errors -and $errors.Count -gt 0) { $errors | ForEach-Object { Write-Error $_.Message }; exit 1 }"
                ),
            ]
            res = subprocess.run(cmd, capture_output=True, text=True, check=False)
            self.assertEqual(res.returncode, 0, f"PowerShell AST parse failed: {res.stderr}")

    def test_runner_behavioral_execution_with_mock_exe(self) -> None:
        """Execute the real run-um-auto-smoke.ps1 end-to-end against a compiled mock executable
        with -SkipDisplayWake to prove zero success-stream pollution, MLVAPP_RUN_NONCE correlation,
        exact telemetry parsing, planned-leg persistence, and fail-closed exit codes."""
        pwsh = shutil.which("pwsh") or shutil.which("powershell")
        windir = os.environ.get("WINDIR") or os.environ.get("SystemRoot") or ""
        csc = Path(windir) / "Microsoft.NET" / "Framework64" / "v4.0.30319" / "csc.exe" if windir else None
        if not pwsh or not csc or not csc.is_file():
            self.skipTest("Requires Windows PowerShell/pwsh and .NET csc.exe for mock-exe behavioral test")

        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            mock_cs = root / "MockMlvApp.cs"
            mock_exe = root / "MockMlvApp.exe"
            png_classic = root / "tpl_classic.png"
            png_alexa = root / "tpl_alexa.png"
            # Generate valid >20KB synthetic windowed PNGs with distinct colors
            pad_chunk = _png_chunk(b"tEXt", b"pad\x00" + b"0" * 20480)
            def _pad_png(data: bytes) -> bytes:
                # Insert harmless tEXt chunk immediately before IEND (last 12 bytes)
                return data[:-12] + pad_chunk + data[-12:]

            png_classic.write_bytes(_pad_png(_make_windowed_frame(320, 200, (135, 115, 95), right_dock=40)))
            png_alexa.write_bytes(_pad_png(_make_windowed_frame(320, 200, (95, 125, 145), right_dock=40)))
            self.assertGreaterEqual(png_classic.stat().st_size, 20000)
            self.assertGreaterEqual(png_alexa.stat().st_size, 20000)

            mock_cs.write_text(
                r"""
using System;
using System.IO;
using System.Text;
using System.Threading;

class MockMlvApp
{
    static int Main(string[] args)
    {
        string pngOut = "";
        bool noLook = false;
        string inputClip = "";
        for (int i = 0; i < args.Length; i++)
        {
            if (args[i] == "--window-screenshot-output" && i + 1 < args.Length) pngOut = args[++i];
            else if (args[i] == "--input" && i + 1 < args.Length) inputClip = args[++i];
            else if (args[i] == "--no-look-assist") noLook = true;
        }
        int sleepMs = 0;
        int.TryParse(Environment.GetEnvironmentVariable("MOCK_SLEEP_MS") ?? "0", out sleepMs);
        if (sleepMs > 0) Thread.Sleep(sleepMs);

        string isolatedLogDir = Environment.GetEnvironmentVariable("MLVAPP_CRASH_FORENSICS_LOG_DIR") ?? "";
        string logFile = !string.IsNullOrEmpty(isolatedLogDir)
            ? Path.Combine(isolatedLogDir, "mlvapp-20261208.log")
            : (Environment.GetEnvironmentVariable("MOCK_LOG_FILE") ?? "");
        string tplClassic = Environment.GetEnvironmentVariable("MOCK_PNG_CLASSIC") ?? "";
        string tplAlexa = Environment.GetEnvironmentVariable("MOCK_PNG_ALEXA") ?? "";
        string forceFallback = Environment.GetEnvironmentVariable("MOCK_FORCE_LA_FALLBACK") ?? "0";
        string emitAmazeRoute = Environment.GetEnvironmentVariable("MOCK_EMIT_AMAZE_ROUTE") ?? "0";
        string shortSource = Environment.GetEnvironmentVariable("MOCK_SHORT_SOURCE_FRAMES") ?? "0";
        string nonce = Environment.GetEnvironmentVariable("MLVAPP_RUN_NONCE") ?? "";
        string settingsDir = Environment.GetEnvironmentVariable("MLVAPP_AUTOMATION_SETTINGS_DIR") ?? "";
        string gpuRecon = Environment.GetEnvironmentVariable("MLVAPP_GPU_PLAYBACK_RECON") ?? "1";

        string flavor = "classic";
        string iniPath = Path.Combine(settingsDir, "MLVApp.ini");
        if (File.Exists(iniPath))
        {
            foreach (string line in File.ReadAllLines(iniPath))
            {
                if (line.StartsWith("lookAssistFlavor="))
                    flavor = line.Substring("lookAssistFlavor=".Length).Trim();
            }
        }

        string srcPng = (flavor == "alexa") ? tplAlexa : tplClassic;
        if (!string.IsNullOrEmpty(pngOut) && File.Exists(srcPng))
            File.Copy(srcPng, pngOut, true);

        bool is60p = inputClip.IndexOf("clip60p", StringComparison.OrdinalIgnoreCase) >= 0;
        string fps = is60p ? "59.940" : "23.976";
        int pf = is60p ? 1200 : 480;
        int totalFrames = is60p ? 1500 : 600;
        string clipSeconds = "25.025";
        int srcAdv = (shortSource == "1") ? 120 : pf;
        int gpuNr = (gpuRecon == "0") ? 0 : pf;
        int reconConsumed = (gpuRecon == "0") ? pf : 0;

        var sb = new StringBuilder();
        if (!noLook)
        {
            if (forceFallback == "1")
                sb.AppendLine("look_assist.apply.safety_fallback warning=cast decision=revert frame=0");
            else
                sb.AppendLine("look_assist.apply.result analysis=raw scene=daytime flavor=" + flavor);
        }
        sb.AppendLine("playback_smoke.summary session=7 reason=play-stop elapsed_ms=20000.000 presented_frames=" + pf + " presented_fps=" + fps + " avg_render_work_ms=0.520 wrapped=0 wrap_count=0 total_frames=" + totalFrames + " clip_seconds=" + clipSeconds + " source_advanced=" + srcAdv + " required_source_frames=" + pf + " native_fps=" + fps + " pace_fps=" + fps + " fps_override=0 source_start_frame=0 run_nonce=" + nonce);
        sb.AppendLine("playback_smoke.gpu_summary session=7 cpu_frames=0 gpu_preview_frames=0 gpu_recon_readback_frames=0 gpu_texture_readback_frames=0 gpu_texture_no_readback_frames=" + gpuNr);
        sb.AppendLine("playback_smoke.debayered16_recon_reuse_summary session=7 scope=presented_frames debayered16_recon_consumed_frames=" + reconConsumed + " debayered16_own_recon_frames=0 honour_scale_refusal_last=none");
        string splitLine = "playback_smoke.texture_present_split session=7 path=gl_window frames=" + pf + " painted=" + pf + " tail_window_known=0 recon_in_flight=0 pct_sampled=0 first_wall_ms=1.000 median_draw_total_ms=2.000";
        if (emitAmazeRoute == "1")
            splitLine += " amaze_route=slot amaze_route_inline=0 amaze_route_slot=" + pf + " amaze_route_slot_fallback=0 amaze_route_warm_reuse=0 amaze_route_bridge=0";
        sb.AppendLine(splitLine);
        if (!string.IsNullOrEmpty(logFile))
        {
            Directory.CreateDirectory(Path.GetDirectoryName(logFile));
            File.AppendAllText(logFile, sb.ToString(), Encoding.UTF8);
        }
        return 0;
    }
}
""",
                encoding="utf-8",
            )
            comp = subprocess.run(
                [str(csc), "/nologo", "/optimize+", f"/out:{mock_exe}", str(mock_cs)],
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(comp.returncode, 0, f"csc.exe failed: {comp.stdout}\n{comp.stderr}")

            clip_perf = write_synthetic_mlv(root / ("clip24p" + MLV_EXTENSION), 600, fps_nom=24000, fps_denom=1001)
            clip_60p = write_synthetic_mlv(root / ("clip60p" + MLV_EXTENSION), 1500, fps_nom=60000, fps_denom=1001)

            env = os.environ.copy()
            env["MLVAPP_HUB_PLAYBACK_CI_FIXTURE"] = "CI_FIXTURE_ONLY"
            env["MOCK_PNG_CLASSIC"] = str(png_classic)
            env["MOCK_PNG_ALEXA"] = str(png_alexa)
            env["MOCK_FORCE_LA_FALLBACK"] = "0"
            env["MOCK_EMIT_AMAZE_ROUTE"] = "0"
            env["MOCK_SHORT_SOURCE_FRAMES"] = "0"
            env["MOCK_SLEEP_MS"] = "0"

            # Positive 1: Default master-compatible run (NO -LogFile -> isolated per-leg MLVAPP_CRASH_FORENSICS_LOG_DIR;
            # NO amaze_route* fields on master -> default 60p gate PASSES!)
            out_pass = root / "out_pass"
            run_pass = subprocess.run(
                [
                    pwsh,
                    "-NoProfile",
                    "-File",
                    str(RUNNER_PATH),
                    "-ExePath",
                    str(mock_exe),
                    "-OutDir",
                    str(out_pass),
                    "-PerfClip",
                    str(clip_perf),
                    "-Perf60pClip",
                    str(clip_60p),
                    "-FlavorClips",
                    str(clip_perf),
                    "-Flavors",
                    "classic,alexa",
                    "-Suite",
                    "All",
                    "-Quick",
                    "-Seconds",
                    "20",
                    "-SkipDisplayWake",
                ],
                capture_output=True,
                text=True,
                env=env,
                check=False,
            )
            self.assertEqual(
                run_pass.returncode,
                0,
                f"Expected PASS (rc=0), got {run_pass.returncode}\nSTDOUT\n{run_pass.stdout}\nSTDERR\n{run_pass.stderr}",
            )
            res_data = json.loads((out_pass / "results.json").read_text(encoding="utf-8-sig"))
            self.assertEqual(len(res_data["planned_perf_legs"]), 5)  # 4 Quick + 60p
            self.assertEqual(len(res_data["perf_legs"]), 5)
            self.assertEqual(len(res_data["planned_flavor_legs"]), 2)
            self.assertEqual(len(res_data["flavor_legs"]), 2)
            log_dirs = set()
            for row in res_data["perf_legs"] + res_data["flavor_legs"]:
                self.assertTrue(row["run_nonce_matched"])
                self.assertTrue(row["passed"])
                self.assertTrue(row["log_dir"])
                log_dirs.add(row["log_dir"])
            # Every leg gets its own isolated MLVAPP_CRASH_FORENSICS_LOG_DIR (zero cross-process ambiguity)
            self.assertEqual(len(log_dirs), 7)

            # Negative 1: -RequireAmazeSlotRoute against master telemetry (no amaze_route* fields) -> MUST FAIL CLOSED
            out_slot_fail = root / "out_slot_fail"
            run_slot_fail = subprocess.run(
                [
                    pwsh,
                    "-NoProfile",
                    "-File",
                    str(RUNNER_PATH),
                    "-ExePath",
                    str(mock_exe),
                    "-OutDir",
                    str(out_slot_fail),
                    "-PerfClip",
                    str(clip_perf),
                    "-Perf60pClip",
                    str(clip_60p),
                    "-Suite",
                    "Perf",
                    "-Quick",
                    "-Seconds",
                    "20",
                    "-RequireAmazeSlotRoute",
                    "-SkipDisplayWake",
                ],
                capture_output=True,
                text=True,
                env=env,
                check=False,
            )
            self.assertNotEqual(run_slot_fail.returncode, 0)

            # Positive 2: -RequireAmazeSlotRoute with 60P-GAP amaze_route=slot fields -> PASSES
            env["MOCK_EMIT_AMAZE_ROUTE"] = "1"
            out_slot_pass = root / "out_slot_pass"
            run_slot_pass = subprocess.run(
                [
                    pwsh,
                    "-NoProfile",
                    "-File",
                    str(RUNNER_PATH),
                    "-ExePath",
                    str(mock_exe),
                    "-OutDir",
                    str(out_slot_pass),
                    "-PerfClip",
                    str(clip_perf),
                    "-Perf60pClip",
                    str(clip_60p),
                    "-Suite",
                    "Perf",
                    "-Quick",
                    "-Seconds",
                    "20",
                    "-RequireAmazeSlotRoute",
                    "-SkipDisplayWake",
                ],
                capture_output=True,
                text=True,
                env=env,
                check=False,
            )
            self.assertEqual(run_slot_pass.returncode, 0, run_slot_pass.stdout + run_slot_pass.stderr)

            # Negative 2: Suite B with < 2 flavors -> MUST FAIL CLOSED with INSUFFICIENT_FLAVORS
            out_1flav = root / "out_1flav"
            run_1flav = subprocess.run(
                [
                    pwsh,
                    "-NoProfile",
                    "-File",
                    str(RUNNER_PATH),
                    "-ExePath",
                    str(mock_exe),
                    "-OutDir",
                    str(out_1flav),
                    "-FlavorClips",
                    str(clip_perf),
                    "-Flavors",
                    "classic",
                    "-Suite",
                    "Flavors",
                    "-Seconds",
                    "20",
                    "-SkipDisplayWake",
                ],
                capture_output=True,
                text=True,
                env=env,
                check=False,
            )
            self.assertNotEqual(run_1flav.returncode, 0)
            self.assertIn("INSUFFICIENT_FLAVORS", run_1flav.stderr + run_1flav.stdout)

            # Negative 3: Look Assist safety_fallback -> runner must FAIL closed (non-zero exit)
            env["MOCK_FORCE_LA_FALLBACK"] = "1"
            out_fb = root / "out_fb"
            run_fb = subprocess.run(
                [
                    pwsh,
                    "-NoProfile",
                    "-File",
                    str(RUNNER_PATH),
                    "-ExePath",
                    str(mock_exe),
                    "-OutDir",
                    str(out_fb),
                    "-FlavorClips",
                    str(clip_perf),
                    "-Flavors",
                    "classic,alexa",
                    "-Suite",
                    "Flavors",
                    "-Seconds",
                    "20",
                    "-SkipDisplayWake",
                ],
                capture_output=True,
                text=True,
                env=env,
                check=False,
            )
            self.assertNotEqual(run_fb.returncode, 0)

            # Negative 4: Explicit missing -Perf60pClip -> must fail closed (never silently omit)
            env["MOCK_FORCE_LA_FALLBACK"] = "0"
            out_m60 = root / "out_missing60"
            run_m60 = subprocess.run(
                [
                    pwsh,
                    "-NoProfile",
                    "-File",
                    str(RUNNER_PATH),
                    "-ExePath",
                    str(mock_exe),
                    "-OutDir",
                    str(out_m60),
                    "-PerfClip",
                    str(clip_perf),
                    "-Perf60pClip",
                    str(root / "nonexistent_60p.mlv"),
                    "-Suite",
                    "Perf",
                    "-Quick",
                    "-Seconds",
                    "20",
                    "-SkipDisplayWake",
                ],
                capture_output=True,
                text=True,
                env=env,
                check=False,
            )
            self.assertNotEqual(run_m60.returncode, 0)
            self.assertIn("MISSING_PERF_60P_CLIP", run_m60.stderr + run_m60.stdout)

            # Negative 5: Missing analyzer script without -SkipAnalyze -> must fail closed
            out_noana = root / "out_noana"
            run_noana = subprocess.run(
                [
                    pwsh,
                    "-NoProfile",
                    "-File",
                    str(RUNNER_PATH),
                    "-ExePath",
                    str(mock_exe),
                    "-OutDir",
                    str(out_noana),
                    "-PerfClip",
                    str(clip_perf),
                    "-Suite",
                    "Perf",
                    "-Quick",
                    "-Seconds",
                    "20",
                    "-AnalyzerScript",
                    str(root / "missing-analyzer.py"),
                    "-SkipDisplayWake",
                ],
                capture_output=True,
                text=True,
                env=env,
                check=False,
            )
            self.assertNotEqual(run_noana.returncode, 0)

            # Negative 6: Duplicate clip basenames across different directories -> must fail closed up front
            dir_a = root / "dir_a"
            dir_b = root / "dir_b"
            dir_a.mkdir()
            dir_b.mkdir()
            dup_a = write_synthetic_mlv(dir_a / ("same_name" + MLV_EXTENSION), 600, fps_nom=24000, fps_denom=1001)
            dup_b = write_synthetic_mlv(dir_b / ("same_name" + MLV_EXTENSION), 600, fps_nom=24000, fps_denom=1001)
            out_dup = root / "out_dup"
            run_dup = subprocess.run(
                [
                    pwsh,
                    "-NoProfile",
                    "-File",
                    str(RUNNER_PATH),
                    "-ExePath",
                    str(mock_exe),
                    "-OutDir",
                    str(out_dup),
                    "-FlavorClips",
                    f"{dup_a},{dup_b}",
                    "-Flavors",
                    "classic,alexa",
                    "-Suite",
                    "Flavors",
                    "-Seconds",
                    "20",
                    "-SkipDisplayWake",
                ],
                capture_output=True,
                text=True,
                env=env,
                check=False,
            )
            self.assertNotEqual(run_dup.returncode, 0)
            self.assertIn("DUPLICATE_CLIP_BASENAME", run_dup.stderr + run_dup.stdout)

            # Negative 7: Strict deadline overrun -> child killed, timed_out=True, runner fails closed
            env["MOCK_SLEEP_MS"] = "700"
            out_to = root / "out_timeout"
            run_to = subprocess.run(
                [
                    pwsh,
                    "-NoProfile",
                    "-File",
                    str(RUNNER_PATH),
                    "-ExePath",
                    str(mock_exe),
                    "-OutDir",
                    str(out_to),
                    "-PerfClip",
                    str(clip_perf),
                    "-Suite",
                    "Perf",
                    "-Quick",
                    "-Seconds",
                    "20",
                    "-LegTimeoutMs",
                    "200",
                    "-SkipDisplayWake",
                ],
                capture_output=True,
                text=True,
                env=env,
                check=False,
            )
            self.assertNotEqual(run_to.returncode, 0)
            to_data = json.loads((out_to / "results.json").read_text(encoding="utf-8-sig"))
            self.assertTrue(len(to_data["perf_legs"]) >= 1)
            self.assertTrue(to_data["perf_legs"][0]["timed_out"])

            # Negative 8: Receipt oracle catches short source_advanced and exits 43 even on preflight abort
            env["MOCK_SLEEP_MS"] = "0"
            env["MOCK_SHORT_SOURCE_FRAMES"] = "1"
            out_short = root / "out_short_source"
            run_short = subprocess.run(
                [
                    pwsh,
                    "-NoProfile",
                    "-File",
                    str(RUNNER_PATH),
                    "-ExePath",
                    str(mock_exe),
                    "-OutDir",
                    str(out_short),
                    "-PerfClip",
                    str(clip_perf),
                    "-Suite",
                    "Perf",
                    "-Quick",
                    "-Seconds",
                    "20",
                    "-SkipDisplayWake",
                ],
                capture_output=True,
                text=True,
                env=env,
                check=False,
            )
            self.assertEqual(
                run_short.returncode,
                43,
                f"Expected exit 43 on receipt oracle invalid, got {run_short.returncode}\n{run_short.stdout}\n{run_short.stderr}",
            )
            short_data = json.loads((out_short / "results.json").read_text(encoding="utf-8-sig"))
            self.assertTrue(len(short_data["perf_legs"]) >= 1)
            self.assertFalse(short_data["perf_legs"][0]["receipt_oracle_valid"])
            self.assertIn("INVALID_SOURCE_FRAMES", short_data["perf_legs"][0]["fail_reason"])

            # Negative 9: Clip-length gate exits 41 (CLIP_TOO_SHORT) and 42 (CLIP_LENGTH_UNKNOWN)
            env["MOCK_SHORT_SOURCE_FRAMES"] = "0"
            clip_short = write_synthetic_mlv(root / ("clip_short" + MLV_EXTENSION), 16, fps_nom=24000, fps_denom=1001)
            run_clip_short = subprocess.run(
                [
                    pwsh,
                    "-NoProfile",
                    "-File",
                    str(RUNNER_PATH),
                    "-ExePath",
                    str(mock_exe),
                    "-OutDir",
                    str(root / "out_clip_short"),
                    "-PerfClip",
                    str(clip_short),
                    "-Suite",
                    "Perf",
                    "-Quick",
                    "-Seconds",
                    "20",
                    "-SkipDisplayWake",
                ],
                capture_output=True,
                text=True,
                env=env,
                check=False,
            )
            self.assertEqual(run_clip_short.returncode, 41, run_clip_short.stdout + run_clip_short.stderr)

            clip_bad = root / ("clip_bad" + MLV_EXTENSION)
            clip_bad.write_bytes(b"NOPE")
            run_clip_bad = subprocess.run(
                [
                    pwsh,
                    "-NoProfile",
                    "-File",
                    str(RUNNER_PATH),
                    "-ExePath",
                    str(mock_exe),
                    "-OutDir",
                    str(root / "out_clip_bad"),
                    "-PerfClip",
                    str(clip_bad),
                    "-Suite",
                    "Perf",
                    "-Quick",
                    "-Seconds",
                    "20",
                    "-SkipDisplayWake",
                ],
                capture_output=True,
                text=True,
                env=env,
                check=False,
            )
            self.assertEqual(run_clip_bad.returncode, 42, run_clip_bad.stdout + run_clip_bad.stderr)

    def test_discover_png_matrix_ignores_stale_and_invalid_and_keeps_valid_dotted_names(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            q_dir = Path(tmp)
            for name in (
                "clipA-classic.png",
                "clipA-alexa.png",
                "clip.INVALID.take-classic.png",
                "STALE-20261209T000000-clipA-film.png",
                "INVALID-20261209T000000-clipA-cinematic.png",
                "clipA-vision50d.INVALID.png",
            ):
                (q_dir / name).write_bytes(b"png")
            discovered = self.mod.discover_png_matrix(q_dir)
            self.assertEqual(sorted(discovered.keys()), ["clip.INVALID.take", "clipA"])
            self.assertEqual(sorted(discovered["clipA"].keys()), ["alexa", "classic"])
            self.assertEqual(sorted(discovered["clip.INVALID.take"].keys()), ["classic"])

    def test_tracked_files_have_no_private_paths_or_camera_clip_names(self) -> None:
        # Generic structural NA-4 patterns only (zero literal private tokens in this test!)
        structural_forbidden = (
            re.compile(r"[A-Za-z]:\\"),
            re.compile(r"(?i)users\\"),
            re.compile(r"\bM\d{2}-\d{4}\b"),
            re.compile(r"\\\\[A-Za-z0-9_.-]+\\[A-Za-z]\$"),
        )
        for p in (ANALYZER_PATH, RUNNER_PATH, EXAMPLE_MANIFEST_PATH, SELF_PATH):
            text = p.read_text(encoding="utf-8")
            # Strip this test's own raw regex lines before scanning SELF_PATH
            if p == SELF_PATH:
                text = "\n".join(
                    ln for ln in text.splitlines() if "re.compile(" not in ln
                )
            for rx in structural_forbidden:
                m = rx.search(text)
                if m is not None:
                    self.fail(f"Forbidden pattern {rx.pattern} matched {m.group(0)!r} in {p.name}")


if __name__ == "__main__":
    unittest.main()
