"""LOOK-ASSIST-CINEMATIC-BENCH-PAIR-1: the Classic | Cinematic look-flavor diff (tools/profiling/look-flavor-diff.py), its pair driver
(tools/profiling/dual-venue/New-VenueFlavorPair.ps1) and the cooldown gate's pure decision (tools/profiling/dual-venue/Wait-VenueQuiet.ps1).

Synthetic only: PNGs and sidecars are generated in a temp directory; no owner footage and no venue is touched. The refusals that come before
any frame is read (out dir, sliders, flavor) run on every host; the image tests need Pillow + numpy and skip without them, as the side-by-side
sheet tests in test_dual_venue_evidence.py do.
"""
import hashlib
import importlib.util
import json
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
TOOL = ROOT / "tools" / "profiling" / "look-flavor-diff.py"
DV = ROOT / "tools" / "profiling" / "dual-venue"
PWSH = shutil.which("pwsh")
requires_windows_pwsh = unittest.skipIf(PWSH is None or sys.platform != "win32", "needs pwsh on Windows")
HAS_IMAGING = importlib.util.find_spec("PIL") is not None and importlib.util.find_spec("numpy") is not None
requires_imaging = unittest.skipUnless(HAS_IMAGING, "Pillow + numpy are required")

W, H = 64, 40
CLASSIC = {"scene": "shade", "presetExposure": 380, "presetContrast": 15, "presetPivot": 55, "presetShadows": 12, "presetHighlights": -28,
           "presetVibrance": 5, "presetTemperatureDelta": 485, "presetTintDelta": -12, "finalTemperature": 6485, "finalTint": -12}
CINEMATIC = dict(CLASSIC, presetContrast=22, presetPivot=50, presetShadows=4, presetHighlights=-40, presetVibrance=-6)
OMIT = object()  # a display_frames value: the sidecar carries no display_frame key at all


def tile(seed, letterbox=0):
    import numpy as np
    arr = np.random.default_rng(seed).integers(20, 236, size=(H, W, 3), dtype=np.uint8)
    if letterbox:
        arr[:letterbox] = 0
        arr[-letterbox:] = 0
    return arr


def independent_luma(arr):
    import numpy as np
    f = arr.astype(np.float64)
    return 0.299 * f[:, :, 0] + 0.587 * f[:, :, 1] + 0.114 * f[:, :, 2]


def independent_stats(arr):
    import numpy as np
    f = arr.astype(np.float64)
    r, g, b = f[:, :, 0], f[:, :, 1], f[:, :, 2]
    luma = 0.299 * r + 0.587 * g + 0.114 * b
    mx, mn = np.maximum(np.maximum(r, g), b), np.minimum(np.minimum(r, g), b)
    sat = np.where(mx > 0, (mx - mn) / np.where(mx > 0, mx, 1), 0.0)
    return {"luma_p50": float(np.median(luma)), "mean_saturation": float(sat.mean()), "mean_r": float(r.mean()), "mean_g": float(g.mean()),
            "mean_b": float(b.mean())}


class FlavorDiffHarness(unittest.TestCase):
    def setUp(self) -> None:
        tmp = tempfile.TemporaryDirectory(prefix="look-flavor-pair-")
        self.addCleanup(tmp.cleanup)
        self.tmp = Path(tmp.name)
        self.runs = 0

    def make_side(self, base: Path, name: str, tiles: dict, display_frames: dict | None):
        """tiles: {index: uint8 array, or None for placeholder bytes (a refusal that never reads a frame)}."""
        d = base / name
        d.mkdir(parents=True)
        for i, arr in tiles.items():
            if arr is None:
                (d / f"frame-{i:02d}.png").write_bytes(b"not-read")
            else:
                from PIL import Image
                Image.fromarray(arr).save(d / f"frame-{i:02d}.png")
            sidecar = {"index": i, "saved": True, "display_frame": (display_frames or {}).get(i, 30 + 40 * i), "elapsed_ms": 2000.0 + 4000 * i,
                       "path": f"frame-{i:02d}.png", "playback_path": True}
            if sidecar["display_frame"] is OMIT:
                del sidecar["display_frame"]
            (d / f"frame-{i:02d}.json").write_text(json.dumps(sidecar), encoding="utf-8")
        listing = base / f"{name}.listed.json"
        listing.write_text(json.dumps({"files": [{"name": p.name, "sha256": hashlib.sha256(p.read_bytes()).hexdigest()} for p in sorted(d.iterdir())]}),
                           encoding="utf-8")
        return d, listing

    def run_tool(self, classic_tiles: dict, cinematic_tiles: dict, *, classic_sliders=CLASSIC, cinematic_sliders=CINEMATIC,
                 classic_reported="classic", cinematic_reported="cinematic", out_dir: Path | None = None,
                 classic_frames: dict | None = None, cinematic_frames: dict | None = None, after_staging=None):
        self.runs += 1
        run = self.tmp / f"run{self.runs}"
        stage = run / ".claude-state" / "stage"
        cla_dir, cla_list = self.make_side(stage, "classic", classic_tiles, classic_frames)
        cin_dir, cin_list = self.make_side(stage, "cinematic", cinematic_tiles, cinematic_frames)
        if after_staging:
            after_staging(cla_dir, cin_dir)
        sliders = {}
        for side, doc in (("classic", classic_sliders), ("cinematic", cinematic_sliders)):
            sliders[side] = stage / f"sliders-{side}.json"
            sliders[side].write_text(json.dumps(doc), encoding="utf-8")
        out = out_dir if out_dir is not None else run / ".claude-state" / "pair"
        proc = subprocess.run([sys.executable, str(TOOL),
                               "--classic-frames", str(cla_dir), "--classic-listed", str(cla_list), "--classic-sliders", str(sliders["classic"]),
                               "--classic-flavor-reported", classic_reported, "--classic-receipt-id", "r-classic",
                               "--cinematic-frames", str(cin_dir), "--cinematic-listed", str(cin_list), "--cinematic-sliders", str(sliders["cinematic"]),
                               "--cinematic-flavor-reported", cinematic_reported, "--cinematic-receipt-id", "r-cinematic",
                               "--clip-id", "M16-1243", "--venue", "bachelor", "--build-sha", "0123456789ab", "--out-dir", str(out)],
                              capture_output=True, text=True, timeout=300)
        return proc, out

    @staticmethod
    def pngs(out: Path):
        return sorted(out.glob("*.png")) if out.exists() else []


# 1, 2, 5 and the slider refusal: decided before any frame is read, on every host ---------------------------------------------------------
class FlavorDiffRefusalTests(FlavorDiffHarness):
    def test_identical_flavor_owned_sliders_are_refused_as_inert_and_write_no_sheet(self) -> None:
        """The five flavor-owned fields are identical; the fields the flavor does NOT own (exposure, white balance) differ -- still inert."""
        same_tone = dict(CLASSIC, presetExposure=410, finalTemperature=6250, finalTint=22)
        proc, out = self.run_tool({0: None}, {0: None}, cinematic_sliders=same_tone)
        self.assertEqual(proc.returncode, 10, proc.stdout + proc.stderr)
        self.assertTrue(proc.stderr.startswith("FLAVOR_INERT"), proc.stderr)
        self.assertFalse((out / "sheet-classic-vs-cinematic.png").exists())
        self.assertEqual(self.pngs(out), [])

    def test_a_side_reporting_the_wrong_flavor_is_refused_as_inert(self) -> None:
        for classic_reported, cinematic_reported in (("classic", "none"), ("classic", "classic"), ("cinematic", "cinematic")):
            with self.subTest(classic=classic_reported, cinematic=cinematic_reported):
                proc, out = self.run_tool({0: None}, {0: None}, classic_reported=classic_reported, cinematic_reported=cinematic_reported)
                self.assertEqual(proc.returncode, 10, proc.stdout + proc.stderr)
                self.assertIn("FLAVOR_INERT", proc.stderr)
                self.assertEqual(self.pngs(out), [])

    def test_an_out_dir_outside_claude_state_is_refused(self) -> None:
        proc, out = self.run_tool({0: None}, {0: None}, out_dir=self.tmp / "public" / "pair")
        self.assertEqual(proc.returncode, 13, proc.stdout + proc.stderr)
        self.assertTrue(proc.stderr.startswith("PAIR_OWNER_SHEET_MUST_STAY_LOCAL"), proc.stderr)
        self.assertFalse(out.exists())

    def test_a_slider_file_without_a_flavor_owned_field_is_refused(self) -> None:
        partial = {k: v for k, v in CINEMATIC.items() if k != "presetVibrance"}
        proc, _ = self.run_tool({0: None}, {0: None}, cinematic_sliders=partial)
        self.assertEqual(proc.returncode, 14, proc.stdout + proc.stderr)
        self.assertIn("PAIR_INPUT_INVALID", proc.stderr)


