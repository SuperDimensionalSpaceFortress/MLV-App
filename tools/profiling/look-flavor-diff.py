#!/usr/bin/env python3
"""Compose a Classic | Cinematic look-flavor diff from two look legs' captured frames (LOOK-ASSIST-CINEMATIC-BENCH-PAIR-1).

WHY THIS EXISTS
    The Bachelor CPU look benchmark runs the SAME leg twice from one build: once with Look Assist's Classic flavor and once with Cinematic
    (legs m16-1243-look-scale2 and m16-1243-look-scale2-cinematic). This tool puts the two captures side by side, adds a |dY| heatmap per
    tile, and measures each tile pair, so the owner can SEE Cinematic and the numbers say what changed. It refuses a pair whose flavor
    switch did nothing (the app fell back to Classic, or the flavor-owned sliders are identical): such a sheet would show two Classic
    looks under a Cinematic label.

    It is normally driven by tools/profiling/dual-venue/New-VenueFlavorPair.ps1, which validates both receipts, stages the hashed frames
    and reads the sliders from the validated evidence. It can be run by hand on any two staged captures.

INPUT
    --classic-frames / --cinematic-frames   staged frame dirs (frame-NN.png + frame-NN.json, as the app's contact-sheet pass writes them)
    --classic-listed / --cinematic-listed   {"files": [{"name", "sha256"}]}: every file each dir may hold. An unlisted file is refused and
                                            every file is verified against its sha256 AT READ TIME (make-contact-sheet.py's StagedFrames).
    --classic-sliders / --cinematic-sliders JSON object with the Look Assist sliders the run applied (result JSON visualQuality.lookAssist
                                            names: presetExposure, presetContrast, presetPivot, presetShadows, presetHighlights,
                                            presetVibrance, presetTemperatureDelta, presetTintDelta, finalTemperature, finalTint, scene).
    --classic-flavor-reported / --cinematic-flavor-reported   the flavor each app run reports having applied (visual_state look_assist_flavor).
    --clip-id --venue --build-sha (12 hex) --classic-receipt-id --cinematic-receipt-id   header text only.
    --out-dir                               must contain a `.claude-state` path segment: the frames are owner footage and stay local.

REFUSALS (exit codes; the token is the first word on stderr)
    2   usage (argparse)
    10  FLAVOR_INERT                       the five flavor-owned sliders (presetContrast, presetPivot, presetShadows, presetHighlights,
                                           presetVibrance) are equal on both sides, or the Cinematic side reported anything but
                                           `cinematic`, or the Classic side anything but `classic`. Nothing is written.
    11  PAIR_TILE_COUNT_DIFFERS            the two sides hold different tile indices.
    12  PAIR_FRAME_NOT_LISTED              an unlisted, hash-mismatched or out-of-directory file (also PAIR_FRAME_HASH_MISMATCH,
                                           PAIR_SIDECAR_PATH_OUTSIDE_STAGING, PAIR_LISTING_INVALID: make-contact-sheet.py's tokens).
    13  PAIR_OWNER_SHEET_MUST_STAY_LOCAL   --out-dir has no `.claude-state` segment.
    14  PAIR_INPUT_INVALID                 a slider file is unreadable or lacks a flavor-owned field, or a side has no saved frame.
    15  PAIR_TILE_SIZE_DIFFERS             tile i is not the same pixel size on both sides (no per-pixel difference is defined).
    16  PAIR_OUTPUT_EXISTS                 --out-dir already holds the sheet, metrics.json, table.md or a row-NN / heat-NN png. Outputs are
                                           append-only: checked before anything is written, and every file is created exclusively (the
                                           attempt marker, then the sheet), so a second or concurrent composer changes nothing of the first
                                           one's evidence.
    17  PAIR_INCOMPLETE_ATTEMPT            --out-dir holds .pair-in-progress.json: an earlier attempt wrote its marker and did not finish
                                           (a crash between the sheet and the metrics, or before the driver's record). What it left is NOT
                                           recorded evidence. Nothing is changed. Compose into a new directory, or re-run with
                                           --recover-incomplete, which MOVES the marker and the unrecorded outputs into incomplete-<utc>/
                                           (nothing is deleted) and composes again -- only when no composer is still running there.

ATTEMPT MARKER
    Before the first output the composer creates .pair-in-progress.json exclusively (pid, start time, receipt ids) and removes it after the last
    one. Exactly one composer can hold it, so it doubles as the directory's reservation. --keep-marker leaves it for the caller (the pair driver
    removes it after its own record is written, so the window between the sheet and the record is marked too). A composer that loses the race
    removes nothing of the winner's and leaves no marker of its own.

OUTPUT (in --out-dir)
    sheet-classic-vs-cinematic.png   3840 px wide. A HEADER_HEIGHT header (clip, venue, build, flavors, receipt ids, claims), then per tile a
                                     ROW_LABEL_HEIGHT label band (tile index, both display_frames, delta, `NOT FRAME-MATCHED (d=k)` on EVERY
                                     row once the pair's FRAME-MATCHED is false, i.e. when any |d| > FRAME_MATCH_TOLERANCE) over [Classic | Cinematic | |dY| heatmap] at 1280 px each, aspect kept.
                                     Height = HEADER_HEIGHT + tiles * (ROW_LABEL_HEIGHT + round(1280 * h / w)).
    row-NN.png                       Classic | Cinematic at 1920 px each (3840 wide), under a ROW_LABEL_HEIGHT label band.
    heat-NN.png                      |dY| at full resolution on a FIXED 0..HEAT_SCALE_MAX code-value scale (black -> red -> yellow -> white;
                                     exactly black where the tiles are equal), with a LEGEND_HEIGHT legend bar below it.
    metrics.json                     per tile, then the means over tiles, the sliders and the claims (frameMatched, sameFrames, maxFrameDelta,
                                     flavorLive).
    table.md                         the slider table (Classic | Cinematic | delta) and the per-frame table.

METRICS (on the full-resolution tiles)
    Median luma (BT.601 0.299/0.587/0.114 on 8-bit sRGB) and mean saturation ((max-min)/max, 0 at black) are make-contact-sheet.py's
    channel_stats(), imported, so the numbers compare with every earlier sheet; R/G/B means; mean |delta| per channel; p95 |dY|; and
    d display_frame = cinematic - classic. Letterbox rows -- a row whose max luma is <= LETTERBOX_MAX_LUMA on BOTH sides -- are excluded
    from every per-tile metric; channel_stats() of the whole frame is kept beside them as `fullFrame` for continuity.

    Frames are paired by recorded tile index. The app grabs "the first frame presented at or after each target time", so on CPU the two
    runs can present different frames at a tile; the offset is reported per tile, never hidden. Exact pinning is a harness change
    (CONTACT-SHEET-PINNED-FRAMES-1), out of this tool's scope.

    Requires Pillow + numpy, loaded only after the input refusals (out dir, sliders, flavor), so those refuse on any host.

RE-GRADE MODE (LOOK-ASSIST-FILM-FLAVOR-2, -3)
    `look-flavor-diff.py regrade ...` lays two engine-built Film tables (film-v1, film-v2), and optionally a third (film-v3), over ONE
    Cinematic capture: a frame-locked Cinematic | v1 | v2 (| v3) strip. See `look-flavor-diff.py regrade --help`.
    LOOK-REGRADE-CAPTURE-BOUND-STATE-1: a Film re-grade is valid only when the capture's own receipt (--capture-receipt, hash-pinned)
    binds tone=film, grade=none and AgX, LUT and filter off; otherwise only the --illustrative strip, valid=false, is composed.

WARM-COOL MODE (LOOK-ASSIST-WARMTH-MEASURE-1)
    `look-flavor-diff.py warmcool ...` measures the blue-amber lean, mean((R + G) / 2 - B) on [0, 1] code values, of engine grade tables
    (over a neutral ramp, and weighted by a capture's luma histogram) and of a capture before and after each table. Numbers only, on stdout.
    See `look-flavor-diff.py warmcool --help`.
"""
import argparse
import hashlib
import importlib.util
import io
import json
import os
import re
import subprocess
import sys
from datetime import datetime, timezone
from pathlib import Path

_NO_WINDOW = getattr(subprocess, "CREATE_NO_WINDOW", 0) if os.name == "nt" else 0

np = Image = ImageDraw = mcs = None

EXIT_FLAVOR_INERT = 10
EXIT_TILE_COUNT = 11
EXIT_NOT_LISTED = 12
EXIT_NOT_LOCAL = 13
EXIT_INPUT_INVALID = 14
EXIT_TILE_SIZE = 15
EXIT_OUTPUT_EXISTS = 16
EXIT_INCOMPLETE = 17

SHEET_NAME = "sheet-classic-vs-cinematic.png"
MARKER_NAME = ".pair-in-progress.json"
SCHEMA_MARKER = "mlv-app/look-flavor-diff-in-progress/v1"
_OUTPUT_NAME = re.compile(r"^(?:sheet-classic-vs-cinematic\.png|metrics\.json|table\.md|(?:row|heat)-\d{2}\.png)$")
SCHEMA_METRICS = "mlv-app/look-flavor-diff-metrics/v1"
FLAVOR_OWNED_FIELDS = ("presetContrast", "presetPivot", "presetShadows", "presetHighlights", "presetVibrance")
SLIDER_FIELDS = ("scene", "presetExposure", *FLAVOR_OWNED_FIELDS, "presetTemperatureDelta", "presetTintDelta", "finalTemperature", "finalTint")
FRAME_MATCH_TOLERANCE = 12      # display frames: 0.5 s at 23.976
LETTERBOX_MAX_LUMA = 2.0
HEAT_SCALE_MAX = 64.0
SHEET_WIDTH = 3840
SHEET_COLUMN = 1280
ROW_COLUMN = 1920
HEADER_HEIGHT = 220
ROW_LABEL_HEIGHT = 44
LEGEND_HEIGHT = 64

_MCS_PATH = Path(__file__).resolve().parent / "make-contact-sheet.py"


def _load_imaging():
    """numpy, Pillow and make-contact-sheet.py (its StagedFrames reader and channel_stats definitions)."""
    global np, Image, ImageDraw, mcs
    import numpy as np
    from PIL import Image, ImageDraw
    spec = importlib.util.spec_from_file_location("make_contact_sheet", _MCS_PATH)
    mcs = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mcs)


class Refusal(Exception):
    def __init__(self, code, message):
        super().__init__(message)
        self.code = code


def flavor_live(classic_sliders, cinematic_sliders, classic_reported, cinematic_reported):
    """(live, reasons). Live only when each side reports its own flavor AND at least one flavor-owned slider differs."""
    reasons = []
    if classic_reported != "classic":
        reasons.append(f"the Classic side reported lookFlavorReported={classic_reported!r}, not 'classic'")
    if cinematic_reported != "cinematic":
        reasons.append(f"the Cinematic side reported lookFlavorReported={cinematic_reported!r}, not 'cinematic' (the app fell back)")
    differing = [f for f in FLAVOR_OWNED_FIELDS if classic_sliders.get(f) != cinematic_sliders.get(f)]
    if not differing:
        reasons.append("the five flavor-owned sliders are identical: " + ", ".join(f"{f}={classic_sliders.get(f)}" for f in FLAVOR_OWNED_FIELDS))
    return (not reasons), reasons


def require_local(out_dir):
    parts = Path(out_dir).resolve().parts
    if ".claude-state" not in parts:
        raise Refusal(EXIT_NOT_LOCAL, "PAIR_OWNER_SHEET_MUST_STAY_LOCAL --out-dir must be under a .claude-state directory; a sheet of owner footage "
                                      "is never committed, attached or published")


def load_sliders(path, side):
    try:
        doc = json.loads(Path(path).read_text(encoding="utf-8-sig"))
    except (OSError, ValueError) as exc:
        raise Refusal(EXIT_INPUT_INVALID, f"PAIR_INPUT_INVALID the {side} slider file {path} is unreadable: {exc}") from exc
    if not isinstance(doc, dict):
        raise Refusal(EXIT_INPUT_INVALID, f"PAIR_INPUT_INVALID the {side} slider file is not a JSON object")
    missing = [f for f in FLAVOR_OWNED_FIELDS if doc.get(f) is None]
    if missing:
        raise Refusal(EXIT_INPUT_INVALID, f"PAIR_INPUT_INVALID the {side} slider file has no {', '.join(missing)}: the flavor switch cannot be judged")
    return doc


def load_side(frames_dir, listed_path, side, strict_sidecars=False):
    try:
        staged = mcs.StagedFrames(Path(frames_dir), mcs.load_listing(listed_path))
        frames = mcs.load_staged_frames(staged, strict=strict_sidecars)
    except mcs.FrameConfinementError as exc:
        raise Refusal(EXIT_NOT_LISTED, str(exc)) from exc
    except mcs.SidecarMalformed as exc:
        raise Refusal(EXIT_INPUT_INVALID, f"WARMCOOL_SIDECAR_MALFORMED {staged.dir / exc.name} ({exc}): a capture with a sidecar that cannot "
                                          "be read is not measured as if the remaining tiles were all of it. Nothing is printed.") from exc
    if not frames:
        raise Refusal(EXIT_INPUT_INVALID, f"PAIR_INPUT_INVALID the {side} side has no saved (saved=true) frame")
    return staged, frames


def read_rgb(staged, sidecar, side):
    try:
        image = mcs.open_staged_image(staged, sidecar)
    except mcs.FrameConfinementError as exc:
        raise Refusal(EXIT_NOT_LISTED, str(exc)) from exc
    if image is None:
        raise Refusal(EXIT_NOT_LISTED, f"PAIR_FRAME_NOT_LISTED the {side} side has no image for tile {sidecar.get('index')}")
    with image:
        return np.asarray(image.convert("RGB")).astype(np.uint8)


def luma_of(arr):
    a = arr.astype(np.float64)
    return 0.299 * a[:, :, 0] + 0.587 * a[:, :, 1] + 0.114 * a[:, :, 2]


def refuse_empty_tile(arr, index, token):
    """A zero-width or zero-height tile has no pixel to measure: luma_of(arr).max(axis=1) raises on width 0, and height 0 leaves a NaN lean."""
    if arr.shape[0] == 0 or arr.shape[1] == 0:
        raise Refusal(EXIT_INPUT_INVALID, f"{token} {index} {arr.shape[1]}x{arr.shape[0]}: a tile with no pixels has no lean to measure. Nothing is written.")


def finite_json(doc, token):
    """json.dumps that never writes NaN or Infinity as a number: a non-finite measurement is a refusal, not a figure."""
    try:
        return json.dumps(doc, indent=2, allow_nan=False)
    except ValueError as exc:
        raise Refusal(EXIT_INPUT_INVALID, f"{token} a measurement is not a finite number ({exc}). Nothing is written.") from exc


def side_metrics(arr, keep, sidecar):
    kept = arr[keep]
    cs = mcs.channel_stats(Image.fromarray(kept))
    f = kept.astype(np.float64)
    return {
        "display_frame": sidecar.get("display_frame"),
        "elapsed_ms": sidecar.get("elapsed_ms"),
        "playback_path": sidecar.get("playback_path"),
        "luma_p50": cs["luma_p50"],
        "mean_saturation": cs["mean_saturation"],
        "mean_r": float(f[:, :, 0].mean()),
        "mean_g": float(f[:, :, 1].mean()),
        "mean_b": float(f[:, :, 2].mean()),
        "fullFrame": mcs.channel_stats(Image.fromarray(arr)),
    }


def heat_rgb(abs_dy):
    """|dY| -> RGB on the fixed 0..HEAT_SCALE_MAX scale: black -> red -> yellow -> white. Exactly black at 0."""
    t = np.clip(abs_dy / HEAT_SCALE_MAX, 0.0, 1.0)
    r = np.clip(3.0 * t, 0.0, 1.0)
    g = np.clip(3.0 * t - 1.0, 0.0, 1.0)
    b = np.clip(3.0 * t - 2.0, 0.0, 1.0)
    return (np.stack([r, g, b], axis=-1) * 255.0 + 0.5).astype(np.uint8)


def legend_strip(width, font):
    strip = Image.new("RGB", (width, LEGEND_HEIGHT), (16, 16, 16))
    bar_w = max(16, width - 220)
    ramp = heat_rgb(np.linspace(0.0, HEAT_SCALE_MAX, bar_w)[None, :].repeat(20, axis=0))
    strip.paste(Image.fromarray(ramp), (60, 8))
    draw = ImageDraw.Draw(strip)
    draw.text((8, 8), "|dY| 0", fill=(255, 255, 255), font=font)
    draw.text((60 + bar_w + 8, 8), f"{HEAT_SCALE_MAX:.0f}+", fill=(255, 255, 255), font=font)
    draw.text((60, 34), f"fixed scale 0..{HEAT_SCALE_MAX:.0f} 8-bit code values (BT.601 luma), black = equal", fill=(200, 200, 200), font=font)
    return strip


