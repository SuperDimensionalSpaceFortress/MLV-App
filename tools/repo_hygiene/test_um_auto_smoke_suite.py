"""Unit tests for the Ultra-Magnus auto-smoke & multi-flavor analyzer suite."""

from __future__ import annotations

import importlib.util
import json
import re
import shutil
import struct
import subprocess
import tempfile
import unittest
import zlib
from pathlib import Path
from typing import Iterable, Tuple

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
                    _make_windowed_frame(320, 200, col, right_dock=40 if fl == "alexa" else 0)
                )

            results = {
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
                        "exit_code": 0,
                        "timed_out": False,
                        "passed": True,
                        "presented_fps": 23.95,
                        "presented_frames": 480,
                        "gpu_nr": 480,
                        "gpu_rb": 0,
                    }
                    for fl in flavor_colors
                ],
            }
            res_path = root / "results.json"
            res_path.write_text(json.dumps(results), encoding="utf-8")

            rep = self.mod.analyze_directory(png_dir, out_dir, results_json=res_path, min_pair_mae=3.0)
            self.assertTrue(rep["passed"], rep["failures"])
            gallery = (out_dir / "gallery.html").read_text(encoding="utf-8")
            self.assertIn("ARRI Alexa", gallery)
            # URL-encoded space and '#' in gallery img src
            self.assertIn("sample%20clip%231-alexa.png", gallery)

            # Mutation 1: collapse alexa onto film -> must FAIL flavor collapse gate
            (png_dir / "sample clip#1-alexa.png").write_bytes(_make_windowed_frame(320, 200, flavor_colors["film"]))
            rep_collapse = self.mod.analyze_directory(png_dir, out_dir, results_json=res_path, min_pair_mae=3.0)
            self.assertFalse(rep_collapse["passed"])
            self.assertTrue(any("flavor collapse" in f for f in rep_collapse["failures"]))

            # Restore alexa; Mutation 2: 99% GPU Tex NR (479/480) -> must FAIL strict 100% gate
            (png_dir / "sample clip#1-alexa.png").write_bytes(_make_windowed_frame(320, 200, flavor_colors["alexa"]))
            results["flavor_legs"][0]["gpu_nr"] = 479
            res_path.write_text(json.dumps(results), encoding="utf-8")
            rep_nr = self.mod.analyze_directory(png_dir, out_dir, results_json=res_path, min_pair_mae=3.0)
            self.assertFalse(rep_nr["passed"])
            self.assertTrue(any("GPU Tex NR not 100%" in f for f in rep_nr["failures"]))

            # Mutation 3: missing PNG for an expected flavor leg -> non-zero CLI exit
            results["flavor_legs"][0]["gpu_nr"] = 480
            res_path.write_text(json.dumps(results), encoding="utf-8")
            (png_dir / "sample clip#1-film.png").unlink()
            rc = self.mod.main(["--png-dir", str(png_dir), "--out-dir", str(out_dir), "--results-json", str(res_path)])
            self.assertNotEqual(rc, 0)

            # Mutation 4: JSON null arrays + empty PNG directory -> resilient load & fail-closed
            empty_dir = root / "empty_pngs"
            empty_dir.mkdir()
            null_res = root / "null_results.json"
            null_res.write_text(json.dumps({"perf_legs": None, "flavor_legs": None}), encoding="utf-8")
            rc_empty = self.mod.main(["--png-dir", str(empty_dir), "--out-dir", str(out_dir), "--results-json", str(null_res)])
            self.assertNotEqual(rc_empty, 0)

    def test_runner_telemetry_regexes_and_guardrails(self) -> None:
        ps = RUNNER_PATH.read_text(encoding="utf-8")
        # Stale log-seek fix: only read when $fs.Length -gt $logBefore
        self.assertIn("if ($fs.Length -gt $logBefore)", ps)
        self.assertIn("[void]$fs.Seek([int64]$logBefore, [IO.SeekOrigin]::Begin)", ps)
        # Real MLVApp telemetry markers
        self.assertIn("fullscreen_lost_count=([1-9]\\d*)", ps)
        self.assertIn("fullscreen_lost_mid_session", ps)
        self.assertIn("playback_smoke\\.texture_present_split\\b", ps)
        self.assertIn("amaze_route_slot", ps)
        self.assertIn("amaze_route_slot_fallback", ps)
        self.assertIn("look_assist\\.apply\\.(result|safety_fallback|safety_retreat|auto_wb_async_applied)\\b", ps)
        # Strict 100% GPU Tex NR gate
        self.assertIn("$Row.gpu_nr -ne $Row.presented_frames", ps)
        # Separate Suite A/B preflights, env cleanup, process tree kill + Dispose
        self.assertIn("$perfPreflightDone", ps)
        self.assertIn("$flavorPreflightDone", ps)
        self.assertIn("MLVAPP_LOOK_ASSIST_FLAVOR", ps)
        self.assertIn("$p.Kill($true)", ps)
        self.assertIn("$p.Dispose()", ps)

    def test_runner_display_wake_mouse_nudge_foreground_and_finally_cleanup(self) -> None:
        ps = RUNNER_PATH.read_text(encoding="utf-8")
        # -SkipDisplayWake switch
        self.assertIn("[switch]$SkipDisplayWake", ps)
        # Bachelor AttrCudaArtifacts.psm1 integration + finally cleanup
        self.assertIn("bachelor\\AttrCudaArtifacts.psm1", ps)
        self.assertIn("Start-AttrCudaDisplayWake", ps)
        self.assertIn("Start-AttrCudaDisplayWakeKeepAlive", ps)
        self.assertIn("Stop-AttrCudaDisplayWakeKeepAlive", ps)
        self.assertIn("Stop-AttrCudaDisplayWake", ps)
        # Fail-closed session lock / secure screensaver refusal
        self.assertIn("SESSION_LOCKED_OWNER_ONLY", ps)
        self.assertIn("SCREENSAVER_SECURE_OWNER_ONLY", ps)
        # Self-contained Win32 fallback + mouse nudge + foreground bring-up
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
        # Finally block must release both bachelor keep-alive/wake and fallback execution state
        finally_idx = ps.rfind("} finally {")
        self.assertNotEqual(finally_idx, -1, "Missing outer finally block for display-wake cleanup")
        finally_tail = ps[finally_idx:]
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