# 3, 4 and the frame refusals: need Pillow + numpy ------------------------------------------------------------------------------------------
@requires_imaging
class FlavorDiffComposeTests(FlavorDiffHarness):
    def test_a_live_pair_writes_the_sheet_rows_heatmaps_metrics_and_table(self) -> None:
        import numpy as np
        from PIL import Image
        a0, a1 = tile(10), tile(11)
        b0 = a0.copy()
        b0[:, W // 2:] = tile(12)[:, W // 2:]          # left half equal, right half different
        b1 = tile(13)
        proc, out = self.run_tool({0: a0, 1: a1}, {0: b0, 1: b1})
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertIn("LOOK_FLAVOR_DIFF_OK", proc.stdout)

        tile_h = round(1280 * H / W)
        with Image.open(out / "sheet-classic-vs-cinematic.png") as sheet:
            self.assertEqual(sheet.size, (3840, 220 + 2 * (44 + tile_h)))
        for i in (0, 1):
            with Image.open(out / f"row-{i:02d}.png") as row:
                self.assertEqual(row.size, (3840, 44 + round(1920 * H / W)))
            self.assertTrue((out / f"heat-{i:02d}.png").exists())

        metrics = json.loads((out / "metrics.json").read_text(encoding="utf-8"))
        self.assertIs(metrics["flavorLive"], True)
        for t, (a, b) in zip(metrics["tiles"], ((a0, b0), (a1, b1))):
            for side, arr in (("classic", a), ("cinematic", b)):
                for k, v in independent_stats(arr).items():
                    self.assertAlmostEqual(t[side][k], v, delta=1e-6, msg=f"{side} {k}")
            d = np.abs(b.astype(np.float64) - a.astype(np.float64))
            for c, ch in zip("rgb", range(3)):
                self.assertAlmostEqual(t["mean_abs_delta"][c], float(d[:, :, ch].mean()), delta=1e-6)
        # PIN-FLAVOR-DIFF-P95-1: p95 |dY| against a value computed here from the test's own luma, so a percentile replaced by 0.0 (or by the
        # mean) cannot pass. No tile in this test has letterbox rows, so every row is used.
        expected_p95 = [float(np.percentile(np.abs(independent_luma(b) - independent_luma(a)), 95)) for a, b in ((a0, b0), (a1, b1))]
        for t, want in zip(metrics["tiles"], expected_p95):
            self.assertGreater(want, 1.0, "the synthetic pair must give a non-trivial p95")
            self.assertAlmostEqual(t["p95_abs_delta_y"], want, delta=1e-6)
        self.assertAlmostEqual(metrics["means"]["p95_abs_delta_y"], sum(expected_p95) / 2, delta=1e-6)

        with Image.open(out / "heat-00.png") as heat:
            h = np.asarray(heat.convert("RGB"))
        self.assertEqual((h.shape[1], h.shape[0]), (W, H + 64), "full-resolution heatmap plus the legend bar")
        self.assertFalse(h[:H, : W // 2].any(), "the heatmap is exactly black where the two tiles are equal")
        self.assertTrue(h[:H, W // 2:].any(), "and not black where they differ")

        table = (out / "table.md").read_text(encoding="utf-8")
        self.assertIn("| presetContrast * | 15 | 22 | 7 |", table)
        self.assertIn("| presetExposure | 380 | 380 | 0 |", table)

    def test_letterbox_rows_dark_on_both_sides_are_excluded_from_the_metrics(self) -> None:
        a, b = tile(20, letterbox=5), tile(21, letterbox=5)
        proc, out = self.run_tool({0: a}, {0: b})
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        t = json.loads((out / "metrics.json").read_text(encoding="utf-8"))["tiles"][0]
        self.assertEqual((t["rows_excluded_letterbox"], t["rows_used"]), (10, H - 10))
        self.assertAlmostEqual(t["classic"]["luma_p50"], independent_stats(a[5:-5])["luma_p50"], delta=1e-6)

    def test_a_display_frame_offset_beyond_12_is_labelled_not_frame_matched(self) -> None:
        proc, out = self.run_tool({0: tile(1), 1: tile(2)}, {0: tile(3), 1: tile(4)}, classic_frames={0: 30, 1: 70}, cinematic_frames={0: 30, 1: 83})
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        m = json.loads((out / "metrics.json").read_text(encoding="utf-8"))
        self.assertEqual((m["frameMatched"], m["sameFrames"], m["maxFrameDelta"]), (False, False, 13))
        self.assertEqual([t["display_frame_delta"] for t in m["tiles"]], [0, 13])
        # the aggregate FRAME-MATCHED is false, so EVERY row says so -- including tile 0, whose own offset (d=0) is within tolerance
        self.assertIn("NOT FRAME-MATCHED (d=0)", m["tiles"][0]["label"])
        self.assertIn("NOT FRAME-MATCHED (d=13)", m["tiles"][1]["label"])
        self.assertIn("NOT FRAME-MATCHED (d=13)", (out / "table.md").read_text(encoding="utf-8"))

    def test_zero_offsets_on_every_tile_are_same_frames(self) -> None:
        proc, out = self.run_tool({0: tile(1), 1: tile(2)}, {0: tile(3), 1: tile(4)}, classic_frames={0: 30, 1: 70}, cinematic_frames={0: 30, 1: 70})
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        m = json.loads((out / "metrics.json").read_text(encoding="utf-8"))
        self.assertEqual((m["frameMatched"], m["sameFrames"], m["maxFrameDelta"]), (True, True, 0))
        self.assertTrue(all("NOT FRAME-MATCHED" not in t["label"] for t in m["tiles"]), "a frame-matched pair labels no row")

    @staticmethod
    def tree_hashes(root: Path) -> dict:
        return {str(p.relative_to(root)): hashlib.sha256(p.read_bytes()).hexdigest() for p in sorted(root.rglob("*")) if p.is_file()}

    def test_a_second_composition_into_an_occupied_out_dir_is_refused_and_leaves_the_first_byte_identical(self) -> None:
        shared = self.tmp / "shared" / ".claude-state" / "pair"
        proc, out = self.run_tool({0: tile(1), 1: tile(2)}, {0: tile(3), 1: tile(4)}, out_dir=shared)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        before = self.tree_hashes(out)
        self.assertIn("sheet-classic-vs-cinematic.png", before)
        self.assertIn("metrics.json", before)
        proc2, _ = self.run_tool({0: tile(31), 1: tile(32)}, {0: tile(33), 1: tile(34)}, out_dir=shared)
        self.assertEqual(proc2.returncode, 16, proc2.stdout + proc2.stderr)
        self.assertTrue(proc2.stderr.startswith("PAIR_OUTPUT_EXISTS"), proc2.stderr)
        self.assertEqual(self.tree_hashes(out), before, "the first run's sheet, rows, heatmaps, metrics and table are byte-identical")

    def test_any_one_existing_artifact_refuses_before_anything_is_written(self) -> None:
        for name in ("table.md", "metrics.json", "sheet-classic-vs-cinematic.png", "row-00.png", "heat-01.png"):
            with self.subTest(existing=name):
                shared = self.tmp / name / ".claude-state" / "pair"
                shared.mkdir(parents=True)
                (shared / name).write_bytes(b"earlier evidence")
                proc, out = self.run_tool({0: tile(1), 1: tile(2)}, {0: tile(3), 1: tile(4)}, out_dir=shared)
                self.assertEqual(proc.returncode, 16, proc.stdout + proc.stderr)
                self.assertIn(name, proc.stderr)
                self.assertEqual(self.tree_hashes(out), {name: hashlib.sha256(b"earlier evidence").hexdigest()})

    def test_an_unlisted_file_in_a_staging_dir_is_refused(self) -> None:
        from PIL import Image
        proc, out = self.run_tool({0: tile(1)}, {0: tile(2)}, after_staging=lambda cla, _cin: Image.fromarray(tile(99)).save(cla / "frame-07.png"))
        self.assertEqual(proc.returncode, 12, proc.stdout + proc.stderr)
        self.assertIn("PAIR_FRAME_NOT_LISTED", proc.stderr)
        self.assertEqual(self.pngs(out), [])

    def test_a_frame_edited_after_it_was_listed_is_refused(self) -> None:
        from PIL import Image
        proc, _ = self.run_tool({0: tile(1)}, {0: tile(2)}, after_staging=lambda _cla, cin: Image.fromarray(tile(98)).save(cin / "frame-00.png"))
        self.assertEqual(proc.returncode, 12, proc.stdout + proc.stderr)
        self.assertIn("PAIR_FRAME_HASH_MISMATCH", proc.stderr)

    def test_unequal_tile_counts_are_refused(self) -> None:
        proc, out = self.run_tool({0: tile(1), 1: tile(2)}, {0: tile(3)})
        self.assertEqual(proc.returncode, 11, proc.stdout + proc.stderr)
        self.assertIn("PAIR_TILE_COUNT_DIFFERS", proc.stderr)
        self.assertEqual(self.pngs(out), [])


# LOOK-ASSIST-FILM-FLAVOR-1: the three-side mode (Classic | Cinematic | Film) ------------------------------------------------------------
FILM = dict(CINEMATIC, presetGrade="film-v3")
BASE_COMMIT = "1581f29e57d5a636fc84656400f778f63ec9a406"


def independent_split_and_green(arr):
    import numpy as np
    f = arr.reshape(-1, 3).astype(np.float64)
    y = 0.299 * f[:, 0] + 0.587 * f[:, 1] + 0.114 * f[:, 2]
    p05, p30, p70, p95 = np.percentile(y, [5, 30, 70, 95])
    ba, ga = f[:, 2] - f[:, 0], f[:, 1] - (f[:, 0] + f[:, 2]) / 2.0
    s = ba[(y >= p05) & (y <= p30)].mean() - ba[(y >= p70) & (y <= p95)].mean()
    return float(s), float(ga[(y >= p30) & (y <= p70)].mean())


def independent_mad(x, y):
    import numpy as np
    d = np.abs(x.astype(np.float64) - y.astype(np.float64))
    return float((d[:, :, 0].mean() + d[:, :, 1].mean() + d[:, :, 2].mean()) / 3.0)


def graded(arr):
    """A blue-amber split laid over a tile: blue up in the dark half of the pixels, red up in the bright half."""
    import numpy as np
    f = arr.astype(np.int32)
    dark = independent_luma(arr) < 128
    f[..., 2] = np.where(dark, f[..., 2] + 9, f[..., 2] - 9)
    f[..., 0] = np.where(dark, f[..., 0] - 9, f[..., 0] + 9)
    return np.clip(f, 0, 255).astype(np.uint8)


class FlavorTrioHarness(FlavorDiffHarness):
    def run_trio(self, tiles: dict, *, film_sliders=FILM, film_reported="film", out_dir: Path | None = None, tool: Path = TOOL,
                 frames: dict | None = None, third_flavor: str | None = None):
        """tiles: {"classic": {i: arr}, "cinematic": {...}, "film": {...}}; frames: {side: {i: display_frame or OMIT}}; third_flavor: --third-flavor
        (None passes nothing: the Film trio's argv exactly)."""
        self.runs += 1
        run = self.tmp / f"trio{self.runs}"
        stage = run / ".claude-state" / "stage"
        args = [sys.executable, str(tool)]
        for side, doc, reported in (("classic", CLASSIC, "classic"), ("cinematic", CINEMATIC, "cinematic"), ("film", film_sliders, film_reported)):
            d, listed = self.make_side(stage, side, tiles[side], (frames or {}).get(side))
            sliders = stage / f"sliders-{side}.json"
            sliders.write_text(json.dumps(doc), encoding="utf-8")
            args += [f"--{side}-frames", str(d), f"--{side}-listed", str(listed), f"--{side}-sliders", str(sliders),
                     f"--{side}-flavor-reported", reported, f"--{side}-receipt-id", f"r-{side}"]
        out = out_dir if out_dir is not None else run / ".claude-state" / "trio"
        args += ["--clip-id", "M16-1243", "--venue", "bachelor", "--build-sha", "0123456789ab", "--out-dir", str(out)]
        if third_flavor is not None:
            args += ["--third-flavor", third_flavor]
        return subprocess.run(args, capture_output=True, text=True, timeout=300), out


# LOOK-ASSIST-KODAK-VISION-50D-1: the third side as Kodak Vision3 50D (--third-flavor vision50d).
VISION50D = dict(CINEMATIC, presetGrade="vision50d-v1")


class FlavorTrioVision50dRefusalTests(FlavorTrioHarness):
    def test_a_vision50d_side_without_its_grade_or_its_name_is_refused_as_inert(self) -> None:
        cases = ((dict(VISION50D, presetGrade="none"), "vision50d"), (dict(VISION50D, presetGrade="skipped_user_curve"), "vision50d"),
                 (dict(VISION50D, presetGrade="film-v3"), "vision50d"), ({k: v for k, v in VISION50D.items() if k != "presetGrade"}, "vision50d"),
                 (VISION50D, "film"), (VISION50D, "cinematic"), (VISION50D, "none"), (FILM, "film"))
        for sliders, reported in cases:
            with self.subTest(grade=sliders.get("presetGrade"), reported=reported):
                proc, out = self.run_trio({s: {0: None} for s in ("classic", "cinematic", "film")}, film_sliders=sliders, film_reported=reported,
                                          third_flavor="vision50d")
                self.assertEqual(proc.returncode, 10, proc.stdout + proc.stderr)
                self.assertTrue(proc.stderr.startswith("FLAVOR_INERT"), proc.stderr)
                self.assertIn("Kodak Vision3 50D side", proc.stderr)
                self.assertEqual(self.pngs(out), [])

    def test_a_vision50d_side_is_inert_under_the_default_film_check(self) -> None:
        # Without --third-flavor the third side must be Film: a live Kodak Vision3 50D side is refused, exactly as before this card.
        proc, out = self.run_trio({s: {0: None} for s in ("classic", "cinematic", "film")}, film_sliders=VISION50D, film_reported="vision50d")
        self.assertEqual(proc.returncode, 10, proc.stdout + proc.stderr)
        self.assertIn("the Film side reported lookFlavorReported='vision50d', not 'film'", proc.stderr)
        self.assertIn("the Film side's presetGrade='vision50d-v1', not 'film-v3'", proc.stderr)
        self.assertEqual(self.pngs(out), [])

    def test_an_unknown_third_flavor_is_a_usage_error(self) -> None:
        proc, _ = self.run_trio({s: {0: None} for s in ("classic", "cinematic", "film")}, third_flavor="vision")
        self.assertEqual(proc.returncode, 2, proc.stdout + proc.stderr)


@requires_imaging
class FlavorTrioVision50dComposeTests(FlavorTrioHarness):
    def test_third_flavor_is_recorded_only_for_vision50d_and_the_labels_follow_it(self) -> None:
        tiles = {"classic": {0: tile(80), 1: tile(81)}, "cinematic": {0: tile(82), 1: tile(83)}}
        tiles["film"] = {i: graded(a) for i, a in tiles["cinematic"].items()}
        proc, out = self.run_trio(tiles, film_sliders=VISION50D, film_reported="vision50d", third_flavor="vision50d")
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        m = json.loads((out / "metrics.json").read_text(encoding="utf-8"))
        self.assertEqual(m["thirdFlavor"], "vision50d")
        self.assertEqual(list(m)[:2], ["schema", "thirdFlavor"])
        self.assertIs(m["filmLive"], True)
        self.assertEqual(m["presetGrade"], {"classic": "none", "cinematic": "none", "film": "vision50d-v1"})
        self.assertEqual(m["lookFlavorReported"], {"classic": "classic", "cinematic": "cinematic", "film": "vision50d"})
        table = (out / "table.md").read_text(encoding="utf-8")
        self.assertIn("| field | Classic | Cinematic | Kodak Vision3 50D |", table)
        self.assertIn("| presetGrade | none | none | vision50d-v1 |", table)
        self.assertTrue((out / "sheet-classic-cinematic-film.png").exists())
        # The same tiles as a Film trio (the default): no thirdFlavor key, Film's column, and the metrics otherwise the same numbers.
        proc, fout = self.run_trio(tiles)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        f = json.loads((fout / "metrics.json").read_text(encoding="utf-8"))
        self.assertNotIn("thirdFlavor", f)
        self.assertIn("| field | Classic | Cinematic | Film |", (fout / "table.md").read_text(encoding="utf-8"))
        self.assertEqual(f["means"], m["means"])
        self.assertEqual([t["MAD"] for t in f["tiles"]], [t["MAD"] for t in m["tiles"]])

    def test_an_explicit_third_flavor_film_is_byte_identical_to_the_default(self) -> None:
        tiles = {"classic": {0: tile(84)}, "cinematic": {0: tile(85)}}
        tiles["film"] = {0: graded(tiles["cinematic"][0])}
        runs = []
        for third in (None, "film"):
            proc, out = self.run_trio(tiles, third_flavor=third)
            self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
            runs.append((proc.stdout.replace(str(out), "<OUT>"), FlavorDiffComposeTests.tree_hashes(out)))
        self.assertEqual(runs[0], runs[1])


class FlavorTrioRefusalTests(FlavorTrioHarness):
    def test_a_film_side_without_its_grade_or_its_name_is_refused_as_inert(self) -> None:
        cases = ((dict(FILM, presetGrade="none"), "film"), (dict(FILM, presetGrade="skipped_user_curve"), "film"),
                 ({k: v for k, v in FILM.items() if k != "presetGrade"}, "film"), (FILM, "cinematic"), (FILM, "none"))
        for sliders, reported in cases:
            with self.subTest(grade=sliders.get("presetGrade"), reported=reported):
                proc, out = self.run_trio({s: {0: None} for s in ("classic", "cinematic", "film")}, film_sliders=sliders, film_reported=reported)
                self.assertEqual(proc.returncode, 10, proc.stdout + proc.stderr)
                self.assertTrue(proc.stderr.startswith("FLAVOR_INERT"), proc.stderr)
                self.assertEqual(self.pngs(out), [])

    def test_a_partial_set_of_film_arguments_is_a_usage_error(self) -> None:
        proc = subprocess.run([sys.executable, str(TOOL), "--classic-frames", "a", "--classic-listed", "a", "--classic-sliders", "a",
                               "--classic-flavor-reported", "classic", "--cinematic-frames", "a", "--cinematic-listed", "a",
                               "--cinematic-sliders", "a", "--cinematic-flavor-reported", "cinematic", "--film-frames", "a",
                               "--out-dir", str(self.tmp / ".claude-state" / "x")], capture_output=True, text=True, timeout=60)
        self.assertEqual(proc.returncode, 2, proc.stdout + proc.stderr)


@requires_imaging
class FlavorTrioComposeTests(FlavorTrioHarness):
    def test_a_live_trio_writes_the_sheet_rows_heatmaps_and_the_metrics_numpy_recomputes(self) -> None:
        import numpy as np
        from PIL import Image
        cla = {0: tile(40), 1: tile(41)}
        cin = {0: tile(42), 1: tile(43)}
        fil = {i: graded(a) for i, a in cin.items()}
        proc, out = self.run_trio({"classic": cla, "cinematic": cin, "film": fil})
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertIn("LOOK_FLAVOR_DIFF_OK", proc.stdout)
        tile_h = round(1280 * H / W)
        with Image.open(out / "sheet-classic-cinematic-film.png") as sheet:
            self.assertEqual(sheet.size, (3840, 220 + 2 * (44 + tile_h)))
        for i in (0, 1):
            with Image.open(out / f"row-{i:02d}.png") as row:
                self.assertEqual(row.size, (3840, 44 + tile_h))
            for kind in ("heat-film-vs-classic", "heat-film-vs-cinematic"):
                with Image.open(out / f"{kind}-{i:02d}.png") as heat:
                    self.assertEqual(heat.size, (W, H + 64))
        self.assertFalse((out / "sheet-classic-vs-cinematic.png").exists())

        m = json.loads((out / "metrics.json").read_text(encoding="utf-8"))
        self.assertEqual(m["schema"], "mlv-app/look-flavor-diff-metrics/v2")
        self.assertIs(m["flavorLive"], True)
        self.assertIs(m["filmLive"], True)
        self.assertEqual(m["presetGrade"], {"classic": "none", "cinematic": "none", "film": "film-v3"})
        want = {"MAD": {"cinematic_classic": [], "film_classic": [], "film_cinematic": []}, "dS": {"cinematic": [], "film": []},
                "dGA": {"cinematic": [], "film": []}}
        for t, i in zip(m["tiles"], (0, 1)):
            s_cla, ga_cla = independent_split_and_green(cla[i])
            s_cin, ga_cin = independent_split_and_green(cin[i])
            s_fil, ga_fil = independent_split_and_green(fil[i])
            for side, s, ga in (("classic", s_cla, ga_cla), ("cinematic", s_cin, ga_cin), ("film", s_fil, ga_fil)):
                self.assertAlmostEqual(t[side]["S"], s, delta=1e-6, msg=f"S {side}")
                self.assertAlmostEqual(t[side]["GA"], ga, delta=1e-6, msg=f"GA {side}")
            expected = {"cinematic_classic": independent_mad(cin[i], cla[i]), "film_classic": independent_mad(fil[i], cla[i]),
                        "film_cinematic": independent_mad(fil[i], cin[i])}
            for k, v in expected.items():
                self.assertAlmostEqual(t["MAD"][k], v, delta=1e-6, msg=f"MAD {k}")
                want["MAD"][k].append(v)
            self.assertAlmostEqual(t["dS"]["film"], s_fil - s_cla, delta=1e-6)
            self.assertAlmostEqual(t["dS"]["cinematic"], s_cin - s_cla, delta=1e-6)
            self.assertAlmostEqual(t["dGA"]["film"], ga_fil - ga_cla, delta=1e-6)
            want["dS"]["film"].append(s_fil - s_cla); want["dS"]["cinematic"].append(s_cin - s_cla)
            want["dGA"]["film"].append(ga_fil - ga_cla); want["dGA"]["cinematic"].append(ga_cin - ga_cla)
        for group, keys in want.items():
            for k, vals in keys.items():
                self.assertAlmostEqual(m["means"][group][k], float(np.mean(vals)), delta=1e-6, msg=f"mean {group} {k}")
        self.assertAlmostEqual(m["means"]["dSGapFilmMinusCinematic"], float(np.mean(want["dS"]["film"]) - np.mean(want["dS"]["cinematic"])), delta=1e-6)
        # The synthetic grade really is a split (blue up in the shadows, red up in the highlights), so S rises.
        self.assertGreater(m["means"]["dSGapFilmMinusCinematic"], 4.0)
        self.assertIn("| presetGrade | none | none | film-v3 |", (out / "table.md").read_text(encoding="utf-8"))

    def test_a_trio_into_an_occupied_out_dir_is_refused(self) -> None:
        for name in ("sheet-classic-cinematic-film.png", "heat-film-vs-cinematic-01.png", "metrics.json"):
            with self.subTest(existing=name):
                shared = self.tmp / name / ".claude-state" / "trio"
                shared.mkdir(parents=True)
                (shared / name).write_bytes(b"earlier evidence")
                tiles = {s: {0: tile(1), 1: tile(2)} for s in ("classic", "cinematic")}
                tiles["film"] = {0: graded(tile(1)), 1: graded(tile(2))}
                proc, out = self.run_trio(tiles, out_dir=shared)
                self.assertEqual(proc.returncode, 16, proc.stdout + proc.stderr)
                self.assertEqual(sorted(p.name for p in out.iterdir()), [name])

    def test_a_sidecar_without_display_frame_is_unknown_frame_matching_as_on_the_pair_path(self) -> None:
        # FILM-TRIO-MISSING-FRAME-TYPED-REFUSAL-1: the pair path reports a missing display_frame as unknown frame matching
        # (maxFrameDelta null, NOT FRAME-MATCHED); the trio must do the same, not raise TypeError from abs(None).
        tiles = {s: {0: tile(60), 1: tile(61)} for s in ("classic", "cinematic")}
        tiles["film"] = {0: graded(tile(60)), 1: graded(tile(61))}
        for side in ("cinematic", "film", "classic"):
            with self.subTest(missing_on=side):
                proc, out = self.run_trio(tiles, frames={side: {1: OMIT}})
                self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
                self.assertNotIn("Traceback", proc.stderr)
                self.assertIn("LOOK_FLAVOR_DIFF_OK", proc.stdout)
                self.assertIn("frameMatched=false maxFrameDelta=None", proc.stdout)
                m = json.loads((out / "metrics.json").read_text(encoding="utf-8"))
                self.assertEqual((m["frameMatched"], m["maxFrameDelta"]), (False, None))
                self.assertIsNone(m["tiles"][1][side]["display_frame"])
                self.assertTrue(all("NOT FRAME-MATCHED" in t["label"] for t in m["tiles"]))
                self.assertTrue((out / "sheet-classic-cinematic-film.png").exists())
                self.assertIn("max |d frame|=None", (out / "table.md").read_text(encoding="utf-8"))
        # the pair path, for the same missing sidecar key
        proc, out = self.run_tool({0: tile(60), 1: tile(61)}, {0: tile(62), 1: tile(63)}, cinematic_frames={1: OMIT})
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        m = json.loads((out / "metrics.json").read_text(encoding="utf-8"))
        self.assertEqual((m["frameMatched"], m["maxFrameDelta"]), (False, None))

    def test_the_two_side_outputs_are_byte_identical_to_the_base_commits_tool(self) -> None:
        """The same fixed synthetic pair through this tool and through the tool as it was at the base commit (with ITS make-contact-sheet.py)."""
        base_dir = self.tmp / "base-tool"
        base_dir.mkdir()
        for rel in ("tools/profiling/look-flavor-diff.py", "tools/profiling/make-contact-sheet.py"):
            show = subprocess.run(["git", "-C", str(ROOT), "show", f"{BASE_COMMIT}:{rel}"], capture_output=True, timeout=60)
            if show.returncode != 0:
                self.skipTest(f"base commit {BASE_COMMIT[:12]} is not in this clone (shallow checkout)")
            (base_dir / Path(rel).name).write_bytes(show.stdout)
        outputs = []
        for tool in (TOOL, base_dir / "look-flavor-diff.py"):
            self.runs += 1
            run = self.tmp / f"twoside{self.runs}"
            stage = run / ".claude-state" / "stage"
            cla_dir, cla_list = self.make_side(stage, "classic", {0: tile(50), 1: tile(51, letterbox=4)}, {0: 30, 1: 75})
            cin_dir, cin_list = self.make_side(stage, "cinematic", {0: tile(52), 1: tile(53, letterbox=4)}, {0: 31, 1: 70})
            sliders = {}
            for side, doc in (("classic", CLASSIC), ("cinematic", CINEMATIC)):
                sliders[side] = stage / f"sliders-{side}.json"
                sliders[side].write_text(json.dumps(doc), encoding="utf-8")
            out = run / ".claude-state" / "pair"
            proc = subprocess.run([sys.executable, str(tool),
                                   "--classic-frames", str(cla_dir), "--classic-listed", str(cla_list), "--classic-sliders", str(sliders["classic"]),
                                   "--classic-flavor-reported", "classic", "--classic-receipt-id", "r-classic",
                                   "--cinematic-frames", str(cin_dir), "--cinematic-listed", str(cin_list), "--cinematic-sliders", str(sliders["cinematic"]),
                                   "--cinematic-flavor-reported", "cinematic", "--cinematic-receipt-id", "r-cinematic",
                                   "--clip-id", "M16-1243", "--venue", "bachelor", "--build-sha", "0123456789ab", "--out-dir", str(out)],
                                  capture_output=True, text=True, timeout=300)
            self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
            outputs.append((proc.stdout.replace(str(out), "<OUT>"), FlavorDiffComposeTests.tree_hashes(out)))
        self.assertEqual(outputs[0][1], outputs[1][1], "every two-side output file is byte-identical to the base commit's tool")
        self.assertEqual(outputs[0][0], outputs[1][0])

    def test_the_two_side_and_trio_outputs_are_byte_identical_to_the_film_v1_merge_tool(self) -> None:
        """LOOK-ASSIST-FILM-FLAVOR-2 and -3 add the regrade mode and rename the grade id; the two-side and trio outputs are otherwise the tool's
        at the #319 merge (758e978e), byte for byte. The base tool's FILM_GRADE_ID is set to film-v3 in memory (the one intended change), so
        both accept the same Film side."""
        base_dir = self.tmp / "v1-merge-tool"
        base_dir.mkdir()
        for rel in ("tools/profiling/look-flavor-diff.py", "tools/profiling/make-contact-sheet.py"):
            show = subprocess.run(["git", "-C", str(ROOT), "show", f"{FILM_V1_MERGE}:{rel}"], capture_output=True, timeout=60)
            if show.returncode != 0:
                self.skipTest(f"base commit {FILM_V1_MERGE[:12]} is not in this clone (shallow checkout)")
            data = show.stdout
            if rel.endswith("look-flavor-diff.py"):
                self.assertEqual(data.count(b'FILM_GRADE_ID = "film-v1"'), 1)
                data = data.replace(b'FILM_GRADE_ID = "film-v1"', b'FILM_GRADE_ID = "film-v3"')
            (base_dir / Path(rel).name).write_bytes(data)
        tiles = {"classic": {0: tile(70), 1: tile(71, letterbox=4)}, "cinematic": {0: tile(72), 1: tile(73, letterbox=4)}}
        tiles["film"] = {i: graded(a) for i, a in tiles["cinematic"].items()}
        frames = {"classic": {0: 30, 1: 75}, "cinematic": {0: 31, 1: 70}, "film": {0: 33, 1: 90}}
        trio, pair = [], []
        for tool in (TOOL, base_dir / "look-flavor-diff.py"):
            proc, out = self.run_trio(tiles, tool=tool, frames=frames)
            self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
            trio.append((proc.stdout.replace(str(out), "<OUT>"), FlavorDiffComposeTests.tree_hashes(out)))
            self.runs += 1
            run = self.tmp / f"twoside-v1merge{self.runs}"
            stage = run / ".claude-state" / "stage"
            cla_dir, cla_list = self.make_side(stage, "classic", tiles["classic"], frames["classic"])
            cin_dir, cin_list = self.make_side(stage, "cinematic", tiles["cinematic"], frames["cinematic"])
            sliders = {}
            for side, doc in (("classic", CLASSIC), ("cinematic", CINEMATIC)):
                sliders[side] = stage / f"sliders-{side}.json"
                sliders[side].write_text(json.dumps(doc), encoding="utf-8")
            pout = run / ".claude-state" / "pair"
            proc = subprocess.run([sys.executable, str(tool),
                                   "--classic-frames", str(cla_dir), "--classic-listed", str(cla_list), "--classic-sliders", str(sliders["classic"]),
                                   "--classic-flavor-reported", "classic", "--classic-receipt-id", "r-classic",
                                   "--cinematic-frames", str(cin_dir), "--cinematic-listed", str(cin_list), "--cinematic-sliders", str(sliders["cinematic"]),
                                   "--cinematic-flavor-reported", "cinematic", "--cinematic-receipt-id", "r-cinematic",
                                   "--clip-id", "M16-1243", "--venue", "bachelor", "--build-sha", "0123456789ab", "--out-dir", str(pout)],
                                  capture_output=True, text=True, timeout=300)
            self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
            pair.append((proc.stdout.replace(str(pout), "<OUT>"), FlavorDiffComposeTests.tree_hashes(pout)))
        self.assertEqual(trio[0][1], trio[1][1], "every trio output file is byte-identical to the #319 merge's tool")
        self.assertEqual(trio[0][0], trio[1][0])
        self.assertEqual(pair[0][1], pair[1][1], "every two-side output file is byte-identical to the #319 merge's tool")
        self.assertEqual(pair[0][0], pair[1][0])


# LOOK-ASSIST-FILM-FLAVOR-2: the regrade mode (Cinematic | v1 re-grade | v2 re-grade, frame-locked) --------------------------------------
FILM_V1_MERGE = "758e978e8c1488c5f0e6dafc941b8de30c2ed839"
STATE_OFF = {"agx": False, "lut": False, "filter": False, "source": "synthetic"}
# LOOK-REGRADE-CAPTURE-BOUND-STATE-1: the render state is derived from the capture's own receipt; a run without --capture-receipt is
# REGRADE_INVALID capture-receipt-absent whatever the state file says, so every row that must reach a later check (a table refusal, the
# binding, a tile, the occupied out dir, the composition itself) and names no capture passes --illustrative and reads valid=false.
ILLUSTRATIVE = ("--illustrative",)
FILM_UNBOUND = "capture-receipt-absent"
LEGS = ROOT / "tools" / "profiling" / "dual-venue" / "legs"
FILM_AGXOFF_LEG = "m16-1243-look-scale2-film-agxoff.json"
CINEMATIC_AGXOFF_LEG = "m16-1243-look-scale2-cinematic-agxoff.json"


def clean_git_env() -> dict:
    """The environment without GIT_* (r2 A16): an inherited GIT_DIR would answer for another repository."""
    return {k: v for k, v in os.environ.items() if not k.upper().startswith("GIT_")}


def head_commit(rev: str = "HEAD") -> str:
    return subprocess.run(["git", "-C", str(ROOT), "rev-parse", rev], capture_output=True, text=True, check=True,
                          env=clean_git_env()).stdout.strip()


def write_capture(root: Path, listed: Path | None = None, *, leg=FILM_AGXOFF_LEG, flavor="film", reported=None, subject_flavor=None,
                  honored=True, grade="none", tamper_result=False, spec_sha=None, summary=None, result_bytes=None, alter_frames=False,
                  commit=None, receipt_bytes=None, evidence_dir=None, result_edit=None, receipt_edit=None, log_text=None):
    """A capture's dual-venue receipt as Invoke-VenueLeg.ps1 writes the fields the regrade derives from: admission.headCommit (here the
    repo's HEAD, where the legs and look receipts are committed), subject.legSpecSha256 (the committed leg spec's LF-normalised sha256), the
    flavor fields, and evidence.localEvidenceDir + the sha256 of result.json (presetGrade), summary.json (lookFlavor, lookFlavorReported,
    lookAssistForced, lookReceiptSha256) and contact-frames.json (the staged listing's entries). Returns (receipt path, its sha256)."""
    ev = root / "evidence"
    ev.mkdir(parents=True)
    spec_bytes = (LEGS / leg).read_bytes()
    spec_sha = spec_sha or hashlib.sha256(spec_bytes.replace(b"\r\n", b"\n")).hexdigest()
    spec_doc = json.loads(spec_bytes.decode("utf-8-sig"))
    spec_look = spec_doc.get("look", {})
    # r2: the result.json fields run-release-gui-smoke.ps1 writes for a look leg: the app's visual_state and look_assist.apply.result lines
    # (log.visualState / log.lookAssistApply, parsed: integers stay integers, no grade= token when no grade was laid), the launch binding of
    # the receipt it applied (inputBindings.receipt) and the projection (visualQuality.lookAssist.presetGrade).
    apply = {"analysis": "raw", "flavor": reported or flavor}
    if grade != "none":
        apply["grade"] = grade
    # r2 pass-4 A3: the app's literal trace lines (log.raw) and the hashed run log that holds them, as the smoke writer keeps them
    apply_line = (f"2026-12-04T20:00:01Z INTERACTION_TRACE event=look_assist.apply.result analysis=raw flavor={reported or flavor}"
                  + (f" grade={grade}" if grade != "none" else ""))
    state_line = (f"2026-12-04T20:00:02Z INTERACTION_TRACE event=gui_smoke.visual_state look_assist_enabled=1 receipt_supplied=1 "
                  f"look_assist_flavor={reported or flavor}")
    result_doc = {"inputBindings": {"receipt": {"path": "staged.marxml", "sha256": spec_look.get("receiptSha256")}},
                  "log": {"visualState": {"look_assist_enabled": 1, "look_assist_flavor": reported or flavor, "receipt_supplied": 1},
                          "lookAssistApply": apply, "raw": {"lookAssistApply": apply_line, "visualState": state_line}},
                  "visualQuality": {"lookAssist": {"presetGrade": grade}}}
    if result_edit is not None:
        result_edit(result_doc)
    result = result_bytes or json.dumps(result_doc).encode("utf-8")
    (ev / "result.json").write_bytes(result + (b" " if tamper_result else b""))
    log_doc = (log_text if log_text is not None else
               "2026-12-04T20:00:00Z INTERACTION_TRACE event=playback.start\n" + apply_line + "\n" + state_line + "\n").encode("utf-8")
    (ev / "logs").mkdir()
    (ev / "logs" / "smoke-run.log").write_bytes(log_doc)
    summary_doc = {"lookLeg": True, "lookAssistForced": True, "lookFlavor": subject_flavor or flavor, "lookFlavorReported": reported or flavor,
                   "lookReceiptSha256": spec_look.get("receiptSha256"), "clipId": "M16-1243", "sourceCommit": "0123456789ab" + "0" * 28}
    summary_doc.update(summary or {})
    summary_bytes = json.dumps(summary_doc).encode("utf-8")
    (ev / "summary.json").write_bytes(summary_bytes)
    files = json.loads(listed.read_text(encoding="utf-8"))["files"] if listed is not None else [{"name": "frame-00.png", "sha256": "0" * 64}]
    if alter_frames:
        files = [dict(files[0], sha256=("1" if files[0]["sha256"][0] != "1" else "2") + files[0]["sha256"][1:])] + files[1:]
    manifest = json.dumps({"schema": "mlv-app/dual-venue-contact-frames/v1", "files": files}).encode("utf-8")
    (ev / "contact-frames.json").write_bytes(manifest)
    receipt = {"schema": "mlv-app/dual-venue-receipt/v1", "receiptId": "r-cinematic", "card": spec_doc.get("card"), "legId": spec_doc.get("legId"),
               "outcome": "PASS", "venue": {"name": "bachelor"},
               "admission": {"mode": "production", "headCommit": head_commit() if commit is None else commit},
               "subject": {"legSpecSha256": spec_sha, "clipId": "M16-1243", "lookFlavor": subject_flavor or flavor},
               "look": {"legType": "look", "lookFlavor": subject_flavor or flavor, "lookFlavorReported": reported or flavor,
                        "lookFlavorHonored": honored},
               "evidence": {"localEvidenceDir": evidence_dir if evidence_dir is not None else str(ev),
                            "resultJsonSha256": hashlib.sha256(result).hexdigest(), "logSha256": hashlib.sha256(log_doc).hexdigest(),
                            "summaryJsonSha256": hashlib.sha256(summary_bytes).hexdigest(),
                            "contactFramesJsonSha256": hashlib.sha256(manifest).hexdigest()}}
    if receipt_edit is not None:
        receipt_edit(receipt)
    path = root / "receipt.json"
    data = receipt_bytes(receipt) if receipt_bytes is not None else json.dumps(receipt).encode("utf-8")
    path.write_bytes(data)
    return path, hashlib.sha256(data).hexdigest()


def table_bytes(y, r, g, b):
    """Four 65536-entry tables as the pipeline test dumps them: uint16 little-endian, Y R G B."""
    import numpy as np
    return b"".join(np.asarray(t, dtype="<u2").tobytes() for t in (y, r, g, b))


def identity_tables():
    import numpy as np
    ident = np.arange(65536)
    return table_bytes(ident, ident, ident, ident)


def known_tables(lift, split):
    """A Y lift and a split (R down / B up below mid-grey, the reverse above), different per channel, so a swap or a skipped Y is visible."""
    import numpy as np
    v = np.arange(65536, dtype=np.float64)
    sign = np.where(v < 32768, -1.0, 1.0)
    y = np.clip(lift + v * (65535.0 - lift) / 65535.0, 0, 65535).astype(np.int64)
    r = np.clip(v + sign * split, 0, 65535).astype(np.int64)
    g = np.clip(v + 0.15 * split, 0, 65535).astype(np.int64)
    b = np.clip(v - sign * split, 0, 65535).astype(np.int64)
    return table_bytes(y, r, g, b)


def independent_regrade(arr, data):
    """The re-grade, computed independently: Y then the channel table at index c * 257, back by round(v / 257)."""
    import numpy as np
    t = np.frombuffer(data, dtype="<u2").reshape(4, 65536).astype(np.int64)
    out = np.empty(arr.shape, dtype=np.uint8)
    for c in range(3):
        v = t[c + 1][t[0][arr[..., c].astype(np.int64) * 257]]
        out[..., c] = np.floor(v / 257.0 + 0.5).astype(np.uint8)
    return out


VERDICT_SHIM = """
import hashlib, importlib.util, json, sys
status, tool = sys.argv[1], sys.argv[2]
spec = importlib.util.spec_from_file_location("lfd_verdict_shim", tool)
m = importlib.util.module_from_spec(spec)
spec.loader.exec_module(m)
def verdict(path, repo):
    data = open(path, "rb").read()
    ev = json.loads(data.decode("utf-8-sig")).get("evidence", {}).get("localEvidenceDir")
    return {"sha256": hashlib.sha256(data).hexdigest(), "status": status, "legType": "look", "evidenceDir": ev,
            "reasons": ["VENUE_ANCHOR_ABSENT (test shim)"] if status == "ADVISORY" else ["SHIM_REFUSED (test shim)"]}
m.runner_receipt_verdict = verdict
sys.exit(m.main(sys.argv[3:]))
"""


class FlavorRegradeHarness(FlavorDiffHarness):
    def run_regrade(self, tiles: dict, v1: bytes | None, v2: bytes | None, *, state=STATE_OFF, film: dict | None = None,
                    frames: dict | None = None, extra=(), out_dir: Path | None = None, v3: bytes | None = None, tool: Path = TOOL,
                    capture: tuple | None = None, verdict: str | None = "ADVISORY"):
        self.runs += 1
        run = self.tmp / f"regrade{self.runs}"
        stage = run / ".claude-state" / "stage"
        cin_dir, cin_list = self.make_side(stage, "cinematic", tiles, (frames or {}).get("cinematic"))
        paths = {}
        for name, data in (("v1", v1), ("v2", v2)):
            paths[name] = stage / f"film-{name}-shade.u16"
            if data is not None:
                paths[name].write_bytes(data)
        # r2: a capture-bound run asks the dual-venue validator (pwsh Test-DvReceiptValid) for its verdict on the receipt. The synthetic
        # capture has no committed consent, so the test runs the CLI through VERDICT_SHIM, which stands in for that ONE call with the
        # verdict `verdict` names (None = the real validator); the CLI itself has no switch that skips it.
        head = [sys.executable, str(tool)] if capture is None or verdict is None else [sys.executable, "-c", VERDICT_SHIM, verdict, str(tool)]
        args = [*head, "regrade", "--cinematic-frames", str(cin_dir), "--cinematic-listed", str(cin_list),
                "--v1-table", str(paths["v1"]), "--v2-table", str(paths["v2"]),
                "--cinematic-receipt-id", "r-cinematic", "--clip-id", "M16-1243", "--venue", "bachelor", "--build-sha", "0123456789ab"]
        if state is not None:
            state_path = stage / "cinematic-state.json"
            state_path.write_text(json.dumps(state), encoding="utf-8")
            args += ["--cinematic-state", str(state_path)]
        if callable(capture):
            capture = capture(cin_list)   # a capture built over this run's own staged listing
        if capture is not None:
            args += ["--capture-receipt", str(capture[0]), "--capture-receipt-sha256", capture[1]]
        if v3 is not None:
            paths["v3"] = stage / "film-v3-shade.u16"
            paths["v3"].write_bytes(v3)
            args += ["--v3-table", str(paths["v3"])]
        if film is not None:
            fd, fl = self.make_side(stage, "film", film, (frames or {}).get("film"))
            args += ["--film-frames", str(fd), "--film-listed", str(fl), "--film-receipt-id", "r-film"]
        out = out_dir if out_dir is not None else run / ".claude-state" / "regrade"
        args += ["--out-dir", str(out), *extra]
        return subprocess.run(args, capture_output=True, text=True, timeout=300), out


class FlavorRegradeRefusalTests(FlavorRegradeHarness):
    def test_a_missing_or_short_table_is_a_typed_refusal_not_a_traceback(self) -> None:
        for v1, v2, missing in ((None, b"\0" * (4 * 65536 * 2), "v1"), (b"\0" * (4 * 65536 * 2), None, "v2"), (b"\0" * 100, b"\0" * (4 * 65536 * 2), "v1")):
            with self.subTest(missing=missing, short=v1 is not None and len(v1) == 100):
                proc, out = self.run_regrade({0: None}, v1, v2, extra=ILLUSTRATIVE)
                self.assertEqual(proc.returncode, 19, proc.stdout + proc.stderr)
                self.assertTrue(proc.stderr.startswith("REGRADE_TABLE_INVALID"), proc.stderr)
                self.assertIn(f"the {missing} table", proc.stderr)
                self.assertNotIn("Traceback", proc.stderr)
                self.assertEqual(self.pngs(out), [])

    def test_a_cinematic_render_with_agx_lut_or_filter_on_is_regrade_invalid_and_writes_nothing(self) -> None:
        for state in (dict(STATE_OFF, agx=True), dict(STATE_OFF, lut=True), dict(STATE_OFF, filter=True), {"source": "nothing said"}):
            with self.subTest(state=state):
                proc, out = self.run_regrade({0: None}, b"\0" * (4 * 65536 * 2), b"\0" * (4 * 65536 * 2), state=state)
                self.assertEqual(proc.returncode, 18, proc.stdout + proc.stderr)
                self.assertTrue(proc.stderr.startswith("REGRADE_INVALID"), proc.stderr)
                self.assertFalse(out.exists() and any(out.iterdir()))

    def test_the_usage_says_the_state_is_derived_from_the_capture_and_the_state_file_is_an_annotation(self) -> None:
        proc = subprocess.run([sys.executable, str(TOOL), "regrade", "--help"], capture_output=True, text=True, timeout=60)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        text = " ".join(proc.stdout.split())
        self.assertIn("LOOK-REGRADE-CAPTURE-BOUND-STATE-1", text)
        self.assertIn("--capture-receipt PATH --capture-receipt-sha256 HEX", text)
        self.assertIn("an annotation only", text)
        self.assertIn("the receipt wins", text)
        source = TOOL.read_text(encoding="utf-8")
        self.assertNotIn("REGRADE_TONE", source)
        self.assertNotIn("film-tone-unbound", source)

    def test_a_film_regrade_without_a_capture_receipt_is_refused_whatever_the_state_file_claims(self) -> None:
        # Adversary A1 (LOOK-ASSIST-FLAVOR-DISTINCT-1 r4): a state file's own "tone": "film" (and agx/lut/filter false) proves nothing.
        # With no capture receipt every field is unbound: REGRADE_INVALID capture-receipt-absent, refused before any table, imaging import
        # or frame read (the tables here are MISSING: a refusal after the table read would be 19).
        off = {"agx": False, "lut": False, "filter": False, "source": "synthetic"}
        for state in (dict(off, tone="film"), off, None, dict(off, tone="film", captureBound=True)):
            with self.subTest(state=state):
                proc, out = self.run_regrade({0: None}, None, None, state=state)
                self.assertEqual(proc.returncode, 18, proc.stdout + proc.stderr)
                self.assertTrue(proc.stderr.startswith("REGRADE_INVALID"), proc.stderr)
                self.assertIn(FILM_UNBOUND, proc.stderr)
                self.assertNotIn("Traceback", proc.stderr)
                self.assertNotIn("LOOK_FLAVOR_REGRADE_OK", proc.stdout)
                self.assertFalse(out.exists() and any(out.iterdir()))

    def test_an_out_dir_outside_claude_state_is_refused(self) -> None:
        proc, out = self.run_regrade({0: None}, None, None, out_dir=self.tmp / "public" / "regrade")
        self.assertEqual(proc.returncode, 13, proc.stdout + proc.stderr)
        self.assertFalse(out.exists())


class CaptureBoundRegradeTests(FlavorRegradeHarness):
    """LOOK-REGRADE-CAPTURE-BOUND-STATE-1: tone, grade, AgX, LUT and filter are derived from the capture's own receipt chain (no numpy
    needed: every refusal comes before the imaging import, and a valid state reaches the table read, 19 with the tables missing)."""

    def capture(self, **kw):
        """A capture built over the run's own staged listing (run_regrade calls it with that listing)."""
        self.runs += 1
        root = self.tmp / f"capture{self.runs}"
        return lambda listed: write_capture(root, listed, **kw)

    def assertRefused(self, proc, out, *needles):
        self.assertEqual(proc.returncode, 18, proc.stdout + proc.stderr)
        self.assertTrue(proc.stderr.startswith("REGRADE_INVALID") or "\nREGRADE_INVALID" in proc.stderr, proc.stderr)
        for n in needles:
            self.assertIn(n, proc.stderr)
        self.assertNotIn("Traceback", proc.stderr)
        self.assertFalse(out.exists() and any(out.iterdir()))

    def regrade(self, capture, state=None):
        return self.run_regrade({0: None}, None, None, state=state, capture=capture)

    def test_a1_a_cinematic_capture_with_a_state_file_saying_film_is_invalid_and_the_disagreement_is_reported(self) -> None:
        state = {"agx": False, "lut": False, "filter": False, "tone": "film", "source": "Cinematic Night capture: 74/43/-18/-41/11"}
        proc, out = self.regrade(self.capture(leg=CINEMATIC_AGXOFF_LEG, flavor="cinematic"), state)
        self.assertRefused(proc, out, "capture-tone-not-film", "REGRADE_STATE_DISAGREES tone: state file says 'film', the capture's receipt says 'cinematic'")

    def test_a_receipt_that_does_not_hash_to_the_pin_is_invalid_and_nothing_in_it_is_read(self) -> None:
        make = self.capture()

        def mispinned(listed):
            path, sha = make(listed)
            return path, ("0" if sha[0] != "0" else "1") + sha[1:]
        proc, out = self.regrade(mispinned)
        self.assertRefused(proc, out, "capture-receipt-hash-mismatch")
        self.assertNotIn("capture-tone", proc.stderr)

    def test_a_missing_receipt_is_invalid(self) -> None:
        make = self.capture()
        proc, out = self.regrade(lambda listed: (lambda p, s: (p.with_name("absent.json"), s))(*make(listed)))
        self.assertRefused(proc, out, "capture-receipt-unreadable")

    def test_a_receipt_that_names_two_tones_is_invalid(self) -> None:
        proc, out = self.regrade(self.capture(subject_flavor="film", reported="cinematic"))
        self.assertRefused(proc, out, "capture-tone-ambiguous")

    def test_an_unhonoured_flavor_is_unbound(self) -> None:
        proc, out = self.regrade(self.capture(honored=False))
        self.assertRefused(proc, out, "capture-tone-unbound")

    def test_a_film_capture_that_already_carries_its_grade_is_invalid(self) -> None:
        # adversary A2 (r4 advisory): re-grading a capture the app already graded (grade=film-v3) grades it twice
        proc, out = self.regrade(self.capture(grade="film-v3"))
        self.assertRefused(proc, out, "capture-already-graded")

    def test_a_result_json_that_does_not_hash_to_the_receipt_leaves_the_grade_unbound(self) -> None:
        proc, out = self.regrade(self.capture(tamper_result=True))
        self.assertRefused(proc, out, "capture-grade-unbound")

    def test_a_leg_with_no_look_receipt_leaves_agx_lut_and_filter_unbound(self) -> None:
        plain = next(p.name for p in sorted(LEGS.glob("m16-1243-look-scale2*.json"))
                     if "receipt" not in json.loads(p.read_text(encoding="utf-8-sig")).get("look", {})
                     and json.loads(p.read_text(encoding="utf-8-sig")).get("look", {}).get("lookFlavor") == "film")
        proc, out = self.regrade(self.capture(leg=plain))
        self.assertRefused(proc, out, "capture-agx-unbound", "capture-lut-unbound", "capture-filter-unbound")

    def test_a3_a_leg_spec_not_committed_at_the_admission_head_leaves_the_stages_unbound(self) -> None:
        # adversary A3 (r1): an uncommitted spec (or one whose hash no committed leg has) binds nothing; nor does a receipt with no head
        for kw, needle in (({"spec_sha": "ab" * 32}, "no leg spec committed at"), ({"commit": ""}, "names no admission.headCommit")):
            with self.subTest(**kw):
                proc, out = self.regrade(self.capture(**kw))
                self.assertRefused(proc, out, "capture-look-receipt-unbound", needle, "capture-agx-unbound")

    def test_a2_a_film_receipt_on_the_cinematic_leg_spec_is_ambiguous(self) -> None:
        # adversary A2 (r1): the receipt's flavor claims must agree with the committed leg spec they name
        proc, out = self.regrade(self.capture(leg=CINEMATIC_AGXOFF_LEG, flavor="film"))
        self.assertRefused(proc, out, "capture-tone-ambiguous (the committed leg spec")

    def test_a2_a_summary_that_disagrees_with_the_receipt_or_the_spec_is_refused(self) -> None:
        for summary, needle in (({"lookFlavorReported": "cinematic"}, "capture-tone-ambiguous"),
                                ({"lookFlavor": "cinematic"}, "capture-tone-ambiguous"),
                                ({"lookAssistForced": False}, "capture-tone-unbound"),
                                ({"lookReceiptSha256": "cd" * 32}, "lookReceiptSha256 is not the leg spec's")):
            with self.subTest(summary=summary):
                proc, out = self.regrade(self.capture(summary=summary))
                self.assertRefused(proc, out, needle)

    def test_a1_staged_frames_that_are_not_the_receipts_contact_frames_are_refused(self) -> None:
        proc, out = self.regrade(self.capture(alter_frames=True))
        self.assertRefused(proc, out, "capture-frames-unbound", "is not the capture's hashed contact-frames manifest")

    def test_a5_a_nul_evidence_path_or_deep_json_fails_closed_without_a_traceback(self) -> None:
        deep = "[" * 100000 + "0" + "]" * 100000
        rows = (({"evidence_dir": "C:\\capture\u0000suffix"}, "capture-grade-unbound"),
                ({"receipt_bytes": lambda r: (json.dumps(r)[:-1] + ', "deep": ' + deep + "}").encode("utf-8")}, "capture-receipt-unreadable"),
                ({"result_bytes": ('{"visualQuality": {"lookAssist": {"presetGrade": "none"}}, "deep": ' + deep + "}").encode("utf-8")},
                 "capture-grade-unbound"))
        for kw, needle in rows:
            with self.subTest(which=sorted(kw)[0]):
                proc, out = self.regrade(self.capture(**kw))
                self.assertRefused(proc, out, needle)

    def test_a6_a_member_named_twice_is_refused_not_read_as_its_last_value(self) -> None:
        rows = (({"receipt_bytes": lambda r: json.dumps(r).replace('"lookFlavorReported": "film"',
                                                                   '"lookFlavorReported": "cinematic", "lookFlavorReported": "film"').encode("utf-8")},
                 "capture-receipt-unreadable"),
                ({"result_bytes": b'{"visualQuality": {"lookAssist": {"presetGrade": "film-v3", "presetGrade": "none"}}}'},
                 "capture-grade-unbound"))
        for kw, needle in rows:
            with self.subTest(which=sorted(kw)[0]):
                proc, out = self.regrade(self.capture(**kw))
                self.assertRefused(proc, out, needle, "twice")

    def test_a4_a_stage_tag_repeated_anywhere_in_the_look_receipt_is_unbound(self) -> None:
        spec = importlib.util.spec_from_file_location("lfd_marxml", TOOL)
        module = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(module)
        flat = b'<receipt version="4">\n<agx>0</agx>\n<lutEnabled>0</lutEnabled>\n<filterEnabled>0</filterEnabled>\n</receipt>'
        self.assertEqual([module._marxml_stage(flat, t) for t in ("agx", "lutEnabled", "filterEnabled")], [False, False, False])
        for tag in ("agx", "lutEnabled", "filterEnabled"):
            with self.subTest(tag=tag):
                nested = flat.replace(b"</receipt>", f"<extension><{tag}>1</{tag}></extension>\n</receipt>".encode("ascii"))
                self.assertIsNone(module._marxml_stage(nested, tag))
                self.assertIsNone(module._marxml_stage(flat.replace(b"</receipt>", f"<{tag}>1</{tag}>\n</receipt>".encode("ascii")), tag))
        committed = (ROOT / "tools" / "profiling" / "dual-venue" / "look-receipts" / "agx-off.marxml").read_bytes()
        self.assertEqual([module._marxml_stage(committed, t) for t in ("agx", "lutEnabled", "filterEnabled")], [False, False, False])

    def test_p2_a1_a_result_whose_app_flavor_contradicts_the_receipt_is_ambiguous(self) -> None:
        # adversary r1 pass 2 A1: the hashed result.json's own visual_state flavor must be the receipt's
        for where in ("log", "visualQuality"):
            with self.subTest(where=where):
                doc = {"visualQuality": {"lookAssist": {"presetGrade": "none"}}}
                doc.setdefault(where, {})["visualState"] = {"look_assist_enabled": 1, "look_assist_flavor": "cinematic"}
                proc, out = self.regrade(self.capture(result_bytes=json.dumps(doc).encode("utf-8")))
                self.assertRefused(proc, out, "capture-tone-ambiguous", "look_assist_flavor='cinematic'")

    def test_p2_a3_a_compose_listing_other_than_the_bound_manifest_is_refused(self) -> None:
        # adversary r1 pass 2 A3: the in-memory listing the compose reads must be the manifest validity was decided on
        spec = importlib.util.spec_from_file_location("lfd_frames", TOOL)
        module = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(module)

        class Staged:
            def __init__(self, listed, blobs):
                self.listed, self.blobs = listed, blobs

            def read(self, name):
                return self.blobs[name]
        bound = {"frame-00.png": "a" * 64, "frame-00.json": "b" * 64}
        with self.assertRaises(module.Refusal) as caught:
            module.verify_bound_frames(Staged(dict(bound, **{"frame-00.png": "c" * 64}), {}), bound)
        self.assertEqual(caught.exception.code, 18)
        self.assertIn("capture-frames-unbound", str(caught.exception))
        # the same listing passes, and a sidecar naming a member twice does not
        module.verify_bound_frames(Staged(dict(bound), {"frame-00.png": b"x", "frame-00.json": b'{"index": 0}'}), bound)
        with self.assertRaises(module.Refusal):
            module.verify_bound_frames(Staged(dict(bound), {"frame-00.png": b"x", "frame-00.json": b'{"index": 0, "index": 1}'}), bound)

    def test_green_a_film_tone_ungraded_agx_off_capture_is_valid_and_reaches_the_table_read(self) -> None:
        # GREEN: every field bound and right, so validity passes and the run goes on to read the (missing) tables: 19, not 18.
        state = {"agx": True, "lut": False, "filter": False, "source": "a stale state file"}
        proc, out = self.regrade(self.capture(), state)
        self.assertEqual(proc.returncode, 19, proc.stdout + proc.stderr)
        self.assertIn("REGRADE_STATE_DISAGREES agx: state file says True, the capture's receipt says False", proc.stderr)
        self.assertNotIn("REGRADE_INVALID", proc.stderr)


def load_tool_module(name: str):
    spec = importlib.util.spec_from_file_location(name, TOOL)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def tiny_png(seed: int = 0) -> bytes:
    """A real 1x1 RGB PNG without PIL (signature, IHDR, IDAT, IEND), so the frame checks run on every host."""
    import zlib

    def chunk(kind: bytes, body: bytes) -> bytes:
        return struct.pack(">I", len(body)) + kind + body + struct.pack(">I", zlib.crc32(kind + body) & 0xFFFFFFFF)
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", 1, 1, 8, 2, 0, 0, 0))
            + chunk(b"IDAT", zlib.compress(bytes([0, seed % 256, 40, 50]))) + chunk(b"IEND", b""))


def pure_identity_table() -> bytes:
    """The identity tables without numpy (Y R G B, uint16 little-endian), so a refusal after the table read is reachable on every host."""
    return struct.pack("<65536H", *range(65536)) * 4


class CaptureBoundR2Tests(FlavorRegradeHarness):
    """LOOK-REGRADE-CAPTURE-BOUND-STATE-1 r2: one RED row per adversary pass-3 finding (adversary-88f5ac0f.json), each on the exact input the
    finding names; at 88f5ac0f every end-to-end row is valid (19 at the missing tables) or an untyped failure, and here it is REGRADE_INVALID (18)."""
    capture = CaptureBoundRegradeTests.capture
    assertRefused = CaptureBoundRegradeTests.assertRefused
    regrade = CaptureBoundRegradeTests.regrade

    def test_r2_a1_a_result_that_does_not_bind_the_applied_look_receipt_is_refused(self) -> None:
        def zero_launch(d):
            d["inputBindings"]["receipt"]["sha256"] = "0" * 64

        def zero_inputs(d):
            d["evidence"] = {"inputs": {"receipt": {"sha256": "0" * 64}}}

        def null_inputs(d):
            d["evidence"] = {"inputs": {"receipt": None}}

        def no_receipt(d):
            d["log"]["visualState"]["receipt_supplied"] = 0

        def null_launch(d):
            d["inputBindings"]["receipt"] = None
        for edit, needle in ((zero_launch, "inputBindings.receipt"), (zero_inputs, "evidence.inputs.receipt"), (null_inputs, "evidence.inputs.receipt"),
                             (no_receipt, "receipt_supplied is not 1"), (null_launch, "inputBindings.receipt")):
            with self.subTest(edit=edit.__name__):
                proc, out = self.regrade(self.capture(result_edit=edit))
                self.assertRefused(proc, out, "capture-look-receipt-unbound", needle, "capture-agx-unbound")

    def test_r2_a2_a_result_whose_raw_apply_or_visual_state_contradicts_the_projection_is_refused(self) -> None:
        def graded_raw(d):
            d["log"]["lookAssistApply"]["grade"] = "film-v3"

        def disabled(d):
            d["log"]["visualState"]["look_assist_enabled"] = 0

        def bool_enabled(d):
            d["log"]["visualState"]["look_assist_enabled"] = True

        def raw_cinematic(d):
            d["log"]["lookAssistApply"]["flavor"] = "cinematic"

        def no_apply(d):
            del d["log"]["lookAssistApply"]
        for edit, needle in ((graded_raw, "grade='film-v3' is not visualQuality.lookAssist.presetGrade='none'"),
                             (disabled, "look_assist_enabled=0"), (bool_enabled, "look_assist_enabled=True"),
                             (raw_cinematic, "log.lookAssistApply does not name the flavor 'film'"), (no_apply, "log.lookAssistApply")):
            with self.subTest(edit=edit.__name__):
                proc, out = self.regrade(self.capture(result_edit=edit))
                self.assertRefused(proc, out, "capture-grade-unbound", needle)

    def test_r2_a3_a_receipt_that_is_not_production_signal_evidence_is_refused(self) -> None:
        def set_(path, value):
            def edit(r):
                node = r
                for k in path[:-1]:
                    node = node[k]
                node[path[-1]] = value
            edit.__name__ = ".".join(path) + "=" + repr(value)
            return edit
        for edit, needle in ((set_(("schema",), "unrelated"), "schema='unrelated'"),
                             (set_(("admission", "mode"), "offline-test"), "admission.mode='offline-test'"),
                             (set_(("outcome",), "NO_SIGNAL"), "outcome='NO_SIGNAL'"),
                             (set_(("subject", "clipId"), "different-clip"), "subject.clipId='different-clip'")):
            with self.subTest(edit=edit.__name__):
                proc, out = self.regrade(self.capture(receipt_edit=edit))
                self.assertRefused(proc, out, "capture-receipt-not-evidence", needle)
                self.assertNotIn("capture-tone", proc.stderr)
        # a well-formed clip id that is not the committed spec's clip, and a summary naming another clip
        proc, out = self.regrade(self.capture(receipt_edit=set_(("subject", "clipId"), "M16-9999")))
        self.assertRefused(proc, out, "capture-look-receipt-unbound", "another leg, card or clip")
        proc, out = self.regrade(self.capture(summary={"clipId": "M16-9999"}))
        self.assertRefused(proc, out, "capture-identity-mismatch")

    def test_r2_a4_a_tree_id_as_the_admission_head_is_refused(self) -> None:
        proc, out = self.regrade(self.capture(commit=head_commit("HEAD^{tree}")))
        self.assertRefused(proc, out, "capture-look-receipt-unbound", "is not a commit object")

    def test_r2_a5_a6_only_the_canonical_look_receipt_shape_the_app_reads_identically_is_read(self) -> None:
        module = load_tool_module("lfd_r2_marxml")
        tags = ("agx", "lutEnabled", "filterEnabled")
        committed = (ROOT / "tools" / "profiling" / "dual-venue" / "look-receipts" / "agx-off.marxml").read_bytes()
        self.assertEqual([module._marxml_stage(committed, t) for t in tags], [False, False, False])
        compact = b'<receipt version="4"><lookAssistEnabled>1</lookAssistEnabled><agx>0</agx><lutEnabled>0</lutEnabled><filterEnabled>0</filterEnabled></receipt>'
        namespaced = (b'<receipt version="4" xmlns:x="urn:test">\n<agx>0</agx>\n<x:agx>1</x:agx>\n<lutEnabled>0</lutEnabled>\n'
                      b'<filterEnabled>0</filterEnabled>\n</receipt>')
        other_root = committed.replace(b"<receipt", b"<other").replace(b"</receipt>", b"</other>")
        unknown_first = committed.replace(b"<agx>", b"<exposure>0</exposure>\n  <agx>")
        flavor_leaf = committed.replace(b"<agx>", b"<lookAssistFlavor>film</lookAssistFlavor>\n  <agx>")
        spaced = committed.replace(b"<agx>0</agx>", b"<agx> 0 </agx>")
        commented = committed.replace(b"<agx>", b"<!-- c -->\n  <agx>")
        attributed = committed.replace(b"<agx>", b'<agx on="1">')
        unknown_encoding = committed.replace(b'encoding="UTF-8"', b'encoding="x-unknown"')
        for name, data in (("compact", compact), ("namespaced", namespaced), ("other_root", other_root), ("unknown_first", unknown_first),
                           ("flavor_leaf", flavor_leaf), ("commented", commented), ("attributed", attributed),
                           ("unknown_encoding", unknown_encoding)):
            with self.subTest(shape=name):
                self.assertIsNotNone(module._marxml_canonical(data))
                self.assertIsNone(module._marxml_stage(data, "agx"))
        # canonical, but " 0 " is not the exact text the app's toInt() is proven to read as 0
        self.assertIsNone(module._marxml_stage(spaced, "agx"))

    def test_r2_a7_a_non_finite_number_in_any_evidence_json_is_refused(self) -> None:
        module = load_tool_module("lfd_r2_json")
        for text in (b'{"unused": NaN}', b'{"unused": Infinity}', b'{"unused": -Infinity}', b'[NaN]'):
            with self.subTest(text=text):
                with self.assertRaises(module.CaptureUnbound):
                    module.strict_json(text, "x")
        rows = (({"receipt_bytes": lambda r: (json.dumps(r)[:-1] + ', "unused": NaN}').encode("utf-8")}, "capture-receipt-unreadable"),
                ({"summary": {"unused": float("inf")}}, "capture-summary-unbound"),
                ({"result_edit": lambda d: d.update(unused=float("inf"))}, "capture-grade-unbound"))
        for kw, needle in rows:
            with self.subTest(which=sorted(kw)[0]):
                proc, out = self.regrade(self.capture(**kw))
                self.assertRefused(proc, out, needle, "non-finite")

    def test_r2_a8_a9_a10_every_bound_frame_failure_is_capture_frames_unbound(self) -> None:
        module = load_tool_module("lfd_r2_frames")
        png = tiny_png()
        good = {"frame-00.png": png, "frame-00.json": json.dumps({"index": 0, "saved": True, "display_frame": 30}).encode(),
                "frame-01.png": tiny_png(7), "frame-01.json": json.dumps({"index": 1, "saved": True, "display_frame": 70,
                                                                          "look_assist_enabled": True}).encode()}
        deep = ("[" * 100000 + "0" + "]" * 100000).encode()
        rows = {
            "duplicate_index": dict(good, **{"frame-01.json": b'{"index": 0, "saved": true, "display_frame": 70}'}),
            "array_sidecar": dict(good, **{"frame-01.json": b"[]"}),
            "string_saved": dict(good, **{"frame-01.json": b'{"index": 1, "saved": "false"}'}),
            "list_index": dict(good, **{"frame-01.json": b'{"index": [], "saved": true}'}),
            "bool_index": dict(good, **{"frame-01.json": b'{"index": true, "saved": true}'}),
            "bool_display_frame": dict(good, **{"frame-01.json": b'{"index": 1, "saved": true, "display_frame": true}'}),
            "other_path": dict(good, **{"frame-01.json": b'{"index": 1, "saved": true, "path": "frame-00.png"}'}),
            "deep_sidecar": dict(good, **{"frame-01.json": deep}),
            "nan_sidecar": dict(good, **{"frame-01.json": b'{"index": 1, "saved": true, "display_frame": NaN}'}),
            "zero_byte_png": dict(good, **{"frame-00.png": b""}),
            "jpeg_as_png": dict(good, **{"frame-00.png": b"\xff\xd8\xff\xe0\x00\x10JFIF\x00"}),
            "no_saved_frame": {"frame-00.png": png, "frame-00.json": b'{"index": 0, "saved": false}'},
            # pass 4: A4 a frame captured with Look Assist off; A5 a signature-only PNG no saved sidecar names, and an unsaved frame's PNG;
            # A11 a sidecar with a byte-order mark; A14 an index no tile file name can carry
            "look_assist_off": dict(good, **{"frame-01.json": b'{"index": 1, "saved": true, "look_assist_enabled": false}'}),
            "look_assist_zero": dict(good, **{"frame-01.json": b'{"index": 1, "saved": true, "look_assist_enabled": 0}'}),
            "signature_only_orphan": dict(good, **{"frame-02.png": b"\x89PNG\r\n\x1a\n"}),
            "unsaved_png": dict(good, **{"frame-02.png": tiny_png(9), "frame-02.json": b'{"index": 2, "saved": false}'}),
            "bom_sidecar": dict(good, **{"frame-01.json": b'\xef\xbb\xbf{"index": 1, "saved": true}'}),
            "huge_index": dict(good, **{"frame-01.json": ('{"index": ' + "9" * 300 + ', "saved": true}').encode()}),
            "negative_index": dict(good, **{"frame-01.json": b'{"index": -1, "saved": true}'}),
            "overflow_float": dict(good, **{"frame-01.json": b'{"index": 1, "saved": true, "elapsed_ms": 1e400}'}),
        }
        self.assertEqual(module.verify_capture_frames(self.write_frames("ok", good), self.bound_of(good)), [0, 1])
        for name, files in rows.items():
            with self.subTest(row=name):
                with self.assertRaises(module.Refusal) as caught:
                    module.verify_capture_frames(self.write_frames(name, files), self.bound_of(files))
                self.assertEqual(caught.exception.code, 18)
                self.assertIn("capture-frames-unbound", str(caught.exception))
        # a sidecar the manifest lists but staging lacks, a changed byte, an extra staged file
        for name, drop, change, extra in (("missing", "frame-01.json", None, None), ("changed", None, "frame-01.json", None),
                                          ("extra", None, None, "frame-02.png")):
            with self.subTest(row=name):
                d = self.write_frames(name, good)
                if drop:
                    (d / drop).unlink()
                if change:
                    (d / change).write_bytes((d / change).read_bytes() + b" ")
                if extra:
                    (d / extra).write_bytes(png)
                with self.assertRaises(module.Refusal) as caught:
                    module.verify_capture_frames(d, self.bound_of(good))
                self.assertEqual(caught.exception.code, 18)

    # ---- r2 pass 4 (adversary-17928077.json) ----
    @unittest.skipIf(shutil.which("pwsh") is None, "the dual-venue validator runs under pwsh")
    def test_p4_a1_a2_a_receipt_the_dual_venue_validator_does_not_pass_is_not_evidence(self) -> None:
        # A2's input: a production PASS receipt with no consent / venue-table admission and no full evidence set. The REAL validator
        # (Test-DvReceiptValid via regrade-receipt-verdict.ps1) re-derives admission, evidence, clip / venue / build and the outcome, and
        # refuses it; at 17928077 the same receipt reached the table read (valid).
        proc, out = self.run_regrade({0: None}, None, None, capture=self.capture(), verdict=None)
        self.assertRefused(proc, out, "capture-receipt-not-evidence", "Test-DvReceiptValid status='INVALID'")

    def test_p4_a2_only_an_advisory_verdict_on_the_pinned_bytes_is_evidence(self) -> None:
        for status in ("INVALID", "INCOMPLETE", "VERIFIED_OFFLINE_TEST", "NO_SIGNAL", "ERROR"):
            with self.subTest(status=status):
                proc, out = self.run_regrade({0: None}, None, None, capture=self.capture(), verdict=status)
                self.assertRefused(proc, out, "capture-receipt-not-evidence", f"status={status!r}")
        module = load_tool_module("lfd_p4_verdict")
        verdict = module.runner_receipt_verdict(self.tmp / "absent-receipt.json", self.tmp / "not-a-repo")
        self.assertEqual(verdict["status"], "ERROR")

    def test_p4_a3_a_literal_trace_line_or_run_log_that_contradicts_the_parsed_record_is_refused(self) -> None:
        def raw_graded(d):
            d["log"]["raw"]["lookAssistApply"] += " grade=film-v3"

        def raw_disabled(d):
            d["log"]["raw"]["visualState"] = d["log"]["raw"]["visualState"].replace("look_assist_enabled=1", "look_assist_enabled=0")

        def raw_absent(d):
            del d["log"]["raw"]
        for edit, needle in ((raw_graded, "log.raw.lookAssistApply says grade='film-v3'"),
                             (raw_disabled, "log.raw.visualState says look_assist_enabled='0'"), (raw_absent, "log.raw.lookAssistApply")):
            with self.subTest(edit=edit.__name__):
                proc, out = self.regrade(self.capture(result_edit=edit))
                self.assertRefused(proc, out, "capture-grade-unbound", needle)
        later = ("2026-12-04T20:00:01Z INTERACTION_TRACE event=look_assist.apply.result analysis=raw flavor=film\n"
                 "2026-12-04T20:00:02Z INTERACTION_TRACE event=gui_smoke.visual_state look_assist_enabled=1 receipt_supplied=1 look_assist_flavor=film\n"
                 "2026-12-04T20:00:03Z INTERACTION_TRACE event=look_assist.apply.result analysis=raw flavor=film grade=film-v3\n")
        proc, out = self.regrade(self.capture(log_text=later))
        self.assertRefused(proc, out, "capture-grade-unbound", "the hashed run log's last look_assist.apply.result line")

    def test_p4_a6_an_overflowing_number_is_non_finite_and_a_state_annotation_never_vetoes(self) -> None:
        proc, out = self.regrade(self.capture(receipt_bytes=lambda r: (json.dumps(r)[:-1] + ', "unused": 1e400}').encode("utf-8")))
        self.assertRefused(proc, out, "capture-receipt-unreadable", "non-finite")
        self.runs += 1
        state = self.tmp / f"state-overflow-{self.runs}.json"
        state.write_bytes(b'{"agx": 1e400}')
        proc, out = self.run_regrade({0: None}, None, None, state=None, capture=self.capture(), extra=("--cinematic-state", str(state)))
        self.assertEqual(proc.returncode, 19, proc.stdout + proc.stderr)
        self.assertIn("REGRADE_STATE_DISAGREES the state file", proc.stderr)
        self.assertIn("non-finite", proc.stderr)

    def test_p4_a7_a8_git_reads_disable_replace_refs_traces_and_lazy_fetch(self) -> None:
        module = load_tool_module("lfd_p4_git")
        env = module._git_env()
        for k, v in (("GIT_TRACE", "0"), ("GIT_TRACE2", "0"), ("GIT_TRACE2_EVENT", "0"), ("GIT_TRACE2_PERF", "0"), ("GIT_NO_LAZY_FETCH", "1")):
            self.assertEqual(env.get(k), v, k)
        seen = []
        real = subprocess.run

        def spy(cmd, *a, **kw):
            seen.append(list(cmd))
            return real(cmd, *a, **kw)
        subprocess.run = spy
        try:
            module._git(ROOT, "rev-parse", "HEAD")
        finally:
            subprocess.run = real
        self.assertEqual(seen[0][:2], ["git", "--no-replace-objects"])

    def test_p4_a9_a_valid_run_with_an_unbound_film_side_is_refused(self) -> None:
        proc, out = self.run_regrade({0: None}, None, None, capture=self.capture(), film={0: None})
        self.assertRefused(proc, out, "film-side-unbound")

    def test_p4_a11_a_staged_listing_with_a_byte_order_mark_is_unbound(self) -> None:
        make = self.capture()

        def bom(listed):
            made = make(listed)
            listed.write_bytes(b"\xef\xbb\xbf" + listed.read_bytes())
            return made
        proc, out = self.regrade(bom)
        self.assertRefused(proc, out, "capture-frames-unbound", "byte-order mark")

    def write_frames(self, name, files):
        d = self.tmp / f"frames-{name}-{self.runs}"
        self.runs += 1
        d.mkdir(parents=True)
        for n, data in files.items():
            (d / n).write_bytes(data)
        return d

    @staticmethod
    def bound_of(files):
        return {n: hashlib.sha256(data).hexdigest() for n, data in files.items()}

    def test_r2_a10_a_non_png_bound_frame_end_to_end_is_capture_frames_unbound_before_imaging(self) -> None:
        # the staged frame is placeholder bytes (no PNG signature); with readable tables the run reaches the frame check: 18, not a traceback
        table = pure_identity_table()
        proc, out = self.run_regrade({0: None}, table, table, capture=self.capture())
        self.assertRefused(proc, out, "capture-frames-unbound", "not a PNG")

    def test_r2_a11_labels_other_than_the_captures_own_are_refused(self) -> None:
        for flag, value in (("--cinematic-receipt-id", "other-run"), ("--clip-id", "other-clip"), ("--venue", "other-venue"),
                            ("--build-sha", "000000000000")):
            with self.subTest(flag=flag):
                proc, out = self.run_regrade({0: None}, None, None, capture=self.capture(), extra=(flag, value))
                self.assertRefused(proc, out, "capture-label-mismatch", flag)
        module = load_tool_module("lfd_r2_labels")
        lines, cols = module.regrade_header(True, [], {"clip_id": "M16-1243"}, {"tone": "film"}, "", False)
        self.assertTrue(all("Cinematic" not in c and "CINEMATIC" not in c for c in cols), cols)
        self.assertIn("FILM-TONE", cols[0])

    def test_r2_a12_the_state_file_is_compared_by_type_and_grade_and_never_hides_the_captures_verdict(self) -> None:
        state = {"agx": 0, "lut": 0.0, "filter": False, "grade": "film-v3"}
        proc, out = self.regrade(self.capture(), state)
        self.assertEqual(proc.returncode, 19, proc.stdout + proc.stderr)
        for field in ("agx: state file says 0", "lut: state file says 0.0", "grade: state file says 'film-v3'"):
            self.assertIn("REGRADE_STATE_DISAGREES " + field, proc.stderr)
        self.assertNotIn("REGRADE_STATE_DISAGREES filter", proc.stderr)
        proc, out = self.run_regrade({0: None}, None, None, state=[])
        self.assertRefused(proc, out, FILM_UNBOUND)
        self.assertIn("is not a JSON object", proc.stderr)

    def test_r2_a13_the_invalid_banner_leads_the_header_and_labels_are_bounded(self) -> None:
        module = load_tool_module("lfd_r2_banner")
        lines, _ = module.regrade_header(False, ["illustrative"], {"clip_id": "W" * 4096, "venue": "V" * 4096}, {}, "F" * 4096, True)
        self.assertTrue(lines[0].startswith("ILLUSTRATIVE ONLY, NOT EVIDENCE"), lines[0][:80])
        self.assertTrue(all("W" * 65 not in ln and "V" * 65 not in ln and "F" * 65 not in ln for ln in lines))
        valid_lines, _ = module.regrade_header(True, [], {"clip_id": "M16-1243"}, {"tone": "film"}, "", False)
        self.assertFalse(any("ILLUSTRATIVE" in ln for ln in valid_lines))

    def test_r2_a16_git_reads_ignore_an_inherited_git_environment(self) -> None:
        module = load_tool_module("lfd_r2_git")
        spec_bytes = (LEGS / FILM_AGXOFF_LEG).read_bytes()
        want = hashlib.sha256(spec_bytes.replace(b"\r\n", b"\n")).hexdigest()
        trace = self.tmp / "trace-target.json"
        trace.write_bytes(b"{}")
        saved = {k: os.environ.get(k) for k in ("GIT_DIR", "GIT_TRACE")}
        try:
            os.environ["GIT_DIR"] = str(self.tmp / "not-a-repo")
            os.environ["GIT_TRACE"] = str(trace)
            self.assertNotIn("GIT_DIR", module._git_env())
            spec, path = module.committed_leg_spec(ROOT, head_commit(), want)
        finally:
            for k, v in saved.items():
                if v is None:
                    os.environ.pop(k, None)
                else:
                    os.environ[k] = v
        self.assertEqual(spec["legId"], "m16-1243-look-scale2-film-agxoff")
        self.assertEqual(trace.read_bytes(), b"{}")


@requires_imaging
class FlavorRegradeComposeTests(FlavorRegradeHarness):
    def test_identity_tables_reproduce_the_cinematic_capture_byte_for_byte(self) -> None:
        import numpy as np
        from PIL import Image
        cin = {0: tile(80), 1: tile(81, letterbox=4)}
        proc, out = self.run_regrade(cin, identity_tables(), identity_tables(), extra=ILLUSTRATIVE)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertIn("LOOK_FLAVOR_REGRADE_OK", proc.stdout)
        self.assertIn("valid=false", proc.stdout)
        for i, arr in cin.items():
            for v in ("v1", "v2"):
                with Image.open(out / f"regrade-{v}-{i:02d}.png") as im:
                    self.assertTrue(np.array_equal(np.asarray(im.convert("RGB")), arr), f"{v} tile {i}")
        m = json.loads((out / "regrade-metrics.json").read_text(encoding="utf-8"))
        # AgX, LUT and filter all off: the ONLY reason left is the Film binding (LOOK-ASSIST-FLAVOR-DISTINCT-1 r5), so never valid
        self.assertIs(m["valid"], False)
        self.assertEqual(len(m["invalidReasons"]), 1)
        self.assertTrue(m["invalidReasons"][0].startswith(FILM_UNBOUND), m["invalidReasons"])
        for t in m["tiles"]:
            self.assertEqual((t["MAD"]["v1"], t["MAD"]["v2"]), (0.0, 0.0))
            self.assertEqual((t["dS"]["v1"], t["dS"]["v2"]), (0.0, 0.0))

    def test_known_tables_give_the_independently_computed_regrade_and_metrics(self) -> None:
        import numpy as np
        from PIL import Image
        cin = {0: tile(82), 1: tile(83, letterbox=3)}
        film = {i: graded(a) for i, a in cin.items()}
        v1 = known_tables(lift=300, split=900)
        v2 = known_tables(lift=1300, split=2300)
        proc, out = self.run_regrade(cin, v1, v2, film=film, frames={"cinematic": {0: 30, 1: 70}, "film": {0: 34, 1: 99}}, extra=ILLUSTRATIVE)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        m = json.loads((out / "regrade-metrics.json").read_text(encoding="utf-8"))
        self.assertIs(m["valid"], False)
        with Image.open(out / "regrade-cinematic-v1-v2.png") as sheet:
            self.assertEqual(sheet.size, (3840, 220 + 2 * (44 + round(1280 * H / W))))
        ds = {"v1": [], "v2": []}
        for t, i in zip(m["tiles"], (0, 1)):
            keep = ~(independent_luma(cin[i]).max(axis=1) <= 2.0)
            expected = {"v1": independent_regrade(cin[i], v1), "v2": independent_regrade(cin[i], v2)}
            s_c, ga_c = independent_split_and_green(cin[i][keep])
            for v in ("v1", "v2"):
                with Image.open(out / f"regrade-{v}-{i:02d}.png") as im:
                    self.assertTrue(np.array_equal(np.asarray(im.convert("RGB")), expected[v]), f"{v} tile {i} pixels")
                s_v, ga_v = independent_split_and_green(expected[v][keep])
                self.assertAlmostEqual(t[v]["S"], s_v, delta=1e-6, msg=f"S {v}")
                self.assertAlmostEqual(t[v]["GA"], ga_v, delta=1e-6, msg=f"GA {v}")
                self.assertAlmostEqual(t["dS"][v], s_v - s_c, delta=1e-6)
                self.assertAlmostEqual(t["MAD"][v], independent_mad(expected[v][keep], cin[i][keep]), delta=1e-6)
                ds[v].append(s_v - s_c)
            self.assertAlmostEqual(t["film"]["MAD_v2_vs_film"], independent_mad(expected["v2"][keep], film[i][keep]), delta=1e-6)
        self.assertEqual([t["film"]["frame_matched"] for t in m["tiles"]], [True, False])
        self.assertAlmostEqual(m["dSRatioV2OverV1"], float(np.mean(ds["v2"]) / np.mean(ds["v1"])), delta=1e-6)
        # the known v2 table is the stronger split, as built
        self.assertGreater(m["means"]["dS"]["v2"], m["means"]["dS"]["v1"])

    def test_illustrative_composes_an_invalid_regrade_marked_invalid(self) -> None:
        cin = {0: tile(84)}
        proc, out = self.run_regrade(cin, identity_tables(), identity_tables(), state=dict(STATE_OFF, agx=True), extra=("--illustrative",))
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertIn("valid=false", proc.stdout)
        m = json.loads((out / "regrade-metrics.json").read_text(encoding="utf-8"))
        self.assertIs(m["valid"], False)
        # LOOK-REGRADE-CAPTURE-BOUND-STATE-1: the state file's agx=True is an annotation; with no capture receipt nothing is bound
        self.assertTrue(any(r.startswith(FILM_UNBOUND) for r in m["invalidReasons"]), m["invalidReasons"])
        self.assertEqual(m["state"]["stateFile"]["agx"], True)
        self.assertIsNone(m["state"]["agx"])

    def test_green_a_capture_bound_film_capture_composes_valid_true(self) -> None:
        # LOOK-REGRADE-CAPTURE-BOUND-STATE-1: with the capture's receipt binding tone=film, grade=none and AgX/LUT/filter off (the
        # committed agx-off look receipt), Film regrade validity is re-enabled: no --illustrative, valid=true everywhere.
        self.runs += 1
        root, made = self.tmp / f"capture{self.runs}", []
        proc, out = self.run_regrade({0: tile(86)}, identity_tables(), identity_tables(), state=None,
                                     capture=lambda listed: made.append(write_capture(root, listed)) or made[0])
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertIn("valid=true", proc.stdout)
        m = json.loads((out / "regrade-metrics.json").read_text(encoding="utf-8"))
        self.assertIs(m["valid"], True)
        self.assertEqual(m["invalidReasons"], [])
        self.assertEqual(m["stateDisagreements"], [])
        self.assertEqual((m["state"]["tone"], m["state"]["grade"], m["state"]["agx"], m["state"]["lut"], m["state"]["filter"]),
                         ("film", "none", False, False, False))
        self.assertEqual(m["state"]["receipt"]["sha256"], made[0][1])
        # r2 A11: the metrics name the capture's own receipt, clip, venue and build (the summary's sourceCommit, 12 hex)
        self.assertEqual((m["receiptIds"]["cinematic"], m["clipId"], m["venue"], m["buildSha12"]),
                         ("r-cinematic", "M16-1243", "bachelor", "0123456789ab"))

    def test_p2_a2_a4_a_bound_manifest_frame_missing_or_a_sidecar_naming_a_member_twice_is_refused(self) -> None:
        # adversary r1 pass 2 A2 (a manifest frame the staging directory lacks) and A4 (a hash-listed sidecar with display_frame twice)
        def missing_pair(listed):
            doc = json.loads(listed.read_text(encoding="utf-8"))
            doc["files"] += [{"name": "frame-01.png", "sha256": "1" * 64}, {"name": "frame-01.json", "sha256": "2" * 64}]
            listed.write_text(json.dumps(doc), encoding="utf-8")
            return write_capture(root, listed)

        def duplicate_member(listed):
            sidecar = listed.parent / "cinematic" / "frame-00.json"
            sidecar.write_bytes(sidecar.read_bytes().replace(b'"display_frame": 30', b'"display_frame": 30, "display_frame": 70'))
            doc = json.loads(listed.read_text(encoding="utf-8"))
            for e in doc["files"]:
                if e["name"] == "frame-00.json":
                    e["sha256"] = hashlib.sha256(sidecar.read_bytes()).hexdigest()
            listed.write_text(json.dumps(doc), encoding="utf-8")
            return write_capture(root, listed)
        for name, make in (("missing", missing_pair), ("duplicate", duplicate_member)):
            with self.subTest(name=name):
                self.runs += 1
                root = self.tmp / f"capture{self.runs}"
                proc, out = self.run_regrade({0: tile(86)}, identity_tables(), identity_tables(), state=None, capture=make)
                self.assertEqual(proc.returncode, 18, proc.stdout + proc.stderr)
                self.assertIn("capture-frames-unbound", proc.stderr)
                self.assertNotIn("Traceback", proc.stderr)
                self.assertFalse((out / "regrade-metrics.json").exists())

    def test_r2_a8_two_bound_sidecars_naming_one_index_are_refused_not_composed(self) -> None:
        # adversary r1 pass 3 A8, end to end: at 88f5ac0f this composed valid=true from frame-01 alone (frame-00 silently dropped)
        def same_index(listed):
            sidecar = listed.parent / "cinematic" / "frame-01.json"
            sidecar.write_bytes(sidecar.read_bytes().replace(b'"index": 1', b'"index": 0'))
            doc = json.loads(listed.read_text(encoding="utf-8"))
            for e in doc["files"]:
                if e["name"] == "frame-01.json":
                    e["sha256"] = hashlib.sha256(sidecar.read_bytes()).hexdigest()
            listed.write_text(json.dumps(doc), encoding="utf-8")
            return write_capture(root, listed)
        self.runs += 1
        root = self.tmp / f"capture{self.runs}"
        proc, out = self.run_regrade({0: tile(86), 1: tile(87)}, identity_tables(), identity_tables(), state=None, capture=same_index)
        self.assertEqual(proc.returncode, 18, proc.stdout + proc.stderr)
        self.assertIn("capture-frames-unbound", proc.stderr)
        self.assertIn("both name index 0", proc.stderr)
        self.assertFalse((out / "regrade-metrics.json").exists())

    def test_a7_illustrative_on_a_bound_capture_is_still_marked_invalid(self) -> None:
        # adversary A7 (r1): --illustrative is an eyeball strip, never evidence, even when the capture binds a valid state
        self.runs += 1
        root = self.tmp / f"capture{self.runs}"
        proc, out = self.run_regrade({0: tile(86)}, identity_tables(), identity_tables(), state=None,
                                     capture=lambda listed: write_capture(root, listed), extra=("--illustrative",))
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertIn("valid=false", proc.stdout)
        m = json.loads((out / "regrade-metrics.json").read_text(encoding="utf-8"))
        self.assertIs(m["valid"], False)
        self.assertEqual(len(m["invalidReasons"]), 1)
        self.assertTrue(m["invalidReasons"][0].startswith("illustrative"), m["invalidReasons"])

    def test_a_regrade_into_an_occupied_out_dir_is_refused(self) -> None:
        shared = self.tmp / "occupied" / ".claude-state" / "regrade"
        shared.mkdir(parents=True)
        (shared / "regrade-metrics.json").write_bytes(b"earlier evidence")
        proc, out = self.run_regrade({0: tile(85)}, identity_tables(), identity_tables(), out_dir=shared, extra=ILLUSTRATIVE)
        self.assertEqual(proc.returncode, 16, proc.stdout + proc.stderr)
        self.assertEqual(sorted(p.name for p in out.iterdir()), ["regrade-metrics.json"])


# LOOK-ASSIST-WARMTH-MEASURE-1: the warm-cool (blue-amber) lean, mean((R + G) / 2 - B) on [0, 1] code values -------------------------------
def flat(rgb, rows=H):
    import numpy as np
    return np.tile(np.asarray(rgb, dtype=np.uint8), (rows, W, 1))


def constant_y_tables(dr, dg, db):
    """Y sends every code to 32768 (so a channel table applied BEFORE Y would read 0); each channel then adds a constant: every neutral input
    leaves as (32768 + dr, 32768 + dg, 32768 + db), lean ((dr + dg) / 2 - db) / 65535 exactly."""
    import numpy as np
    v = np.arange(65536)
    return table_bytes(np.full(65536, 32768), np.clip(v + dr, 0, 65535), np.clip(v + dg, 0, 65535), np.clip(v + db, 0, 65535))


def split_tables(step):
    """Identity Y, G and B; R up by `step` below mid-code and down by `step` above: the neutral lean is +step/2 in the low half, -step/2 in the
    high half, so the ramp lean is 0 and only a histogram that favours one half sees a lean."""
    import numpy as np
    v = np.arange(65536)
    return table_bytes(v, np.clip(v + np.where(v < 32768, step, -step), 0, 65535), v, v)


class WarmCoolHarness(FlavorDiffHarness):
    def run_warmcool(self, tables: dict, tiles: dict | None = None):
        self.runs += 1
        stage = self.tmp / f"warmcool{self.runs}" / ".claude-state" / "stage"
        stage.mkdir(parents=True)
        args = [sys.executable, str(TOOL), "warmcool"]
        for name, data in tables.items():
            path = stage / f"{name}.u16"
            path.write_bytes(data)
            args += ["--table", f"{name}={path}"]
        if tiles is not None:
            frames, listing = self.make_side(stage, "capture", tiles, None)
            args += ["--frames", str(frames), "--listed", str(listing)]
        return subprocess.run(args, capture_output=True, text=True, timeout=300)

    def lean_doc(self, tables: dict, tiles: dict | None = None):
        proc = self.run_warmcool(tables, tiles)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        return json.loads(proc.stdout)


class WarmCoolRefusalTests(WarmCoolHarness):
    def test_a_short_table_is_a_typed_refusal_and_no_input_is_a_usage_error(self) -> None:
        proc = self.run_warmcool({"bad": b"\0" * 100})
        self.assertEqual(proc.returncode, 19, proc.stdout + proc.stderr)
        self.assertTrue(proc.stderr.startswith("REGRADE_TABLE_INVALID"), proc.stderr)
        self.assertNotIn("Traceback", proc.stderr)
        self.assertEqual(self.run_warmcool({}).returncode, 2)


@requires_imaging
class WarmCoolMetricTests(WarmCoolHarness):
    def test_neutral_grey_is_zero_amber_is_positive_and_blue_is_negative(self) -> None:
        for rgb, expected in (((128, 128, 128), 0.0), ((150, 150, 100), 50 / 255), ((100, 100, 150), -50 / 255), ((160, 120, 100), 40 / 255)):
            with self.subTest(rgb=rgb):
                cap = self.lean_doc({}, {0: flat(rgb), 1: flat(rgb)})["capture"]
                self.assertAlmostEqual(cap["meanLean"], expected, delta=1e-12)
                self.assertEqual([t["lean"] for t in cap["tiles"]], [cap["meanLean"]] * 2)

    def test_a_table_ramp_lean_is_the_known_offset_and_y_runs_first(self) -> None:
        doc = self.lean_doc({"ident": identity_tables(), "amber": constant_y_tables(2570, 2570, -2570), "blue": constant_y_tables(-2570, -2570, 2570),
                             "redonly": constant_y_tables(1000, 0, 0)})["tables"]
        self.assertEqual(doc["ident"]["rampLean"], 0.0)
        self.assertAlmostEqual(doc["amber"]["rampLean"], 2 * 2570 / 65535, delta=1e-12)
        self.assertAlmostEqual(doc["blue"]["rampLean"], -2 * 2570 / 65535, delta=1e-12)
        self.assertAlmostEqual(doc["redonly"]["rampLean"], 500 / 65535, delta=1e-12)
        self.assertNotIn("histogramLean", doc["amber"], "no capture, no histogram")

    def test_the_histogram_lean_weights_the_neutral_curve_by_the_capture_and_dlean_is_the_regrade(self) -> None:
        import numpy as np
        tile0 = np.concatenate([flat((50, 50, 50), rows=30), flat((200, 200, 200), rows=10)])   # 3/4 of the pixels in the low half
        doc = self.lean_doc({"split": split_tables(2570)}, {0: tile0})
        t = doc["tables"]["split"]
        self.assertAlmostEqual(t["rampLean"], 0.0, delta=1e-12)
        self.assertAlmostEqual(t["histogramLean"], (0.75 - 0.25) * 1285 / 65535, delta=1e-12)
        cap = doc["capture"]
        self.assertEqual(cap["meanLean"], 0.0)
        # re-graded: 50 -> R 60, 200 -> R 190 (+-2570 / 257 = 10), so the pixel lean is +5 / 255 on 3/4 of the pixels and -5 / 255 on 1/4
        self.assertAlmostEqual(cap["meanRegradedLean"]["split"], (0.75 * 5 - 0.25 * 5) / 255, delta=1e-12)
        self.assertAlmostEqual(cap["meanDLean"]["split"], cap["meanRegradedLean"]["split"] - cap["meanLean"], delta=1e-15)

    def test_letterbox_rows_are_excluded_from_the_capture_lean(self) -> None:
        import numpy as np
        tile0 = flat((150, 150, 100))
        tile0[:4] = 0
        tile0[-4:] = 0
        cap = self.lean_doc({}, {0: tile0})["capture"]
        self.assertAlmostEqual(cap["meanLean"], 50 / 255, delta=1e-12)
        self.assertEqual(cap["tiles"][0]["rows_used"], H - 8)


# LOOK-FLAVOR-DIFF-WARMCOOL-INPUT-REFUSALS-1: a zero-sized staged tile and a malformed standalone-warmcool sidecar are typed refusals --------
# PIL can neither write nor open a zero-width or zero-height image, so the empty tile is injected the one way it can arise in the tool: read_rgb()
# returns an empty array. The wrapper below patches that one function and then runs the real main().
EMPTY_TILE_WRAPPER = """import importlib.util, sys
import numpy as np
spec = importlib.util.spec_from_file_location("lfd_empty", {tool!r})
module = importlib.util.module_from_spec(spec)
spec.loader.exec_module(module)
_real = module.read_rgb
def read_rgb(staged, sidecar, side):
    if sidecar.get("index") == {index}:
        return np.zeros(({h}, {w}, 3), dtype=np.uint8)
    return _real(staged, sidecar, side)
module.read_rgb = read_rgb
sys.exit(module.main(sys.argv[1:]))
"""


def list_dir(frames: Path, listing: Path) -> None:
    listing.write_text(json.dumps({"files": [{"name": p.name, "sha256": hashlib.sha256(p.read_bytes()).hexdigest()}
                                              for p in sorted(frames.iterdir())]}), encoding="utf-8")


@requires_imaging
class WarmCoolInputRefusalTests(FlavorRegradeHarness):
    EMPTY_SHAPES = ((0, H), (W, 0))     # (width, height) of the empty tile

    def empty_tile_tool(self, w, h, index=1) -> Path:
        path = self.tmp / f"empty-{w}x{h}-{self.runs}.py"
        path.write_text(EMPTY_TILE_WRAPPER.format(tool=str(TOOL), index=index, w=w, h=h), encoding="utf-8")
        return path

    def run_capture(self, tiles: dict, *, sidecars: dict | None = None, tool: Path = TOOL):
        """Standalone warmcool over a staged capture. `sidecars` {name: text} replaces a sidecar BEFORE the listing is hashed, so the
        listing still verifies and only the sidecar's own content is wrong."""
        self.runs += 1
        stage = self.tmp / f"capture{self.runs}" / ".claude-state" / "stage"
        frames, listing = self.make_side(stage, "capture", tiles, None)
        for name, text in (sidecars or {}).items():
            (frames / name).write_text(text, encoding="utf-8")
        list_dir(frames, listing)
        proc = subprocess.run([sys.executable, str(tool), "warmcool", "--frames", str(frames), "--listed", str(listing)],
                              capture_output=True, text=True, timeout=300)
        return proc, frames

    def test_warmcool_refuses_a_zero_sized_tile_with_a_named_token_and_no_measurement(self) -> None:
        for w, h in self.EMPTY_SHAPES:
            with self.subTest(size=f"{w}x{h}"):
                proc, _ = self.run_capture({0: tile(90), 1: tile(91)}, tool=self.empty_tile_tool(w, h))
                self.assertEqual(proc.returncode, 14, proc.stdout + proc.stderr)
                self.assertTrue(proc.stderr.startswith(f"WARMCOOL_TILE_EMPTY 1 {w}x{h}"), proc.stderr)
                self.assertNotIn("Traceback", proc.stderr)
                self.assertEqual(proc.stdout, "", "no measurement JSON, and so no NaN lean, may be printed")

    def test_warmcool_regrade_refuses_a_zero_sized_tile_with_a_named_token_and_writes_nothing(self) -> None:
        for w, h in self.EMPTY_SHAPES:
            for v3 in (False, True):
                with self.subTest(size=f"{w}x{h}", v3=v3):
                    proc, out = self.run_regrade({0: tile(92), 1: tile(93)}, identity_tables(), identity_tables(), tool=self.empty_tile_tool(w, h),
                                                 v3=identity_tables() if v3 else None, extra=ILLUSTRATIVE)
                    self.assertEqual(proc.returncode, 14, proc.stdout + proc.stderr)
                    self.assertTrue(proc.stderr.startswith(f"REGRADE_TILE_EMPTY 1 {w}x{h}"), proc.stderr)
                    self.assertNotIn("Traceback", proc.stderr)
                    self.assertFalse(out.exists() and any(out.iterdir()), "a refused regrade leaves no sheet, no tile and no metrics.json")

    def test_warmcool_refuses_a_malformed_sidecar_instead_of_measuring_the_rest(self) -> None:
        for label, text in (("truncated", '{"index": 1, "saved": tr'), ("not json", "not json at all"), ("a list", "[1, 2, 3]"), ("empty", "")):
            with self.subTest(sidecar=label):
                proc, frames = self.run_capture({0: tile(94), 1: tile(95), 2: tile(96)}, sidecars={"frame-01.json": text})
                self.assertEqual(proc.returncode, 14, proc.stdout + proc.stderr)
                self.assertTrue(proc.stderr.startswith("WARMCOOL_SIDECAR_MALFORMED " + str(frames / "frame-01.json")), proc.stderr)
                self.assertNotIn("Traceback", proc.stderr)
                self.assertEqual(proc.stdout, "", "a partial capture is never reported as the whole one")

    def test_warmcool_still_skips_a_sidecar_that_says_saved_false(self) -> None:
        unsaved = json.dumps({"index": 1, "saved": False, "path": "frame-01.png"})
        proc, _ = self.run_capture({0: tile(97), 1: tile(98), 2: tile(99)}, sidecars={"frame-01.json": unsaved})
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertEqual([t["index"] for t in json.loads(proc.stdout)["capture"]["tiles"]], [0, 2])

    def test_warmcool_shared_loader_keeps_warn_and_skip_for_its_other_callers(self) -> None:
        spec = importlib.util.spec_from_file_location("mcs_loader", ROOT / "tools" / "profiling" / "make-contact-sheet.py")
        mcs = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(mcs)
        stage = self.tmp / "loader" / ".claude-state" / "stage"
        frames, listing = self.make_side(stage, "capture", {0: tile(100), 1: tile(101)}, None)
        (frames / "frame-01.json").write_text("{broken", encoding="utf-8")
        list_dir(frames, listing)
        staged = mcs.StagedFrames(frames, mcs.load_listing(listing))
        self.assertEqual([f["index"] for f in mcs.load_staged_frames(staged)], [0])
        self.assertEqual([f["index"] for f in mcs.load_frames(frames)], [0])

    def test_warmcool_usage_says_the_lean_is_not_the_probe_scripts_r_minus_b(self) -> None:
        proc = subprocess.run([sys.executable, str(TOOL), "warmcool", "--help"], capture_output=True, text=True, timeout=60)
        text = " ".join(proc.stdout.split())
        self.assertIn("warmCool = R - B", text)
        self.assertIn("code values", text)
        self.assertIn("WARMCOOL_TILE_EMPTY", text)
        self.assertIn("WARMCOOL_SIDECAR_MALFORMED", text)


# LOOK-ASSIST-FILM-FLAVOR-3: the optional v3 column of the regrade mode, and the warm-cool guard --------------------------------------------
WARMTH_MEASURE_MERGE = "5757fc6674ac022dcc95d86b2b1a0417a72629be"   # #358: the tool as it was before this card


def independent_lean(arr):
    """mean((R + G) / 2 - B) / 255, computed independently."""
    import numpy as np
    f = arr.reshape(-1, 3).astype(np.float64) / 255.0
    return float(((f[:, 0] + f[:, 1]) / 2.0 - f[:, 2]).mean())


def merged_tool(test, tmp: Path, name: str) -> Path:
    """The look-flavor-diff.py (and its make-contact-sheet.py) as #358 merged them, written under `tmp`; skips on a shallow clone."""
    base_dir = tmp / name
    base_dir.mkdir()
    for rel in ("tools/profiling/look-flavor-diff.py", "tools/profiling/make-contact-sheet.py"):
        show = subprocess.run(["git", "-C", str(ROOT), "show", f"{WARMTH_MEASURE_MERGE}:{rel}"], capture_output=True, timeout=60)
        if show.returncode != 0:
            test.skipTest(f"base commit {WARMTH_MEASURE_MERGE[:12]} is not in this clone (shallow checkout)")
        (base_dir / Path(rel).name).write_bytes(show.stdout)
    return base_dir / "look-flavor-diff.py"


@requires_imaging
class RegradeV3Tests(FlavorRegradeHarness):
    def test_the_v3_column_gives_the_independently_computed_regrade_metrics_ratio_and_dlean(self) -> None:
        import numpy as np
        from PIL import Image
        cin = {0: tile(86), 1: tile(87, letterbox=3)}
        film = {i: graded(a) for i, a in cin.items()}
        tables = {"v1": known_tables(lift=300, split=900), "v2": known_tables(lift=1300, split=2300), "v3": known_tables(lift=1300, split=1600)}
        proc, out = self.run_regrade(cin, tables["v1"], tables["v2"], v3=tables["v3"], film=film,
                                     frames={"cinematic": {0: 30, 1: 70}, "film": {0: 30, 1: 99}}, extra=ILLUSTRATIVE)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertIn("dSv3=", proc.stdout)
        self.assertFalse((out / "regrade-cinematic-v1-v2.png").exists())
        with Image.open(out / "regrade-cinematic-v1-v2-v3.png") as sheet:
            self.assertEqual(sheet.size, (3840, 220 + 2 * (44 + round(960 * H / W))))
        m = json.loads((out / "regrade-metrics.json").read_text(encoding="utf-8"))
        self.assertEqual(m["sheet"], "regrade-cinematic-v1-v2-v3.png")
        self.assertEqual(sorted(m["tables"]), ["v1", "v2", "v3"])
        ds, dlean = {v: [] for v in tables}, {v: [] for v in tables}
        for t, i in zip(m["tiles"], (0, 1)):
            keep = ~(independent_luma(cin[i]).max(axis=1) <= 2.0)
            s_c, _ = independent_split_and_green(cin[i][keep])
            for v, data in tables.items():
                expected = independent_regrade(cin[i], data)
                with Image.open(out / f"regrade-{v}-{i:02d}.png") as im:
                    self.assertTrue(np.array_equal(np.asarray(im.convert("RGB")), expected), f"{v} tile {i} pixels")
                s_v, ga_v = independent_split_and_green(expected[keep])
                self.assertAlmostEqual(t[v]["S"], s_v, delta=1e-6, msg=f"S {v}")
                self.assertAlmostEqual(t[v]["GA"], ga_v, delta=1e-6, msg=f"GA {v}")
                self.assertAlmostEqual(t["dS"][v], s_v - s_c, delta=1e-6)
                self.assertAlmostEqual(t["MAD"][v], independent_mad(expected[keep], cin[i][keep]), delta=1e-6)
                d = independent_lean(expected[keep]) - independent_lean(cin[i][keep])
                self.assertAlmostEqual(t["dLean"][v], d, delta=1e-9, msg=f"dLean {v}")
                ds[v].append(s_v - s_c)
                dlean[v].append(d)
            self.assertAlmostEqual(t["film"]["MAD_v3_vs_film"], independent_mad(independent_regrade(cin[i], tables["v3"])[keep], film[i][keep]),
                                   delta=1e-6)
        for v in tables:
            self.assertAlmostEqual(m["means"]["dLean"][v], float(np.mean(dlean[v])), delta=1e-9)
            self.assertAlmostEqual(m["means"]["dS"][v], float(np.mean(ds[v])), delta=1e-6)
        self.assertAlmostEqual(m["dSRatioV3OverV2"], float(np.mean(ds["v3"]) / np.mean(ds["v2"])), delta=1e-6)
        self.assertAlmostEqual(m["dSRatioV2OverV1"], float(np.mean(ds["v2"]) / np.mean(ds["v1"])), delta=1e-6)

    def test_without_v3_every_output_is_byte_identical_to_the_merged_tool(self) -> None:
        base = merged_tool(self, self.tmp, "warmth-merge-tool")
        cin = {0: tile(88), 1: tile(89, letterbox=4)}
        v1, v2 = known_tables(lift=300, split=900), known_tables(lift=1300, split=2300)
        runs = []
        # LOOK-REGRADE-CAPTURE-BOUND-STATE-1: this tool is valid only with a capture-bound state (the capture's receipt, below); the #358
        # tool took the state file's word. Every re-graded tile and every metric are still the #358 tool's; only "state" (now the derived
        # state) and the added "stateDisagreements" differ in the metrics, and the sheet's header names the derived state.
        # r2 (pass-4 A9): a valid run takes no --film-* side (it is bound to no receipt), so the comparison runs without one on both tools.
        self.runs += 1
        capture_root = self.tmp / f"capture{self.runs}"
        for tool, cap in ((TOOL, lambda listed: write_capture(capture_root, listed)), (base, None)):
            proc, out = self.run_regrade(cin, v1, v2, frames={"cinematic": {0: 30, 1: 70}}, tool=tool, capture=cap)
            self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
            metrics = json.loads((out / "regrade-metrics.json").read_text(encoding="utf-8"))
            # the table paths name each run's own stage directory; everything else must match byte for byte
            for doc in metrics["tables"].values():
                doc["path"] = Path(doc["path"]).name
            self.assertTrue((out / "regrade-cinematic-v1-v2.png").exists())
            hashes = {k: v for k, v in FlavorDiffComposeTests.tree_hashes(out).items()
                      if k not in ("regrade-metrics.json", "regrade-cinematic-v1-v2.png")}
            runs.append((proc.stdout.replace(str(out), "<OUT>"), hashes, metrics))
        self.assertEqual(runs[0][1], runs[1][1], "every re-graded tile PNG is byte-identical to the #358 merge's tool")
        self.assertEqual((runs[0][2].pop("valid"), runs[1][2].pop("valid")), (True, True))
        self.assertEqual((runs[0][2].pop("invalidReasons"), runs[1][2].pop("invalidReasons")), ([], []))
        self.assertEqual(runs[0][2].pop("stateDisagreements"), [])
        ours, theirs = runs[0][2].pop("state"), runs[1][2].pop("state")
        self.assertEqual(theirs, STATE_OFF)
        self.assertEqual((ours["tone"], ours["grade"], ours["agx"], ours["lut"], ours["filter"]), ("film", "none", False, False, False))
        self.assertEqual(ours["stateFile"], STATE_OFF)
        self.assertEqual(runs[0][2], runs[1][2], "every other metric is the #358 merge's tool's")
        # L-04 adds one field to the OK line, the sha256 of every table graded; the rest of the line is the #358 merge's tool's
        added = f" tableSha256=v1:{hashlib.sha256(v1).hexdigest()},v2:{hashlib.sha256(v2).hexdigest()}"
        self.assertIn(added, runs[0][0])
        self.assertIn(" valid=true ", runs[0][0])
        self.assertEqual(runs[0][0].replace(added, ""), runs[1][0])
        self.assertNotIn("dLean", json.dumps(runs[0][2]))


# LOOK-ASSIST-FILM-FLAVOR-3 r2 (catalogue L-04): a stale candidate table was graded and labelled as the shipped grade ---------------------------
class RegradeTableBindingRefusalTests(FlavorRegradeHarness):
    TABLE = 4 * 65536 * 2

    def test_a_table_other_than_the_expected_sha256_is_table_unbound_before_any_frame_is_read(self) -> None:
        v1, v2, v3 = b"\0" * self.TABLE, b"\2" * self.TABLE, b"\3" * self.TABLE
        sha = {name: hashlib.sha256(data).hexdigest() for name, data in (("v1", v1), ("v2", v2), ("v3", v3))}
        # with --v3-table the option binds v3; without it, v2 (the newest table graded). Another table's sha does not bind it.
        for bound, v3_data, expected in (("v3", v3, sha["v2"]), ("v3", v3, "0" * 64), ("v2", None, sha["v1"])):
            with self.subTest(bound=bound, expected=expected[:8]):
                proc, out = self.run_regrade({0: None}, v1, v2, v3=v3_data, extra=("--expect-table-sha256", expected, *ILLUSTRATIVE))
                self.assertEqual(proc.returncode, 21, proc.stdout + proc.stderr)
                self.assertTrue(proc.stderr.startswith("TABLE_UNBOUND"), proc.stderr)
                self.assertIn(f"the {bound} table", proc.stderr)
                self.assertIn(sha[bound], proc.stderr)
                self.assertIn(expected, proc.stderr)
                self.assertNotIn("Traceback", proc.stderr)
                self.assertFalse(out.exists() and any(out.iterdir()), "nothing is written")

    def test_an_expected_sha256_that_is_not_64_hex_digits_is_a_usage_error(self) -> None:
        for bad in ("913cbec9", "g" * 64, "0" * 65, ""):
            with self.subTest(bad=bad):
                proc, out = self.run_regrade({0: None}, b"\0" * self.TABLE, b"\0" * self.TABLE, extra=("--expect-table-sha256", bad))
                self.assertEqual(proc.returncode, 2, proc.stdout + proc.stderr)
                self.assertFalse(out.exists())


@requires_imaging
class RegradeTableBindingComposeTests(FlavorRegradeHarness):
    def test_the_expected_sha256_grades_and_every_output_names_the_bound_table(self) -> None:
        cin = {0: tile(90)}
        tables = {"v1": known_tables(lift=300, split=900), "v2": known_tables(lift=1300, split=2300), "v3": known_tables(lift=1300, split=1600)}
        sha = {v: hashlib.sha256(d).hexdigest() for v, d in tables.items()}
        proc, out = self.run_regrade(cin, tables["v1"], tables["v2"], v3=tables["v3"], extra=("--expect-table-sha256", sha["v3"].upper(), *ILLUSTRATIVE))
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertIn(f" tableSha256=v1:{sha['v1']},v2:{sha['v2']},v3:{sha['v3']}", proc.stdout)
        m = json.loads((out / "regrade-metrics.json").read_text(encoding="utf-8"))
        self.assertEqual(m["tableBinding"], {"table": "v3", "expectedSha256": sha["v3"], "bound": True})
        self.assertEqual({v: d["sha256"] for v, d in m["tables"].items()}, sha)
        self.assertTrue((out / "regrade-cinematic-v1-v2-v3.png").exists())

    def test_without_the_option_the_ok_line_still_names_every_table_and_no_binding_is_claimed(self) -> None:
        v1, v2 = identity_tables(), known_tables(lift=1300, split=2300)
        proc, out = self.run_regrade({0: tile(91)}, v1, v2, extra=ILLUSTRATIVE)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertTrue(proc.stdout.rstrip().endswith(f" tableSha256=v1:{hashlib.sha256(v1).hexdigest()},v2:{hashlib.sha256(v2).hexdigest()}"),
                        proc.stdout)
        self.assertNotIn("tableBinding", json.loads((out / "regrade-metrics.json").read_text(encoding="utf-8")))


class WarmCoolBoundTests(WarmCoolHarness):
    BOUND = "0.0058823529411764705"   # WC_NEUTRAL_BOUND = 1.5 / 255

    def run_bound(self, tables: dict, tiles: dict | None = None, bound: str | None = BOUND, tool: Path = TOOL):
        self.runs += 1
        stage = self.tmp / f"warmbound{self.runs}" / ".claude-state" / "stage"
        stage.mkdir(parents=True)
        args = [sys.executable, str(tool), "warmcool"]
        for name, data in tables.items():
            path = stage / f"{name}.u16"
            path.write_bytes(data)
            args += ["--table", f"{name}={path}"]
        if tiles is not None:
            frames, listing = self.make_side(stage, "capture", tiles, None)
            args += ["--frames", str(frames), "--listed", str(listing)]
        if bound is not None:
            args += ["--max-abs-lean", bound]
        proc = subprocess.run(args, capture_output=True, text=True, timeout=300)
        return proc, stage

    def breaches(self, proc):
        return [line.split()[1:3] for line in proc.stderr.splitlines() if line.startswith("WARMCOOL_BOUND_EXCEEDED")]

    @requires_imaging
    def test_the_module_bound_is_the_apps_neutrality_bar(self) -> None:
        spec = importlib.util.spec_from_file_location("lfd_bound", TOOL)
        module = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(module)
        self.assertEqual(module.WC_NEUTRAL_BOUND, 1.5 / 255)
        self.assertEqual(module.EXIT_WARMCOOL_BOUND, 20)
        self.assertEqual(repr(module.WC_NEUTRAL_BOUND), self.BOUND)

    @requires_imaging
    def test_a_ramp_lean_beyond_the_bound_either_way_is_refused_and_inside_it_passes(self) -> None:
        # constant_y_tables: lean ((dr + dg) / 2 - db) / 65535; 514 / 65535 = 2 / 255, 257 / 65535 = 1 / 255
        for name, data, code in (("amber2", constant_y_tables(257, 257, -257), 20), ("blue2", constant_y_tables(-257, -257, 257), 20),
                                 ("amber1", constant_y_tables(0, 0, -257), 0), ("blue1", constant_y_tables(0, 0, 257), 0)):
            with self.subTest(table=name):
                proc, _ = self.run_bound({name: data})
                self.assertEqual(proc.returncode, code, proc.stdout + proc.stderr)
                self.assertNotIn("Traceback", proc.stderr)
                doc = json.loads(proc.stdout)   # the measurement is printed either way
                self.assertIn("rampLean", doc["tables"][name])
                self.assertEqual(self.breaches(proc), [[name, "rampLean"]] if code else [])
                if code:
                    self.assertTrue(proc.stderr.startswith(f"WARMCOOL_BOUND_EXCEEDED {name} rampLean "), proc.stderr)

    @requires_imaging
    def test_a_histogram_breach_and_a_regrade_breach_are_each_refused_on_their_own(self) -> None:
        import numpy as np
        # A flat (200, 200, 50) capture: BT.601 luma 182.9 -> level 183; the channels sit at 200 and 50.
        v = np.arange(65536)
        band = lambda c: np.abs(v - c * 257) <= 128
        # R up by 2570 on the level-183 band only: the neutral curve there leans +5 / 255, the pixels (R = 200) never touch it.
        hist_only = table_bytes(v, np.clip(v + np.where(band(183), 2570, 0), 0, 65535), v, v)
        # B down by 2570 on the code-50 band only: the luma histogram never reaches it, the pixels' B does (lean +10 / 255).
        regrade_only = table_bytes(v, v, v, np.clip(v - np.where(band(50), 2570, 0), 0, 65535))
        cap = {0: flat((200, 200, 50)), 1: flat((200, 200, 50))}
        for name, data, which in (("histonly", hist_only, "histogramLean"), ("regradeonly", regrade_only, "meanDLean")):
            with self.subTest(table=name):
                proc, _ = self.run_bound({name: data}, cap)
                self.assertEqual(proc.returncode, 20, proc.stdout + proc.stderr)
                self.assertEqual(self.breaches(proc), [[name, which]])
                doc = json.loads(proc.stdout)
                self.assertLessEqual(abs(doc["tables"][name]["rampLean"]), 1.5 / 255)

    @requires_imaging
    def test_without_the_bound_the_output_and_exit_are_the_merged_tools(self) -> None:
        base = merged_tool(self, self.tmp, "warmth-merge-tool-wc")
        cap = {0: flat((200, 200, 50)), 1: flat((120, 110, 90))}
        tables = {"amber2": constant_y_tables(257, 257, -257), "split": split_tables(2570)}
        outs = []
        for tool in (TOOL, base):
            proc, stage = self.run_bound(tables, cap, bound=None, tool=tool)
            self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
            self.assertEqual(proc.stderr, "")
            outs.append(proc.stdout.replace(json.dumps(str(stage))[1:-1], "<STAGE>"))   # the path as JSON escapes it
        self.assertEqual(outs[0], outs[1])

    def test_a_negative_bound_is_a_usage_error(self) -> None:
        proc, _ = self.run_bound({"ident": b"\0" * (4 * 65536 * 2)}, bound="-1")
        self.assertEqual(proc.returncode, 2, proc.stdout + proc.stderr)


# the pair driver and the cooldown gate (pwsh) ----------------------------------------------------------------------------------------------
def synthetic_receipt(flavor, manifest="a" * 64):
    return {"receiptId": f"r-{flavor}", "card": "DUAL-VENUE-EVIDENCE-1", "legId": f"leg-{flavor}", "outcome": "PASS",
            "subject": {"buildManifestSha256": manifest, "clipId": "M16-1243", "backend": "cpu", "lookFlavor": flavor},
            "venue": {"name": "bachelor"}, "metrics": {"sourceCommit": "c" * 40}, "scale": {"requestedScale": 2, "effectiveScale": 2},
            "evidence": {}, "look": {}}


@requires_windows_pwsh
class FlavorPairDriverTests(unittest.TestCase):
    def setUp(self) -> None:
        tmp = tempfile.TemporaryDirectory(prefix="flavor-pair-driver-")
        self.addCleanup(tmp.cleanup)
        self.tmp = Path(tmp.name)

    def pair(self, classic, cinematic, out: Path | None = None):
        paths = []
        for name, doc in (("classic", classic), ("cinematic", cinematic)):
            p = self.tmp / f"{name}.receipt.json"
            p.write_text(json.dumps(doc), encoding="utf-8")
            paths.append(p)
        return subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(DV / "New-VenueFlavorPair.ps1"),
                               "-ClassicReceipt", str(paths[0]), "-CinematicReceipt", str(paths[1]),
                               "-OutDir", str(out or self.tmp / ".claude-state" / "pair")], capture_output=True, text=True, timeout=300)

    def test_two_receipts_of_different_builds_are_refused(self) -> None:
        proc = self.pair(synthetic_receipt("classic"), synthetic_receipt("cinematic", manifest="b" * 64))
        self.assertNotEqual(proc.returncode, 0)
        self.assertIn("PAIR_SUBJECT_DIFFERS the receipts differ in subject.buildManifestSha256", proc.stdout + proc.stderr)

    def test_two_receipts_of_different_source_commits_are_refused(self) -> None:
        cinematic = synthetic_receipt("cinematic")
        cinematic["metrics"]["sourceCommit"] = "d" * 40
        proc = self.pair(synthetic_receipt("classic"), cinematic)
        self.assertNotEqual(proc.returncode, 0)
        self.assertIn("PAIR_SUBJECT_DIFFERS the receipts differ in metrics.sourceCommit", proc.stdout + proc.stderr)

    def test_the_flavors_in_the_wrong_order_are_refused(self) -> None:
        proc = self.pair(synthetic_receipt("cinematic"), synthetic_receipt("classic"))
        self.assertNotEqual(proc.returncode, 0)
        self.assertIn("PAIR_FLAVORS_WRONG", proc.stdout + proc.stderr)

    def test_an_out_dir_outside_claude_state_is_refused(self) -> None:
        proc = self.pair(synthetic_receipt("classic"), synthetic_receipt("cinematic"), out=self.tmp / "public")
        self.assertNotEqual(proc.returncode, 0)
        self.assertIn("PAIR_OWNER_SHEET_MUST_STAY_LOCAL", proc.stdout + proc.stderr)


    @staticmethod
    def tree_hashes(root: Path) -> dict:
        return {str(p.relative_to(root)): hashlib.sha256(p.read_bytes()).hexdigest() for p in sorted(root.rglob("*")) if p.is_file()}

    def test_an_out_dir_that_holds_a_pair_record_is_refused_before_any_artifact_changes(self) -> None:
        # A DIFFERENT valid-looking pair (other leg ids) aimed at the occupied directory: refused with its own exit code, nothing touched.
        out = self.tmp / ".claude-state" / "occupied"
        out.mkdir(parents=True)
        for name, data in (("flavor-pair-leg-old-vs-leg-old2-bachelor.json", b'{"record":1}\n'), ("sheet-classic-vs-cinematic.png", b"sheet"),
                           ("metrics.json", b"{}")):
            (out / name).write_bytes(data)
        before = self.tree_hashes(out)
        classic, cinematic = synthetic_receipt("classic"), synthetic_receipt("cinematic")
        classic["legId"], cinematic["legId"] = "leg-new-classic", "leg-new-cinematic"
        proc = self.pair(classic, cinematic, out=out)
        self.assertEqual(proc.returncode, 16, proc.stdout + proc.stderr)
        self.assertIn("PAIR_RECORD_EXISTS", proc.stdout + proc.stderr)
        self.assertEqual(self.tree_hashes(out), before)

    def test_an_out_dir_that_holds_a_sheet_metrics_or_table_is_refused(self) -> None:
        for name in ("sheet-classic-vs-cinematic.png", "metrics.json", "table.md"):
            with self.subTest(existing=name):
                out = self.tmp / name / ".claude-state" / "pair"
                out.mkdir(parents=True)
                (out / name).write_bytes(b"earlier evidence")
                proc = self.pair(synthetic_receipt("classic"), synthetic_receipt("cinematic"), out=out)
                self.assertEqual(proc.returncode, 16, proc.stdout + proc.stderr)
                self.assertIn(f"PAIR_OUTPUT_EXISTS {name}", proc.stdout + proc.stderr)
                self.assertEqual(sorted(p.name for p in out.iterdir()), [name])

    # LOOK-ASSIST-FILM-FLAVOR-1: -FilmReceipt makes it a trio; the same equality checks hold across all three.
    def trio(self, classic, cinematic, film, out: Path | None = None, third_flavor: str | None = None):
        paths = []
        for name, doc in (("classic", classic), ("cinematic", cinematic), ("film", film)):
            p = self.tmp / f"{name}.receipt.json"
            p.write_text(json.dumps(doc), encoding="utf-8")
            paths.append(p)
        extra = ["-ThirdFlavor", third_flavor] if third_flavor is not None else []
        return subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(DV / "New-VenueFlavorPair.ps1"),
                               "-ClassicReceipt", str(paths[0]), "-CinematicReceipt", str(paths[1]), "-FilmReceipt", str(paths[2]), *extra,
                               "-OutDir", str(out or self.tmp / ".claude-state" / "trio")], capture_output=True, text=True, timeout=300)

    # LOOK-ASSIST-KODAK-VISION-50D-1: -ThirdFlavor names the third receipt's flavor (default film).
    def test_third_flavor_vision50d_takes_only_a_vision50d_third_receipt(self) -> None:
        proc = self.trio(synthetic_receipt("classic"), synthetic_receipt("cinematic"), synthetic_receipt("film"), third_flavor="vision50d")
        self.assertNotEqual(proc.returncode, 0)
        self.assertIn("PAIR_FLAVORS_WRONG the third receipt must be the vision50d flavor (got 'film')", proc.stdout + proc.stderr)
        proc = self.trio(synthetic_receipt("classic"), synthetic_receipt("cinematic"), synthetic_receipt("vision50d"))
        self.assertNotEqual(proc.returncode, 0)
        self.assertIn("PAIR_FLAVORS_WRONG the third receipt must be the film flavor (got 'vision50d')", proc.stdout + proc.stderr)
        # Past the flavor check, a vision50d trio meets the same equality checks as a Film trio.
        proc = self.trio(synthetic_receipt("classic"), synthetic_receipt("cinematic"), synthetic_receipt("vision50d", manifest="b" * 64),
                         third_flavor="vision50d")
        self.assertNotEqual(proc.returncode, 0)
        self.assertIn("PAIR_SUBJECT_DIFFERS the film receipt differs in subject.buildManifestSha256", proc.stdout + proc.stderr)

    def test_third_flavor_without_a_third_receipt_or_misspelt_is_refused(self) -> None:
        paths = []
        for name in ("classic", "cinematic"):
            p = self.tmp / f"{name}.receipt.json"
            p.write_text(json.dumps(synthetic_receipt(name)), encoding="utf-8")
            paths.append(p)
        proc = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(DV / "New-VenueFlavorPair.ps1"),
                               "-ClassicReceipt", str(paths[0]), "-CinematicReceipt", str(paths[1]), "-ThirdFlavor", "vision50d",
                               "-OutDir", str(self.tmp / ".claude-state" / "pair")], capture_output=True, text=True, timeout=300)
        self.assertNotEqual(proc.returncode, 0)
        self.assertIn("PAIR_THIRD_FLAVOR_NEEDS_TRIO", proc.stdout + proc.stderr)
        proc = self.trio(synthetic_receipt("classic"), synthetic_receipt("cinematic"), synthetic_receipt("vision50d"), third_flavor="Vision 50D")
        self.assertNotEqual(proc.returncode, 0)
        self.assertNotIn("PAIR_RECORD", proc.stdout + proc.stderr)

    def test_a_third_receipt_that_is_not_film_is_refused(self) -> None:
        proc = self.trio(synthetic_receipt("classic"), synthetic_receipt("cinematic"), synthetic_receipt("cinematic"))
        self.assertNotEqual(proc.returncode, 0)
        self.assertIn("PAIR_FLAVORS_WRONG the third receipt must be the film flavor", proc.stdout + proc.stderr)

    def test_a_film_receipt_of_another_build_is_refused(self) -> None:
        proc = self.trio(synthetic_receipt("classic"), synthetic_receipt("cinematic"), synthetic_receipt("film", manifest="b" * 64))
        self.assertNotEqual(proc.returncode, 0)
        self.assertIn("PAIR_SUBJECT_DIFFERS the film receipt differs in subject.buildManifestSha256", proc.stdout + proc.stderr)

    def test_an_out_dir_that_holds_a_trio_record_is_refused(self) -> None:
        out = self.tmp / ".claude-state" / "occupied-trio"
        out.mkdir(parents=True)
        (out / "flavor-trio-a-b-c-bachelor.json").write_bytes(b'{"record":1}\n')
        proc = self.trio(synthetic_receipt("classic"), synthetic_receipt("cinematic"), synthetic_receipt("film"), out=out)
        self.assertEqual(proc.returncode, 16, proc.stdout + proc.stderr)
        self.assertIn("PAIR_RECORD_EXISTS", proc.stdout + proc.stderr)