def row_label(tile, pair_matched):
    """The row's label. When the pair as a whole is NOT frame-matched every row says so (not only the rows past the tolerance)."""
    d = tile["display_frame_delta"]
    text = (f"tile {tile['index']:02d}  classic disp {tile['classic']['display_frame']}  cinematic disp {tile['cinematic']['display_frame']}  "
            f"d={d:+d}" if isinstance(d, int) else f"tile {tile['index']:02d}  display_frame unknown")
    if not (tile["frame_matched"] and pair_matched):
        text += f"  NOT FRAME-MATCHED (d={d})"
    return text


def output_names(indices):
    return [SHEET_NAME, "metrics.json", "table.md"] + [f"{kind}-{i:02d}.png" for i in indices for kind in ("row", "heat")]


def refuse_if_occupied(out, indices):
    """Every output is append-only: a name already in --out-dir is refused BEFORE anything is written into it (exit 16)."""
    existing = [n for n in output_names(indices) if (out / n).exists()]
    if existing:
        raise Refusal(EXIT_OUTPUT_EXISTS, "PAIR_OUTPUT_EXISTS " + ", ".join(existing) + f" already in {out}: an earlier pair's evidence is never "
                                          "overwritten; compose into a new directory")


def refuse_if_incomplete(out, recover):
    """True when `out` holds an earlier attempt's marker and the caller asked to recover it; exit 17 when it did not."""
    marker = out / MARKER_NAME
    if not marker.exists():
        return False
    if recover:
        # FLAVOR-DIFF-RECOVER-RECORD-GUARD-1 / FLAVOR-TRIO-RECOVERY-PROTECT-1: a pair OR trio record names its outputs (the pair's sheet by hash), so a directory
        # that holds either is never recovered (nothing is moved).
        records = sorted(p.name for pattern in ("flavor-pair-*.json", "flavor-trio-*.json") for p in out.glob(pattern) if p.is_file())
        if records:
            raise Refusal(EXIT_OUTPUT_EXISTS, f"PAIR_RECORD_EXISTS {records[0]} is already in {out}: its outputs are named by that record, so --recover-incomplete "
                                              "will not move anything here; compose into a new directory")
        return True
    try:
        started = json.loads(marker.read_text(encoding="utf-8")).get("startedUtc", "unknown time")
    except (OSError, ValueError, AttributeError):
        started = "unknown time"
    left = sorted(p.name for p in out.iterdir() if p.is_file() and _OUTPUT_NAME.match(p.name))
    raise Refusal(EXIT_INCOMPLETE, f"PAIR_INCOMPLETE_ATTEMPT {out} holds {MARKER_NAME} (an attempt started {started} and did not finish); it left "
                                   f"{', '.join(left) if left else 'no outputs'}, none of it recorded evidence. Nothing was changed. Compose into a new directory, or "
                                   "re-run with --recover-incomplete to MOVE the marker and those files into incomplete-<utc>/ (nothing is deleted) -- only "
                                   "when no composer is still running there")


def quarantine_incomplete(out):
    """Move the dead attempt's marker and unrecorded outputs into incomplete-<utc>/ beside them. Moves only; a pair or trio record is never touched."""
    dest = out / ("incomplete-" + datetime.now(timezone.utc).strftime("%Y%m%dT%H%M%S%fZ"))
    dest.mkdir()
    for path in sorted(out.iterdir()):
        if path.is_file() and (path.name == MARKER_NAME or _OUTPUT_NAME.match(path.name)):
            path.rename(dest / path.name)


def write_new(path, data):
    """Create `path` exclusively. A composer that lost a race for the directory fails here, on the first (sheet) write, with nothing of its own written."""
    try:
        with open(path, "xb") as handle:
            handle.write(data)
    except FileExistsError as exc:
        raise Refusal(EXIT_OUTPUT_EXISTS, f"PAIR_OUTPUT_EXISTS {Path(path).name} already in {Path(path).parent}: an earlier pair's evidence is never "
                                          "overwritten") from exc


def png_bytes(image):
    buf = io.BytesIO()
    image.save(buf, "PNG")
    return buf.getvalue()


def fit(arr, width):
    image = Image.fromarray(arr)
    height = max(1, round(width * image.height / image.width))
    return image.resize((width, height), Image.LANCZOS)


def compose(args):
    require_local(args.out_dir)
    classic_sliders = load_sliders(args.classic_sliders, "Classic")
    cinematic_sliders = load_sliders(args.cinematic_sliders, "Cinematic")
    live, reasons = flavor_live(classic_sliders, cinematic_sliders, args.classic_flavor_reported, args.cinematic_flavor_reported)
    if not live:
        raise Refusal(EXIT_FLAVOR_INERT, "FLAVOR_INERT " + "; ".join(reasons))

    _load_imaging()
    classic_staged, classic_frames = load_side(args.classic_frames, args.classic_listed, "Classic")
    cinematic_staged, cinematic_frames = load_side(args.cinematic_frames, args.cinematic_listed, "Cinematic")
    classic_by = {f.get("index"): f for f in classic_frames}
    cinematic_by = {f.get("index"): f for f in cinematic_frames}
    if sorted(classic_by) != sorted(cinematic_by):
        raise Refusal(EXIT_TILE_COUNT, f"PAIR_TILE_COUNT_DIFFERS Classic holds tiles {sorted(classic_by)}, Cinematic {sorted(cinematic_by)}")

    out = Path(args.out_dir)
    recovering = refuse_if_incomplete(out, args.recover_incomplete)
    if not recovering:   # (a recovered directory's files are about to be moved aside, so they are not an obstacle)
        refuse_if_occupied(out, sorted(classic_by))
    font =mcs._load_font(22)
    small = mcs._load_font(16)
    tiles, panels, row_images, heat_images = [], [], {}, {}
    for index in sorted(classic_by):
        a = read_rgb(classic_staged, classic_by[index], "Classic")
        b = read_rgb(cinematic_staged, cinematic_by[index], "Cinematic")
        if a.shape != b.shape:
            raise Refusal(EXIT_TILE_SIZE, f"PAIR_TILE_SIZE_DIFFERS tile {index}: Classic {a.shape[1]}x{a.shape[0]}, Cinematic {b.shape[1]}x{b.shape[0]}")
        ya, yb = luma_of(a), luma_of(b)
        keep = ~((ya.max(axis=1) <= LETTERBOX_MAX_LUMA) & (yb.max(axis=1) <= LETTERBOX_MAX_LUMA))
        if not keep.any():
            keep = np.ones_like(keep)
        abs_d = np.abs(b.astype(np.float64) - a.astype(np.float64))[keep]
        abs_dy = np.abs(yb - ya)
        cla, cin = side_metrics(a, keep, classic_by[index]), side_metrics(b, keep, cinematic_by[index])
        da, db = cla["display_frame"], cin["display_frame"]
        delta = (db - da) if isinstance(da, int) and isinstance(db, int) else None
        tile = {
            "index": index,
            "classic": cla,
            "cinematic": cin,
            "delta": {k: cin[k] - cla[k] for k in ("luma_p50", "mean_saturation", "mean_r", "mean_g", "mean_b")},
            "mean_abs_delta": {"r": float(abs_d[:, :, 0].mean()), "g": float(abs_d[:, :, 1].mean()), "b": float(abs_d[:, :, 2].mean())},
            "p95_abs_delta_y": float(np.percentile(abs_dy[keep], 95)),
            "display_frame_delta": delta,
            "frame_matched": delta is not None and abs(delta) <= FRAME_MATCH_TOLERANCE,
            "rows_used": int(keep.sum()),
            "rows_excluded_letterbox": int((~keep).sum()),
            "size": [int(a.shape[1]), int(a.shape[0])],
        }
        tiles.append(tile)

        heat = heat_rgb(abs_dy)
        heat_image = Image.new("RGB", (heat.shape[1], heat.shape[0] + LEGEND_HEIGHT), (16, 16, 16))
        heat_image.paste(Image.fromarray(heat), (0, 0))
        heat_image.paste(legend_strip(heat.shape[1], small), (0, heat.shape[0]))
        heat_images[index] = heat_image

        ra, rb = fit(a, ROW_COLUMN), fit(b, ROW_COLUMN)
        row = Image.new("RGB", (SHEET_WIDTH, ROW_LABEL_HEIGHT + ra.height), (8, 8, 8))
        row.paste(ra, (0, ROW_LABEL_HEIGHT))
        row.paste(rb, (ROW_COLUMN, ROW_LABEL_HEIGHT))
        row_images[index] = row
        panels.append((tile, fit(a, SHEET_COLUMN), fit(b, SHEET_COLUMN), fit(heat, SHEET_COLUMN)))

    matched = all(t["frame_matched"] for t in tiles)
    for t in tiles:
        t["label"] = row_label(t, matched)
    same_frames = all(t["display_frame_delta"] == 0 for t in tiles)
    deltas = [abs(t["display_frame_delta"]) for t in tiles if t["display_frame_delta"] is not None]
    max_delta = max(deltas) if len(deltas) == len(tiles) else None

    tile_h = panels[0][1].height
    sheet = Image.new("RGB", (SHEET_WIDTH, HEADER_HEIGHT + len(panels) * (ROW_LABEL_HEIGHT + tile_h)), (8, 8, 8))
    draw = ImageDraw.Draw(sheet)
    header = [
        f"clip={args.clip_id}  venue={args.venue}  build={args.build_sha}  LEFT=Classic  MIDDLE=Cinematic  RIGHT=|dY| heatmap 0..{HEAT_SCALE_MAX:.0f}",
        f"flavors: classic reported={args.classic_flavor_reported}  cinematic reported={args.cinematic_flavor_reported}",
        f"receipts: classic={args.classic_receipt_id}  cinematic={args.cinematic_receipt_id}",
        "sliders classic:   " + "  ".join(f"{k}={classic_sliders.get(k)}" for k in SLIDER_FIELDS),
        "sliders cinematic: " + "  ".join(f"{k}={cinematic_sliders.get(k)}" for k in SLIDER_FIELDS),
        f"paired by tile index  FRAME-MATCHED(|d|<={FRAME_MATCH_TOLERANCE})={str(matched).lower()}  SAME-FRAMES={str(same_frames).lower()}  max|d|={max_delta}",
    ]
    for i, text in enumerate(header):
        draw.text((10, 8 + i * 34), text, fill=(255, 255, 255), font=font)
    for n, (tile, pa, pb, ph) in enumerate(panels):
        y = HEADER_HEIGHT + n * (ROW_LABEL_HEIGHT + tile_h)
        colour = (255, 255, 255) if matched else (255, 120, 120)
        draw.text((10, y + 10), tile["label"], fill=colour, font=font)
        for col, panel in enumerate((pa, pb, ph)):
            sheet.paste(panel.crop((0, 0, SHEET_COLUMN, tile_h)), (col * SHEET_COLUMN, y + ROW_LABEL_HEIGHT))
    sheet_path = out / SHEET_NAME
    # Nothing has been written yet. The attempt marker is created first and exclusively: it is this directory's reservation (see write_new), and it
    # stays until the last output (or, with --keep-marker, until the caller's own record) so an attempt that dies in between is recognisable.
    out.mkdir(parents=True, exist_ok=True)
    if recovering:
        quarantine_incomplete(out)
    marker_path = out / MARKER_NAME
    write_new(marker_path, json.dumps({"schema": SCHEMA_MARKER, "pid": os.getpid(), "startedUtc": datetime.now(timezone.utc).isoformat(),
                                       "classicReceiptId": args.classic_receipt_id, "cinematicReceiptId": args.cinematic_receipt_id,
                                       "keptForCaller": bool(args.keep_marker)}, indent=2).encode("utf-8"))
    try:
        write_new(sheet_path, png_bytes(sheet))
    except Refusal:
        marker_path.unlink(missing_ok=True)   # this composer lost the race for the sheet: nothing of ITS attempt may remain
        raise

    numeric = ("luma_p50", "mean_saturation", "mean_r", "mean_g", "mean_b")
    means = {
        "classic": {k: float(np.mean([t["classic"][k] for t in tiles])) for k in numeric},
        "cinematic": {k: float(np.mean([t["cinematic"][k] for t in tiles])) for k in numeric},
        "delta": {k: float(np.mean([t["delta"][k] for t in tiles])) for k in numeric},
        "mean_abs_delta": {c: float(np.mean([t["mean_abs_delta"][c] for t in tiles])) for c in "rgb"},
        "p95_abs_delta_y": float(np.mean([t["p95_abs_delta_y"] for t in tiles])),
    }
    doc = {
        "schema": SCHEMA_METRICS,
        "clipId": args.clip_id, "venue": args.venue, "buildSha12": args.build_sha,
        "classicReceiptId": args.classic_receipt_id, "cinematicReceiptId": args.cinematic_receipt_id,
        "lookFlavorReported": {"classic": args.classic_flavor_reported, "cinematic": args.cinematic_flavor_reported},
        "sliders": {"classic": {k: classic_sliders.get(k) for k in SLIDER_FIELDS}, "cinematic": {k: cinematic_sliders.get(k) for k in SLIDER_FIELDS}},
        "flavorOwnedFields": list(FLAVOR_OWNED_FIELDS),
        "flavorLive": live,
        "frameMatchTolerance": FRAME_MATCH_TOLERANCE,
        "frameMatched": matched, "sameFrames": same_frames, "maxFrameDelta": max_delta,
        "letterboxMaxLuma": LETTERBOX_MAX_LUMA, "heatScaleMax": HEAT_SCALE_MAX,
        "tiles": tiles, "means": means,
        "sheet": sheet_path.name,
    }
    write_new(out / "metrics.json", json.dumps(doc, indent=2).encode("utf-8"))
    write_new(out / "table.md", render_table(doc).encode("utf-8"))
    for index in sorted(row_images):
        label = next(t["label"] for t in tiles if t["index"] == index)
        ImageDraw.Draw(row_images[index]).text((10, 10), f"CLASSIC | CINEMATIC   {label}", fill=(255, 255, 255), font=font)
        write_new(out / f"row-{index:02d}.png", png_bytes(row_images[index]))
        write_new(out / f"heat-{index:02d}.png", png_bytes(heat_images[index]))
    if not args.keep_marker:
        marker_path.unlink()
    print(f"LOOK_FLAVOR_DIFF_OK sheet={sheet_path} tiles={len(tiles)} frameMatched={str(matched).lower()} "
          f"sameFrames={str(same_frames).lower()} maxFrameDelta={max_delta}")
    return 0


# ---- Three-side mode (LOOK-ASSIST-FILM-FLAVOR-1): Classic | Cinematic | Film ----
# Reached only when the --film-* arguments are given; without them the tool above is byte-for-byte the two-side tool.
# --third-flavor vision50d (LOOK-ASSIST-KODAK-VISION-50D-1) makes the third side Kodak Vision3 50D; the default, film, is byte-for-byte the Film trio.

TRIO_SHEET_NAME = "sheet-classic-cinematic-film.png"
SCHEMA_METRICS_TRIO = "mlv-app/look-flavor-diff-metrics/v2"
FILM_GRADE_ID = "film-v3"
TRIO_SIDES = ("classic", "cinematic", "film")
# LOOK-ASSIST-KODAK-VISION-50D-1: the third side is a grade flavor, Film by default or Kodak Vision3 50D (--third-flavor). The JSON keys stay "film"
# (the grade side) either way; only the check, the labels and a top-level "thirdFlavor" (written only when it is not film) follow the flavor.
GRADE_IDS = {"film": FILM_GRADE_ID, "vision50d": "vision50d-v1"}
THIRD_SIDE_NAMES = {"film": "Film", "vision50d": "Kodak Vision3 50D"}          # the side, in refusals and the table's column
THIRD_SHEET_LABELS = {"film": "Film grade", "vision50d": "Kodak Vision3 50D"}   # the sheet's header and row labels (the GUI's)


def film_live(film_sliders, film_reported, third_flavor="film"):
    """(live, reasons). The grade side must report the third flavor (`film` by default) AND carry that flavor's presetGrade (GRADE_IDS: its
    colour grade was laid)."""
    reasons = []
    side, grade_id = THIRD_SIDE_NAMES[third_flavor], GRADE_IDS[third_flavor]
    if film_reported != third_flavor:
        reasons.append(f"the {side} side reported lookFlavorReported={film_reported!r}, not {third_flavor!r} (the app fell back)")
    grade = film_sliders.get("presetGrade") or "none"
    if grade != grade_id:
        reasons.append(f"the {side} side's presetGrade={grade!r}, not {grade_id!r} (no colour grade was laid)")
    return (not reasons), reasons


