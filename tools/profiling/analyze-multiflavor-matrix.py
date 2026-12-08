#!/usr/bin/env python3
"""
Pure-Python (stdlib-only) Multi-Flavor Aesthetic & Playback Smoke Analyzer.

Decodes PNG screenshots (8-bit or 16-bit, RGB/RGBA/Gray, filters 0..4) using
only Python 3 standard library modules (zlib, struct) — zero PIL/numpy deps.

Detects the active video viewport inside windowed, fullscreen, or raw-frame
MLVApp screenshots (applying a per-(dims, layout) consensus crop across flavors
of the same clip so pairwise comparison uses identical coordinates), computes
exposure/color/saturation/crush/clip metrics and all pairwise flavor MAE
distances, enforces automated regression gates, and emits:
  - report.json
  - summary.md
  - gallery.html (dark-themed side-by-side contact sheet)
"""

from __future__ import annotations

import argparse
import datetime as dt
import html
import json
import os
import re
import struct
import sys
import urllib.parse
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
    cx0, cx1 = 0, w
    layout_mode = "raw_or_fullscreen"

    # 1. Sample top & bottom letterbox candidate rows to find the GL viewport span.
    #    Use the tightest common pure-black span containing x = w // 2 across all
    #    letterbox rows so a black widget in the right Edit dock never widens cx1.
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
        mid_ys = [int(h * f) for f in (0.20, 0.35, 0.50, 0.65, 0.80) if 0 <= int(h * f) < h]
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
        bottom_chrome = 0
        for py in (int(h * 0.95), int(h * 0.98)):
            if py >= h:
                continue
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
    #    letterbox rows so a timeline slider / transport bar near cy1 never pulls vy1 down.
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
    if cy0 < cy1 and not row_is_black_bar(mid_y):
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

    if vx1 - vx0 < 32 or vy1 - vy0 < 32:
        vx0, vy0, vx1, vy1 = cx0, cy0, cx1, cy1

    return vx0, vy0, vx1, vy1, layout_mode


def compute_consensus_boxes(
    detected: Dict[str, Tuple[int, int, Tuple[int, int, int, int], str]]
) -> Dict[str, Tuple[int, int, int, int]]:
    """
    Compute ONE shared consensus video box per (png_dims, layout) group across all flavors
    of the same clip so every flavor with the same image geometry and window layout is
    sampled on identical pixel coordinates (preventing a dark/crushed flavor from
    splitting into a narrower over-cropped box).
    `detected` maps flavor -> (w, h, (vx0, vy0, vx1, vy1), layout).
    """
    groups: Dict[Tuple[int, int, str], List[Tuple[str, Tuple[int, int, int, int]]]] = {}
    for fl, (w, h, box, layout) in detected.items():
        groups.setdefault((w, h, layout), []).append((fl, box))

    consensus: Dict[str, Tuple[int, int, int, int]] = {}
    for (w, h, _layout), members in groups.items():
        if len(members) == 1:
            fl, box = members[0]
            consensus[fl] = box
            continue

        # Filter out clearly over-cropped dark-scene candidates (< 40% of the largest
        # detected box area in the group) before taking the shared median box.
        areas = [
            (fl, box, max(1, box[2] - box[0]) * max(1, box[3] - box[1]))
            for fl, box in members
        ]
        max_area = max(a[2] for a in areas)
        valid = [box for _fl, box, area in areas if area >= max_area * 0.40]
        if not valid:
            valid = [box for _fl, box in members]

        xs0 = sorted(b[0] for b in valid)
        ys0 = sorted(b[1] for b in valid)
        xs1 = sorted(b[2] for b in valid)
        ys1 = sorted(b[3] for b in valid)
        mid = len(valid) // 2
        cx0 = max(0, min(w - 1, xs0[mid]))
        cy0 = max(0, min(h - 1, ys0[mid]))
        cx1 = max(cx0 + 1, min(w, xs1[mid]))
        cy1 = max(cy0 + 1, min(h, ys1[mid]))
        shared = (cx0, cy0, cx1, cy1)
        for fl, _box in members:
            consensus[fl] = shared

    return consensus