@requires_windows_pwsh
class VenueQuietDecisionTests(unittest.TestCase):
    def test_the_decision_is_the_mean_of_three_samples_and_a_failed_read_is_never_quiet(self) -> None:
        for samples, decision in (("[10, 20, 30]", "DECISION QUIET mean=20.0%"),
                                  ("[30.5, 18.0, 22.0]", "DECISION BUSY mean=23.5%"),
                                  ("[10, null, 5]", "DECISION UNKNOWN mean=UNKNOWN"),
                                  ("[10, 5]", "DECISION UNKNOWN mean=UNKNOWN"),
                                  ("[10, 5, 140]", "DECISION UNKNOWN mean=UNKNOWN"),
                                  # the comparison is on the UNROUNDED mean: three 20.04% samples are above a threshold of 20 and print as 20.0%
                                  ("[20.04, 20.04, 20.04]", "DECISION BUSY mean=20.0%"),
                                  ("[20, 20, 20.01]", "DECISION BUSY mean=20.0%"),
                                  ("[19.96, 19.96, 19.96]", "DECISION QUIET mean=20.0%")):
            with self.subTest(samples=samples):
                proc = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(DV / "Wait-VenueQuiet.ps1"),
                                       "-SamplesJson", samples], capture_output=True, text=True, timeout=120)
                self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
                self.assertEqual(proc.stdout.strip(), decision)

    def test_an_unreachable_agent_share_is_a_typed_gate_unreadable_never_an_empty_queue(self) -> None:
        work = Path(tempfile.mkdtemp(prefix="venue-quiet-gate-"))
        self.addCleanup(shutil.rmtree, work, ignore_errors=True)
        gate_log = work / "w" / "gate.log"   # (-GateLog is bound to the run's -WorkDir or a .claude-state directory)
        proc = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(DV / "Wait-VenueQuiet.ps1"), "-WorkDir", str(work / "w"),
                               "-AgentShare", str(work / "no-such-share"), "-AllowShareOverride", "-ReadBackoffSec", "0", "-GateLog", str(gate_log)],
                              capture_output=True, text=True, timeout=120)
        out = proc.stdout + proc.stderr
        self.assertEqual(proc.returncode, 4, out)
        self.assertIn("GATE_UNREADABLE quiet-probe bachelor", out)
        self.assertIn("DECISION UNKNOWN mean=UNKNOWN", out)
        self.assertNotIn("queued=0 running=0", out, "an unreadable share must never print as an empty queue")
        self.assertNotIn("PROBE ", out, "no probe job is submitted through an unreadable share")
        log = gate_log.read_text(encoding="utf-8")
        self.assertIn("GATE_UNREADABLE", log)
        self.assertNotIn("queued=0", log)

    def test_a_queue_that_never_clears_is_gate_busy_with_its_gate_lines_on_stdout(self) -> None:
        # Wait-QueueGate used to be consumed as a boolean while its GATE lines went down the same pipeline, so a busy queue read as truthy.
        work = Path(tempfile.mkdtemp(prefix="venue-quiet-busy-"))
        self.addCleanup(shutil.rmtree, work, ignore_errors=True)
        (work / "share" / "inbox").mkdir(parents=True)
        (work / "share" / "running").mkdir()
        (work / "share" / "inbox" / "earlier.job.ps1").write_text("# queued", encoding="utf-8")
        proc = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(DV / "Wait-VenueQuiet.ps1"), "-WorkDir", str(work / "w"),
                               "-AgentShare", str(work / "share"), "-AllowShareOverride", "-MaxGateSec", "0"], capture_output=True, text=True, timeout=120)
        self.assertEqual(proc.returncode, 3, proc.stdout + proc.stderr)
        self.assertIn("queued=1 running=0", proc.stdout)
        self.assertIn("GATE_BUSY quiet-probe", proc.stdout)


if __name__ == "__main__":
    unittest.main()