def trio_output_names(indices):
    return [TRIO_SHEET_NAME, "metrics.json", "table.md"] + [
        f"{kind}-{i:02d}.png" for i in indices for kind in ("row", "heat-film-vs-classic", "heat-film-vs-cinematic")]


def mad(x, y):
    """MAD(X,Y): mean over channels of mean |X - Y| (rows already letterbox-filtered)."""
    d = np.abs(x.astype(np.float64) - y.astype(np.float64))
    return float(np.mean([d[..., c].mean() for c in range(3)]))


def split_and_green(kept):
    """S = BA(shadows) - BA(highlights), BA = mean(B - R); shadows = luma in [p05, p30], highlights = [p70, p95];
    GA = mean(G - (R+B)/2) over the mid band [p30, p70]. Luma is BT.601 on the 8-bit pixels, ranked per image."""
    f = kept.reshape(-1, 3).astype(np.float64)
    y = 0.299 * f[:, 0] + 0.587 * f[:, 1] + 0.114 * f[:, 2]
    p05, p30, p70, p95 = np.percentile(y, [5, 30, 70, 95])
    ba = f[:, 2] - f[:, 0]
    ga = f[:, 1] - (f[:, 0] + f[:, 2]) / 2.0
    sh = (y >= p05) & (y <= p30)
    hi = (y >= p70) & (y <= p95)
    mid = (y >= p30) & (y <= p70)
    return {"BA_shadows": float(ba[sh].mean()), "BA_highlights": float(ba[hi].mean()),
            "S": float(ba[sh].mean() - ba[hi].mean()), "GA": float(ga[mid].mean()),
            "luma_p05": float(p05), "luma_p30": float(p30), "luma_p70": float(p70), "luma_p95": float(p95)}


def heat_image_with_legend(abs_dy, small):
    heat = heat_rgb(abs_dy)
    image = Image.new("RGB", (heat.shape[1], heat.shape[0] + LEGEND_HEIGHT), (16, 16, 16))
    image.paste(Image.fromarray(heat), (0, 0))
    image.paste(legend_strip(heat.shape[1], small), (0, heat.shape[0]))
    return image


def compose_trio(args):
    require_local(args.out_dir)
    sliders = {s: load_sliders(getattr(args, f"{s}_sliders"), s.capitalize()) for s in TRIO_SIDES}
    reported = {s: getattr(args, f"{s}_flavor_reported") for s in TRIO_SIDES}
    live, reasons = flavor_live(sliders["classic"], sliders["cinematic"], reported["classic"], reported["cinematic"])
    third = args.third_flavor
    flive, freasons = film_live(sliders["film"], reported["film"], third)
    if not (live and flive):
        raise Refusal(EXIT_FLAVOR_INERT, "FLAVOR_INERT " + "; ".join(reasons + freasons))

    _load_imaging()
    staged, by = {}, {}
    for s in TRIO_SIDES:
        staged[s], frames = load_side(getattr(args, f"{s}_frames"), getattr(args, f"{s}_listed"), s.capitalize())
        by[s] = {f.get("index"): f for f in frames}
    if not (sorted(by["classic"]) == sorted(by["cinematic"]) == sorted(by["film"])):
        raise Refusal(EXIT_TILE_COUNT, "PAIR_TILE_COUNT_DIFFERS Classic holds tiles {}, Cinematic {}, Film {}".format(
            sorted(by["classic"]), sorted(by["cinematic"]), sorted(by["film"])))
    indices = sorted(by["classic"])

    out = Path(args.out_dir)
    refuse_if_incomplete(out, False)   # a dead attempt's marker is the typed 17; the trio is never recovered in place
    existing = [n for n in trio_output_names(indices) if (out / n).exists()]
    if existing:
        raise Refusal(EXIT_OUTPUT_EXISTS, "PAIR_OUTPUT_EXISTS " + ", ".join(existing) + f" already in {out}: an earlier pair's evidence is never "
                                          "overwritten; compose into a new directory")
    font = mcs._load_font(22)
    small = mcs._load_font(16)
    tiles, panels, row_images, heat_images = [], [], {}, {}
    for index in indices:
        arr = {s: read_rgb(staged[s], by[s][index], s.capitalize()) for s in TRIO_SIDES}
        if not (arr["classic"].shape == arr["cinematic"].shape == arr["film"].shape):
            raise Refusal(EXIT_TILE_SIZE, f"PAIR_TILE_SIZE_DIFFERS tile {index}: " + ", ".join(
                f"{s} {arr[s].shape[1]}x{arr[s].shape[0]}" for s in TRIO_SIDES))
        lum = {s: luma_of(arr[s]) for s in TRIO_SIDES}
        keep = ~np.logical_and.reduce([lum[s].max(axis=1) <= LETTERBOX_MAX_LUMA for s in TRIO_SIDES])
        if not keep.any():
            keep = np.ones_like(keep)
        kept = {s: arr[s][keep] for s in TRIO_SIDES}
        side = {s: side_metrics(arr[s], keep, by[s][index]) for s in TRIO_SIDES}
        for s in TRIO_SIDES:
            side[s].update(split_and_green(kept[s]))
        frame_delta = {}
        for s in ("cinematic", "film"):
            da, db = side["classic"]["display_frame"], side[s]["display_frame"]
            frame_delta[s] = (db - da) if isinstance(da, int) and isinstance(db, int) else None
        tile = {
            "index": index,
            **{s: side[s] for s in TRIO_SIDES},
            "MAD": {"cinematic_classic": mad(kept["cinematic"], kept["classic"]),
                    "film_classic": mad(kept["film"], kept["classic"]),
                    "film_cinematic": mad(kept["film"], kept["cinematic"])},
            "dS": {s: side[s]["S"] - side["classic"]["S"] for s in ("cinematic", "film")},
            "dGA": {s: side[s]["GA"] - side["classic"]["GA"] for s in ("cinematic", "film")},
            "display_frame_delta": frame_delta,
            "frame_matched": {s: frame_delta[s] is not None and abs(frame_delta[s]) <= FRAME_MATCH_TOLERANCE for s in ("cinematic", "film")},
            "rows_used": int(keep.sum()),
            "rows_excluded_letterbox": int((~keep).sum()),
            "size": [int(arr["classic"].shape[1]), int(arr["classic"].shape[0])],
        }
        tiles.append(tile)
        heat_images[index] = {
            "classic": heat_image_with_legend(np.abs(lum["film"] - lum["classic"]), small),
            "cinematic": heat_image_with_legend(np.abs(lum["film"] - lum["cinematic"]), small),
        }
        cols = [fit(arr[s], SHEET_COLUMN) for s in TRIO_SIDES]
        row = Image.new("RGB", (SHEET_WIDTH, ROW_LABEL_HEIGHT + cols[0].height), (8, 8, 8))
        for c, panel in enumerate(cols):
            row.paste(panel, (c * SHEET_COLUMN, ROW_LABEL_HEIGHT))
        row_images[index] = row
        panels.append((tile, cols))

    matched = all(all(t["frame_matched"].values()) for t in tiles)
    for t in tiles:
        d = t["display_frame_delta"]
        t["label"] = (f"tile {t['index']:02d}  classic disp {t['classic']['display_frame']}  cinematic disp {t['cinematic']['display_frame']} "
                      f"(d={d['cinematic']})  film disp {t['film']['display_frame']} (d={d['film']})")
        if not matched:
            worst = max((abs(v) for v in d.values() if v is not None), default=None)
            t["label"] += f"  NOT FRAME-MATCHED (d={worst})"
    # The None guard comes before abs(), as on the pair path: a sidecar without display_frame is unknown frame matching, not a TypeError.
    all_deltas = [t["display_frame_delta"][s] for t in tiles for s in ("cinematic", "film")]
    max_delta = max(abs(v) for v in all_deltas) if all(v is not None for v in all_deltas) else None

    tile_h = panels[0][1][0].height
    sheet = Image.new("RGB", (SHEET_WIDTH, HEADER_HEIGHT + len(panels) * (ROW_LABEL_HEIGHT + tile_h)), (8, 8, 8))
    draw = ImageDraw.Draw(sheet)
    header = [
        f"clip={args.clip_id}  venue={args.venue}  build={args.build_sha}  LEFT=Classic  MIDDLE=Cinematic  RIGHT={THIRD_SHEET_LABELS[third]}",
        f"flavors reported: classic={reported['classic']}  cinematic={reported['cinematic']}  film={reported['film']}  "
        f"presetGrade: classic={sliders['classic'].get('presetGrade') or 'none'}  cinematic={sliders['cinematic'].get('presetGrade') or 'none'}  "
        f"film={sliders['film'].get('presetGrade') or 'none'}",
        f"receipts: classic={args.classic_receipt_id}  cinematic={args.cinematic_receipt_id}  film={args.film_receipt_id}",
    ] + [f"sliders {s}: " + "  ".join(f"{k}={sliders[s].get(k)}" for k in SLIDER_FIELDS) for s in TRIO_SIDES]
    for i, text in enumerate(header):
        draw.text((10, 8 + i * 34), text, fill=(255, 255, 255), font=font)
    for n, (tile, cols) in enumerate(panels):
        y = HEADER_HEIGHT + n * (ROW_LABEL_HEIGHT + tile_h)
        draw.text((10, y + 10), tile["label"], fill=(255, 255, 255) if matched else (255, 120, 120), font=font)
        for c, panel in enumerate(cols):
            sheet.paste(panel.crop((0, 0, SHEET_COLUMN, tile_h)), (c * SHEET_COLUMN, y + ROW_LABEL_HEIGHT))
    sheet_path = out / TRIO_SHEET_NAME
    # FILM-TRIO-INCOMPLETE-ATTEMPT-MARKER-1: the pair's attempt marker, created first and exclusively, kept until the last output (or, with
    # --keep-marker, until the driver's trio record), so a trio that dies in between is recognisable (17) instead of a silent PAIR_OUTPUT_EXISTS.
    out.mkdir(parents=True, exist_ok=True)
    marker_path = out / MARKER_NAME
    write_new(marker_path, json.dumps({"schema": SCHEMA_MARKER, "pid": os.getpid(), "startedUtc": datetime.now(timezone.utc).isoformat(),
                                       **{f"{s}ReceiptId": getattr(args, f"{s}_receipt_id") for s in TRIO_SIDES},
                                       "keptForCaller": bool(args.keep_marker)}, indent=2).encode("utf-8"))
    try:
        write_new(sheet_path, png_bytes(sheet))
    except Refusal:
        marker_path.unlink(missing_ok=True)   # this composer lost the race for the sheet: nothing of ITS attempt may remain
        raise

    def mean_of(get):
        return float(np.mean([get(t) for t in tiles]))
    means = {
        "MAD": {k: mean_of(lambda t, k=k: t["MAD"][k]) for k in ("cinematic_classic", "film_classic", "film_cinematic")},
        "S": {s: mean_of(lambda t, s=s: t[s]["S"]) for s in TRIO_SIDES},
        "GA": {s: mean_of(lambda t, s=s: t[s]["GA"]) for s in TRIO_SIDES},
        "dS": {s: mean_of(lambda t, s=s: t["dS"][s]) for s in ("cinematic", "film")},
        "dGA": {s: mean_of(lambda t, s=s: t["dGA"][s]) for s in ("cinematic", "film")},
        "luma_p50": {s: mean_of(lambda t, s=s: t[s]["luma_p50"]) for s in TRIO_SIDES},
        "mean_saturation": {s: mean_of(lambda t, s=s: t[s]["mean_saturation"]) for s in TRIO_SIDES},
    }
    means["dSGapFilmMinusCinematic"] = means["dS"]["film"] - means["dS"]["cinematic"]
    doc = {
        "schema": SCHEMA_METRICS_TRIO,
        **({"thirdFlavor": third} if third != "film" else {}),
        "clipId": args.clip_id, "venue": args.venue, "buildSha12": args.build_sha,
        "receiptIds": {s: getattr(args, f"{s}_receipt_id") for s in TRIO_SIDES},
        "lookFlavorReported": reported,
        "presetGrade": {s: sliders[s].get("presetGrade") or "none" for s in TRIO_SIDES},
        "sliders": {s: {k: sliders[s].get(k) for k in SLIDER_FIELDS} for s in TRIO_SIDES},
        "flavorOwnedFields": list(FLAVOR_OWNED_FIELDS),
        "flavorLive": live, "filmLive": flive,
        "frameMatchTolerance": FRAME_MATCH_TOLERANCE,
        "frameMatched": matched, "maxFrameDelta": max_delta,
        "letterboxMaxLuma": LETTERBOX_MAX_LUMA, "heatScaleMax": HEAT_SCALE_MAX,
        "metricDefinitions": {
            "MAD": "mean over channels of mean |X - Y|, letterbox rows excluded",
            "S": "BA(luma in [p05,p30]) - BA(luma in [p70,p95]), BA = mean(B - R), BT.601 luma ranked per image",
            "GA": "mean(G - (R+B)/2) over luma in [p30,p70]",
            "dS": "S(F) - S(classic)", "dGA": "GA(F) - GA(classic)",
        },
        "tiles": tiles, "means": means,
        "sheet": sheet_path.name,
    }
    write_new(out / "metrics.json", json.dumps(doc, indent=2).encode("utf-8"))
    write_new(out / "table.md", render_trio_table(doc).encode("utf-8"))
    for index in indices:
        label = next(t["label"] for t in tiles if t["index"] == index)
        ImageDraw.Draw(row_images[index]).text((10, 10), f"CLASSIC | CINEMATIC | {THIRD_SHEET_LABELS[third].upper()}   {label}", fill=(255, 255, 255), font=font)
        write_new(out / f"row-{index:02d}.png", png_bytes(row_images[index]))
        write_new(out / f"heat-film-vs-classic-{index:02d}.png", png_bytes(heat_images[index]["classic"]))
        write_new(out / f"heat-film-vs-cinematic-{index:02d}.png", png_bytes(heat_images[index]["cinematic"]))
    if not args.keep_marker:
        marker_path.unlink()
    print(f"LOOK_FLAVOR_DIFF_OK sheet={sheet_path} tiles={len(tiles)} frameMatched={str(matched).lower()} maxFrameDelta={max_delta} "
          f"dSGap={means['dSGapFilmMinusCinematic']:.3f} MADfilmCinematic={means['MAD']['film_cinematic']:.3f}")
    return 0


def render_trio_table(doc):
    third = THIRD_SIDE_NAMES[doc.get("thirdFlavor", "film")]
    lines = ["### Look Assist sliders (flavor-owned fields marked *)", "", f"| field | Classic | Cinematic | {third} |", "|---|---|---|---|"]
    for k in SLIDER_FIELDS:
        vals = [doc["sliders"][s].get(k) for s in TRIO_SIDES]
        lines.append(f"| {k}{' *' if k in FLAVOR_OWNED_FIELDS else ''} | " + " | ".join(_num(v) for v in vals) + " |")
    lines.append("| presetGrade | " + " | ".join(doc["presetGrade"][s] for s in TRIO_SIDES) + " |")
    lines += ["", "lookFlavorReported: " + ", ".join(f"{s}={doc['lookFlavorReported'][s]}" for s in TRIO_SIDES)
              + f"; flavorLive={str(doc['flavorLive']).lower()} filmLive={str(doc['filmLive']).lower()}", "",
              f"### Per tile (letterbox rows excluded; FRAME-MATCHED = |d frame| <= {doc['frameMatchTolerance']} against Classic)", "",
              "| tile | disp cla / cin / film | d cin / film | MAD cin-cla | MAD film-cla | MAD film-cin | S cla / cin / film | dS cin / film | GA cla / cin / film | dGA cin / film |",
              "|---|---|---|---|---|---|---|---|---|---|"]
    for t in doc["tiles"]:
        d = t["display_frame_delta"]
        lines.append(f"| {t['index']:02d} | {t['classic']['display_frame']} / {t['cinematic']['display_frame']} / {t['film']['display_frame']} | "
                     f"{_num(d['cinematic'])} / {_num(d['film'])} | {t['MAD']['cinematic_classic']:.2f} | {t['MAD']['film_classic']:.2f} | "
                     f"{t['MAD']['film_cinematic']:.2f} | {t['classic']['S']:.2f} / {t['cinematic']['S']:.2f} / {t['film']['S']:.2f} | "
                     f"{t['dS']['cinematic']:.2f} / {t['dS']['film']:.2f} | {t['classic']['GA']:.2f} / {t['cinematic']['GA']:.2f} / {t['film']['GA']:.2f} | "
                     f"{t['dGA']['cinematic']:.2f} / {t['dGA']['film']:.2f} |")
    m = doc["means"]
    lines.append(f"| mean | | | {m['MAD']['cinematic_classic']:.2f} | {m['MAD']['film_classic']:.2f} | {m['MAD']['film_cinematic']:.2f} | "
                 f"{m['S']['classic']:.2f} / {m['S']['cinematic']:.2f} / {m['S']['film']:.2f} | {m['dS']['cinematic']:.2f} / {m['dS']['film']:.2f} | "
                 f"{m['GA']['classic']:.2f} / {m['GA']['cinematic']:.2f} / {m['GA']['film']:.2f} | {m['dGA']['cinematic']:.2f} / {m['dGA']['film']:.2f} |")
    lines += ["", f"dS(film) - dS(cinematic) = {m['dSGapFilmMinusCinematic']:.3f}  FRAME-MATCHED={str(doc['frameMatched']).lower()}  "
                  f"max |d frame|={doc['maxFrameDelta']}", ""]
    return "\n".join(lines)


