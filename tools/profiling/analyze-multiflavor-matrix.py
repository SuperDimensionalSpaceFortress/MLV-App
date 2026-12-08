#!/usr/bin/env python3
"""
Pure-Python (stdlib-only) Multi-Flavor Aesthetic & Playback Smoke Analyzer.

Decodes PNG screenshots (8-bit or 16-bit, RGB/RGBA/Gray, filters 0..4) using
only Python 3 standard library modules (zlib, struct) — zero PIL/numpy deps.

Detects the active video viewport inside windowed, fullscreen, or raw-frame
MLVApp screenshots, computes exposure/color/saturation/crush/clip metrics and
all pairwise flavor MAE distances, enforces automated regression gates, and
emits:
  - report.json
  - summary.md
  - gallery.html (dark-themed side-by-side contact sheet)
"""

from __future__ import annotations

import argparse
import datetime as dt
import html
import json
import math
import os
import re
import struct
import sys
import zlib
from pathlib import Path
from typing import Any, Dict, List, Optional, Sequence, Tuple

CANONICAL_FLAVORS = ["classic", "cinematic", "film", "vision50d", "alexa"]
FLAVOR_LABELS = {
    "classic": "Classic",
    "cinematic": "Cinematic",
    "film": "Film",
    "vision50d": "Vision 50D",
    "alexa": "ARRI Alexa",
}

# Target grid for aligned cross-flavor comparison & stats
GRID_W = 240
GRID_H = 135


def _paeth(a: int, b: int, c: int) -> int:
    p = a + b - c
    pa = p - a if p >= a else a - p
    pb = p - b if p >= b else b - p
    pc = p - c if p >= c else c - p
    if pa <= pb and pa <= pc:
        return a
    if pb <= pc:
        return b
    return c


def decode_png_rgb8(path: Path) -> Tuple[int, int, bytearray]:
    """Decode a non-interlaced PNG to packed RGB8 (width * height * 3 bytes)."""
    with path.open("rb") as f:
        sig = f.read(8)
        if sig != b"\x89PNG\r\n\x1a\n":
            raise ValueError(f"Not a PNG file: {path}")
        width = height = bit_depth = color_type = interlace = 0
        idat = bytearray()
        while True:
            hdr = f.read(8)
            if len(hdr) < 8:
                break
            length, ctype = struct.unpack(">I4s", hdr)
            data = f.read(length)
            f.read(4)  # CRC
            if ctype == b"IHDR":
                width, height, bit_depth, color_type, comp, flt, interlace = struct.unpack(
                    ">IIBBBBB", data
                )
                if comp != 0 or flt != 0:
                    raise ValueError(f"Unsupported PNG compression/filter in {path}")
                if interlace != 0:
                    raise ValueError(f"Interlaced PNG not supported: {path}")
                if bit_depth not in (8, 16):
                    raise ValueError(f"Unsupported bit depth {bit_depth} in {path}")
                if color_type not in (0, 2, 4, 6):
                    raise ValueError(f"Unsupported color type {color_type} in {path}")
            elif ctype == b"IDAT":
                idat.extend(data)
            elif ctype == b"IEND":
                break

    if width <= 0 or height <= 0:
        raise ValueError(f"Invalid PNG dimensions {width}x{height} in {path}")

    channels = {0: 1, 2: 3, 4: 2, 6: 4}[color_type]
    bytes_per_sample = bit_depth // 8
    bpp = channels * bytes_per_sample
    stride = width * bpp
    raw = zlib.decompress(bytes(idat))
    expected = height * (1 + stride)
    if len(raw) < expected:
        raise ValueError(f"Truncated PNG IDAT in {path}: {len(raw)} < {expected}")

    out = bytearray(width * height * 3)
    prev = bytearray(stride)
    raw_mv = memoryview(raw)

    for y in range(height):
        row_off = y * (1 + stride)
        ftype = raw[row_off]
        row = bytearray(raw_mv[row_off + 1 : row_off + 1 + stride])
        if ftype == 0:
            pass
        elif ftype == 1:
            for i in range(bpp, stride):
                row[i] = (row[i] + row[i - bpp]) & 0xFF
        elif ftype == 2:
            for i in range(stride):
                row[i] = (row[i] + prev[i]) & 0xFF
        elif ftype == 3:
            for i in range(bpp):
                row[i] = (row[i] + (prev[i] >> 1)) & 0xFF
            for i in range(bpp, stride):
                row[i] = (row[i] + ((row[i - bpp] + prev[i]) >> 1)) & 0xFF
        elif ftype == 4:
            for i in range(bpp):
                row[i] = (row[i] + prev[i]) & 0xFF
            for i in range(bpp, stride):
                a = row[i - bpp]
                b = prev[i]
                c = prev[i - bpp]
                p = a + b - c
                pa = p - a if p >= a else a - p
                pb = p - b if p >= b else b - p
                pc = p - c if p >= c else c - p
                pr = a if (pa <= pb and pa <= pc) else (b if pb <= pc else c)
                row[i] = (row[i] + pr) & 0xFF
        else:
            raise ValueError(f"Unknown PNG filter {ftype} at row {y} in {path}")
        prev = row

        dst_off = y * width * 3
        if color_type == 2 and bit_depth == 8:
            out[dst_off : dst_off + stride] = row
        elif color_type == 6 and bit_depth == 8:
            out[dst_off : dst_off + width * 3 : 3] = row[0::4]
            out[dst_off + 1 : dst_off + width * 3 : 3] = row[1::4]
            out[dst_off + 2 : dst_off + width * 3 : 3] = row[2::4]
        elif color_type == 0 and bit_depth == 8:
            out[dst_off : dst_off + width * 3 : 3] = row
            out[dst_off + 1 : dst_off + width * 3 : 3] = row
            out[dst_off + 2 : dst_off + width * 3 : 3] = row
        elif color_type == 4 and bit_depth == 8:
            g = row[0::2]
            out[dst_off : dst_off + width * 3 : 3] = g
            out[dst_off + 1 : dst_off + width * 3 : 3] = g
            out[dst_off + 2 : dst_off + width * 3 : 3] = g
        elif color_type == 2 and bit_depth == 16:
            out[dst_off : dst_off + width * 3 : 3] = row[0::6]
            out[dst_off + 1 : dst_off + width * 3 : 3] = row[2::6]
            out[dst_off + 2 : dst_off + width * 3 : 3] = row[4::6]
        elif color_type == 6 and bit_depth == 16:
            out[dst_off : dst_off + width * 3 : 3] = row[0::8]
            out[dst_off + 1 : dst_off + width * 3 : 3] = row[2::8]
            out[dst_off + 2 : dst_off + width * 3 : 3] = row[4::8]
        elif color_type == 0 and bit_depth == 16:
            g = row[0::2]
            out[dst_off : dst_off + width * 3 : 3] = g
            out[dst_off + 1 : dst_off + width * 3 : 3] = g
            out[dst_off + 2 : dst_off + width * 3 : 3] = g
        elif color_type == 4 and bit_depth == 16:
            g = row[0::4]
            out[dst_off : dst_off + width * 3 : 3] = g
            out[dst_off + 1 : dst_off + width * 3 : 3] = g
            out[dst_off + 2 : dst_off + width * 3 : 3] = g

    return width, height, out