def sample_video_grid(
    w: int,
    h: int,
    rgb: bytearray,
    box: Tuple[int, int, int, int],
    gw: int = GRID_W,
    gh: int = GRID_H,
) -> List[Tuple[float, float, float]]:
    """
    Box-sample the detected video box (with a safe 1% inset margin) onto a gw x gh RGB grid.
    Clamps all coordinates cleanly so tiny boxes (down to 1x1) never index out of bounds.
    """
    vx0 = max(0, min(w - 1, box[0]))
    vy0 = max(0, min(h - 1, box[1]))
    vx1 = max(vx0 + 1, min(w, box[2]))
    vy1 = max(vy0 + 1, min(h, box[3]))
    bw = vx1 - vx0
    bh = vy1 - vy0
    mx = int(bw * 0.01) if bw >= 8 else 0
    my = int(bh * 0.01) if bh >= 8 else 0
    x0 = vx0 + mx
    x1 = max(x0 + 1, vx1 - mx)
    y0 = vy0 + my
    y1 = max(y0 + 1, vy1 - my)
    span_w = x1 - x0
    span_h = y1 - y0
    stride = w * 3
    max_x = w - 1
    max_y = h - 1

    grid: List[Tuple[float, float, float]] = []
    for gy in range(gh):
        sy0 = min(max_y, max(0, y0 + int((gy + 0.25) * span_h / gh)))
        sy1 = min(max_y, max(0, y0 + int((gy + 0.75) * span_h / gh)))
        row0 = sy0 * stride
        row1 = sy1 * stride
        for gx in range(gw):
            sx0 = min(max_x, max(0, x0 + int((gx + 0.25) * span_w / gw)))
            sx1 = min(max_x, max(0, x0 + int((gx + 0.75) * span_w / gw)))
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
    """Group `<clip>-<flavor>.png` files into `{ clip: { flavor: Path } }`."""
    pattern = re.compile(
        r"^(.+?)-(classic|cinematic|film|vision50d|alexa)\.png$", re.IGNORECASE
    )
    matrix: Dict[str, Dict[str, Path]] = {}
    if not png_dir.is_dir():
        return matrix
    for p in sorted(png_dir.glob("*.png")):
        m = pattern.match(p.name)
        if not m:
            continue
        clip_name = m.group(1)
        flavor = m.group(2).lower()
        matrix.setdefault(clip_name, {})[flavor] = p
    return matrix