def _num(v, nd=2):
    return "-" if v is None else (f"{v:.{nd}f}" if isinstance(v, float) else str(v))


def render_table(doc):
    lines = ["### Look Assist sliders (flavor-owned fields marked *)", "", "| field | Classic | Cinematic | delta |", "|---|---|---|---|"]
    cla, cin = doc["sliders"]["classic"], doc["sliders"]["cinematic"]
    for k in SLIDER_FIELDS:
        a, b = cla.get(k), cin.get(k)
        d = (b - a) if isinstance(a, (int, float)) and isinstance(b, (int, float)) and not isinstance(a, bool) else ("same" if a == b else "differs")
        lines.append(f"| {k}{' *' if k in FLAVOR_OWNED_FIELDS else ''} | {_num(a)} | {_num(b)} | {_num(d)} |")
    lines += ["", f"lookFlavorReported: classic={doc['lookFlavorReported']['classic']}, cinematic={doc['lookFlavorReported']['cinematic']}; "
                  f"flavorLive={str(doc['flavorLive']).lower()}", "",
              f"### Per tile (Classic -> Cinematic; letterbox rows excluded; FRAME-MATCHED = |d frame| <= {doc['frameMatchTolerance']})", "",
              "| tile | disp cla | disp cin | d frame | match | luma p50 cla / cin | sat cla / cin | R cla / cin | G cla / cin | B cla / cin | mean abs d R / G / B | p95 abs dY |",
              "|---|---|---|---|---|---|---|---|---|---|---|---|"]
    for t in doc["tiles"]:
        a, b, m = t["classic"], t["cinematic"], t["mean_abs_delta"]
        match = "yes" if (t["frame_matched"] and doc["frameMatched"]) else f"NOT FRAME-MATCHED (d={t['display_frame_delta']})"
        lines.append(f"| {t['index']:02d} | {a['display_frame']} | {b['display_frame']} | {_num(t['display_frame_delta'])} | {match} | "
                     f"{a['luma_p50']:.1f} / {b['luma_p50']:.1f} | {a['mean_saturation']:.4f} / {b['mean_saturation']:.4f} | "
                     f"{a['mean_r']:.2f} / {b['mean_r']:.2f} | {a['mean_g']:.2f} / {b['mean_g']:.2f} | {a['mean_b']:.2f} / {b['mean_b']:.2f} | "
                     f"{m['r']:.2f} / {m['g']:.2f} / {m['b']:.2f} | {t['p95_abs_delta_y']:.2f} |")
    mn = doc["means"]
    lines.append(f"| mean | | | | | {mn['classic']['luma_p50']:.1f} / {mn['cinematic']['luma_p50']:.1f} | "
                 f"{mn['classic']['mean_saturation']:.4f} / {mn['cinematic']['mean_saturation']:.4f} | "
                 f"{mn['classic']['mean_r']:.2f} / {mn['cinematic']['mean_r']:.2f} | {mn['classic']['mean_g']:.2f} / {mn['cinematic']['mean_g']:.2f} | "
                 f"{mn['classic']['mean_b']:.2f} / {mn['cinematic']['mean_b']:.2f} | "
                 f"{mn['mean_abs_delta']['r']:.2f} / {mn['mean_abs_delta']['g']:.2f} / {mn['mean_abs_delta']['b']:.2f} | {mn['p95_abs_delta_y']:.2f} |")
    lines += ["", f"FRAME-MATCHED={str(doc['frameMatched']).lower()}  SAME-FRAMES={str(doc['sameFrames']).lower()}  max |d frame|={doc['maxFrameDelta']}", ""]
    return "\n".join(lines)


# ---- Re-grade mode (LOOK-ASSIST-FILM-FLAVOR-2): Cinematic | v1 re-grade | v2 re-grade, frame-locked ----
# Reached only through `look-flavor-diff.py regrade ...`; the two-side and three-side tools above are untouched by it.
REGRADE_USAGE = """look-flavor-diff.py regrade: re-grade ONE Cinematic capture through two engine-built Film tables (film-v1, film-v2).

WHY
    Film's grade is the gradation stage, the last engine stage before AgX, LUT and filter (src/processing/raw_processing.c, the
    gradation loop then the AgX inverse, apply_lut and applyFilterObject). Laying the Film tables over a capture gives a frame-locked
    v1 / v2 comparison without the CPU venue's frame-to-frame offsets, but it is the engine's Film picture only for a capture rendered
    with AgX, LUT and filter all off AND at Film's own tone row AND with no grade laid yet.
    LOOK-REGRADE-CAPTURE-BOUND-STATE-1: that render state is DERIVED from the capture's own records, never taken from a state file:
    tone from the capture's dual-venue receipt (look.lookFlavorReported, honoured, one flavor), grade from the result.json it hashes
    (visualQuality.lookAssist.presetGrade), AgX / LUT / filter from the look receipt (.marxml) its leg spec binds, both read as the
    blobs committed at the receipt's admission.headCommit; the hashed summary.json must agree (flavor, lookReceiptSha256), and the
    staged frames must be the receipt's hashed contact-frames manifest. A field no record binds fails closed. --illustrative still composes the strip, valid=false: an eyeball aid, never evidence.
    r2: only a production receipt (schema mlv-app/dual-venue-receipt/v1, admission.mode production, outcome PASS or FAIL, a clip id) is
    read; the committed leg spec must be for its leg, card and clip, and admission.headCommit a commit. The result.json must also show the
    app applied that look (log.visualState look_assist_enabled=1 at the derived flavor, receipt_supplied=1; log.lookAssistApply naming the
    flavor and the same grade; inputBindings.receipt hashing to the look receipt). The look receipt is read only in the canonical shape the
    app's ReceiptLoader reads the same way (a <receipt> root of whitespace-separated lookAssistEnabled / agx / lutEnabled / filterEnabled
    leaves). Every bound frame is checked before any imaging import: plain files hashing to the manifest, PNG signatures, strict sidecars
    with unique integer indices. The receipt itself must pass the dual-venue validator (Test-DvReceiptValid via
    tools/profiling/regrade-receipt-verdict.ps1, needs pwsh): status ADVISORY on the pinned bytes, for a look leg. The app's literal trace
    lines (result log.raw) and the hashed run log must agree with the parsed records. A valid run takes no --film-* side
    (film-side-unbound: it is bound to no receipt).

INPUT
    --cinematic-frames / --cinematic-listed   the staged Cinematic capture (hash-verified, as above)
    --capture-receipt PATH --capture-receipt-sha256 HEX   the capture's dual-venue receipt.json and the sha256 the caller pins for it.
                          Without them, or when the bytes do not hash to the pin, every field is unbound: REGRADE_INVALID.
    --cinematic-state     optional JSON object {"agx": bool, "lut": bool, "filter": bool, "tone": str, "grade": str, "source": str}: an
                          annotation only. Each field it states that the receipt contradicts (value or JSON type) is reported
                          (REGRADE_STATE_DISAGREES on stderr and stateDisagreements in the metrics); the receipt wins. An unreadable or
                          non-object file is reported the same way, never a refusal.
    --v1-table / --v2-table   4 x 65536 uint16 little-endian, Y R G B (pipeline test LookAssistFilmGrade.DumpTablesWhenAsked)
    --v3-table            optional (LOOK-ASSIST-FILM-FLAVOR-3): a third table, film-v3; adds a v3 column and the v3 metrics (below).
                          Without it every output is byte-identical to the two-table mode.
    --film-frames / --film-listed   optional: the real Film capture, for MAD(v2(C), Film) on tiles frame-matched with Cinematic
    --clip-id --venue --build-sha --cinematic-receipt-id --film-receipt-id   header text only. With a readable capture receipt the
                          first four must be empty or the capture's own (receiptId, subject.clipId, venue.name, a prefix of the
                          summary's sourceCommit), else capture-label-mismatch; the sheet and metrics then print the capture's values.
    --out-dir             must contain a `.claude-state` path segment (owner footage)
    --illustrative        compose an eyeball-only strip even with an invalid state: ALWAYS valid=false in the metrics, the OK line and a
                          banner on the strip (never evidence), whatever the capture binds.
    --expect-table-sha256 HEX   optional (L-04): the sha256 the NEWEST table graded must have (v3 with --v3-table, else v2), e.g. the
                          subject's FilmCurveIsPinned pin. Any other table is refused (21) before a frame is read; with a match the
                          metrics carry tableBinding and the strip names the bound table. Without it the outputs are unchanged.

RE-GRADE (per 8-bit pixel value c, per channel)
    v = T_ch[ T_Y[ round(c * 257) ] ];  out = round(v / 257)   -- Y first, then the channel's own table, as every kernel applies them.

REFUSALS: 12, 13, 14, 16 as above, and
    18  REGRADE_INVALID         the capture's receipt is absent, unreadable or not the pinned bytes, names two flavors, or does not bind
                                tone=film, grade=none, AgX, LUT and filter off and the staged frames (each reason named: capture-<field>-unbound,
                                capture-tone-not-film, capture-already-graded, <stage>=True, capture-receipt-not-evidence,
                                capture-identity-mismatch, capture-label-mismatch). It is refused before any table, imaging
                                import or frame read, so it refuses on every host. capture-frames-unbound for a bound frame that
                                fails its checks comes after the table read and before the imaging import.
    19  REGRADE_TABLE_INVALID   a table file is missing, unreadable or not 4 x 65536 uint16.
    21  TABLE_UNBOUND           with --expect-table-sha256: the newest table's sha256 is not the expected one (a stale candidate table
                                must never be graded under the shipped grade's name). Nothing is written.

OUTPUT (in --out-dir; created exclusively, never overwritten)
    stdout: LOOK_FLAVOR_REGRADE_OK ... ending in tableSha256=v1:<hex>,v2:<hex>[,v3:<hex>], the sha256 of every table graded.
    regrade-cinematic-v1-v2.png   3840 px wide: a header, then per tile a label band over [Cinematic | v1 re-grade | v2 re-grade] at 1280 px;
                                  every re-graded column is labelled "re-graded from the Cinematic capture".
    regrade-v1-NN.png / regrade-v2-NN.png   the full-resolution re-graded tiles.
    regrade-metrics.json          per tile S, GA (as the trio defines them) for C, v1(C), v2(C); MAD(v(C), C); dS_v = S(v(C)) - S(C); means;
                                  dSRatioV2OverV1; with --film-*: MAD(v2(C), Film) and frame matching; valid and the state.
    With --v3-table: regrade-cinematic-v1-v2-v3.png instead (four 960 px columns), regrade-v3-NN.png, the v3 entries of every per-tile
    and mean S / GA / dS / dGA / MAD, dSRatioV3OverV2, per tile and as a mean dLean = lean(v(C)) - lean(C) for v1, v2 and v3 (the warmcool
    metric), and with --film-*: MAD(v3(C), Film) too.
"""
EXIT_REGRADE_INVALID = 18
EXIT_REGRADE_TABLE = 19
EXIT_TABLE_UNBOUND = 21
REGRADE_SHEET_NAME = "regrade-cinematic-v1-v2.png"
REGRADE_V3_SHEET_NAME = "regrade-cinematic-v1-v2-v3.png"
REGRADE_V3_COLUMN = 960
REGRADE_METRICS_NAME = "regrade-metrics.json"
SCHEMA_METRICS_REGRADE = "mlv-app/look-flavor-regrade-metrics/v1"
REGRADE_TABLE_BYTES = 4 * 65536 * 2
REGRADE_SIDES = ("cinematic", "v1", "v2")


def read_regrade_table(path, name):
    """The table file's bytes, checked before any imaging import (so it refuses on every host); a typed refusal otherwise."""
    try:
        data = Path(path).read_bytes()
    except OSError as exc:
        raise Refusal(EXIT_REGRADE_TABLE, f"REGRADE_TABLE_INVALID the {name} table {path} is unreadable: {exc}") from exc
    if len(data) != REGRADE_TABLE_BYTES:
        raise Refusal(EXIT_REGRADE_TABLE, f"REGRADE_TABLE_INVALID the {name} table {path} holds {len(data)} bytes, not 4 x 65536 uint16 ({REGRADE_TABLE_BYTES})")
    return data


def regrade_tables(data):
    """The four engine tables (Y, R, G, B) as a (4, 65536) int64 array."""
    return np.frombuffer(data, dtype="<u2").reshape(4, 65536).astype(np.int64)


# LOOK-REGRADE-CAPTURE-BOUND-STATE-1: the regrade's render state is DERIVED from records the capture route itself wrote, each read by path and
# hash-checked along one chain that starts at the sha256 the caller pins for the capture's dual-venue receipt (Invoke-VenueLeg.ps1):
#   tone   receipt.subject.lookFlavor, receipt.look.lookFlavor and receipt.look.lookFlavorReported, which must name ONE flavor, with
#          receipt.look.lookFlavorHonored true; the hashed summary.json (evidence.summaryJsonSha256) and the committed leg spec must name it too
#   grade  receipt.evidence.localEvidenceDir \ result.json, hashed against receipt.evidence.resultJsonSha256: visualQuality.lookAssist.presetGrade
#          (run-release-gui-smoke.ps1 copies it from the app's look_assist.apply.result grade=)
#   agx / lut / filter   the leg spec COMMITTED at receipt.admission.headCommit whose LF-normalised sha256 is receipt.subject.legSpecSha256
#          (Find-DvCommittedLegSpec), its look.receipt read as the blob committed there and hashed against look.receiptSha256
#          (Read-DvCommittedLookReceipt), which the hashed summary.json's lookReceiptSha256 must equal: the <agx>, <lutEnabled> and
#          <filterEnabled> of that .marxml, the receipt the GUI smoke applied before playback
#   frames the staged listing (--cinematic-listed) must be exactly the hashed contact-frames.json manifest (evidence.contactFramesJsonSha256)
# Every JSON record is read strictly (one document, no member named twice, bounded nesting). A field no record binds stays UNBOUND and fails
# closed; it is never filled in from the state file, and no failure here escapes as a traceback.
REGRADE_RECEIPT_STAGES = (("agx", "agx"), ("lut", "lutEnabled"), ("filter", "filterEnabled"))
REPO_ROOT = Path(__file__).resolve().parents[2]
DUAL_VENUE_REL = "tools/profiling/dual-venue"
CONTACT_FRAMES_SCHEMA = "mlv-app/dual-venue-contact-frames/v1"   # DualVenueRunner.psm1 $script:ContactFramesSchema
CONTACT_FRAME_NAME = re.compile(r"[A-Za-z0-9][A-Za-z0-9._-]*\.(png|json)")   # $script:ContactFrameNamePattern
RECEIPT_SCHEMA = "mlv-app/dual-venue-receipt/v1"   # DualVenueRunner.psm1 $script:ReceiptSchema
CLIP_ID = re.compile(r"[A-Za-z][0-9]{2}-[0-9]{3,4}")   # $script:ClipIdPattern (ASCII digits)
PNG_SIGNATURE = b"\x89PNG\r\n\x1a\n"


class CaptureUnbound(Exception):
    """A capture record that cannot be read as one unambiguous, hash-bound document. Caught inside capture_bound_state; never escapes."""


def _sha256_hex(data):
    return hashlib.sha256(data).hexdigest()


def _no_duplicate_members(pairs):
    seen = {}
    for k, v in pairs:
        if k in seen:
            raise CaptureUnbound(f"a JSON object names the member {k!r} twice")
        seen[k] = v
    return seen