def _is_pure_black(rgb: bytearray, off: int) -> bool:
    return rgb[off] <= 3 and rgb[off + 1] <= 3 and rgb[off + 2] <= 3


def _is_qt_chrome(rgb: bytearray, off: int) -> bool:
    r, g, b = rgb[off], rgb[off + 1], rgb[off + 2]
    mx = r if r >= g and r >= b else (g if g >= b else b)
    mn = r if r <= g and r <= b else (g if g <= b else b)
    return 14 <= mn and mx <= 72 and (mx - mn) <= 8


def detect_video_box(w: int, h: int, rgb: bytearray) -> Tuple[int, int, int, int, str]:
    """
    Detect active video frame bounds (x0, y0, x1, y1) inside MLVApp screenshots.
    Handles windowed screenshots (left Session dock, right Edit dock, top toolbar,
    bottom timeline/statusbar), fullscreen screenshots (bottom transport bar +
    top/bottom letterbox), and raw presented-frame PNGs.
    Returns (x0, y0, x1, y1, layout_mode).
    """
    row_stride = w * 3

    # 1. Determine horizontal viewport canvas bounds [cx0, cx1] by checking for
    #    pure-black GL canvas bands (letterbox) or Qt dark-gray side docks.
    cx0, cx1 = 0, w
    layout_mode = "raw_or_fullscreen"

    # Sample top & bottom letterbox candidate rows to find the GL viewport span.
    # Use the tightest common pure-black span containing x = w // 2 across all
    # letterbox rows so a black widget in the right Edit dock (e.g. Gradation
    # Curves near the bottom) never widens cx1 past the dock divider.
    mid_x = w // 2
    spans: List[Tuple[int, int]] = []
    probe_ys = [
        int(h * frac)
        for frac in (
            0.050, 0.058, 0.066, 0.074, 0.082, 0.090, 0.098, 0.106,
            0.855, 0.870, 0.885, 0.900,
        )
        if 0 <= int(h * frac) < h
    ]
    for py in probe_ys:
        base = py * row_stride
        if not _is_pure_black(rgb, base + mid_x * 3):
            continue
        lx = mid_x
        while lx > 0 and _is_pure_black(rgb, base + (lx - 1) * 3):
            lx -= 1
        rx = mid_x + 1
        while rx < w and _is_pure_black(rgb, base + rx * 3):
            rx += 1
        if (rx - lx) >= int(w * 0.55):
            spans.append((lx, rx))

    if spans:
        # Take the 25th-percentile tightest span (ignores a black widget in the
        # right dock on 1-2 rows and ignores any HUD text on 1-2 rows).
        lefts = sorted(s[0] for s in spans)
        rights = sorted(s[1] for s in spans)
        cx0 = lefts[min(len(lefts) - 1, (3 * len(lefts)) // 4)]
        cx1 = rights[len(rights) // 4]
        if cx1 - cx0 < int(w * 0.55):
            cx0 = lefts[len(lefts) // 2]
            cx1 = rights[len(rights) // 2]
        if cx0 > int(w * 0.02) or cx1 < int(w * 0.98):
            layout_mode = "windowed"
        else:
            layout_mode = "fullscreen"
    else:
        # Fallback when there is no letterbox (e.g. 16:9 clip filling viewport height):
        # scan inward from left/right edges across mid rows for uniform Qt dock chrome.
        mid_ys = [int(h * f) for f in (0.20, 0.35, 0.50, 0.65, 0.80)]
        left = 0
        while left < w // 4:
            chrome_hits = sum(
                1 for py in mid_ys if _is_qt_chrome(rgb, py * row_stride + left * 3)
            )
            if chrome_hits >= 4:
                left += 1
            else:
                break
        right = w
        while right > (3 * w) // 4:
            chrome_hits = sum(
                1
                for py in mid_ys
                if _is_qt_chrome(rgb, py * row_stride + (right - 1) * 3)
            )
            if chrome_hits >= 4:
                right -= 1
            else:
                break
        if left > int(w * 0.02) or right < int(w * 0.98):
            cx0, cx1 = left, right
            layout_mode = "windowed"

    # 2. Exclude top toolbar and bottom timeline / statusbar / transport chrome.
    cy0 = int(h * 0.045) if layout_mode == "windowed" else 0
    cy1 = int(h * 0.925) if layout_mode == "windowed" else int(h * 0.915)
    if layout_mode == "raw_or_fullscreen":
        # Check if bottom 5% looks like a Qt statusbar/transport chrome
        bottom_chrome = 0
        for py in (int(h * 0.95), int(h * 0.98)):
            base = py * row_stride
            hits = sum(
                1
                for x in range(0, w, max(1, w // 40))
                if _is_qt_chrome(rgb, base + x * 3)
            )
            if hits >= 25:
                bottom_chrome += 1
        if bottom_chrome == 0:
            cy1 = h
            layout_mode = "raw_frame"
        else:
            layout_mode = "fullscreen"

    # 3. Locate exact active video frame [vx0, vx1] x [vy0, vy1] inside [cx0, cx1] x [cy0, cy1].
    #    Scan OUTWARD from the vertical center until hitting consecutive pure-black
    #    letterbox rows so a timeline slider / transport bar near cy1 can never pull vy1
    #    down past the bottom letterbox bar!
    sample_xs = [cx0 + int((cx1 - cx0) * (i + 0.5) / 48) for i in range(48)]

    def row_is_black_bar(y: int) -> bool:
        base = y * row_stride
        non_black = 0
        for x in sample_xs:
            off = base + x * 3
            if rgb[off] > 4 or rgb[off + 1] > 4 or rgb[off + 2] > 4:
                non_black += 1
        return non_black <= 3

    mid_y = (cy0 + cy1) // 2
    # If dead-center is black (e.g. a very dark scene), fall back to inward trim.
    if not row_is_black_bar(mid_y):
        vy0 = mid_y
        black_run = 0
        for y in range(mid_y, cy0 - 1, -1):
            if row_is_black_bar(y):
                black_run += 1
                if black_run >= 4:
                    vy0 = y + black_run
                    break
            else:
                black_run = 0
                vy0 = y
        vy1 = mid_y + 1
        black_run = 0
        for y in range(mid_y, cy1):
            if row_is_black_bar(y):
                black_run += 1
                if black_run >= 4:
                    vy1 = y - black_run + 1
                    break
            else:
                black_run = 0
                vy1 = y + 1
    else:
        vy0 = cy0
        while vy0 < cy1 - 16 and row_is_black_bar(vy0):
            vy0 += 1
        vy1 = cy1
        while vy1 > vy0 + 16 and row_is_black_bar(vy1 - 1):
            vy1 -= 1

    sample_ys = [vy0 + int((vy1 - vy0) * (i + 0.5) / 36) for i in range(36)]

    def col_is_black_bar(x: int) -> bool:
        non_black = 0
        for y in sample_ys:
            off = y * row_stride + x * 3
            if rgb[off] > 4 or rgb[off + 1] > 4 or rgb[off + 2] > 4:
                non_black += 1
        return non_black <= 2

    vx0 = cx0
    while vx0 < cx1 - 16 and col_is_black_bar(vx0):
        vx0 += 1

    vx1 = cx1
    while vx1 > vx0 + 16 and col_is_black_bar(vx1 - 1):
        vx1 -= 1

    # Sanity fallback if image was genuinely pitch black
    if vx1 - vx0 < 32 or vy1 - vy0 < 32:
        vx0, vy0, vx1, vy1 = cx0, cy0, cx1, cy1

    return vx0, vy0, vx1, vy1, layout_mode


def sample_video_grid(
    w: int,
    h: int,
    rgb: bytearray,
    box: Tuple[int, int, int, int],
    gw: int = GRID_W,
    gh: int = GRID_H,
) -> List[Tuple[float, float, float]]:
    """
    Box-sample the detected video box (with a 1% inset margin) onto a gw x gh RGB grid.
    """
    vx0, vy0, vx1, vy1 = box
    bw = max(1, vx1 - vx0)
    bh = max(1, vy1 - vy0)
    mx = max(1, int(bw * 0.01))
    my = max(1, int(bh * 0.01))
    x0 = vx0 + mx
    x1 = max(x0 + 1, vx1 - mx)
    y0 = vy0 + my
    y1 = max(y0 + 1, vy1 - my)
    span_w = x1 - x0
    span_h = y1 - y0
    stride = w * 3

    grid: List[Tuple[float, float, float]] = []
    # 2x2 sub-cell box average per grid cell for anti-aliased comparison
    for gy in range(gh):
        sy0 = y0 + int((gy + 0.25) * span_h / gh)
        sy1 = y0 + int((gy + 0.75) * span_h / gh)
        if sy1 >= h:
            sy1 = h - 1
        row0 = sy0 * stride
        row1 = sy1 * stride
        for gx in range(gw):
            sx0 = x0 + int((gx + 0.25) * span_w / gw)
            sx1 = x0 + int((gx + 0.75) * span_w / gw)
            if sx1 >= w:
                sx1 = w - 1
            o00 = row0 + sx0 * 3
            o01 = row0 + sx1 * 3
            o10 = row1 + sx0 * 3
            o11 = row1 + sx1 * 3
            r = (rgb[o00] + rgb[o01] + rgb[o10] + rgb[o11]) * 0.25
            g = (rgb[o00 + 1] + rgb[o01 + 1] + rgb[o10 + 1] + rgb[o11 + 1]) * 0.25
            b = (rgb[o00 + 2] + rgb[o01 + 2] + rgb[o10 + 2] + rgb[o11 + 2]) * 0.25
            grid.append((r, g, b))
    return grid


def _hud_excluded_mask(gw: int = GRID_W, gh: int = GRID_H) -> List[bool]:
    """Exclude bottom-right HUD pill region (x > 68%, y > 78%) so fullscreen HUD text
    never perturbs exposure stats or cross-flavor MAE."""
    mask: List[bool] = []
    x_cut = int(gw * 0.68)
    y_cut = int(gh * 0.78)
    for y in range(gh):
        for x in range(gw):
            mask.append(not (x >= x_cut and y >= y_cut))
    return mask


_HUD_MASK = _hud_excluded_mask()


def compute_grid_metrics(grid: Sequence[Tuple[float, float, float]]) -> Dict[str, Any]:
    sum_r = sum_g = sum_b = 0.0
    sum_sat = 0.0
    lumas: List[float] = []
    crush = 0
    clip = 0
    n = 0
    for keep, (r, g, b) in zip(_HUD_MASK, grid):
        if not keep:
            continue
        n += 1
        sum_r += r
        sum_g += g
        sum_b += b
        luma = 0.2126 * r + 0.7152 * g + 0.0722 * b
        lumas.append(luma)
        mx = r if r >= g and r >= b else (g if g >= b else b)
        mn = r if r <= g and r <= b else (g if g <= b else b)
        if mx > 1.0:
            sum_sat += (mx - mn) / mx
        if luma < 8.0:
            crush += 1
        if mx > 250.0:
            clip += 1

    if n == 0:
        raise ValueError("Empty sample grid")

    lumas.sort()
    mean_r = sum_r / n
    mean_g = sum_g / n
    mean_b = sum_b / n

    def pct(p: float) -> float:
        idx = min(n - 1, max(0, int(round(p * (n - 1)))))
        return lumas[idx]

    return {
        "mean_rgb": [round(mean_r, 2), round(mean_g, 2), round(mean_b, 2)],
        "luma_mean": round(sum(lumas) / n, 2),
        "luma_p05": round(pct(0.05), 2),
        "luma_median": round(pct(0.50), 2),
        "luma_p95": round(pct(0.95), 2),
        "mean_sat": round(sum_sat / n, 4),
        "shadow_crush_pct": round(100.0 * crush / n, 2),
        "highlight_clip_pct": round(100.0 * clip / n, 2),
        "wb_rg_ratio": round(mean_r / max(1.0, mean_g), 4),
        "wb_bg_ratio": round(mean_b / max(1.0, mean_g), 4),
    }


def compute_pairwise_mae(
    g1: Sequence[Tuple[float, float, float]],
    g2: Sequence[Tuple[float, float, float]],
) -> float:
    acc = 0.0
    n = 0
    for keep, (r1, g1v, b1), (r2, g2v, b2) in zip(_HUD_MASK, g1, g2):
        if not keep:
            continue
        acc += (abs(r1 - r2) + abs(g1v - g2v) + abs(b1 - b2)) / 3.0
        n += 1
    return round(acc / max(1, n), 3)


def discover_png_matrix(png_dir: Path) -> Dict[str, Dict[str, Path]]:
    """
    Group `<clip>-<flavor>.png` files into `{ clip: { flavor: Path } }`.
    """
    pattern = re.compile(
        r"^(.+?)-(classic|cinematic|film|vision50d|alexa)\.png$", re.IGNORECASE
    )
    matrix: Dict[str, Dict[str, Path]] = {}
    for p in sorted(png_dir.glob("*.png")):
        m = pattern.match(p.name)
        if not m:
            continue
        clip_name = m.group(1)
        flavor = m.group(2).lower()
        matrix.setdefault(clip_name, {})[flavor] = p
    return matrix


def load_telemetry(results_json: Optional[Path]) -> Tuple[Dict[str, Dict[str, Any]], List[Dict[str, Any]]]:
    """
    Load optional run-um-auto-smoke.ps1 results.json.
    Returns (flavor_telemetry_by_clip_and_flavor, perf_legs).
    """
    flavor_map: Dict[str, Dict[str, Any]] = {}
    perf_legs: List[Dict[str, Any]] = []
    if not results_json or not results_json.is_file():
        return flavor_map, perf_legs
    raw = json.loads(results_json.read_text(encoding="utf-8-sig"))
    for leg in raw.get("perf_legs", []):
        perf_legs.append(leg)
    for leg in raw.get("flavor_legs", []):
        clip = leg.get("clip_base") or leg.get("clip") or ""
        flavor = (leg.get("flavor") or "").lower()
        if clip and flavor:
            flavor_map.setdefault(clip, {})[flavor] = leg
    return flavor_map, perf_legs


def render_summary_md(report: Dict[str, Any]) -> str:
    lines: List[str] = []
    lines.append("# Ultra-Magnus Auto-Smoke & Multi-Flavor Report")
    lines.append("")
    lines.append(f"- **Generated (UTC):** `{report['generated_utc']}`")
    lines.append(f"- **Overall Verdict:** **{'PASS' if report['passed'] else 'FAIL'}**")
    lines.append(
        f"- **Clips Analyzed:** `{len(report['clips'])}` | **Perf Legs:** `{len(report['perf_legs'])}` | **Gate Failures:** `{len(report['failures'])}`"
    )
    lines.append("")

    if report["failures"]:
        lines.append("## Gate Failures")
        lines.append("")
        for f in report["failures"]:
            lines.append(f"- **FAIL:** {f}")
        lines.append("")

    if report["perf_legs"]:
        lines.append("## Suite A — Playback Performance Gate")
        lines.append("")
        lines.append(
            "| Leg | Mode | Scale | FPS | PF | Render Work (ms) | GPU NR / RB | CPU Recon Consumed | Verdict |"
        )
        lines.append("|---|---|---:|---:|---:|---:|---|---:|---|")
        for leg in report["perf_legs"]:
            gpu_str = f"{leg.get('gpu_nr', '-')}/{leg.get('gpu_rb', '-')}"
            verdict = "PASS" if leg.get("passed", False) else f"FAIL ({leg.get('fail_reason', '')})"
            lines.append(
                f"| `{leg.get('name', '')}` | {leg.get('mode', '')} | x{leg.get('scale', '')} "
                f"| {leg.get('presented_fps', '-')} | {leg.get('presented_frames', '-')} "
                f"| {leg.get('avg_render_work_ms', '-')} | {gpu_str} "
                f"| {leg.get('recon_consumed', '-')} | {verdict} |"
            )
        lines.append("")

    if report["clips"]:
        lines.append("## Suite B — Multi-Flavor Look Assist Matrix")
        lines.append("")
        for clip_name, cdata in report["clips"].items():
            lines.append(f"### `{clip_name}` (scene: `{cdata['scene_type']}`)")
            lines.append("")
            lines.append(
                "| Flavor | Layout | Viewport | Mean RGB | Luma Med | P95 | Sat | Crush% | Clip% | ΔRGB vs Classic | FPS | GPU NR/RB |"
            )
            lines.append("|---|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---|")
            for fl in CANONICAL_FLAVORS:
                if fl not in cdata["flavors"]:
                    continue
                fd = cdata["flavors"][fl]
                m = fd["metrics"]
                tel = fd.get("telemetry") or {}
                d_classic = (
                    "0.00"
                    if fl == "classic"
                    else f"{cdata['pairwise_mae'].get('classic:' + fl, cdata['pairwise_mae'].get(fl + ':classic', '-'))}"
                )
                box = fd["video_box"]
                rgb_str = f"({m['mean_rgb'][0]:.1f}, {m['mean_rgb'][1]:.1f}, {m['mean_rgb'][2]:.1f})"
                fps = tel.get("presented_fps", "-")
                nr_rb = (
                    f"{tel.get('gpu_nr', '-')}/{tel.get('gpu_rb', '-')}"
                    if tel
                    else "-"
                )
                lines.append(
                    f"| **{FLAVOR_LABELS[fl]}** | {fd['layout']} | {box[2]-box[0]}x{box[3]-box[1]} "
                    f"| {rgb_str} | {m['luma_median']:.1f} | {m['luma_p95']:.1f} | {m['mean_sat']:.3f} "
                    f"| {m['shadow_crush_pct']:.1f}% | {m['highlight_clip_pct']:.1f}% | {d_classic} "
                    f"| {fps} | {nr_rb} |"
                )
            lines.append("")

            # Pairwise MAE table
            present = [f for f in CANONICAL_FLAVORS if f in cdata["flavors"]]
            if len(present) >= 2:
                lines.append("**Pairwise ΔRGB MAE (0–255 scale):**")
                lines.append("")
                header = "| | " + " | ".join(FLAVOR_LABELS[f] for f in present) + " |"
                sep = "|---|" + "|".join("---:" for _ in present) + "|"
                lines.append(header)
                lines.append(sep)
                for f1 in present:
                    row_cells = [f"**{FLAVOR_LABELS[f1]}**"]
                    for f2 in present:
                        if f1 == f2:
                            row_cells.append("—")
                        else:
                            val = cdata["pairwise_mae"].get(
                                f"{f1}:{f2}", cdata["pairwise_mae"].get(f"{f2}:{f1}", 0.0)
                            )
                            row_cells.append(f"{val:.2f}")
                    lines.append("| " + " | ".join(row_cells) + " |")
                lines.append("")

    return "\n".join(lines) + "\n"


def render_gallery_html(report: Dict[str, Any], out_dir: Path) -> str:
    status_cls = "pass" if report["passed"] else "fail"
    status_txt = "ALL GATES PASSED" if report["passed"] else f"FAILED ({len(report['failures'])} issue(s))"

    perf_html = ""
    if report["perf_legs"]:
        rows = []
        for leg in report["perf_legs"]:
            ok = bool(leg.get("passed", False))
            badge = '<span class="badge pass">PASS</span>' if ok else f'<span class="badge fail">FAIL: {html.escape(str(leg.get("fail_reason", "")))}</span>'
            rows.append(
                f"<tr><td><code>{html.escape(str(leg.get('name','')))}</code></td>"
                f"<td>{html.escape(str(leg.get('mode','')))}</td>"
                f"<td>x{html.escape(str(leg.get('scale','')))}</td>"
                f"<td><b>{html.escape(str(leg.get('presented_fps','-')))}</b></td>"
                f"<td>{html.escape(str(leg.get('avg_render_work_ms','-')))} ms</td>"
                f"<td>{html.escape(str(leg.get('gpu_nr','-')))} / {html.escape(str(leg.get('gpu_rb','-')))}</td>"
                f"<td>{html.escape(str(leg.get('recon_consumed','-')))}</td>"
                f"<td>{badge}</td></tr>"
            )
        perf_html = (
            '<section class="card"><h2>Suite A — Playback Performance Gate</h2>'
            "<table><thead><tr><th>Leg</th><th>Mode</th><th>Scale</th><th>FPS</th>"
            "<th>Render Work</th><th>GPU NR / RB</th><th>CPU Recon</th><th>Verdict</th></tr></thead>"
            f"<tbody>{''.join(rows)}</tbody></table></section>"
        )

    fail_html = ""
    if report["failures"]:
        items = "".join(f"<li>{html.escape(f)}</li>" for f in report["failures"])
        fail_html = f'<section class="card fail-box"><h2>Gate Failures</h2><ul>{items}</ul></section>'

    clip_sections: List[str] = []
    for clip_name, cdata in report["clips"].items():
        cards: List[str] = []
        min_pair = cdata.get("min_pairwise_mae")
        for fl in CANONICAL_FLAVORS:
            if fl not in cdata["flavors"]:
                continue
            fd = cdata["flavors"][fl]
            m = fd["metrics"]
            tel = fd.get("telemetry") or {}
            png_path = Path(fd["png_path"])
            try:
                rel_src = os.path.relpath(png_path, out_dir).replace("\\", "/")
            except ValueError:
                rel_src = png_path.as_uri()

            if fl == "classic":
                delta_str = "Ref (Classic)"
            else:
                dv = cdata["pairwise_mae"].get(
                    f"classic:{fl}", cdata["pairwise_mae"].get(f"{fl}:classic", 0.0)
                )
                delta_str = f"ΔClassic {dv:.2f}"

            # Minimum distance from this flavor to any other flavor
            other_dists = [
                v
                for k, v in cdata["pairwise_mae"].items()
                if fl in k.split(":")
            ]
            min_fl = min(other_dists) if other_dists else 0.0
            fps_badge = (
                f'<span class="pill">{html.escape(str(tel["presented_fps"]))} fps</span>'
                if tel.get("presented_fps") not in (None, "")
                else ""
            )
            nr_badge = ""
            if tel.get("gpu_nr") not in (None, ""):
                rb = tel.get("gpu_rb", 0)
                nr_cls = "pill ok" if str(rb) in ("0", "") else "pill bad"
                nr_badge = f'<span class="{nr_cls}">GPU NR {html.escape(str(tel["gpu_nr"]))} / RB {html.escape(str(rb))}</span>'
            dist_cls = "pill ok" if min_fl >= cdata["min_pair_threshold"] else "pill bad"

            cards.append(
                f"""
                <div class="flavor-card">
                  <div class="flavor-hdr">
                    <span class="flavor-name">{html.escape(FLAVOR_LABELS[fl])}</span>
                    <span class="{dist_cls}">{html.escape(delta_str)} · minΔ {min_fl:.2f}</span>
                  </div>
                  <a href="{html.escape(rel_src)}" target="_blank">
                    <img src="{html.escape(rel_src)}" alt="{html.escape(clip_name + ' ' + fl)}" loading="lazy" />
                  </a>
                  <div class="badges">{fps_badge}{nr_badge}</div>
                  <div class="metrics">
                    <span>Luma med <b>{m['luma_median']:.1f}</b> (p95 {m['luma_p95']:.0f})</span>
                    <span>Sat <b>{m['mean_sat']:.3f}</b></span>
                    <span>Crush <b>{m['shadow_crush_pct']:.1f}%</b></span>
                    <span>Clip <b>{m['highlight_clip_pct']:.1f}%</b></span>
                    <span>RGB <b>{m['mean_rgb'][0]:.0f}/{m['mean_rgb'][1]:.0f}/{m['mean_rgb'][2]:.0f}</b></span>
                  </div>
                </div>
                """
            )

        min_pair_txt = (
            f"Min Pairwise ΔRGB: <b>{min_pair['mae']:.2f}</b> ({html.escape(min_pair['pair'])})"
            if min_pair
            else ""
        )
        clip_sections.append(
            f"""
            <section class="card clip-section">
              <div class="clip-hdr">
                <h2><code>{html.escape(clip_name)}</code> <span class="scene-tag">{html.escape(cdata['scene_type'])}</span></h2>
                <div class="clip-meta">{min_pair_txt}</div>
              </div>
              <div class="flavor-grid">{''.join(cards)}</div>
            </section>
            """
        )

    return f"""<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="utf-8" />
<meta name="viewport" content="width=device-width, initial-scale=1" />
<title>MLVApp Ultra-Magnus Auto-Smoke Gallery</title>
<style>
  :root {{
    --bg: #0f1116; --card: #171b24; --border: #272e3d; --text: #e6ebf5;
    --muted: #9aa4b8; --accent: #5aa9ff; --pass: #2ecc71; --fail: #ff5c5c;
  }}
  * {{ box-sizing: border-box; }}
  body {{
    margin: 0; padding: 24px; background: var(--bg); color: var(--text);
    font-family: -apple-system, BlinkMacSystemFont, "Segoe UI", Roboto, sans-serif;
  }}
  header {{
    display: flex; flex-wrap: wrap; align-items: center; justify-content: space-between;
    gap: 12px; margin-bottom: 20px; padding-bottom: 14px; border-bottom: 1px solid var(--border);
  }}
  h1 {{ margin: 0; font-size: 1.4rem; }}
  h2 {{ margin: 0 0 12px 0; font-size: 1.1rem; }}
  .sub {{ color: var(--muted); font-size: 0.88rem; }}
  .badge {{
    display: inline-block; padding: 4px 10px; border-radius: 999px; font-weight: 600; font-size: 0.82rem;
  }}
  .badge.pass {{ background: rgba(46,204,113,0.16); color: var(--pass); border: 1px solid rgba(46,204,113,0.4); }}
  .badge.fail {{ background: rgba(255,92,92,0.16); color: var(--fail); border: 1px solid rgba(255,92,92,0.4); }}
  .card {{
    background: var(--card); border: 1px solid var(--border); border-radius: 10px;
    padding: 16px; margin-bottom: 20px;
  }}
  .fail-box {{ border-color: rgba(255,92,92,0.5); }}
  .fail-box li {{ color: #ff9c9c; margin: 4px 0; }}
  table {{ width: 100%; border-collapse: collapse; font-size: 0.88rem; }}
  th, td {{ text-align: left; padding: 8px 10px; border-bottom: 1px solid var(--border); }}
  th {{ color: var(--muted); font-weight: 600; }}
  .clip-hdr {{
    display: flex; flex-wrap: wrap; align-items: baseline; justify-content: space-between;
    gap: 10px; margin-bottom: 12px;
  }}
  .scene-tag {{
    font-size: 0.75rem; font-weight: 500; padding: 2px 8px; border-radius: 6px;
    background: #232a38; color: var(--accent); margin-left: 8px; vertical-align: middle;
  }}
  .clip-meta {{ color: var(--muted); font-size: 0.85rem; }}
  .flavor-grid {{
    display: grid; grid-template-columns: repeat(5, minmax(0, 1fr)); gap: 12px;
  }}
  @media (max-width: 1400px) {{ .flavor-grid {{ grid-template-columns: repeat(3, minmax(0, 1fr)); }} }}
  @media (max-width: 900px) {{ .flavor-grid {{ grid-template-columns: repeat(1, minmax(0, 1fr)); }} }}
  .flavor-card {{
    background: #11151d; border: 1px solid var(--border); border-radius: 8px;
    overflow: hidden; display: flex; flex-direction: column;
  }}
  .flavor-hdr {{
    display: flex; align-items: center; justify-content: space-between; gap: 6px;
    padding: 8px 10px; border-bottom: 1px solid var(--border);
  }}
  .flavor-name {{ font-weight: 700; font-size: 0.92rem; }}
  .flavor-card img {{
    width: 100%; height: auto; display: block; background: #000;
  }}
  .badges {{
    display: flex; flex-wrap: wrap; gap: 6px; padding: 8px 10px 4px 10px;
  }}
  .pill {{
    font-size: 0.74rem; padding: 2px 7px; border-radius: 999px;
    background: #222938; color: var(--text); border: 1px solid #303a4f;
  }}
  .pill.ok {{ background: rgba(46,204,113,0.14); color: var(--pass); border-color: rgba(46,204,113,0.35); }}
  .pill.bad {{ background: rgba(255,92,92,0.15); color: var(--fail); border-color: rgba(255,92,92,0.4); }}
  .metrics {{
    display: grid; grid-template-columns: 1fr 1fr; gap: 4px 8px;
    padding: 6px 10px 10px 10px; font-size: 0.78rem; color: var(--muted);
  }}
  .metrics b {{ color: var(--text); }}
</style>
</head>
<body>
  <header>
    <div>
      <h1>MLVApp Ultra-Magnus Auto-Smoke &amp; Multi-Flavor Gallery</h1>
      <div class="sub">Generated UTC: {html.escape(report['generated_utc'])} · Pure Python stdlib analyzer · Click any frame for full resolution</div>
    </div>
    <span class="badge {status_cls}">{html.escape(status_txt)}</span>
  </header>
  {fail_html}
  {perf_html}
  {''.join(clip_sections)}
</body>
</html>
"""


def analyze_directory(
    png_dir: Path,
    out_dir: Path,
    results_json: Optional[Path] = None,
    min_pair_mae: float = 3.0,
    min_pair_mae_dark: float = 1.5,
    scene_types: Optional[Dict[str, str]] = None,
) -> Dict[str, Any]:
    out_dir.mkdir(parents=True, exist_ok=True)
    flavor_tel, perf_legs = load_telemetry(results_json)
    matrix = discover_png_matrix(png_dir)

    failures: List[str] = []
    for leg in perf_legs:
        if not leg.get("passed", False):
            failures.append(
                f"Perf leg {leg.get('name', '?')}: {leg.get('fail_reason', 'failed')}"
            )

    clips_report: Dict[str, Any] = {}
    for clip_name, flavor_paths in sorted(matrix.items()):
        scene_type = (scene_types or {}).get(clip_name, "daytime").lower()
        # Check telemetry metadata if scene_type was recorded there
        if scene_type == "daytime":
            for t in flavor_tel.get(clip_name, {}).values():
                if t.get("scene_type"):
                    scene_type = str(t["scene_type"]).lower()
                    break

        is_dark_scene = scene_type in ("night", "dark", "indoor_dark")
        pair_thresh = min_pair_mae_dark if is_dark_scene else min_pair_mae

        grids: Dict[str, List[Tuple[float, float, float]]] = {}
        flavors_out: Dict[str, Any] = {}

        for fl in CANONICAL_FLAVORS:
            if fl not in flavor_paths:
                continue
            p = flavor_paths[fl]
            w, h, rgb = decode_png_rgb8(p)
            vx0, vy0, vx1, vy1, layout = detect_video_box(w, h, rgb)
            grid = sample_video_grid(w, h, rgb, (vx0, vy0, vx1, vy1))
            metrics = compute_grid_metrics(grid)
            grids[fl] = grid
            tel = flavor_tel.get(clip_name, {}).get(fl)

            flavors_out[fl] = {
                "png_path": str(p.resolve()),
                "png_dims": [w, h],
                "layout": layout,
                "video_box": [vx0, vy0, vx1, vy1],
                "metrics": metrics,
                "telemetry": tel,
            }

            # Automated near-black crush gate
            if metrics["luma_median"] < 8.0 and metrics["luma_p95"] < 25.0:
                failures.append(
                    f"{clip_name}/{fl}: crushed to near-black "
                    f"(luma_median={metrics['luma_median']}, p95={metrics['luma_p95']})"
                )
            elif not is_dark_scene and metrics["shadow_crush_pct"] > 85.0:
                failures.append(
                    f"{clip_name}/{fl}: excessive shadow crush on {scene_type} scene "
                    f"({metrics['shadow_crush_pct']}%)"
                )

            # Automated GPU Tex NR telemetry gate (when telemetry is attached)
            if tel:
                if int(tel.get("exit_code", 0)) != 0:
                    failures.append(f"{clip_name}/{fl}: non-zero exit code {tel.get('exit_code')}")
                pf = int(tel.get("presented_frames") or 0)
                nr = int(tel.get("gpu_nr") or 0)
                rb = int(tel.get("gpu_rb") or 0)
                if rb > 0:
                    failures.append(f"{clip_name}/{fl}: GPU readback regression (GPU_RB={rb})")
                if pf > 0 and (nr / pf) < 0.98:
                    failures.append(
                        f"{clip_name}/{fl}: GPU Tex NR ratio too low ({nr}/{pf})"
                    )

        # Pairwise MAE across all present flavors
        present = [fl for fl in CANONICAL_FLAVORS if fl in grids]
        pairwise: Dict[str, float] = {}
        min_pair: Optional[Dict[str, Any]] = None
        for i in range(len(present)):
            for j in range(i + 1, len(present)):
                f1, f2 = present[i], present[j]
                mae = compute_pairwise_mae(grids[f1], grids[f2])
                key = f"{f1}:{f2}"
                pairwise[key] = mae
                if min_pair is None or mae < min_pair["mae"]:
                    min_pair = {"pair": f"{f1} vs {f2}", "mae": mae}
                if mae < pair_thresh:
                    failures.append(
                        f"{clip_name}: flavor collapse {f1} vs {f2} "
                        f"(MAE={mae:.3f} < {pair_thresh:.2f} for scene={scene_type})"
                    )

        clips_report[clip_name] = {
            "scene_type": scene_type,
            "min_pair_threshold": pair_thresh,
            "flavors": flavors_out,
            "pairwise_mae": pairwise,
            "min_pairwise_mae": min_pair,
        }

    report: Dict[str, Any] = {
        "schema_version": 1,
        "generated_utc": dt.datetime.now(dt.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
        "png_dir": str(png_dir.resolve()),
        "passed": len(failures) == 0,
        "failures": failures,
        "perf_legs": perf_legs,
        "clips": clips_report,
    }

    (out_dir / "report.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    (out_dir / "summary.md").write_text(render_summary_md(report), encoding="utf-8")
    (out_dir / "gallery.html").write_text(render_gallery_html(report, out_dir), encoding="utf-8")
    return report


def parse_args(argv: Optional[Sequence[str]] = None) -> argparse.Namespace:
    ap = argparse.ArgumentParser(
        description="Analyze multi-flavor Look Assist PNGs & playback telemetry (pure Python stdlib)."
    )
    ap.add_argument("--png-dir", required=True, type=Path, help="Directory containing <clip>-<flavor>.png files")
    ap.add_argument("--out-dir", required=True, type=Path, help="Directory to write report.json, summary.md, gallery.html")
    ap.add_argument("--results-json", type=Path, default=None, help="Optional results.json produced by run-um-auto-smoke.ps1")
    ap.add_argument("--min-pair-mae", type=float, default=3.0, help="Minimum pairwise MAE between distinct flavors on daytime scenes (default: 3.0)")
    ap.add_argument("--min-pair-mae-dark", type=float, default=1.5, help="Minimum pairwise MAE on night/dark scenes (default: 1.5)")
    ap.add_argument(
        "--scene-type",
        action="append",
        default=[],
        help="Optional clip=scene_type override (e.g. clipA=night), repeatable",
    )
    return ap.parse_args(argv)


def main(argv: Optional[Sequence[str]] = None) -> int:
    args = parse_args(argv)
    scene_types: Dict[str, str] = {}
    for item in args.scene_type:
        if "=" in item:
            k, v = item.split("=", 1)
            scene_types[k.strip()] = v.strip().lower()

    report = analyze_directory(
        png_dir=args.png_dir,
        out_dir=args.out_dir,
        results_json=args.results_json,
        min_pair_mae=args.min_pair_mae,
        min_pair_mae_dark=args.min_pair_mae_dark,
        scene_types=scene_types,
    )

    print(
        f"[analyze-multiflavor] clips={len(report['clips'])} perf_legs={len(report['perf_legs'])} "
        f"passed={report['passed']} failures={len(report['failures'])}"
    )
    for clip_name, cdata in report["clips"].items():
        mp = cdata.get("min_pairwise_mae")
        mp_str = f"{mp['pair']}={mp['mae']:.2f}" if mp else "n/a"
        print(f"  clip={clip_name} ({cdata['scene_type']}) flavors={len(cdata['flavors'])} min_pair=({mp_str})")
        for k, v in sorted(cdata["pairwise_mae"].items()):
            print(f"    MAE({k}) = {v:.3f}")
    if report["failures"]:
        for f in report["failures"]:
            print(f"  [FAIL] {f}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