def load_telemetry(
    results_json: Optional[Path],
) -> Dict[str, Any]:
    """
    Load optional run-um-auto-smoke.ps1 results.json (resilient to JSON null fields,
    fail-closed on missing/unparseable file or duplicate clip/flavor entries).
    """
    out: Dict[str, Any] = {
        "has_results_json": results_json is not None,
        "load_errors": [],
        "perf_legs": [],
        "planned_perf_legs": [],
        "flavor_map": {},
        "planned_flavor_map": {},
    }
    if results_json is None:
        return out
    if not results_json.is_file():
        out["load_errors"].append(f"results.json not found: {results_json}")
        return out
    try:
        raw = json.loads(results_json.read_text(encoding="utf-8-sig"))
    except Exception as exc:
        out["load_errors"].append(f"Failed to parse results.json {results_json}: {exc}")
        return out
    if not isinstance(raw, dict):
        out["load_errors"].append(f"results.json root is not a JSON object: {results_json}")
        return out

    seen_perf_names: set = set()
    for leg in raw.get("perf_legs") or []:
        if isinstance(leg, dict):
            name = str(leg.get("name") or "")
            if name:
                key = name.lower()
                if key in seen_perf_names:
                    out["load_errors"].append(f"Duplicate perf leg in results.json: {name}")
                seen_perf_names.add(key)
            out["perf_legs"].append(leg)

    seen_planned_perf: set = set()
    for leg in raw.get("planned_perf_legs") or []:
        if isinstance(leg, dict):
            name = str(leg.get("name") or "")
            if name:
                key = name.lower()
                if key in seen_planned_perf:
                    out["load_errors"].append(f"Duplicate planned perf leg in results.json: {name}")
                seen_planned_perf.add(key)
            out["planned_perf_legs"].append(leg)

    seen_flavor_keys: set = set()
    for leg in raw.get("flavor_legs") or []:
        if not isinstance(leg, dict):
            continue
        clip = str(leg.get("clip_base") or leg.get("clip") or "")
        flavor = str(leg.get("flavor") or "").lower()
        if clip and flavor:
            key = (clip.lower(), flavor)
            if key in seen_flavor_keys:
                out["load_errors"].append(f"Duplicate flavor leg in results.json: {clip}/{flavor}")
            seen_flavor_keys.add(key)
            out["flavor_map"].setdefault(clip, {})[flavor] = leg

    seen_planned_flavor_keys: set = set()
    for leg in raw.get("planned_flavor_legs") or []:
        if not isinstance(leg, dict):
            continue
        clip = str(leg.get("clip_base") or leg.get("clip") or "")
        flavor = str(leg.get("flavor") or "").lower()
        if clip and flavor:
            key = (clip.lower(), flavor)
            if key in seen_planned_flavor_keys:
                out["load_errors"].append(f"Duplicate planned flavor leg in results.json: {clip}/{flavor}")
            seen_planned_flavor_keys.add(key)
            out["planned_flavor_map"].setdefault(clip, {})[flavor] = leg

    return out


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
                nr_rb = f"{tel.get('gpu_nr', '-')}/{tel.get('gpu_rb', '-')}" if tel else "-"
                lines.append(
                    f"| **{FLAVOR_LABELS[fl]}** | {fd['layout']} | {box[2]-box[0]}x{box[3]-box[1]} "
                    f"| {rgb_str} | {m['luma_median']:.1f} | {m['luma_p95']:.1f} | {m['mean_sat']:.3f} "
                    f"| {m['shadow_crush_pct']:.1f}% | {m['highlight_clip_pct']:.1f}% | {d_classic} "
                    f"| {fps} | {nr_rb} |"
                )
            lines.append("")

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
    status_txt = (
        "ALL GATES PASSED" if report["passed"] else f"FAILED ({len(report['failures'])} issue(s))"
    )

    perf_html = ""
    if report["perf_legs"]:
        rows = []
        for leg in report["perf_legs"]:
            ok = bool(leg.get("passed", False))
            badge = (
                '<span class="badge pass">PASS</span>'
                if ok
                else f'<span class="badge fail">FAIL: {html.escape(str(leg.get("fail_reason", "")))}</span>'
            )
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
                rel_raw = os.path.relpath(png_path, out_dir).replace("\\", "/")
                rel_src = urllib.parse.quote(rel_raw, safe="/")
            except ValueError:
                rel_src = png_path.as_uri()

            if fl == "classic":
                delta_str = "Ref (Classic)"
            else:
                dv = cdata["pairwise_mae"].get(
                    f"classic:{fl}", cdata["pairwise_mae"].get(f"{fl}:classic", 0.0)
                )
                delta_str = f"ΔClassic {dv:.2f}"

            other_dists = [
                v for k, v in cdata["pairwise_mae"].items() if fl in k.split(":")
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
                pf = tel.get("presented_frames", 0)
                nr_ok = (str(rb) in ("0", "")) and (pf and str(tel.get("gpu_nr")) == str(pf))
                nr_cls = "pill ok" if nr_ok else "pill bad"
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
    tel_bundle = load_telemetry(results_json)
    has_results_json: bool = tel_bundle["has_results_json"]
    flavor_tel: Dict[str, Dict[str, Any]] = tel_bundle["flavor_map"]
    planned_flavor_tel: Dict[str, Dict[str, Any]] = tel_bundle["planned_flavor_map"]
    perf_legs: List[Dict[str, Any]] = tel_bundle["perf_legs"]
    planned_perf_legs: List[Dict[str, Any]] = tel_bundle["planned_perf_legs"]
    matrix = discover_png_matrix(png_dir)

    failures: List[str] = list(tel_bundle["load_errors"])
    if not png_dir.is_dir():
        failures.append(f"PNG directory does not exist or is unreadable: {png_dir}")

    # Verify every planned perf leg executed and passed
    perf_by_name = {str(leg.get("name") or "").lower(): leg for leg in perf_legs if leg.get("name")}
    for planned in planned_perf_legs:
        pname = str(planned.get("name") or "")
        if pname and pname.lower() not in perf_by_name:
            failures.append(f"Perf leg {pname}: planned leg missing from results.json")

    for leg in perf_legs:
        exit_val = leg.get("exit_code")
        exit_bad = exit_val is None or int(exit_val) != 0
        if leg.get("passed") is not True or leg.get("timed_out") is True or exit_bad:
            fallback_reason = (
                f"failed (passed={leg.get('passed')}, exit={exit_val}, timed_out={leg.get('timed_out')})"
            )
            failures.append(
                f"Perf leg {leg.get('name', '?')}: {leg.get('fail_reason') or fallback_reason}"
            )

    # When results.json is provided, restrict strictly to planned/captured legs from THIS run
    # so stale PNGs left in a reused directory can never pollute or satisfy gates.
    if has_results_json:
        all_clips = sorted(set(planned_flavor_tel.keys()) | set(flavor_tel.keys()))
    else:
        all_clips = sorted(matrix.keys())

    if not all_clips and not perf_legs and not planned_perf_legs:
        failures.append(f"No multi-flavor PNGs or perf legs found in {png_dir}")

    clips_report: Dict[str, Any] = {}
    for clip_name in all_clips:
        discovered_paths = matrix.get(clip_name, {})
        tel_by_flavor = flavor_tel.get(clip_name, {})
        planned_by_flavor = planned_flavor_tel.get(clip_name, {})

        if has_results_json:
            expected_flavors = sorted(set(planned_by_flavor.keys()) | set(tel_by_flavor.keys()))
            flavor_paths: Dict[str, Path] = {}
            missing_recorded_png: set = set()
            for fl in expected_flavors:
                # Never fall back to stale directory PNGs for uncaptured legs or missing/invalid recorded paths
                if fl not in tel_by_flavor:
                    continue
                tel_entry = tel_by_flavor[fl]
                if "png_path" in tel_entry:
                    explicit_png = tel_entry.get("png_path")
                    cand = Path(str(explicit_png)) if explicit_png else None
                    if cand is not None and cand.is_file():
                        flavor_paths[fl] = cand
                    else:
                        missing_recorded_png.add(fl)
                        failures.append(
                            f"{clip_name}/{fl}: recorded PNG path missing or invalid ({explicit_png!r})"
                        )
                else:
                    planned_name = (planned_by_flavor.get(fl) or {}).get("png_name")
                    cand = (png_dir / str(planned_name)) if planned_name else (png_dir / f"{clip_name}-{fl}.png")
                    if cand.is_file():
                        flavor_paths[fl] = cand
                    else:
                        missing_recorded_png.add(fl)
                        failures.append(f"{clip_name}/{fl}: expected PNG missing in {png_dir}")
        else:
            expected_flavors = sorted(discovered_paths.keys())
            flavor_paths = dict(discovered_paths)
            missing_recorded_png = set()

        scene_type = (scene_types or {}).get(clip_name, "daytime").lower()
        if scene_type == "daytime":
            for src_map in (tel_by_flavor, planned_by_flavor):
                for t in src_map.values():
                    if t.get("scene_type"):
                        scene_type = str(t["scene_type"]).lower()
                        break
                if scene_type != "daytime":
                    break

        is_dark_scene = scene_type in ("night", "dark", "indoor_dark")
        pair_thresh = min_pair_mae_dark if is_dark_scene else min_pair_mae

        # Validate every planned and recorded flavor leg from results.json (fail closed)
        for fl in sorted(planned_by_flavor.keys()):
            if fl not in tel_by_flavor:
                failures.append(f"{clip_name}/{fl}: planned flavor leg missing from results.json")
            elif fl not in flavor_paths and fl not in missing_recorded_png:
                failures.append(f"{clip_name}/{fl}: planned PNG missing in {png_dir}")

        for fl, tel in sorted(tel_by_flavor.items()):
            exit_val = tel.get("exit_code")
            if exit_val is None or int(exit_val) != 0:
                failures.append(f"{clip_name}/{fl}: non-zero or missing exit code {exit_val}")
            if tel.get("timed_out") is True:
                failures.append(f"{clip_name}/{fl}: capture timed out")
            if tel.get("passed") is not True:
                failures.append(
                    f"{clip_name}/{fl}: capture gate not passed (passed={tel.get('passed')}, reason={tel.get('fail_reason', '')})"
                )
            if tel.get("look_assist_safety_fallback") is True:
                failures.append(f"{clip_name}/{fl}: Look Assist safety fallback triggered")
            pf = int(tel.get("presented_frames") or 0)
            nr = int(tel.get("gpu_nr") or 0)
            rb = int(tel.get("gpu_rb") or 0)
            if pf <= 0:
                failures.append(f"{clip_name}/{fl}: zero presented frames (pf={pf})")
            if rb > 0:
                failures.append(f"{clip_name}/{fl}: GPU readback regression (GPU_RB={rb})")
            if pf > 0 and nr != pf:
                failures.append(f"{clip_name}/{fl}: GPU Tex NR not 100% ({nr}/{pf})")
            if fl not in flavor_paths and fl not in planned_by_flavor and fl not in missing_recorded_png:
                failures.append(f"{clip_name}/{fl}: expected PNG missing in {png_dir}")

        # Pass 1: decode all present expected flavor PNGs and detect per-image boxes
        decoded: Dict[str, Tuple[int, int, bytearray, Path]] = {}
        detected: Dict[str, Tuple[int, int, Tuple[int, int, int, int], str]] = {}
        for fl in CANONICAL_FLAVORS:
            if fl not in flavor_paths:
                continue
            p = flavor_paths[fl]
            try:
                w, h, rgb = decode_png_rgb8(p)
            except Exception as exc:
                failures.append(f"{clip_name}/{fl}: failed to decode PNG {p.name}: {exc}")
                continue
            vx0, vy0, vx1, vy1, layout = detect_video_box(w, h, rgb)
            decoded[fl] = (w, h, rgb, p)
            detected[fl] = (w, h, (vx0, vy0, vx1, vy1), layout)

        # Enforce consistent capture geometry & layout across all flavors of the same clip
        geom_by_flavor = {
            fl: (w, h, layout) for fl, (w, h, _box, layout) in detected.items()
        }
        distinct_geoms = sorted(set(geom_by_flavor.values()))
        if len(distinct_geoms) > 1:
            geom_summary = ", ".join(
                f"{fl}={w}x{h}/{layout}" for fl, (w, h, layout) in sorted(geom_by_flavor.items())
            )
            failures.append(
                f"{clip_name}: inconsistent capture geometry/layout across flavors ({geom_summary})"
            )

        # Pass 2: compute ONE shared consensus box per (dims, layout) across flavors of this clip
        consensus_boxes = compute_consensus_boxes(detected)

        grids: Dict[str, List[Tuple[float, float, float]]] = {}
        flavors_out: Dict[str, Any] = {}
        for fl in CANONICAL_FLAVORS:
            if fl not in decoded:
                continue
            w, h, rgb, p = decoded[fl]
            _w, _h, _raw_box, layout = detected[fl]
            box = consensus_boxes[fl]
            grid = sample_video_grid(w, h, rgb, box)
            metrics = compute_grid_metrics(grid)
            grids[fl] = grid
            tel = tel_by_flavor.get(fl)

            flavors_out[fl] = {
                "png_path": str(p.resolve()),
                "png_dims": [w, h],
                "layout": layout,
                "video_box": [box[0], box[1], box[2], box[3]],
                "metrics": metrics,
                "telemetry": tel,
            }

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

        # Pass 3: pairwise MAE across all present flavors (always require >= 2 valid flavors per clip)
        present = [fl for fl in CANONICAL_FLAVORS if fl in grids]
        planned_count = len(expected_flavors)
        if len(present) < 2:
            failures.append(
                f"{clip_name}: fewer than 2 valid flavors ({len(present)}/{max(planned_count, len(present))}) for pairwise comparison"
            )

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
        "png_dir": str(png_dir.resolve()) if png_dir.exists() else str(png_dir),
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