def _no_non_finite(constant):
    # r2 A7: NaN / Infinity / -Infinity are not JSON; Python's parser accepts them unless told otherwise
    raise CaptureUnbound(f"a JSON document carries the non-finite number {constant}")


def _finite_float(text):
    # r2 pass-4 A6: an exponent overflow (1e400) parses to infinity without ever reaching parse_constant
    value = float(text)
    if value != value or value in (float("inf"), float("-inf")):
        raise CaptureUnbound(f"a JSON document carries the non-finite number {text}")
    return value


def strict_json(data, what, bom=True):
    """One JSON document from bytes: UTF-8 (a BOM allowed unless bom=False), no member named twice in any object, no NaN / Infinity and no
    number that overflows to one, nesting the parser can hold. Anything else is CaptureUnbound naming `what`."""
    try:
        if not bom and data.startswith(b"\xef\xbb\xbf"):
            # r2 pass-4 A11: the staged-frame readers (make-contact-sheet.py) decode plain utf-8, so a BOM there means another document
            raise CaptureUnbound("it starts with a byte-order mark, which the staged-frame reader does not accept")
        return json.loads(data.decode("utf-8-sig"), object_pairs_hook=_no_duplicate_members, parse_constant=_no_non_finite,
                          parse_float=_finite_float)
    except CaptureUnbound as exc:
        raise CaptureUnbound(f"{what}: {exc}") from None
    except (ValueError, RecursionError) as exc:
        raise CaptureUnbound(f"{what} is not one readable JSON document ({type(exc).__name__})") from None


def _read_file(path, what):
    try:
        return Path(path).read_bytes()
    except (OSError, ValueError) as exc:
        raise CaptureUnbound(f"{what} {str(path)!r} is unreadable ({type(exc).__name__})") from None


def _obj(doc, key):
    v = doc.get(key) if isinstance(doc, dict) else None
    return v if isinstance(v, dict) else {}


def _hex64(v):
    return isinstance(v, str) and re.fullmatch(r"[0-9a-f]{64}", v) is not None


def _git_env():
    """The environment Invoke-DvGit gives git (DualVenueRunner.psm1:513-528), for a read-only evidence read: no inherited GIT_* variable
    (r2 A16: GIT_DIR / GIT_WORK_TREE would pick another repository despite -C, GIT_TRACE* would append to the file it names); every trace
    target forced off, because git reads these from the environment BEFORE a trace2.*Target in the global or system config (r2 pass-4 A8);
    no lazy fetch in a partial clone (a read must not write the object store); no prompt, no pager."""
    env = {k: v for k, v in os.environ.items() if not k.upper().startswith("GIT_")}
    env.update({"GIT_TRACE": "0", "GIT_TRACE2": "0", "GIT_TRACE2_EVENT": "0", "GIT_TRACE2_PERF": "0", "GIT_NO_LAZY_FETCH": "1",
                "GIT_TERMINAL_PROMPT": "0", "GIT_PAGER": "cat"})
    return env


def _git(repo, *args, stdin=None):
    try:
        # --no-replace-objects (r2 pass-4 A7): a refs/replace/<id> ref would swap the commit or blob read under the receipt's own id
        proc = subprocess.run(["git", "--no-replace-objects", "-C", str(repo), *args], input=stdin, capture_output=True, timeout=120,
                              env=_git_env(), creationflags=_NO_WINDOW)
    except (OSError, subprocess.SubprocessError) as exc:
        raise CaptureUnbound(f"git {args[0]} could not run ({type(exc).__name__})") from None
    if proc.returncode != 0:
        raise CaptureUnbound(f"git {args[0]} {args[1] if len(args) > 1 else ''} failed (exit {proc.returncode})")
    return proc.stdout


def _git_blobs(repo, ids):
    """{id: bytes} for blob ids, one `git cat-file --batch`."""
    out = _git(repo, "cat-file", "--batch", stdin=("\n".join(ids) + "\n").encode("ascii"))
    blobs, i = {}, 0
    for oid in ids:
        nl = out.index(b"\n", i)
        head = out[i:nl].split(b" ")
        if len(head) != 3 or head[1] != b"blob":
            raise CaptureUnbound(f"git cat-file did not return blob {oid}")
        size = int(head[2])
        blobs[oid] = out[nl + 1:nl + 1 + size]
        i = nl + 1 + size + 1
    return blobs


def committed_leg_spec(repo, commit, want):
    """Find-DvCommittedLegSpec: the blob under tools/profiling/dual-venue/legs/ AT commit (ls-tree -r) whose LF-normalised sha256 is want;
    (spec, path). Never the working copy: an uncommitted spec binds nothing."""
    rows = []
    for row in _git(repo, "ls-tree", "-r", "-z", commit, "--", DUAL_VENUE_REL + "/legs").split(b"\0"):
        m = re.fullmatch(rb"[0-7]{6} blob ([0-9a-f]{40})\t(.+)", row)
        if m and m.group(2).endswith(b".json"):
            rows.append((m.group(1).decode("ascii"), m.group(2).decode("utf-8", "replace")))
    blobs = _git_blobs(repo, [oid for oid, _ in rows]) if rows else {}
    for oid, path in rows:
        if _sha256_hex(blobs[oid].replace(b"\r\n", b"\n")) == want:
            return strict_json(blobs[oid], f"the committed leg spec {path}"), path
    raise CaptureUnbound(f"no leg spec committed at {commit[:12]} under {DUAL_VENUE_REL}/legs hashes to the receipt's legSpecSha256 {want}")


# r2 A5: the leaf elements the app's ReceiptLoader walk handles with readElementText (src/batch/ReceiptLoader.cpp: lookAssistEnabled :602,
# agx :436, lutEnabled :696, filterEnabled :711). An element the walk has no handler for ENDS the walk at its end tag (the loop stops on
# the first EndElement it lands on), so any stage after it keeps the app's default: a look receipt is read only in this canonical shape.
LOOK_RECEIPT_TAGS = ("lookAssistEnabled", "agx", "lutEnabled", "filterEnabled")


def _marxml_canonical(data):
    """None when the look receipt is in the one shape where Python and the app's ReceiptLoader provably read the same values, else the reason:
    the root is an un-namespaced <receipt>; every child is a leaf from LOOK_RECEIPT_TAGS with no attribute, each starting on whitespace (the
    walk's readNext after a handled element lands ON an adjacent start tag and the loop's own readNext then skips it); no namespace, comment,
    CDATA, DOCTYPE or processing instruction other than the XML declaration."""
    import xml.etree.ElementTree as ET
    body = data[3:] if data.startswith(b"\xef\xbb\xbf") else data
    if b"<!" in body or b"xmlns" in body or body.count(b"<?") > (1 if body.startswith(b"<?xml") else 0):
        return "it carries a namespace, comment, CDATA, DOCTYPE or processing instruction"
    try:
        root = ET.fromstring(data)
    except Exception as exc:   # ParseError, an unknown encoding (LookupError, r2 A6), deep nesting: never a traceback
        return f"it is not one readable XML document ({type(exc).__name__})"
    if root.tag != "receipt":
        return f"its root is <{root.tag}>, not <receipt>"
    children = list(root)
    for n, child in enumerate(children):
        if child.tag not in LOOK_RECEIPT_TAGS or len(child) or child.attrib:
            return f"<{child.tag}> is not a plain leaf the app's receipt walk reads ({', '.join(LOOK_RECEIPT_TAGS)})"
        before = root.text if n == 0 else children[n - 1].tail
        if not before or before.strip():
            return f"<{child.tag}> does not start on whitespace after the element before it"
    return None


def _marxml_stage(data, tag):
    """True/False from the look receipt's <tag>0|1</tag>; None unless the receipt is canonical (_marxml_canonical) and the tag occurs EXACTLY
    ONCE, its text exactly 0 or 1 (no surrounding space)."""
    try:
        if _marxml_canonical(data) is not None:
            return None
        import xml.etree.ElementTree as ET
        found = list(ET.fromstring(data).iter(tag))
    except Exception:
        return None
    if len(found) != 1:
        return None
    text = found[0].text or ""
    return None if text not in ("0", "1") else text == "1"


def read_state_file(path):
    """(state, problem): the --cinematic-state file as read. It is an annotation only since LOOK-REGRADE-CAPTURE-BOUND-STATE-1, never an
    authority, so an unreadable or non-object file is a reported problem (r2 A12), never a refusal that hides the capture's own verdict."""
    try:
        state = strict_json(_read_file(path, "the Cinematic state file"), "the Cinematic state file")
    except CaptureUnbound as exc:
        return None, f"the state file {path} is unreadable ({exc})"
    if not isinstance(state, dict):
        return None, f"the state file {path} is not a JSON object"
    return state, None


def _same_value(a, b):
    """Equal AND of the same JSON type (r2 A12): 0, 0.0 and false are three different claims."""
    return type(a) is type(b) and a == b


def _listing_map(doc, what):
    """{name: sha256} of a {"files": [{"name", "sha256"}]} document; CaptureUnbound unless every entry is a plain frame name with a sha256,
    no name repeats (case-insensitively) and at least one is listed."""
    files = doc.get("files") if isinstance(doc, dict) else None
    if not isinstance(files, list) or not files:
        raise CaptureUnbound(f"{what} lists no file")
    out, lower = {}, set()
    for e in files:
        name, sha = (e.get("name"), e.get("sha256")) if isinstance(e, dict) else (None, None)
        if not isinstance(name, str) or not CONTACT_FRAME_NAME.fullmatch(name) or not _hex64(sha):
            raise CaptureUnbound(f"{what} has an entry that is not a plain *.png / *.json name with a 64-hex sha256")
        if name.lower() in lower:
            raise CaptureUnbound(f"{what} lists {name!r} twice")
        lower.add(name.lower())
        out[name] = sha
    return out


RECEIPT_VERDICT_SCRIPT = "tools/profiling/regrade-receipt-verdict.ps1"
_LOG_TOKEN = re.compile(r'([A-Za-z0-9_]+)=("[^"]*"|\S+)')   # Convert-PlaybackLogLineToObject's token pattern (gui-smoke-length-gate.ps1:579)


def _log_tokens(line):
    """{key: raw value} of one app trace line, as Convert-PlaybackLogLineToObject tokenizes it (quotes trimmed); a key named twice keeps the
    LAST value, as that parser's ordered dictionary does."""
    return {m.group(1): m.group(2).strip('"') for m in _LOG_TOKEN.finditer(line)}


def runner_receipt_verdict(receipt_path, repo):
    """The dual-venue validator's verdict on the receipt (regrade-receipt-verdict.ps1 -> Test-DvReceiptValid): {sha256, status, legType,
    evidenceDir, reasons}. r2 pass-4 A1/A2: admission (consent and venue table committed at headCommit, in this history), the evidence set
    (every hashed file, the playback block, the verbatim metrics, the evidence's own clip / venue / build) and the PASS/FAIL outcome are
    RE-DERIVED there, by the one validator every receipt reader uses, never re-implemented here. Any failure is status ERROR."""
    try:
        proc = subprocess.run(["pwsh", "-NoProfile", "-NonInteractive", "-File", str(Path(repo) / RECEIPT_VERDICT_SCRIPT),
                               "-ReceiptPath", str(receipt_path), "-RepoRoot", str(repo)], capture_output=True, timeout=600,
                              creationflags=_NO_WINDOW)
        doc = strict_json(proc.stdout.strip().splitlines()[-1], "the validator's verdict line")
        return doc if isinstance(doc, dict) else {"status": "ERROR", "reasons": ["the verdict is not a JSON object"]}
    except Exception as exc:   # pwsh absent, a timeout, no output: never a traceback, never evidence
        return {"status": "ERROR", "reasons": [f"the validator could not run ({type(exc).__name__})"]}


