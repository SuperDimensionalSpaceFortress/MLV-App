"""Unit tests for the Ultra-Magnus auto-smoke & multi-flavor analyzer suite."""

from __future__ import annotations

import importlib.util
import json
import struct
import tempfile
import unittest
import zlib
from pathlib import Path
from typing import Iterable, Tuple

ROOT = Path(__file__).resolve().parents[2]
ANALYZER_PATH = ROOT / "tools" / "profiling" / "analyze-multiflavor-matrix.py"
RUNNER_PATH = ROOT / "tools" / "profiling" / "run-um-auto-smoke.ps1"
EXAMPLE_MANIFEST_PATH = ROOT / "tools" / "profiling" / "um-auto-smoke-manifest.example.json"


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

    ihdr = struct.pack(">IIBBBBB", w, h, bit_depth, color_type, 0, 0, 0)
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
                # Mild spatial gradient inside video so pixels are realistic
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

    def test_png_decoder_all_filters_and_formats(self) -> None:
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

            # Gray8
            gray_rows = [bytes((x * 10 + y) & 0xFF for x in range(w)) for y in range(h)]
            p_gray = Path(tmp) / "gray.png"
            p_gray.write_bytes(_encode_png(w, h, gray_rows, color_type=0, bit_depth=8, filter_type=2))
            dw, dh, out = self.mod.decode_png_rgb8(p_gray)
            self.assertEqual((dw, dh), (w, h))
            self.assertEqual(out[0], gray_rows[0][0])
            self.assertEqual(out[1], gray_rows[0][0])
            self.assertEqual(out[2], gray_rows[0][0])

    def test_detect_video_box_windowed_ignores_black_dock_widget_and_timeline(self) -> None:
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

    def test_analyze_directory_passes_distinct_flavors_and_catches_regressions(self) -> None:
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
                (png_dir / f"sample-{fl}.png").write_bytes(
                    _make_windowed_frame(320, 200, col, right_dock=40 if fl == "alexa" else 0)
                )

            results = {
                "perf_legs": [
                    {
                        "name": "GPU_WIN_S1",
                        "mode": "GPU_WIN",
                        "scale": 1,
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
                        "clip_base": "sample",
                        "flavor": fl,
                        "scene_type": "daytime",
                        "exit_code": 0,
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
            self.assertTrue((out_dir / "report.json").is_file())
            self.assertTrue((out_dir / "summary.md").is_file())
            self.assertTrue((out_dir / "gallery.html").is_file())
            self.assertIn("ARRI Alexa", (out_dir / "gallery.html").read_text(encoding="utf-8"))

            # Mutation 1: collapse alexa onto film -> must FAIL flavor collapse gate
            (png_dir / "sample-alexa.png").write_bytes(_make_windowed_frame(320, 200, flavor_colors["film"]))
            rep_collapse = self.mod.analyze_directory(png_dir, out_dir, results_json=res_path, min_pair_mae=3.0)
            self.assertFalse(rep_collapse["passed"])
            self.assertTrue(any("flavor collapse" in f for f in rep_collapse["failures"]))

            # Mutation 2: GPU readback regression -> must FAIL GPU Tex NR gate
            results["flavor_legs"][0]["gpu_rb"] = 12
            res_path.write_text(json.dumps(results), encoding="utf-8")
            rep_rb = self.mod.analyze_directory(png_dir, out_dir, results_json=res_path, min_pair_mae=3.0)
            self.assertFalse(rep_rb["passed"])
            self.assertTrue(any("GPU readback regression" in f for f in rep_rb["failures"]))

    def test_tracked_scripts_are_na4_clean(self) -> None:
        forbidden = (
            "obabalola",
            "Spring Break",
            "M:\\",
            "G:\\MLVApp-builds",
            "M14-1530",
            "M16-1327",
            "M16-1457",
        )
        for p in (ANALYZER_PATH, RUNNER_PATH, EXAMPLE_MANIFEST_PATH):
            text = p.read_text(encoding="utf-8")
            for token in forbidden:
                self.assertNotIn(token, text, f"NA-4 forbidden token {token!r} found in {p.name}")


if __name__ == "__main__":
    unittest.main()