def capture_bound_state(receipt_path, pinned_sha256, listed_path=None, repo=REPO_ROOT):
    """(derived, reasons) from the capture's own receipt. derived holds tone, grade, agx, lut, filter (None = unbound) and where each was
    read; reasons names every field that is unbound or not the engine's Film picture. Nothing here ever raises: every failure fails closed."""
    derived = {"tone": None, "grade": None, "agx": None, "lut": None, "filter": None, "sources": {}}
    reasons = []
    if receipt_path is None:
        reasons.append("capture-receipt-absent (no --capture-receipt: nothing binds the render state to the capture, and a state file's own "
                       "claim is not a binding)")
        return derived, reasons
    derived["receipt"] = {"path": str(receipt_path), "pinnedSha256": pinned_sha256}
    try:
        data = _read_file(receipt_path, "the capture receipt")
    except CaptureUnbound as exc:
        reasons.append(f"capture-receipt-unreadable ({exc})")
        return derived, reasons
    actual = _sha256_hex(data)
    derived["receipt"]["sha256"] = actual
    if actual != pinned_sha256:
        reasons.append(f"capture-receipt-hash-mismatch ({receipt_path} has sha256 {actual}, not the pinned {pinned_sha256}: nothing in it is read)")
        return derived, reasons
    try:
        receipt = strict_json(data, "the capture receipt")
    except CaptureUnbound as exc:
        reasons.append(f"capture-receipt-unreadable ({exc})")
        return derived, reasons
    if not isinstance(receipt, dict):
        reasons.append("capture-receipt-unreadable (not a JSON object)")
        return derived, reasons
    subject, look, evidence = _obj(receipt, "subject"), _obj(receipt, "look"), _obj(receipt, "evidence")
    # r2 A3: only a production dual-venue receipt with a signal outcome is evidence (Test-DvReceiptValid: OFFLINE_TEST_RECEIPT, OUTCOME_UNKNOWN,
    # NO_SIGNAL, subject.clipId absent / not a clip id). Anything else certifies nothing, whatever its fields say.
    not_evidence = []
    if receipt.get("schema") != RECEIPT_SCHEMA:
        not_evidence.append(f"schema={receipt.get('schema')!r}, not {RECEIPT_SCHEMA!r}")
    if _obj(receipt, "admission").get("mode") != "production":
        not_evidence.append(f"admission.mode={_obj(receipt, 'admission').get('mode')!r}: only a production receipt is evidence")
    if receipt.get("outcome") not in ("PASS", "FAIL"):
        not_evidence.append(f"outcome={receipt.get('outcome')!r} carries no signal")
    if not (isinstance(subject.get("clipId"), str) and CLIP_ID.fullmatch(subject["clipId"])):
        not_evidence.append(f"subject.clipId={subject.get('clipId')!r} is not a clip id")
    for key in ("receiptId", "legId", "card"):
        if not (isinstance(receipt.get(key), str) and receipt[key]):
            not_evidence.append(f"{key} is absent")
    if not not_evidence:
        verdict = runner_receipt_verdict(receipt_path, repo)
        derived["receipt"]["validator"] = {k: verdict.get(k) for k in ("status", "legType", "reasons")}
        ev_dir = evidence.get("localEvidenceDir")
        if verdict.get("sha256") != pinned_sha256:
            not_evidence.append("the validator did not read the pinned bytes (the receipt changed after it was hashed)")
        elif verdict.get("status") != "ADVISORY" or verdict.get("legType") != "look":
            not_evidence.append(f"Test-DvReceiptValid status={verdict.get('status')!r} legType={verdict.get('legType')!r}: "
                                + "; ".join(str(r) for r in (verdict.get("reasons") or [])[:6]))
        elif not (isinstance(ev_dir, str) and isinstance(verdict.get("evidenceDir"), str)
                  and os.path.normcase(os.path.abspath(verdict["evidenceDir"])) == os.path.normcase(os.path.abspath(ev_dir))):
            not_evidence.append("the validator re-derived another evidence directory than evidence.localEvidenceDir")
    if not_evidence:
        reasons.append("capture-receipt-not-evidence (" + "; ".join(not_evidence) + ")")
        return derived, reasons
    derived["labels"] = {"receiptId": receipt["receiptId"], "clipId": subject["clipId"],
                         "venue": _obj(receipt, "venue").get("name") if isinstance(_obj(receipt, "venue").get("name"), str) else None}
    holder = {}   # the hashed result.json, read once by grade() and checked again by stages()

    def field(label, fn):
        try:
            return fn()
        except CaptureUnbound as exc:
            reasons.append(f"capture-{label}-unbound ({exc})")
        except Exception as exc:   # fail closed: an unforeseen failure is an unbound field, never a traceback
            reasons.append(f"capture-{label}-unbound (unexpected {type(exc).__name__})")
        return None

    def evidence_bytes(name, key):
        ev_dir, sha = evidence.get("localEvidenceDir"), evidence.get(key)
        if not isinstance(ev_dir, str) or not ev_dir or not _hex64(sha):
            raise CaptureUnbound(f"the receipt names no evidence.localEvidenceDir and evidence.{key}")
        path = Path(ev_dir) / name
        raw = _read_file(path, name)
        if _sha256_hex(raw) != sha:
            raise CaptureUnbound(f"{path} does not hash to the receipt's evidence.{key}")
        return raw, path

    def evidence_json(name, key):
        raw, path = evidence_bytes(name, key)
        return strict_json(raw, str(path)), path

    summary = field("summary", lambda: evidence_json("summary.json", "summaryJsonSha256")[0])

    # tone: every flavor field of the receipt and of its hashed summary.json must name the one flavor the app reported and honoured.
    named = {"subject.lookFlavor": subject.get("lookFlavor"), "look.lookFlavor": look.get("lookFlavor"),
             "look.lookFlavorReported": look.get("lookFlavorReported")}
    if isinstance(summary, dict):
        named["summary.lookFlavor"] = summary.get("lookFlavor")
        named["summary.lookFlavorReported"] = summary.get("lookFlavorReported")
    tones = {v for v in named.values() if isinstance(v, str) and v}
    if len(tones) > 1:
        reasons.append("capture-tone-ambiguous (the capture's records name " + ", ".join(f"{k}={v!r}" for k, v in named.items()) + ")")
    elif not isinstance(summary, dict) or summary.get("lookAssistForced") is not True or look.get("lookFlavorHonored") is not True \
            or any(not (isinstance(v, str) and v) for v in named.values()):
        reasons.append("capture-tone-unbound (" + ", ".join(f"{k}={v!r}" for k, v in named.items())
                       + f", look.lookFlavorHonored={look.get('lookFlavorHonored')!r}, summary.lookAssistForced="
                       + f"{summary.get('lookAssistForced') if isinstance(summary, dict) else None!r}: the app did not report one flavor it applied)")
    else:
        derived["tone"] = named["look.lookFlavorReported"]
        derived["sources"]["tone"] = "receipt look.lookFlavorReported (= subject/look.lookFlavor and the hashed summary.json, honoured)"
    if isinstance(summary, dict):
        # r2 A3: the evidence's own clip id is the receipt's; r2 A11: its sourceCommit is the build the labels name
        if "clipId" in summary and summary.get("clipId") != subject["clipId"]:
            reasons.append(f"capture-identity-mismatch (summary.json clipId={summary.get('clipId')!r}, the receipt names {subject['clipId']!r})")
        sc = summary.get("sourceCommit")
        derived["labels"]["build"] = sc if isinstance(sc, str) and re.fullmatch(r"[0-9a-f]{7,64}", sc) else None

    def is_one(v):
        return type(v) is int and v == 1   # the log parser's integer 1 (never True, 1.0 or "1")

    # grade: the hashed result.json the receipt names.
    def grade():
        doc, path = evidence_json("result.json", "resultJsonSha256")
        holder["result"] = (doc, path)
        # adversary r1 pass 2 A1: every flavor the app reported in this hashed result (the gui_smoke.visual_state line, wherever the
        # result carries it) must be the derived tone; a contradiction is two flavors, never certified.
        for where in ("log", "visualQuality"):
            app = _obj(_obj(doc, where), "visualState").get("look_assist_flavor")
            if app is not None and app != derived["tone"]:
                reasons.append(f"capture-tone-ambiguous ({path} {where}.visualState.look_assist_flavor={app!r}, the receipt reports "
                               f"{derived['tone']!r})")
                derived["tone"] = None
                break
        # r2 A2: the app's own records of the apply are bound too, not only their projection. log.visualState says Look Assist was ON at the
        # derived flavor; log.lookAssistApply (the parsed look_assist.apply.result line presetGrade is projected from,
        # run-release-gui-smoke.ps1:2994) names that flavor and the same grade (no grade= token is 'none').
        vs = _obj(_obj(doc, "log"), "visualState")
        if not is_one(vs.get("look_assist_enabled")) or vs.get("look_assist_flavor") != derived["tone"]:
            raise CaptureUnbound(f"{path} log.visualState is not look_assist_enabled=1 at look_assist_flavor={derived['tone']!r} "
                                 f"(look_assist_enabled={vs.get('look_assist_enabled')!r}, look_assist_flavor={vs.get('look_assist_flavor')!r})")
        apply = _obj(doc, "log").get("lookAssistApply")
        if not isinstance(apply, dict) or apply.get("flavor") != derived["tone"]:
            raise CaptureUnbound(f"{path} log.lookAssistApply does not name the flavor {derived['tone']!r} "
                                 f"({apply.get('flavor') if isinstance(apply, dict) else apply!r})")
        g = _obj(_obj(doc, "visualQuality"), "lookAssist").get("presetGrade")
        if not isinstance(g, str) or not g:
            raise CaptureUnbound(f"{path} carries no visualQuality.lookAssist.presetGrade")
        raw = apply.get("grade")
        raw = "none" if raw is None or raw == "" else raw
        if raw != g:
            raise CaptureUnbound(f"{path} log.lookAssistApply grade={raw!r} is not visualQuality.lookAssist.presetGrade={g!r}")
        # r2 pass-4 A3: the parsed objects are projections of the app's literal trace lines, which the result keeps (log.raw, written at
        # run-release-gui-smoke.ps1:3144-3157 from the LAST such line of the run, :2292 / :2319) and the hashed run log holds. The literal
        # lines must carry the same tokens, and they must be the run log's last apply / visual-state lines: a record that says otherwise
        # anywhere along that chain is two states, never certified.
        lines = _obj(_obj(doc, "log"), "raw")
        log_text = None
        for key, event, parsed, fields in (("lookAssistApply", "look_assist.apply.result", apply, ("flavor", "grade")),
                                           ("visualState", "gui_smoke.visual_state", vs,
                                            ("look_assist_enabled", "look_assist_flavor", "receipt_supplied"))):
            line = lines.get(key)
            if not isinstance(line, str) or f"event={event}" not in line:
                raise CaptureUnbound(f"{path} log.raw.{key} is not the app's literal {event} line")
            tokens = _log_tokens(line)
            for f in fields:
                pv, rv = parsed.get(f), tokens.get(f)
                if (pv is None) != (rv is None) or (rv is not None and rv != str(pv)):
                    raise CaptureUnbound(f"{path} log.raw.{key} says {f}={rv!r}, the parsed log.{key} says {pv!r}")
            if log_text is None:
                log_raw, _ = evidence_bytes("logs/smoke-run.log", "logSha256")
                try:
                    log_text = log_raw.decode("utf-8-sig")
                except UnicodeDecodeError:
                    raise CaptureUnbound("the hashed run log is not UTF-8") from None
            last = [ln.strip() for ln in log_text.splitlines() if f"event={event}" in ln]
            if not last or last[-1] != line.strip():
                raise CaptureUnbound(f"the hashed run log's last {event} line is not {path} log.raw.{key}")
        return g, f"{path} visualQuality.lookAssist.presetGrade (= log.lookAssistApply = log.raw = the hashed run log)"
    got = field("grade", grade)
    if got is not None:
        derived["grade"], derived["sources"]["grade"] = got

    # agx / lut / filter: the look receipt the committed leg spec binds, as committed at the admission head.
    def stages():
        commit, spec_sha = _obj(receipt, "admission").get("headCommit"), subject.get("legSpecSha256")
        if not isinstance(commit, str) or not re.fullmatch(r"[0-9a-f]{40}", commit):
            raise CaptureUnbound("the receipt names no admission.headCommit (the revision its leg spec and look receipt are committed at)")
        if not _hex64(spec_sha):
            raise CaptureUnbound("the receipt names no subject.legSpecSha256")
        # r2 A4: the id must name a COMMIT (a tree id lists and reads the same paths, and is not a revision anything was admitted at)
        if _git(repo, "cat-file", "-t", commit).strip() != b"commit":
            raise CaptureUnbound(f"admission.headCommit {commit[:12]} is not a commit object")
        spec, spec_path = committed_leg_spec(repo, commit, spec_sha)
        # r2 A3: the committed spec is for the leg, card and clip the receipt names (Test-DvReceiptValid LEG_SPEC_MISMATCH)
        if not isinstance(spec, dict) or any(spec.get(k) != v for k, v in (("legId", receipt["legId"]), ("card", receipt["card"]),
                                                                             ("clipId", subject["clipId"]))):
            raise CaptureUnbound(f"the committed leg spec {spec_path} is for another leg, card or clip than the receipt names")
        spec_look = _obj(spec, "look")
        spec_flavor = spec_look.get("lookFlavor") or "classic"
        if derived["tone"] is not None and spec_flavor != derived["tone"]:
            reasons.append(f"capture-tone-ambiguous (the committed leg spec {spec_path} is look.lookFlavor={spec_flavor!r}, the capture "
                           f"reports {derived['tone']!r})")
            derived["tone"] = None
        rel, want = spec_look.get("receipt"), spec_look.get("receiptSha256")
        if not isinstance(rel, str) or not rel or not _hex64(want):
            raise CaptureUnbound(f"the leg spec {spec_path} names no look.receipt / look.receiptSha256, so the capture ran on the app's own "
                                 "AgX, LUT and filter settings, which no record names")
        if not re.fullmatch(r"look-receipts/[A-Za-z0-9._-]+\.marxml", rel):
            raise CaptureUnbound(f"the leg spec {spec_path} names look.receipt {rel!r}, not a look-receipts/<name>.marxml")
        if not isinstance(summary, dict) or summary.get("lookReceiptSha256") != want:
            raise CaptureUnbound(f"the hashed summary.json's lookReceiptSha256 is not the leg spec's look.receiptSha256 {want}")
        # r2 A1: the GUI smoke applied exactly this receipt: its launch binding (result.inputBindings.receipt, and evidence.inputs.receipt
        # where the result carries one) hashes to it and the app's visual state says a receipt was supplied
        if "result" not in holder:
            raise CaptureUnbound("the hashed result.json is unbound (above), so nothing binds the receipt the GUI smoke applied")
        doc, path = holder["result"]
        bindings = [("inputBindings.receipt", _obj(doc, "inputBindings").get("receipt"))]
        inputs = _obj(doc, "evidence").get("inputs")
        if isinstance(inputs, dict) and "receipt" in inputs:
            bindings.append(("evidence.inputs.receipt", inputs.get("receipt")))
        for where, b in bindings:
            if not isinstance(b, dict) or b.get("sha256") != want:
                raise CaptureUnbound(f"{path} {where} does not bind the look receipt {want} the leg spec names")
        if not is_one(_obj(_obj(doc, "log"), "visualState").get("receipt_supplied")):
            raise CaptureUnbound(f"{path} log.visualState.receipt_supplied is not 1: the app did not report applying a receipt")
        mbytes = _git(repo, "cat-file", "blob", f"{commit}:{DUAL_VENUE_REL}/{rel}")
        if _sha256_hex(mbytes) != want:
            raise CaptureUnbound(f"the look receipt {rel} committed at {commit[:12]} does not hash to its leg spec's look.receiptSha256")
        return mbytes, f"{rel} (sha256 {want}, committed at {commit[:12]}, bound by leg spec {spec_path})"
    marxml = field("look-receipt", stages)
    canonical = None if marxml is None else field("look-receipt", lambda: _marxml_canonical(marxml[0]))
    for stage, tag in REGRADE_RECEIPT_STAGES:
        value = None if marxml is None else field(stage, lambda tag=tag: _marxml_stage(marxml[0], tag))
        if value is None:
            why = ("the look receipt is unbound (above)" if marxml is None else
                   f"{marxml[1]} is not read the way the app reads it: {canonical}" if canonical else
                   f"{marxml[1]} carries no single <{tag}>0|1</{tag}>")
            reasons.append(f"capture-{stage}-unbound ({why})")
        else:
            derived[stage] = value
            derived["sources"][stage] = f"{marxml[1]} <{tag}>"

    # frames: the staged listing must be the capture's own hashed contact-frames manifest, entry for entry.
    def frames():
        doc, path = evidence_json("contact-frames.json", "contactFramesJsonSha256")
        if not isinstance(doc, dict) or doc.get("schema") != CONTACT_FRAMES_SCHEMA:
            raise CaptureUnbound(f"{path} is not a {CONTACT_FRAMES_SCHEMA} manifest")
        manifest = _listing_map(doc, str(path))
        if listed_path is None:
            raise CaptureUnbound("no staged listing was given to compare with the manifest")
        listed = _listing_map(strict_json(_read_file(listed_path, "the staged listing"), "the staged listing", bom=False), "the staged listing")
        if listed != manifest:
            raise CaptureUnbound(f"the staged listing {listed_path} is not the capture's hashed contact-frames manifest ({len(listed)} vs "
                                 f"{len(manifest)} entries, {len(set(listed.items()) ^ set(manifest.items()))} differ)")
        derived["frames"] = manifest
        return f"{path} (= the staged listing)"
    got = field("frames", frames)
    if got is not None:
        derived["sources"]["frames"] = got

    # validity: the engine's Film picture is a capture at Film's own tone row, with no grade laid yet, and AgX, LUT and filter off.
    if derived["tone"] is not None and derived["tone"] != "film":
        reasons.append(f"capture-tone-not-film (the capture was rendered at the {derived['tone']} tone row; Film lays its own tone row)")
    if derived["grade"] is not None and derived["grade"] != "none":
        reasons.append(f"capture-already-graded (presetGrade={derived['grade']}: re-grading a graded capture grades it twice)")
    for stage, _tag in REGRADE_RECEIPT_STAGES:
        if derived[stage] is True:
            reasons.append(f"{stage}=True (the capture's look receipt turned it on: it runs after the gradation stage)")
    return derived, reasons


REGRADE_LABEL_ARGS = (("cinematic_receipt_id", "--cinematic-receipt-id", "receiptId"), ("clip_id", "--clip-id", "clipId"),
                      ("venue", "--venue", "venue"), ("build_sha", "--build-sha", "build"))


def regrade_state(state_path, receipt_path=None, pinned_sha256=None, listed_path=None, repo=REPO_ROOT, labels=None):
    """(valid, state, reasons, disagreements, frames). LOOK-REGRADE-CAPTURE-BOUND-STATE-1: every field is DERIVED from the capture's own
    receipt (capture_bound_state); the --cinematic-state file, when given, is only compared with it, and every field where it disagrees is
    reported (the receipt wins). valid only when the receipt binds tone=film, grade=none, AgX, LUT and filter off, and the staged frames.
    labels ({arg dest: value}, r2 A11): a non-empty caller label that is not the capture's own is capture-label-mismatch; state["labels"]
    then holds what the sheet and metrics print (the capture's own value wherever the receipt binds one)."""
    derived, reasons = capture_bound_state(receipt_path, pinned_sha256, listed_path, repo)
    claimed, problem = read_state_file(state_path) if state_path is not None else (None, None)
    disagreements = [problem] if problem else []
    if claimed is not None:
        for field in ("tone", "grade", "agx", "lut", "filter"):
            if field in claimed and derived.get(field) is not None and not _same_value(claimed.get(field), derived[field]):
                disagreements.append(f"{field}: state file says {claimed.get(field)!r}, the capture's receipt says {derived[field]!r}")
    shown = dict(labels or {})
    bound = derived.get("labels")
    if bound is not None:
        for dest, flag, key in REGRADE_LABEL_ARGS:
            mine, given = bound.get(key), shown.get(dest) or ""
            if given and (mine is None or not (mine.startswith(given) if key == "build" else mine == given)):
                reasons.append(f"capture-label-mismatch ({flag} {given[:64]!r} is not the capture's {mine!r})")
            if mine is not None:
                shown[dest] = mine[:12] if key == "build" else mine
    state = {"agx": derived["agx"], "lut": derived["lut"], "filter": derived["filter"], "tone": derived["tone"], "grade": derived["grade"],
             "source": "capture-bound: " + ("; ".join(f"{k} <- {v}" for k, v in derived["sources"].items()) or "nothing bound"),
             "receipt": derived.get("receipt"), "stateFile": claimed, "labels": shown}
    return not reasons, state, reasons, disagreements, derived.get("frames")


def verify_bound_frames(staged, bound):
    """Adversary r1 pass 2 A2-A4: the listing the compose actually reads must be the manifest validity was decided on (the same in-memory
    {name: sha256}), and every manifest entry must be present and hash-verified at read time, each sidecar a strict JSON document. Any
    failure is REGRADE_INVALID capture-frames-unbound: a valid=true strip certifies exactly the capture's own frames."""
    if staged.listed != bound:
        raise Refusal(EXIT_REGRADE_INVALID, "REGRADE_INVALID capture-frames-unbound (the listing read for the compose is not the contact-frames "
                                            "manifest validity was decided on). Nothing is written.")
    for name in sorted(bound):
        try:
            data = staged.read(name)
            if name.endswith(".json"):
                strict_json(data, f"the staged sidecar {name}")
        except Refusal:
            raise
        except Exception as exc:   # missing, unlisted, hash mismatch, duplicate member, unreadable: never certified
            raise Refusal(EXIT_REGRADE_INVALID, f"REGRADE_INVALID capture-frames-unbound ({name}: {exc}). Nothing is written.") from None


MAX_FRAME_INDEX = 9999   # r2 pass-4 A14: an index lands in a tile file name (regrade-v1-NN.png); a 300-digit one is no frame


def _png_framed(data):
    """The PNG framing a decoder needs (r2 pass-4 A5): the signature, an IHDR chunk of 13 bytes first, an IEND chunk last. The pixels are
    decoded later, inside the typed refusal."""
    return (len(data) >= 8 + 25 + 12 and data.startswith(PNG_SIGNATURE) and data[8:16] == b"\x00\x00\x00\x0dIHDR"
            and data[-12:] == b"\x00\x00\x00\x00IEND\xaeB`\x82")


def verify_capture_frames(frames_dir, bound):
    """r2 A8-A10: BEFORE the imaging import or any frame read by the shared helpers, the bound capture frames are read here, hash-verified,
    and shape-checked, so every bound-frame failure is the one typed REGRADE_INVALID capture-frames-unbound (exit 18):
      * the staging directory holds exactly the manifest's names, each a plain file whose bytes hash to the manifest entry;
      * every sidecar is a strict JSON object whose index is an integer named by no other sidecar, saved is true or false, display_frame
        (when present) an integer or null and path (when present) its own <stem>.png;
      * every *.png starts with the PNG signature, and every saved sidecar's own PNG is in the manifest.
    Returns the saved indices."""
    def unbound(why):
        return Refusal(EXIT_REGRADE_INVALID, f"REGRADE_INVALID capture-frames-unbound ({why}). Nothing is written.")
    d = Path(frames_dir)
    try:
        present = sorted(p.name for p in d.iterdir())
    except OSError as exc:
        raise unbound(f"the staging directory {d} is unreadable ({type(exc).__name__})") from None
    if present != sorted(bound):
        raise unbound(f"the staging directory holds {len(present)} files, the manifest lists {len(bound)}; "
                      f"{len(set(present) ^ set(bound))} differ")
    blobs = {}
    for name in sorted(bound):
        path = d / name
        try:
            if path.is_symlink() or not path.is_file():
                raise unbound(f"{name} is not a plain file of the staging directory")
            data = path.read_bytes()
        except OSError as exc:
            raise unbound(f"{name} is unreadable ({type(exc).__name__})") from None
        if _sha256_hex(data) != bound[name]:
            raise unbound(f"{name} does not hash to the manifest's sha256")
        if name.endswith(".png") and not _png_framed(data):
            raise unbound(f"{name} is not a PNG (signature, IHDR first, IEND last)")
        blobs[name] = data
    saved, indices = [], {}
    for name in sorted(n for n in bound if n.endswith(".json")):
        try:
            doc = strict_json(blobs[name], f"the sidecar {name}", bom=False)
        except CaptureUnbound as exc:
            raise unbound(str(exc)) from None
        if not isinstance(doc, dict):
            raise unbound(f"the sidecar {name} is not a JSON object")
        index, flag, disp, ref = doc.get("index"), doc.get("saved"), doc.get("display_frame"), doc.get("path")
        if type(index) is not int or not 0 <= index <= MAX_FRAME_INDEX or type(flag) is not bool \
                or not (disp is None or type(disp) is int) or ref not in (None, "", name[:-5] + ".png"):
            raise unbound(f"the sidecar {name} is not index=<integer 0..{MAX_FRAME_INDEX}>, saved=<true|false>, "
                          "display_frame=<integer|null>, path=<own png>")
        # r2 pass-4 A4: the app writes the per-frame Look Assist flag (MainWindow.cpp:12751, :32347); a frame captured with it off is
        # not a frame of the state the receipt binds
        enabled = doc.get("look_assist_enabled", True)
        if not (enabled is True or (type(enabled) is int and enabled == 1)):
            raise unbound(f"the sidecar {name} says look_assist_enabled={enabled!r}: captured with Look Assist off")
        if index in indices:
            raise unbound(f"the sidecars {indices[index]} and {name} both name index {index}")
        indices[index] = name
        if flag:
            if name[:-5] + ".png" not in bound:
                raise unbound(f"the saved sidecar {name} has no {name[:-5]}.png in the manifest")
            saved.append(index)
    # r2 pass-4 A5: every PNG the manifest binds is a saved frame's own image (a PNG no saved sidecar names is never read, so never checked)
    saved_pngs = {indices[i][:-5] + ".png" for i in saved}
    stray = sorted(n for n in bound if n.endswith(".png") and n not in saved_pngs)
    if stray:
        raise unbound(f"the manifest binds PNGs that are no saved frame's image: {', '.join(stray[:4])}")
    if not saved:
        raise unbound("the manifest holds no saved (saved=true) frame")
    return sorted(saved)


REGRADE_LABEL_MAX = 64


def _bounded(text):
    text = str(text or "")
    return text if len(text) <= REGRADE_LABEL_MAX else text[:REGRADE_LABEL_MAX - 3] + "..."


def regrade_header(valid, reasons, labels, state, film_receipt_id, with_v3, table_bound=None):
    """(header lines, column labels) of the regrade sheet. r2 A13: an invalid sheet's FIRST line starts with the illustrative banner, so no
    label can push it off the canvas, and every caller label is bounded. r2 A11: the source column names the capture's own tone."""
    lines = [] if valid else ["ILLUSTRATIVE ONLY, NOT EVIDENCE: REGRADE-INVALID (" + "; ".join(reasons) + ")"]
    tone = state.get("tone")
    source = "CINEMATIC" if tone in (None, "cinematic") else f"{str(tone).upper()}-TONE"
    title = source.title()
    column_labels = (f"{source} (the {title} capture)", f"FILM-V1 re-graded from the {title} capture", f"FILM-V2 re-graded from the {title} capture")
    if with_v3:
        column_labels = (f"{source} (capture)", "FILM-V1 re-graded", "FILM-V2 re-graded", "FILM-V3 re-graded")
    layout = f"LEFT={title}  then v1, v2, v3 re-grades" if with_v3 else f"LEFT={title}  MIDDLE=v1 re-grade  RIGHT=v2 re-grade"
    cols = "v1 / v2 / v3" if with_v3 else "v1 / v2"
    lines += [
        f"clip={_bounded(labels.get('clip_id'))}  venue={_bounded(labels.get('venue'))}  build={_bounded(labels.get('build_sha'))}  {layout}",
        f"receipts: capture={_bounded(labels.get('cinematic_receipt_id'))}  film={_bounded(film_receipt_id)}  capture-bound state: "
        f"tone={tone} grade={state.get('grade')} agx={state.get('agx')} lut={state.get('lut')} filter={state.get('filter')}",
        f"frame-locked: every column is the SAME captured frame; the {cols} columns are re-graded from the {title} capture "
        "(Y then R/G/B tables, round(c*257), /257, round)",
        "  |  ".join(column_labels),
    ]
    if table_bound is not None:
        lines.append(f"table bound: {table_bound[0]} sha256={table_bound[1]} (--expect-table-sha256)")
    return lines, column_labels


def regrade(arr, tables):
    """Y first, then each channel's own table, at index round(c * 257); back to 8 bits by round(v / 257)."""
    idx = np.rint(arr.astype(np.float64) * 257.0).astype(np.int64)
    out = np.empty(arr.shape, dtype=np.float64)
    for c in range(3):
        out[..., c] = tables[c + 1][tables[0][idx[..., c]]]
    return np.clip(np.rint(out / 257.0), 0, 255).astype(np.uint8)


def compose_regrade(args):
    require_local(args.out_dir)
    valid, state, reasons, disagreements, bound_frames = regrade_state(
        args.cinematic_state, getattr(args, "capture_receipt", None), getattr(args, "capture_receipt_sha256", None), args.cinematic_listed,
        labels={dest: getattr(args, dest, "") for dest, _flag, _key in REGRADE_LABEL_ARGS})
    labels = state["labels"]
    if args.illustrative and valid:
        # an --illustrative strip is an eyeball aid and is ALWAYS marked invalid, whatever the capture binds (adversary A7)
        valid = False
        reasons = reasons + ["illustrative (--illustrative composes an eyeball-only strip: never evidence)"]
    if valid and args.film_frames is not None:
        # r2 pass-4 A9: the optional Film side names no capture receipt, so its MAD would publish frames nothing binds next to valid=true
        valid = False
        reasons = reasons + ["film-side-unbound (--film-frames / --film-listed are bound to no capture receipt; compose the evidence strip "
                             "without them, or with --illustrative)"]
    for line in disagreements:
        print(f"REGRADE_STATE_DISAGREES {line} (the receipt wins)", file=sys.stderr)
    if not valid and not args.illustrative:
        raise Refusal(EXIT_REGRADE_INVALID, "REGRADE_INVALID " + "; ".join(reasons) + ". Nothing is written; FILM-STRONGER falls back to the trio means "
                                            "(or re-run with --illustrative for an eyeball-only strip, valid=false)")
    with_v3 = getattr(args, "v3_table", None) is not None
    versions = ("v1", "v2", "v3") if with_v3 else ("v1", "v2")
    sides = ("cinematic",) + versions
    sheet_name = REGRADE_V3_SHEET_NAME if with_v3 else REGRADE_SHEET_NAME
    column = REGRADE_V3_COLUMN if with_v3 else SHEET_COLUMN
    table_bytes = {v: read_regrade_table(getattr(args, f"{v}_table"), v) for v in versions}
    table_sha = {v: hashlib.sha256(table_bytes[v]).hexdigest() for v in versions}
    expected = getattr(args, "expect_table_sha256", None)
    if expected is not None and table_sha[versions[-1]] != expected:
        raise Refusal(EXIT_TABLE_UNBOUND, f"TABLE_UNBOUND the {versions[-1]} table {getattr(args, f'{versions[-1]}_table')} has sha256 "
                                          f"{table_sha[versions[-1]]}, not the expected {expected}: a table other than the bound one is never "
                                          "graded under its name. Nothing is written.")
    saved_indices = verify_capture_frames(args.cinematic_frames, bound_frames) if valid else None
    _load_imaging()
    tables = {v: regrade_tables(table_bytes[v]) for v in versions}
    try:
        staged, frames = load_side(args.cinematic_frames, args.cinematic_listed, "Cinematic")
    except Exception as exc:
        if not valid:
            raise
        # r2 A9: on the evidence path every frame failure (a file changed after verify_capture_frames read it) is the one typed refusal
        raise Refusal(EXIT_REGRADE_INVALID, f"REGRADE_INVALID capture-frames-unbound ({exc}). Nothing is written.") from None
    if valid:
        verify_bound_frames(staged, bound_frames)
        if sorted(f.get("index") for f in frames) != saved_indices:
            raise Refusal(EXIT_REGRADE_INVALID, "REGRADE_INVALID capture-frames-unbound (the frames read for the compose are not the saved frames "
                                                "the manifest was verified to hold). Nothing is written.")
    by = {f.get("index"): f for f in frames}
    film_staged = film_by = None
    if args.film_frames is not None:
        film_staged, film_frames = load_side(args.film_frames, args.film_listed, "Film")
        film_by = {f.get("index"): f for f in film_frames}
        if sorted(film_by) != sorted(by):
            raise Refusal(EXIT_TILE_COUNT, f"PAIR_TILE_COUNT_DIFFERS Cinematic holds tiles {sorted(by)}, Film {sorted(film_by)}")
    indices = sorted(by)
    out = Path(args.out_dir)
    names = [sheet_name, REGRADE_METRICS_NAME] + [f"regrade-{v}-{i:02d}.png" for i in indices for v in versions]
    existing = [n for n in names if (out / n).exists()]
    if existing:
        raise Refusal(EXIT_OUTPUT_EXISTS, "PAIR_OUTPUT_EXISTS " + ", ".join(existing) + f" already in {out}: earlier evidence is never overwritten; "
                                          "compose into a new directory")
    font = mcs._load_font(22)
    tiles, panels, full = [], [], {}
    for index in indices:
        try:
            c = read_rgb(staged, by[index], "Cinematic")
        except Exception as exc:
            if not valid:
                raise
            # r2 A10: a bound frame that does not decode as an image is the typed refusal, never a traceback
            raise Refusal(EXIT_REGRADE_INVALID, f"REGRADE_INVALID capture-frames-unbound (tile {index} does not decode: "
                                                f"{type(exc).__name__}). Nothing is written.") from None
        refuse_empty_tile(c, index, "REGRADE_TILE_EMPTY")
        arr = {"cinematic": c, **{v: regrade(c, tables[v]) for v in versions}}
        keep = ~(luma_of(c).max(axis=1) <= LETTERBOX_MAX_LUMA)
        if not keep.any():
            keep = np.ones_like(keep)
        kept = {s: arr[s][keep] for s in sides}
        sg = {s: split_and_green(kept[s]) for s in sides}
        tile = {
            "index": index,
            "display_frame": by[index].get("display_frame"),
            **{s: sg[s] for s in sides},
            "MAD": {v: mad(kept[v], kept["cinematic"]) for v in versions},
            "dS": {v: sg[v]["S"] - sg["cinematic"]["S"] for v in versions},
            "dGA": {v: sg[v]["GA"] - sg["cinematic"]["GA"] for v in versions},
            "rows_used": int(keep.sum()),
            "size": [int(c.shape[1]), int(c.shape[0])],
        }
        if with_v3:
            base_lean = warmcool_lean(kept["cinematic"], 255)
            tile["dLean"] = {v: warmcool_lean(kept[v], 255) - base_lean for v in versions}
        if film_by is not None:
            f = read_rgb(film_staged, film_by[index], "Film")
            if f.shape != c.shape:
                raise Refusal(EXIT_TILE_SIZE, f"PAIR_TILE_SIZE_DIFFERS tile {index}: Cinematic {c.shape[1]}x{c.shape[0]}, Film {f.shape[1]}x{f.shape[0]}")
            df, dc = film_by[index].get("display_frame"), tile["display_frame"]
            delta = (df - dc) if isinstance(df, int) and isinstance(dc, int) else None
            tile["film"] = {"display_frame": df, "display_frame_delta": delta,
                            "frame_matched": delta is not None and abs(delta) <= FRAME_MATCH_TOLERANCE,
                            "MAD_v2_vs_film": mad(kept["v2"], f[keep])}
            if with_v3:
                tile["film"]["MAD_v3_vs_film"] = mad(kept["v3"], f[keep])
        tiles.append(tile)
        full[index] = arr
        panels.append((tile, [fit(arr[s], column) for s in sides]))

    header, column_labels = regrade_header(valid, reasons, labels, state, args.film_receipt_id, with_v3,
                                           None if expected is None else (versions[-1], expected))
    tile_h = panels[0][1][0].height
    sheet = Image.new("RGB", (SHEET_WIDTH, HEADER_HEIGHT + len(panels) * (ROW_LABEL_HEIGHT + tile_h)), (8, 8, 8))
    draw = ImageDraw.Draw(sheet)
    for i, text in enumerate(header):
        draw.text((10, 8 + i * 34), text, fill=(255, 255, 255) if valid else (255, 120, 120), font=font)
    for n, (tile, cols) in enumerate(panels):
        y = HEADER_HEIGHT + n * (ROW_LABEL_HEIGHT + tile_h)
        for col, panel in enumerate(cols):
            sheet.paste(panel.crop((0, 0, column, tile_h)), (col * column, y + ROW_LABEL_HEIGHT))
            draw.text((col * column + 10, y + 10), f"tile {tile['index']:02d} disp {tile['display_frame']}  {column_labels[col]}",
                      fill=(255, 255, 255), font=font)

    def mean_of(get):
        return float(np.mean([get(t) for t in tiles]))
    means = {
        "S": {s: mean_of(lambda t, s=s: t[s]["S"]) for s in sides},
        "GA": {s: mean_of(lambda t, s=s: t[s]["GA"]) for s in sides},
        "dS": {v: mean_of(lambda t, v=v: t["dS"][v]) for v in versions},
        "dGA": {v: mean_of(lambda t, v=v: t["dGA"][v]) for v in versions},
        "MAD": {v: mean_of(lambda t, v=v: t["MAD"][v]) for v in versions},
    }
    if with_v3:
        means["dLean"] = {v: mean_of(lambda t, v=v: t["dLean"][v]) for v in versions}
    ratio = means["dS"]["v2"] / means["dS"]["v1"] if means["dS"]["v1"] != 0 else None
    doc = {
        "schema": SCHEMA_METRICS_REGRADE,
        "clipId": labels.get("clip_id"), "venue": labels.get("venue"), "buildSha12": labels.get("build_sha"),
        "receiptIds": {"cinematic": labels.get("cinematic_receipt_id"), "film": args.film_receipt_id},
        "valid": valid, "invalidReasons": reasons, "state": state, "stateDisagreements": disagreements,
        "tables": {v: {"path": str(getattr(args, f"{v}_table")), "sha256": table_sha[v]} for v in versions},
        "letterboxMaxLuma": LETTERBOX_MAX_LUMA, "frameMatchTolerance": FRAME_MATCH_TOLERANCE,
        "metricDefinitions": {
            "S": "BA(luma in [p05,p30]) - BA(luma in [p70,p95]), BA = mean(B - R), BT.601 luma ranked per image",
            "GA": "mean(G - (R+B)/2) over luma in [p30,p70]",
            "dS": "S(v(C)) - S(C) = dS(v(C)) - dS(C) for any reference", "dGA": "GA(v(C)) - GA(C)",
            "MAD": "mean over channels of mean |v(C) - C|", "MAD_v2_vs_film": "mean over channels of mean |v2(C) - Film|",
        },
        "tiles": tiles, "means": means, "dSRatioV2OverV1": ratio,
        "sheet": sheet_name,
    }
    ratio3 = None
    if with_v3:
        ratio3 = means["dS"]["v3"] / means["dS"]["v2"] if means["dS"]["v2"] != 0 else None
        doc["dSRatioV3OverV2"] = ratio3
        doc["metricDefinitions"]["MAD_v3_vs_film"] = "mean over channels of mean |v3(C) - Film|"
        doc["metricDefinitions"]["dLean"] = "lean(v(C)) - lean(C), lean = " + WARMCOOL_DEFINITION + " (the warmcool metric)"
    if expected is not None:
        doc["tableBinding"] = {"table": versions[-1], "expectedSha256": expected, "bound": True}
    metrics_bytes = finite_json(doc, "REGRADE_NOT_FINITE").encode("utf-8")
    out.mkdir(parents=True, exist_ok=True)
    write_new(out / sheet_name, png_bytes(sheet))
    for index in indices:
        for v in versions:
            write_new(out / f"regrade-{v}-{index:02d}.png", png_bytes(Image.fromarray(full[index][v])))
    write_new(out / REGRADE_METRICS_NAME, metrics_bytes)
    v3_tail = (f" dSv3={means['dS']['v3']:.3f} ratioV3OverV2={'None' if ratio3 is None else f'{ratio3:.3f}'}" if with_v3 else "")
    print(f"LOOK_FLAVOR_REGRADE_OK sheet={out / sheet_name} tiles={len(tiles)} valid={str(valid).lower()} "
          f"dSv1={means['dS']['v1']:.3f} dSv2={means['dS']['v2']:.3f} ratio={'None' if ratio is None else f'{ratio:.3f}'}{v3_tail}"
          f" tableSha256={','.join(f'{v}:{table_sha[v]}' for v in versions)}")
    return 0


def regrade_main(argv):
    p = argparse.ArgumentParser(prog="look-flavor-diff.py regrade", description=REGRADE_USAGE, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--cinematic-frames", required=True, type=Path)
    p.add_argument("--cinematic-listed", required=True, type=Path)
    p.add_argument("--cinematic-state", type=Path, default=None)
    p.add_argument("--capture-receipt", type=Path, default=None)
    p.add_argument("--capture-receipt-sha256", default=None, metavar="HEX")
    p.add_argument("--v1-table", required=True, type=Path)
    p.add_argument("--v2-table", required=True, type=Path)
    p.add_argument("--v3-table", type=Path, default=None)
    p.add_argument("--film-frames", type=Path, default=None)
    p.add_argument("--film-listed", type=Path, default=None)
    p.add_argument("--cinematic-receipt-id", default="")
    p.add_argument("--film-receipt-id", default="")
    p.add_argument("--clip-id", default="")
    p.add_argument("--venue", default="")
    p.add_argument("--build-sha", default="")
    p.add_argument("--out-dir", required=True, type=Path)
    p.add_argument("--illustrative", action="store_true")
    p.add_argument("--expect-table-sha256", default=None, metavar="HEX")
    args = p.parse_args(argv)
    if (args.film_frames is None) != (args.film_listed is None):
        p.error("the Film side needs both --film-frames and --film-listed, or neither")
    if (args.capture_receipt is None) != (args.capture_receipt_sha256 is None):
        p.error("--capture-receipt needs --capture-receipt-sha256 (the sha256 the caller pins), and the other way round")
    if args.capture_receipt_sha256 is not None:
        if not re.fullmatch(r"[0-9a-fA-F]{64}", args.capture_receipt_sha256):
            p.error("--capture-receipt-sha256 wants a sha256: 64 hex digits")
        args.capture_receipt_sha256 = args.capture_receipt_sha256.lower()
    if args.expect_table_sha256 is not None:
        if not re.fullmatch(r"[0-9a-fA-F]{64}", args.expect_table_sha256):
            p.error("--expect-table-sha256 wants a sha256: 64 hex digits")
        args.expect_table_sha256 = args.expect_table_sha256.lower()
    try:
        return compose_regrade(args)
    except Refusal as exc:
        print(str(exc), file=sys.stderr)
        return exc.code


# ---- Warm-cool mode (LOOK-ASSIST-WARMTH-MEASURE-1): the blue-amber lean of grade tables and captures ----
# Reached only through `look-flavor-diff.py warmcool ...`; it writes nothing, so every other mode's outputs are untouched by it.
WARMCOOL_USAGE = """look-flavor-diff.py warmcool: the blue-amber (warm-cool) lean of engine grade tables and, optionally, of one staged capture.

WHY
    S and GA (the trio and regrade metrics) are a per-band split and a green axis; neither says whether a look is warm or cool overall.
    This is that number, defined once and used the same way for a table, a capture and a re-grade.

METRIC
    lean = mean over pixels of ((R + G) / 2 - B), code values normalized to [0, 1] (8-bit / 255, table / 65535).
    Positive = amber (warm), negative = blue (cool), exactly 0 on any neutral grey. A grade's lean is lean(graded) - lean(ungraded).
    This is NOT the probe scripts' warmCool = R - B in code values: the lean averages R and G against B and divides by the full scale, so a
    pure R - B offset of 2 codes is a lean of 1.5 / 255, not 2. Compare the two only after converting.

INPUT
    --table NAME=PATH     repeatable: 4 x 65536 uint16 little-endian, Y R G B (the regrade mode's tables)
    --frames / --listed   optional: one staged capture (hash-verified, as above)

OUTPUT (stdout, JSON; nothing is written)
    per table:    rampLean = the lean of the neutral ramp R = G = B = i / 65535 over every 16-bit code, through Y then the channel table.
    with a capture, per table: histogramLean = that neutral lean weighted by the capture's BT.601 luma histogram (8-bit level c read at
                  index c * 257, as the re-grade reads it);
    and per tile and as a mean over tiles: the capture's own lean, the lean of the capture re-graded through each table (as the regrade
                  mode re-grades), and dLean = the re-graded lean minus the capture's. Letterbox rows are excluded, as everywhere here.

REFUSALS: 12, 14 as above, and 19 REGRADE_TABLE_INVALID (a table is missing, unreadable or not 4 x 65536 uint16). Exit 14 also names two
    capture refusals, each with nothing printed: `WARMCOOL_TILE_EMPTY <index> <w>x<h>` (a staged tile with no pixels) and
    `WARMCOOL_SIDECAR_MALFORMED <path>` (a sidecar that is unreadable, not JSON or not a JSON object; the contact-sheet tool warns and skips
    such a sidecar, but a measurement over the rest of a capture would pass for the whole one). A sidecar that says saved=false is still skipped.

GUARD (LOOK-ASSIST-FILM-FLAVOR-3)
    --max-abs-lean X      after printing the JSON, exit 20 WARMCOOL_BOUND_EXCEEDED (one stderr line per breach:
                          `WARMCOOL_BOUND_EXCEEDED <name> <rampLean|histogramLean|meanDLean> <value>`) when |rampLean|, |histogramLean| or
                          |meanDLean| of any table exceeds X, either way (amber or blue). The neutral bound film-v3 was held to is
                          WC_NEUTRAL_BOUND = 1.5 / 255: the app's white-balance search calls a surface neutral at |B - R| < 2 codes, and a pure
                          R - B offset of 2 is a lean of 1.5 codes. Without --max-abs-lean the output and exit code are unchanged.
"""
SCHEMA_WARMCOOL = "mlv-app/look-flavor-warmcool/v1"
WARMCOOL_DEFINITION = "mean((R + G) / 2 - B) on code values normalized to [0, 1]; positive = amber, negative = blue, 0 on neutral grey"
EXIT_WARMCOOL_BOUND = 20
WC_NEUTRAL_BOUND = 1.5 / 255


def warmcool_lean(pixels, full_scale):
    """The blue-amber lean of an (..., 3) array of code values on a 0..full_scale scale."""
    f = np.asarray(pixels, dtype=np.float64).reshape(-1, 3) / float(full_scale)
    return float(((f[:, 0] + f[:, 1]) / 2.0 - f[:, 2]).mean())


def warmcool_neutral_curve(tables):
    """Per 16-bit code i, the lean of the neutral pixel R = G = B = i after the grade (Y first, then each channel's table)."""
    y = tables[0]
    return ((tables[1][y] + tables[2][y]) / 2.0 - tables[3][y]) / 65535.0


def compose_warmcool(named, frames_dir, listed):
    table_bytes = {name: read_regrade_table(path, name) for name, path in named}
    _load_imaging()
    tables = {name: regrade_tables(data) for name, data in table_bytes.items()}
    curves = {name: warmcool_neutral_curve(t) for name, t in tables.items()}
    doc = {
        "schema": SCHEMA_WARMCOOL, "definition": WARMCOOL_DEFINITION, "letterboxMaxLuma": LETTERBOX_MAX_LUMA,
        "tables": {name: {"path": str(path), "sha256": hashlib.sha256(table_bytes[name]).hexdigest(), "rampLean": float(curves[name].mean())}
                   for name, path in named},
    }
    if frames_dir is None:
        return doc
    staged, frames = load_side(frames_dir, listed, "capture", strict_sidecars=True)
    hist = np.zeros(256, dtype=np.float64)
    tiles = []
    for sidecar in sorted(frames, key=lambda f: f.get("index")):
        arr = read_rgb(staged, sidecar, "capture")
        refuse_empty_tile(arr, sidecar.get("index"), "WARMCOOL_TILE_EMPTY")
        keep = ~(luma_of(arr).max(axis=1) <= LETTERBOX_MAX_LUMA)
        if not keep.any():
            keep = np.ones_like(keep)
        kept = arr[keep]
        hist += np.bincount(np.clip(np.rint(luma_of(kept)), 0, 255).astype(np.int64).ravel(), minlength=256)
        lean = warmcool_lean(kept, 255)
        graded = {name: warmcool_lean(regrade(kept, t), 255) for name, t in tables.items()}
        tiles.append({"index": sidecar.get("index"), "display_frame": sidecar.get("display_frame"), "rows_used": int(keep.sum()),
                      "lean": lean, "regradedLean": graded, "dLean": {name: v - lean for name, v in graded.items()}})
    level = np.arange(256) * 257
    for name in tables:
        doc["tables"][name]["histogramLean"] = float((hist / hist.sum() * curves[name][level]).sum())
    doc["capture"] = {
        "frames": str(frames_dir), "tiles": tiles,
        "meanLean": float(np.mean([t["lean"] for t in tiles])),
        "meanRegradedLean": {name: float(np.mean([t["regradedLean"][name] for t in tiles])) for name in tables},
        "meanDLean": {name: float(np.mean([t["dLean"][name] for t in tiles])) for name in tables},
    }
    return doc


def warmcool_breaches(doc, bound):
    """(name, which, value) for every table lean whose magnitude exceeds `bound`, in table order: rampLean, histogramLean, meanDLean."""
    breaches = []
    dlean = doc.get("capture", {}).get("meanDLean", {})
    for name, t in doc["tables"].items():
        for which, value in (("rampLean", t.get("rampLean")), ("histogramLean", t.get("histogramLean")), ("meanDLean", dlean.get(name))):
            if value is not None and abs(value) > bound:
                breaches.append((name, which, value))
    return breaches


def warmcool_main(argv):
    p = argparse.ArgumentParser(prog="look-flavor-diff.py warmcool", description=WARMCOOL_USAGE, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--table", action="append", default=[], metavar="NAME=PATH")
    p.add_argument("--frames", type=Path, default=None)
    p.add_argument("--listed", type=Path, default=None)
    p.add_argument("--max-abs-lean", type=float, default=None, metavar="X")
    args = p.parse_args(argv)
    if (args.frames is None) != (args.listed is None):
        p.error("a capture needs both --frames and --listed, or neither")
    if args.max_abs_lean is not None and not args.max_abs_lean >= 0:
        p.error("--max-abs-lean wants a non-negative number")
    named = []
    for spec in args.table:
        name, sep, path = spec.partition("=")
        if not sep or not name or not path:
            p.error(f"--table wants NAME=PATH, got {spec!r}")
        named.append((name, Path(path)))
    if not named and args.frames is None:
        p.error("give at least one --table, or a capture")
    if len({name for name, _ in named}) != len(named):
        p.error("--table names must be unique")
    try:
        doc = compose_warmcool(named, args.frames, args.listed)
        print(finite_json(doc, "WARMCOOL_NOT_FINITE"))
        if args.max_abs_lean is None:
            return 0
        breaches = warmcool_breaches(doc, args.max_abs_lean)
        for name, which, value in breaches:
            print(f"WARMCOOL_BOUND_EXCEEDED {name} {which} {value:+.6f} (|{which}| > {args.max_abs_lean:.6f})", file=sys.stderr)
        return EXIT_WARMCOOL_BOUND if breaches else 0
    except Refusal as exc:
        print(str(exc), file=sys.stderr)
        return exc.code


def main(argv=None):
    argv = sys.argv[1:] if argv is None else argv
    if argv and argv[0] == "regrade":
        return regrade_main(argv[1:])
    if argv and argv[0] == "warmcool":
        return warmcool_main(argv[1:])
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    for side in ("classic", "cinematic"):
        p.add_argument(f"--{side}-frames", required=True, type=Path)
        p.add_argument(f"--{side}-listed", required=True, type=Path)
        p.add_argument(f"--{side}-sliders", required=True, type=Path)
        p.add_argument(f"--{side}-flavor-reported", required=True)
        p.add_argument(f"--{side}-receipt-id", default="")
    # Three-side mode (LOOK-ASSIST-FILM-FLAVOR-1): all four --film-* inputs, or none.
    p.add_argument("--film-frames", type=Path, default=None)
    p.add_argument("--film-listed", type=Path, default=None)
    p.add_argument("--film-sliders", type=Path, default=None)
    p.add_argument("--film-flavor-reported", default=None)
    p.add_argument("--film-receipt-id", default="")
    # LOOK-ASSIST-KODAK-VISION-50D-1: which grade flavor the third side is (its report and presetGrade are checked against it).
    p.add_argument("--third-flavor", choices=sorted(GRADE_IDS), default="film")
    p.add_argument("--clip-id", default="")
    p.add_argument("--venue", default="")
    p.add_argument("--build-sha", default="")
    p.add_argument("--out-dir", required=True, type=Path)
    p.add_argument("--keep-marker", action="store_true", help="leave .pair-in-progress.json for the caller to remove after its own record")
    p.add_argument("--recover-incomplete", action="store_true",
                   help="move an earlier unfinished attempt's marker and unrecorded outputs into incomplete-<utc>/ and compose again")
    args = p.parse_args(argv)
    film_inputs = [args.film_frames, args.film_listed, args.film_sliders, args.film_flavor_reported]
    if any(v is not None for v in film_inputs) and not all(v is not None for v in film_inputs):
        p.error("three-side mode needs all of --film-frames, --film-listed, --film-sliders and --film-flavor-reported")
    try:
        if all(v is not None for v in film_inputs):
            return compose_trio(args)
        return compose(args)
    except Refusal as exc:
        print(str(exc), file=sys.stderr)
        return exc.code


if __name__ == "__main__":
    sys.exit(main())
