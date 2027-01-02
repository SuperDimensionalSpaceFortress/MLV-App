# Look Assist flavors: Classic | Cinematic | Film grade | Kodak Vision3 50D | ARRI Alexa

Look Assist analyses a clip (scene verdict, exposure, white balance) and writes a handful of receipt sliders.
Since LOOK-ASSIST-FLAVORS-1 it can do so in one of two flavors, since LOOK-ASSIST-FILM-FLAVOR-1 in a third
(Film grade, below), since LOOK-ASSIST-KODAK-VISION-50D-1 in a fourth (Kodak Vision3 50D, below), and since
LOOK-ASSIST-FLAVOR-DISTINCT-1 in a fifth (ARRI Alexa, below), with every graded flavor on its own tone row so that no
two read as the same look (below, *Each flavor's own tone*). The owner's directive (2026-09-26): *video shouldn't look raw or unprocessed with look
assist active; it should have an aesthetic cinematic color grade.*

* **Classic** is Look Assist exactly as it was: the same sliders, the same receipt, the same picture, in every
  state. It is the default.
* **Cinematic** is the same analysis, the same scene verdict and the same white-balance decision, with one table
  of deltas laid over the same sliders. It is applied **only** through the sliders Look Assist already owns:
  contrast, pivot, shadows, highlights, vibrance. It never touches the exposure (Classic's, exactly, including the
  scene limits Classic applied) or the white balance (temperature / tint).
  Saturation and the tone curve are not Look Assist sliders (no preset field, no baseline to restore), so they are
  not used; the modest extra colour comes through vibrance.

The code is one table, `kCinematicFlavorDeltas` in `src/batch/LookAssistAnalysis.cpp`, read through
`lookAssistCinematicDeltasForScene()`. `presetForLookAssistScene()` takes a trailing `flavor` argument that
defaults to Classic; Classic returns before any flavor code runs. The flavor is laid over a preset by
`lookAssistApplyFlavorDeltas()`, which `presetForLookAssistScene()` itself ends in. A last argument, off by
default, says that Dynamic is on.

## Dynamic exposure and white balance

With Dynamic off, a grade has the values and the number of renders it had before Dynamic existed, in the GUI and in
batch. Three steps of the initial look run only with Dynamic on: the night shadow protection of Cinematic (below), the
warmer second try after a tungsten solve that came out slightly too blue, and the check of the original white balance
(see Reporting). A click on Dynamic makes the grade again when one of these steps matters for it and the sliders and the
chroma smoothing are as the grade left them. That click, and every click that switches Dynamic off, first waits up to two
seconds for renders and frame preparations, running or queued, and for the warm-up of the playback route. A grade that is
made again also waits for an analysis on another thread. A click that switches Dynamic on and keeps the grade waits as
long at most for one thing, the RAW state of the clip, which the load of a dark frame can hold. If any of these is still
busy then, the check box goes back and nothing has changed: mode, keyframes and sliders always change together. The
answer can come later than two seconds by the one frame that the prefetch is decoding. An edited grade, or one that came
with a session file, keeps its sliders and its chroma smoothing. A session saved before a clip has its first grade, or
while a click has the grade made again, holds the clip as not graded yet. It is graded when the session is opened, and
until then every later save says the same.

Two repairs count for both modes. With Fast Dual ISO and rows picked by hand, the analysis reads the picture with those
rows, as shown. A row pattern that is picked while a frame is drawing reaches the decoder when that render ends. The
resets of the HQ Dual ISO calibration (another dark frame, another row pattern, the two sliders) do with Dynamic off what
they always did.

The initial look is a preview. During the last 30% of analysis, private workers sample
the clip with the same RAW corrections, Dual ISO settings and exposure anchor. The
sampler keeps thumbnail color at neutral vibrance so colored objects can be distinguished
from neutral surfaces. When both frames have enough near-neutral midtones, temperature
and tint follow the difference between the sample and the graded reference frame.
This preserves intentional warmth or coolness under constant light and avoids a second
decode for a single patch. Dark frames, strong casts and sparse neutral evidence retain the
isolated RAW patch solve and its stability checks. If the patch is missing or rejected,
the fallback measures color relative to the graded anchor even below the midtone
threshold. Both neutral colors are scaled to the dimmer one's intensity before
comparison. A change in brightness alone therefore preserves the anchor balance.
If either thumbnail used whole-image medians because its neutral histogram was
too small, the fallback keeps the anchor balance.

Sampling with an external dark frame uses one private clip. A second open could
validate a different file or silently lose the correction. For parallel sampling
with other settings, check how many workers returned valid non-anchor samples
as well as how many threads started.

For regression checks, compare the same frame, clip, receipt, anchor, flavor and display
scale before and after sampling. Strict log comparisons require matching RAW levels,
chroma smoothing, Dual ISO mode, interpolation, alias map, full-resolution setting,
requested scale, quality mode and receipt presence. The sampler logs RAW correction
status and SHA-256 digests of the job inputs and the landed keyframes. The input
digest includes the saved receipt fields, clip GUID, frame count, downscale and
white-balance bounds. Verify source and external file contents separately. Strict
comparison requires new logs containing both digests. The first Play after
completion must start on the frame requested by the refresh. Record both luma and
RGB on neutral surfaces. Include a
lighting change as a control and compare complete curves across worker counts. Run
`tools/profiling/compare_look_assist_apply.py CONTROL TREATMENT --require-dynamic --json`
for matching smoke runs. Record both logs with a release build: a debug build writes its source
place behind each trace line, and strict comparison refuses such a log.

The report separates initial analysis from `dynamic_ms` and
matches logged sampling inputs, keyframe summaries, refresh and Play positions.
The dynamic interval includes result delivery and GPU configuration prewarming.
Use separate instrumentation to isolate sampling compute time. It rejects
Play before completion and the corresponding frame refresh request. The request alone
does not prove presentation. Disabling Dynamic clears the earlier refresh.
Strict replay requires an unambiguous Play on the loaded clip with matching
cut bounds. A backward clock step invalidates the affected timing intervals
while event order still follows the log. A stable clip may legitimately have one keyframe.
The log check establishes ordering. Check rendered images separately for color and clipping.

### Preventing a repeat

Run the following checks when changing metering, receipts, keyframing or presentation.
Keep camera footage, captures and identifying paths on the authorized machines.

1. **Before review**, run the console LookAssist suites, the pipeline
   LookAssistDynamicPipeline suite with the Dual ISO fixture present and the Qt
   playbackQualityYieldsToStatusMessages test. Record a missing fixture as a coverage
   gap. Exercise both sides of each WB threshold, including unverifiable, saturated,
   sparse, neon and low-light controls. A colored test patch must survive thumbnail
   processing. Compare the whole serialized curve from one configured handle with
   the parallel sampler. Repeat after changing worker setup or cancellation.
2. **On a rendered replay**, hold clip, frame index, sampling anchor, receipt, manual
   trims and presentation geometry fixed. Capture before completion and after the
   frame refresh. Compare each of the five flavors with its own reference. Include
   two adjacent shots under constant light and a genuine lighting transition. Inspect
   shadow texture, skin, neutral patches and highlights. Similar Kelvin values alone
   cannot establish accuracy. Use a calibrated gray target when one is available.
3. **On hardware**, record build hash, active unlocked display, keepalive result,
   requested and observed processing route, first Play and completion events. Exercise
   CPU and OpenGL on all four test hosts and CUDA where supported. Inspect progress at
   narrow and wide widths and after clearing the message. An unavailable backend,
   fallback or failed wake leaves that route unverified. Keep visual checks separate
   from timing runs. Repeat matched trials and report startup, sampling and first
   presentation separately. Discard invalid timings including clock reversals.

Run the synthetic negative controls with
`python -m unittest discover -s tools/repo_hygiene -p "test_*look_assist*.py"`.
When adding a test class run
`python -m unittest tools.repo_hygiene.test_ci_unittest_shard` to verify measured
runtime rows in both profiles and the resulting shard budgets.
For local PNG checks install Pillow and run
`python tools/profiling/check_look_assist_frames.py preview.png final.png`.
Use `--reference-content` and `--candidate-content` to exclude letterboxing.
Supply both `--reference-neutral` and `--candidate-neutral` to check a known
neutral area. Each box uses original PNG pixel coordinates, left and top inclusive,
right and bottom exclusive. Omit the neutral boxes only for exposure-only checks.

The initial backlit replay flags mean luma shifts over 20%, increases over five
percentage points below code 10 or one point above 245, and changes over six codes
in any neutral channel difference. These are investigation thresholds for this
stable scene. Confirm matching content and inspect the image even on a pass.
A shifted crop, different moment, intentional grade change or legitimate lighting
transition needs its own matched reference. Preserve failing references and the
reason for any new baseline. Never refresh a golden automatically.

## The Cinematic table

Additive deltas over the Classic preset the scene and the statistics produced, then clamped to the slider range.
Exposure is not re-clamped: whatever Classic's exposure is (Night's floor, BrightSun's ceiling, a display-meter
lift), Cinematic's is that value. A test pins this table against the code
(`LookAssistFlavors.TheDocumentedTableIsTheCodeTable`).

<!-- cinematic-table:begin -->
| Scene | Exposure | Contrast | Pivot | Shadows | Highlights | Vibrance |
|---|---|---|---|---|---|---|
| Night | 0 | +60 | -3 | -50 | -15 | +8 |
| ArtificialLights | 0 | +70 | -5 | -55 | -15 | +8 |
| Shade | 0 | +70 | -5 | -55 | -15 | +8 |
| BrightSun | 0 | +70 | -5 | -55 | -15 | +8 |
<!-- cinematic-table:end -->

Intent, column by column:

* **Contrast +**: the S-curve. The app's contrast curve darkens the mid-tones and rolls the top off, so the picture
  is lower-key and richer than Classic's.
* **Pivot -**: gives back a little of the mid-tone brightness the contrast takes (measured on the fixtures: a
  lower pivot brightens, a higher one darkens).
* **Shadows -**: lifted-but-not-milky blacks. Classic lifts the shadows (that is what makes a dark clip visible);
  Cinematic lifts them less. With Dynamic on, and only then, on a Night frame with a flat RAW floor and a display
  median of 1–4, Cinematic keeps half of the recovered shadows and adds 30 contrast points. This requires visible
  highlight detail (p99 above 16 and at most 210), no neon spike and at most 0.2% above video white.
  Exposure, white balance, highlight roll-off and color follow the usual rules.
* **Highlights -**: highlights rolled off harder than Classic: controlled, not clipped-looking.
* **Vibrance +**: modest. Richer colour, never a saturation push.
* **Exposure 0**: deliberately held at Classic's. The white-balance refinement renders the picture at the preset's
  exposure, so an exposure delta would move the balance; with none, the headless white balance is Classic's by
  construction (a test pins temperature, tint and the headless picture byte for byte).

### The GUI's white-balance walk

The GUI's post-balance walk renders the picture through the live processing object, so the grade the sliders
hold would steer the temperature and tint it steps to. It therefore runs on the **Classic** preset whatever the
flavor; only then are the flavor's tone sliders laid over the finished balance (`lookAssistApplyFlavorDeltas()`),
and the picture the user will see is measured once more for the diagnostics and the safety guard only. The
balance the GUI settles on is the Classic one by construction, and a test pins that the overlay is exactly the
preset the one call makes. (The opt-in async worker, `MLVAPP_LOOK_ASSIST_ASYNC=1`, measures the picture through
the same live object after applying a preset; it is not the default path and is not covered by this claim.)

### What it does to the tracked fixtures

Frames of `tests/fixtures/clips/large_dual_iso.mlv`, sliders applied the way the app applies them (luma 0..255,
percentiles over the frame; the fixture is a flat, dim dual-ISO test clip, so the absolute picture is plain):

| Frame | Flavor | p5 | median | p95 | mean saturation |
|---|---|---|---|---|---|
| 0 | raw (Look Assist off) | 41 | 63 | 98 | 0.395 |
| 0 | Classic | 100 | 128 | 162 | 0.218 |
| 0 | Cinematic | 85 | 115 | 153 | 0.258 |
| 10 | Classic | 27 | 126 | 162 | 0.264 |
| 10 | Cinematic | 18 | 112 | 152 | 0.309 |

The contrast, shadows and highlights sliders move the picture less than their numbers suggest (the app's curve is
gentle), which is why the deltas are larger than the Classic presets they sit on.

## Film grade

The owner (2026-10-08): Classic and Cinematic look too similar; a third flavor should read as a colour-graded,
big-studio film look. **Film = its own matte tone row + a colour grade in the gradation curves.** (Until
LOOK-ASSIST-FLAVOR-DISTINCT-1 its tone was Cinematic's table, reused; see *Each flavor's own tone*.)
There is no new engine stage, no LUT, no hue curve, no toning and no profile change. The selector label is *Film grade*,
not *Film*: the Profile preset *Film* is a different thing.

The grade in force is **film-v3** (LOOK-ASSIST-FILM-FLAVOR-3). It replaced film-v2 (#328), which replaced film-v1
(#319). The owner found v1 too subtle, so v2 made a stronger teal-shadow / warm-highlight split through the same
per-channel R, G, B curves, plus a gentle black lift and a soft highlight shoulder in the Y curve and a skin-hue guard
built into the curve shape. The owner then found Film warm (2026-10-09). v3 keeps v2's split and Y line and takes out
its blue-amber lean.

### Why v2 was warm

v2's warm half (peak at 0.52, a 0.3 w tail to 0.85) covered about three quarters of the tonal range and its teal half
a fifth. On a neutral ramp the lean, mean((R + G) / 2 - B), was +5.9 / 255 amber at Shade: an evenly exposed picture
went amber by construction (LOOK-ASSIST-WARMTH-MEASURE-1). v3 moves the warm peak down to 0.48, onto M16-1243's
highlight band (p70..p95, about 0.41..0.585), and drops the upper tail: the split is back to identity at 0.75. The
upper tail added about 3.2 / 255 of v2's ramp lean and nothing to its split on M16-1243.

**The white balance is not this.** Look Assist's exposure and white-balance solve are flavor-blind and unchanged; the
amber of the M16-1243 picture common to every flavor is mostly the scene, AgX and the white balance, not Film. That is
a separate card.

### Why v1 was subtle

v1 split R and B about a pivot at 0.45, with knots at 0.18 and 0.72. On the benchmark clip (M16-1243) the trio's
highlight band, BT.601 luma p70..p95, is about 80..145 codes (0.31..0.57). That band straddles the 0.45 pivot, where R
goes negative below it and positive above it, so v1's warm half netted about zero there. Its whole split came from the
shadow knot, about 6 codes of B-R. v2 moves the knots onto the tonal bands real footage grades in.

### The recipe

Control points, display-referred 0..1, per scene strength `s`. With `t = 0.038 s` (teal), `w = 0.024 s` (warm),
`k = 0.15` (G's share, not scaled), `L = 0.020 s` (black lift), `h = 0.010 s` (shoulder), `c = 0.030 s` (white roll):

* Y: (1e-5, L) (0.50, 0.50) (0.80, 0.80 - h) (1, 1 - c). This gives a gentle black lift (about 5 codes at Shade) and
  a soft shoulder that rolls white to about 0.97. It is v2's line, unchanged.
* R: (1e-5,1e-5) (0.10, 0.10 - t) (0.20, 0.20) (0.28, 0.28) (0.48, 0.48 + w) (0.75, 0.75) (1,1)
* B: R's mirror, (0.10, 0.10 + t) .. (0.48, 0.48 - w)
* G: the same x, (0.10, 0.10 + k t) .. (0.48, 0.48 + k w)

On a neutral, that gives teal shadows and gold highlights, with 0.20..0.28 neutral and the split back at identity from
0.75. The code is `kFilmGradeStrength` (the one strength table) and the v3 constants in
`src/batch/LookAssistAnalysis.cpp`, read through `lookAssistFilmGradeForScene()`. `lookAssistFilmGradationCurve()` writes
the receipt's `gradationCurve` string in the Curves widget's own format, so a widget round trip is byte-stable. A console
test pins this table against the code (`LookAssistFlavors.TheDocumentedFilmTableIsTheCodeTable`).

<!-- film-table:begin -->
| Scene | s | R@0.10 | G@0.10 | B@0.10 | R@0.48 | G@0.48 | B@0.48 | Y@0 | Y@0.80 | Y@1 |
|---|---|---|---|---|---|---|---|---|---|---|
| Night | 0.5 | 0.081 | 0.10285 | 0.119 | 0.492 | 0.4818 | 0.468 | 0.01 | 0.795 | 0.985 |
| ArtificialLights | 0.75 | 0.0715 | 0.104275 | 0.1285 | 0.498 | 0.4827 | 0.462 | 0.015 | 0.7925 | 0.9775 |
| Shade | 1.0 | 0.062 | 0.1057 | 0.138 | 0.504 | 0.4836 | 0.456 | 0.02 | 0.79 | 0.97 |
| BrightSun | 0.9 | 0.0658 | 0.10513 | 0.1342 | 0.5016 | 0.48324 | 0.4584 | 0.018 | 0.791 | 0.973 |
<!-- film-table:end -->

**How t and w were chosen (pre-registered, no retune).** The bound and four (t, w) candidates were fixed before any
table was built: C1 (0.042, 0.024), C2 (0.042, 0.020), C3 (0.038, 0.024), C4 (0.046, 0.027). The first one, in that
order, that passed every table gate ships. The gates: the neutral-ramp lean within 1.5 / 255 at every scene; on the
M16-1243 AgX-off Cinematic capture, the histogram-weighted lean and the frame-locked re-grade's lean within 1.5 / 255;
the re-grade's split at least 0.70x v2's and 2x v1's; dS at most 40 and MAD at most 6; the re-grade's green axis at
least -1; and the skin and green-axis guards below. C1, C2 and C4 leaned the M16-1243 re-grade blue by 1.89, 2.35 and
1.98 / 255 (M16-1243's histogram is dark, so it sits on the teal half); C3, at -1.47 / 255, passed every gate.

**Lean, measured** (`look-flavor-diff.py warmcool`, in 8-bit codes). Neutral ramp, v3 / v2: Night +0.32 / +2.89,
ArtificialLights +0.48 / +4.39, Shade +0.66 / +5.92, BrightSun +0.59 / +5.30 (`FilmV3RampLeanIsNeutral` asserts
|v3| <= 1.5 at every scene and v2 > 1.5 at Shade). On M16-1243 at Shade: histogram-weighted -0.53 (v2 +2.38) and
frame-locked re-grade -1.47 (v2 +1.32). The guard for any later grade is `warmcool --max-abs-lean`, which exits 20
(`WARMCOOL_BOUND_EXCEEDED`) when any of the three leans of any table is beyond the bound; the bound used here is the
tool's `WC_NEUTRAL_BOUND`.

**Strength, measured.** Through the engine's tables on a neutral 8-bit ramp, the split S (mean B-R over input codes
[8, 40] minus mean B-R over [85, 140], the #319 trio's tile bands, less the default curve's) is, for v1 / v2 / v3:
Night 3.24 / 14.48 / 12.16, ArtificialLights 4.86 / 21.68 / 18.19, Shade 6.49 / 28.80 / 24.14, BrightSun
5.84 / 25.97 / 21.77. v3 is about 3.7x v1 and 0.84x v2 at every scene (`FilmV3IsMateriallyStrongerThanV1` asserts at
least 3x v1 and 0.70x v2 at Shade). On the M16-1243 re-grade, dS is 9.28 / 30.29 / 23.32.

### The skin-hue guard

The guard is built into the curve shape. There is no hue curve and no extra stage.

* The teal lift ends at 0.20 (v1's ended at 0.45), so the B channel of a dark skin patch (about 0.2) is not lifted.
* 0.20..0.28 is a neutral zone (v2: 0.20..0.26).
* G takes the share `k`, which partly matches skin's R push.

Measured through the engine's stage (Y then the channel table, hue as `fromRGBtoHSV` computes it, against the default
curve). The patches are R:G:B = 1:0.72:0.56 at R in {0.35, 0.50, 0.65, 0.80} and 1:0.80:0.68 at R in {0.55, 0.75, 0.90}:

| Scene | dh v3, 1:0.72:0.56 (R 0.35 / 0.50 / 0.65 / 0.80) | dh v3, 1:0.80:0.68 (R 0.55 / 0.75 / 0.90) | largest magenta-ward v3 / v2 |
|---|---|---|---|
| Night | -0.39 / -1.02 / +0.23 / +1.56 | -0.18 / +2.29 / +1.74 | 1.02 / 1.64 |
| ArtificialLights | -0.49 / -1.51 / +0.35 / +2.32 | -0.25 / +3.36 / +2.62 | 1.51 / 2.35 |
| Shade | -0.53 / -1.97 / +0.47 / +3.08 | -0.29 / +4.38 / +3.53 | 1.97 / 3.01 |
| BrightSun | -0.52 / -1.79 / +0.42 / +2.78 | -0.27 / +3.98 / +3.17 | 1.79 / 2.76 |

Every graded skin hue stays in [19.8, 26.9] degrees. No patch moves more than 1.97 degrees toward magenta (dh < 0),
and at every scene v3's largest magenta-ward move is smaller than v2's (and so than v1's). Light skin yellows by up to
about 4.4 degrees at Shade (v2: 6.2). `FilmV3SkinPatchesKeepTheirHue` asserts hue in [12, 32], a magenta-ward move of
at most 3.5, and v3 <= v2 at Shade. These numbers hold for these patches through the gradation stage alone; they say
nothing about other inputs.

### What it does to the green-magenta axis

R and B move by equal and opposite amounts at every knot, and the engine's spline (`tk::spline`, natural cubic,
`src/processing/interpolation/spline_helper.cpp`) is linear in y. So `gcurve_r[v] + gcurve_b[v] == 2 * default[v]` to
within one table step on every entry the stage can reach. The engine's 0.0001 floor clamps R's dip on a few entries
below `Y[0]`, which the Y line never indexes. G takes `k` of each offset; between knots the natural spline dips it
below the default by at most 42 table steps (0.16 of an 8-bit code, at Shade, near 0.23).

A pixel's green-magenta move through the stage is `dG(g) - (dR(r) + dB(b)) / 2`. Each term depends on one channel
only, so the tables bound it for every pixel. All numbers are in 8-bit codes, measured by
`FilmV3NeutralLeansGreenNeverMagenta`:

* **Neutral (R = G = B):** the move is G's share, so a neutral leans **toward green, never toward magenta**: every
  grey level stays within [-0.08, +0.73] Night, [-0.13, +1.10] ArtificialLights, [-0.17, +1.47] Shade and
  [-0.15, +1.32] BrightSun. The test asserts [-0.5, +2.5], with the lean at least 60% of `k w`.
* **Any pixel at all:** [-8.9, +6.7] Night, [-13.4, +10.0] ArtificialLights, [-17.9, +13.4] Shade and
  [-16.1, +12.1] BrightSun. The extremes need channels sitting on opposite ends of the tone line, for example G near
  white with R and B in the lifted shadows. Most of the bound is the Y line alone, which, like any tone curve, moves
  chroma: Film's Y line with default R, G, B gives ±6.4 / ±9.6 / ±12.7 / ±11.5. The test pins the bound below
  [-9.0, +6.7], [-13.4, +10.1], [-17.9, +13.5] and [-16.1, +12.1].
* **#319's coloured set, at Shade:** amber (0.72, 0.45, 0.18) -0.40 and sodium (0.90, 0.50, 0.10) -2.51 move toward
  magenta. Teal (0.18, 0.45, 0.72) +1.27, sky (0.30, 0.55, 0.85) +1.00 and cyan (0.10, 0.50, 0.90) +5.32 move toward
  green, and skin (0.80, 0.55, 0.35) moves +2.27, also toward green (v1 moved skin toward magenta). Each direction is
  v2's; the other scenes scale with `s`, and the test pins each direction at every scene.

The card's no-magenta tolerance is judged on the **venue picture mean** (over the mid-luma band of real footage), plus
an eyeball check for any magenta, purple, mauve, mint or olive cast. It is not judged per saturated pixel.

**Why it costs nothing per pixel.** The gradation curves are applied unconditionally on every route (identity
tables when unused): the CPU 16-bit loop, both direct8 kernels, and the CUDA display shader, which composes them
into its one creative-curve texture, the Y line included. Direct8 eligibility and the display shader's refused stages
do not look at them. A Film grade is a one-time spline rebuild and one texture upload when it is applied.

**The user's curve wins.** If the receipt's gradation curve is not the default (numerically: four lines, each
exactly the two identity points within 1e-6; an empty string counts as default), Film does **not** overwrite it: it
lays the tone deltas only and reports `grade=skipped_user_curve`.

**The baseline.** The curve Film replaced is kept in the receipt element `lookAssistBaselineGradationCurve`, written
**only while it is non-empty** (a Classic or Cinematic receipt carries no such element; Classic's is byte-identical to
before, Cinematic's differs only by its strengthened sliders). Look Assist's baseline
restore (GUI `restoreLookAssistBaseline`, the safety fallback, headless `restoreHeadlessLookAssistBaseline`) puts
that curve back and clears the element, so every analysis measures at the user's own curve. Capturing a fresh
baseline does the same first. Switching Look Assist off, or re-running as Classic or Cinematic, therefore leaves no
trace of the grade.

The curve goes back only while Film still **owns** it (`lookAssistFilmOwnsGradationCurve`): while it is, point for
point (within 1e-6), a curve Film lays for one of the scenes. That covers the v3 curves and the **legacy v2 and v1
curves** (12 curves in all). A receipt saved under #328 with a v2 curve, or under #319 with a v1 curve, is still put
back by Look Assist off, and a Film re-run over it lays v3 (`AV2LaidCurveIsStillRestoredByLookAssistOff`,
`AV2ReceiptReRunAsFilmLaysV3`, `AV1LaidCurveIsStillRestoredByLookAssistOff`, `AV1ReceiptReRunAsFilmLaysV3`). The v2 and
v1 builders, `lookAssistFilmGradationCurveV2()` and `lookAssistFilmGradationCurveV1()`, are kept byte for byte for that
reason and for the frame-locked comparison below. Neither is selectable anywhere.

If the user edited the laid curve (say, added a Y point), the edit is the user's curve. The restore keeps it and still
clears the element, which retires Film's ownership, and a later Film run reports `grade=skipped_user_curve` over it.
The GUI judges ownership on the curve the widget shows, headless on the receipt's. The white balance stays Classic's
by construction, as for Cinematic. Headless batch exports CDNG (raw), so the grade never reaches a CDNG; headless only
keeps the receipt consistent.

### Frame-locked v1 / v2 / v3 comparison

On CPU, the venue's flavor legs present different frames at a tile, so a v1 column from another run is not
like-for-like. Instead, `LookAssistFilmGrade.DumpTablesWhenAsked` (pipeline tests, only when
`MLVAPP_FILM_TABLE_DUMP_DIR` is set) writes the engine-built tables of v1, v2 and v3 for every scene, and of the four
pre-registered v3 candidates (with their C++ table gates printed). Each table is `film-<v1|v2|v3>-<scene>.u16` (or
`film-v3-<C1..C4>-<scene>.u16`), 4 x 65536 uint16 LE, in Y, R, G, B order.

`tools/profiling/look-flavor-diff.py regrade` lays them over ONE Cinematic capture. For each 8-bit value `c` it
computes `T_ch[T_Y[c * 257]]` and divides by 257, rounding, and writes a Cinematic | v1 re-grade | v2 re-grade strip
plus `regrade-metrics.json` with S, GA and MAD per tile. With `--v3-table` it adds a v3 column (four 960 px columns,
`regrade-cinematic-v1-v2-v3.png`), the v3 metrics, `dSRatioV3OverV2` and the warm-cool lean change `dLean` of each
re-grade; without it the re-graded tiles are byte-identical to before (the sheet header and `regrade-metrics.json` now
also carry the capture-bound state and `stateDisagreements`). Gradation is the last stage before AgX, LUT and filter, so the
re-grade is the engine's picture only when the capture had all three **off**, was rendered at **Film's own tone row**
and had **no grade laid yet** (a graded capture would be graded twice). A state file's own claim is not a binding, so
since LOOK-REGRADE-CAPTURE-BOUND-STATE-1 the tool **derives** that state from the capture's own records, each read by
path and hash-checked from the sha256 the caller pins for the capture's dual-venue receipt (`--capture-receipt`,
`--capture-receipt-sha256`): the tone from the receipt's flavor fields (one flavor, reported and honoured by the app),
the grade from the `result.json` the receipt hashes (`visualQuality.lookAssist.presetGrade`), and AgX, LUT and filter
from the committed look receipt (`.marxml`) its leg spec binds. Any field no record binds, a receipt that is missing or
not the pinned bytes, or two flavors named, is `REGRADE_INVALID` (exit 18) with a named reason, before any table or frame
is read. `--cinematic-state` is now an annotation: where it contradicts the receipt the tool says so
(`REGRADE_STATE_DISAGREES`, `stateDisagreements`) and the receipt wins. Round r2 tightened the chain: only a production
receipt with a PASS or FAIL outcome is read; its committed leg spec must be for the same leg, card and clip, and
`admission.headCommit` must be a commit; the `result.json` must also show the app applied that look (`log.visualState`
with `look_assist_enabled=1` at the derived flavor and `receipt_supplied=1`, `log.lookAssistApply` naming the flavor
and the same grade, `inputBindings.receipt` hashing to the look receipt); the look receipt is read only in the canonical
shape the app's `ReceiptLoader` reads identically; every bound frame is checked (plain files that hash to the manifest,
PNG signatures, strict sidecars with unique integer indices) before any imaging import; and the clip, venue, build and
receipt labels must be the capture's own (`capture-label-mismatch`). The receipt itself is judged by the one dual-venue
validator every receipt reader uses (`Test-DvReceiptValid`, through `tools/profiling/regrade-receipt-verdict.ps1`, as
`New-VenueFlavorPair.ps1` does): only status `ADVISORY` on the pinned bytes, for a look leg, is evidence. The app's
literal trace lines (`log.raw`) and the hashed run log must say what the parsed records say, and a valid run takes no
`--film-*` side (`film-side-unbound`: that side is bound to no receipt). The app lays Film's grade whenever it applies
Film, so no capture today is Film-toned and ungraded: a valid Film re-grade waits on a producer for one.
`--illustrative` still composes an eyeball-only strip, marked `valid=false` with every reason; it is never evidence.

Licence: the control points are original and are evaluated by the already-vendored `tk::spline`; no third-party
LUT or colour-science maths is borrowed.

## Kodak Vision3 50D

Kodak and Vision3 are trademarks of Eastman Kodak Company. This mode is an original approximation: its control points
are original, and no Kodak LUT or data is used. It is not affiliated with or endorsed by Kodak.

The owner's pick from the 2026-10-15 preview sheet (look C, "Vision3 50D clean"): crisp contrast, a neutral colour
balance, richer colour. **Kodak Vision3 50D = its own tone row (with the vibrance delta) + its own gradation curve**
(`vision50d-v1`): a crisper Y line and a near-neutral R / B mirror at one knot. The machine spelling is `vision50d`; the
GUI label is *Kodak Vision3 50D*. The curve is laid exactly where and how Film's is (only over a default curve, the same
baseline element), and the restore puts either grade's curve back (`lookAssistGradeOwnsGradationCurve`). The recipe, its
table, the vibrance ladder, the gates and the measured numbers are in
[look-assist-vision50d.md](look-assist-vision50d.md). The curve ships at strength `s = 0.70`: the M16-1243 re-grade
lean gate (R2) failed at `s = 1` and passes at `s = 0.70` with a thin margin (+0.005619 against B = 1.5 / 255; the R2
row of that page's re-grade table).

## Each flavor's own tone (LOOK-ASSIST-FLAVOR-DISTINCT-1)

The owner (2026-11-29): *"Can we be sure that these dont look too similar? I want them distinct."* Until this card,
Film grade and Kodak Vision3 50D laid **Cinematic's** tone row (Vision50d + 12 vibrance), so the three graded flavors
differed only by their gradation curves and read as one look (the measured before / after matrix is in the card's PR).
Now every graded flavor lays its OWN row (`lookAssistFlavorDeltasForScene()`), each in its
own corner of the look space, and the white balance and exposure are still Classic's in every flavor:

* **Cinematic** -- the punchy S-curve: the most contrast, shadows pressed well down. Its table (above) was
  strengthened by this card (it was +20..+40 contrast, -10..-20 shadows) so it separates from Classic.
* **Film grade** -- matte: less contrast than Cinematic, **lifted** shadows (with film-v3's black lift), muted colour,
  so the teal / warm split reads as the grade.
* **Kodak Vision3 50D** -- clean vivid daylight stock: crisp contrast with open shadows and brighter, less-rolled
  highlights, and by far the richest colour (the vibrance column includes `kVision50dVibranceDelta`, +12). BrightSun
  keeps the full +43 daylight punch; Shade and ArtificialLights moderate vibrance to +34 so shaded neutral and skin
  regions stay free of clipped saturation or cast; Night moderates vibrance to +48 and opens the shadows further (+30)
  so dark footage stays distinct without over-amplifying shadow noise or drifting from the GPU display shader.
* **ARRI Alexa** -- clean neutral blacks (no lifted matte fade), anchored shadows, gentle lower contrast, a long
  strictly concave soft highlight roll-off, and organic skin-friendly saturation (below).

A test pins each table against the code (`LookAssistFlavors.TheDocumentedFlavorToneTablesAreTheCodeTables`).

Film grade:

<!-- film-tone-table:begin -->
| Scene | Exposure | Contrast | Pivot | Shadows | Highlights | Vibrance |
|---|---|---|---|---|---|---|
| Night | 0 | +22 | -6 | +62 | -10 | -38 |
| ArtificialLights | 0 | +22 | -6 | +62 | -10 | -38 |
| Shade | 0 | +22 | -6 | +62 | -10 | -38 |
| BrightSun | 0 | +22 | -6 | +62 | -10 | -38 |
<!-- film-tone-table:end -->

Kodak Vision3 50D:

<!-- vision50d-tone-table:begin -->
| Scene | Exposure | Contrast | Pivot | Shadows | Highlights | Vibrance |
|---|---|---|---|---|---|---|
| Night | 0 | +56 | -7 | +30 | +18 | +48 |
| ArtificialLights | 0 | +32 | -5 | +24 | +20 | +34 |
| Shade | 0 | +56 | -5 | +8 | +24 | +34 |
| BrightSun | 0 | +30 | -5 | +16 | +18 | +43 |
<!-- vision50d-tone-table:end -->

ARRI Alexa:

<!-- alexa-tone-table:begin -->
| Scene | Exposure | Contrast | Pivot | Shadows | Highlights | Vibrance |
|---|---|---|---|---|---|---|
| Night | 0 | -22 | +6 | +2 | -60 | -34 |
| ArtificialLights | 0 | -38 | +14 | -24 | -80 | -12 |
| Shade | 0 | -38 | +14 | -24 | -80 | -12 |
| BrightSun | 0 | -38 | +14 | -24 | -80 | -12 |
<!-- alexa-tone-table:end -->

### The distinctness floor

`tests/pipeline/test_look_assist_flavor_distinctness.cpp` renders every flavor -- the exact sliders
`presetForLookAssistScene()` gives it and its gradation curve, through the real processing engine (the tracked tiny
fixture's receipt-applied processing object) -- over four synthetic scene-linear test scenes: **daylight** (a 24-patch
colour chart, skin tones and a grey ramp; BrightSun rows), **low key** (the chart at 1/8 light, a near-black field and two
lamps; Night rows), **skin** (eight large skin tones, deep to fair, plus the chart; Shade rows) and **high contrast** (the
chart in shadow beside the chart in sun, with an eight-stop ramp; ArtificialLights rows). For every pair of flavors and every
scene it measures the per-pixel CIEDE2000 colour difference (sRGB D65 to CIELAB; the formula is checked against Sharma,
Wu and Dalal's reference pairs) and requires, in every scene, **whole-frame mean dE00 >= 3.5** and **subject mean
dE00 >= 4.0** (every pixel but the flat background field: the chart, skin, ramp and lamps, where the eye looks). The usual
tolerance bands read dE00 below 1 as not perceptible, 1 to 2 as visible on close inspection, 2 to 3.5 as visible at a
glance and 3.5 to 5 as a clear difference; a look picked from a list must be a clear difference, so the floor is the
bottom of that band, and over the subject 4.0, the top of "visible at a glance" plus half a unit, so a dark frame's
black field cannot hide a weak look. The p95 is reported, not pinned: a whole-picture look moves every pixel a little,
and a tail floor would reward wrecking a few patches. The low-key scene binds (most of its pixels are dark); the
tables were tuned with the test's sweep (`MLVAPP_FLAVOR_DISTINCT_SWEEP`), one lever at a time first. A future tweak that
lets two flavors converge fails that test, by name and scene. `ReportTheMatrixBeforeTheFlavorsWereSeparated` prints the
pre-card matrix for comparison, and with `MLVAPP_FLAVOR_DISTINCT_OUT=<file>` the main test writes the full matrix plus a
tone (ramp L* p05 / p50 / p95), chroma, skin-hue, foliage-hue and neutral-lean summary per flavor and scene.

## ARRI Alexa

ARRI and ALEXA are trademarks of ARRI AG. This mode is an original approximation of the Alexa's LogC-to-Rec.709 (K1S1-
style) character: its control points are original, and no ARRI LUT or data is used. It is not affiliated with or endorsed
by ARRI. The machine spelling is `alexa`; the GUI label is *ARRI Alexa* (owner ruling 2026-11-29: *"Lets also have one
that looks like Arri Alexa ... Feel free to use the name despite trademark."*). None of the four earlier flavors was
Alexa-like (Cinematic and Vision50d are the two most contrasty, Film grade is a split-tone grade), so it is a new flavor,
not a rename.

**ARRI Alexa = its own tone row (above) + its own gradation curve (`alexa-v1`).** The tone row gives clean anchored
shadows, gentle lower contrast, a strong highlight-slider roll-off, and organic skin-friendly vibrance. The curve, each
control point `y = x + s * (y_full - x)` at the scene's strength `s` (`kAlexaGradeStrength`: Night 0.70, every other
scene 1.0):

<!-- alexa-table:begin -->
| Line | Knots at full strength |
|---|---|
| Y | (1e-5, 1e-5) (0.18, 0.162) (0.45, 0.418) (0.70, 0.630) (0.88, 0.766) (1, 0.844) |
| R | (1e-5, 1e-5) (0.35, 0.354) (0.65, 0.657) (1, 1) |
| G | (1e-5, 1e-5) (0.35, 0.351) (0.65, 0.651) (1, 1) |
| B | (1e-5, 1e-5) (0.35, 0.347) (0.65, 0.646) (1, 1) |
<!-- alexa-table:end -->

* **Y:** a clean neutral black toe (zero lifted matte fade, unlike Film grade) and a strictly concave, progressively
  softer shoulder from midtones through white (0.844, chord slopes 0.948 -> 0.848 -> 0.756 -> 0.650): highlights
  compress organically instead of clipping, the Alexa's signature.
* **R / B:** R a little up and B a little down through the mid-tones: skin reads neutral to slightly warm and greens turn
  a little toward yellow. At every knot the neutral lean is warm and at most 3 / 255 (B - R), inside the colour-cast
  safety's 4 / 255, and the green-magenta lean is within 1.5 / 255
  (`LookAssistFlavors.TheAlexaCurveIsOwnedOnlyByItsGradeAndLeansWarmWithinTheCastSafety`).
* The curve is laid exactly where and how Film's is: only over a default curve, the same baseline element, and the
  restore puts it back (`lookAssistGradeOwnsGradationCurve` includes `lookAssistAlexaOwnsGradationCurve`, which
  recognises both the polished and legacy pre-polish `alexa-v1` shapes so receipts saved before the polish still restore
  cleanly on Look Assist off). Its grade id is `alexa-v1`, reported as ` grade=alexa-v1|skipped_user_curve` after `flavor=`.

## Choosing the flavor

Layers, first non-empty one wins (`lookAssistSelectFlavor()`):

1. `MLVAPP_LOOK_ASSIST_FLAVOR=classic|cinematic|film|vision50d|alexa`: for runs (the venue legs set it). Case and whitespace do not matter.
2. The receipt's `<lookAssistFlavor>` element, which the headless / batch path reads. It is **written only for a
   non-Classic flavor**, so a Classic receipt is byte-identical to what it always was; absent means Classic.
3. The GUI's *Look Assist flavor* selector next to *Auto Look Assist*, persisted as the app setting
   `lookAssistFlavor` (default `classic`). Changing it with Look Assist on **re-runs the analysis** with the new
   flavor: the "already applied" marker (`LookAssistAppliedMarker::flavorChanged`) forgets the clip so the
   toggle's frame-ready step does not skip it, and the result line logs `flavor=<new>`. A receipt that declares
   a flavor shows it in the selector when it is loaded.

An unknown value is **Classic**, never a fall through to a lower layer, and is logged: the headless applier prints
`[BATCH] WARNING LOOK_ASSIST unknown flavor '<value>' from <env|receipt>; using classic`, the GUI logs
`look_assist.flavor.unknown_value` (for the environment, the app setting **and** a receipt element, through the one
rule `lookAssistSelectorValueForReceipt()` / `lookAssistSelectFlavor()`; an unknown receipt value shows Classic in
the selector and is corrected on the receipt).

## Dynamic white balance

For each sampled frame, the sampler compares the same pixel positions in the graded anchor
and sample. Bypassing the isolated RAW solve requires at least 128 shared low-chroma
midtones (luma 40–215) covering a quarter of the image and a mild cast in both frames.
When the patch is missing or rejected, the paired fallback can use dimmer neutral pixels.
With too little common evidence, the anchor white balance remains in effect.
Exposure continues to use the whole image.

Private sampling checks the live RAW linearisation table against every private
decoder and keeps the selected Dual ISO mode, including Off. A decoder that
could not apply all four grade curves cannot contribute samples. An internal dark
frame must actually be subtracted on each metered decode and successful RAW patch
solve. A failed subtraction invalidates the curve, even when RGB decoding succeeds.

For HQ Dual ISO, the private decoder keeps the signed calibration method
and the exact exposure and black delta captured at launch. This matters
when resetting exposure or black level. Either reset enables the selected
matching method even if the other reset is still pending. Sampling refuses
an inconsistent manual method with a missing value. A refused launch
leaves no new task to wait for. The completion record identifies the calibration used for sampling.
Play reads the live calibration again so a later change is detectable.

Strict dynamic replay requires a measured anchor, every scheduled sample, and at least one
measured non-anchor frame. A stable curve may have one key. An interrupted or partial pass
cannot certify stability. Completion and the end of the Play action must agree on the loaded
clip generation, active receipt, curve, grade, cut and refreshed position. Reopening the clip
or replacing the receipt requires fresh evidence. A replay check does not prove presentation.

## Reporting

With Dynamic on, when an automatic white balance shift triggers a green cast or a floor-lifted AWB risk, Look Assist
first checks the original temperature and tint at the selected exposure. It renders one fresh
thumbnail with the same grade. A verified neutral result keeps the exposure, contrast, vibrance,
flavor and curve. The batch log records `safety_wb_retreat` and the decision
`retreated-to-baseline-wb`. A failed render, inadequate samples or a remaining cast leaves the
existing exposure retreat and safety fallback in force. Saved keyframes keep their original values.

The flavor applied is always reported, appended to the end of the existing lines (never inserted):

* GUI `look_assist.apply.result`: `... next_serial=<n> <decision trace fields> flavor=<classic|cinematic|film|vision50d|alexa>` (the trace is LOOK-ASSIST-DIAG-LOGGING-1's, `has_ev100=` .. `playback_scale=`; flavor comes after it).
* GUI `look_assist.apply.async_dispatch`: `... floor_lifted=<0|1> flavor=<...>`.
* Headless `[BATCH] LOOK_ASSIST applied ...`: `... initialPatchFinalChroma=<x> <decision trace fields> flavor=<...>`.
* On those three lines a Film apply appends ` grade=<film-v3|skipped_user_curve|none>` after `flavor=`, and a Kodak
  Vision3 50D apply ` grade=<vision50d-v1|skipped_user_curve>` (an ARRI Alexa apply ` grade=<alexa-v1|skipped_user_curve>`); Classic and Cinematic lines carry no `grade=` field (they stay byte-identical), and a reader takes its absence as `none`. The
  venue's GUI-smoke result carries it as `visualQuality.lookAssist.presetGrade`.
* `gui_smoke.visual_state`: `... gpu_preview_processing_reject_reason=<r> look_assist_flavor=<...|none>`. It
  names a flavor only for a look that is on screen: `none` until an analysis lands, and `none` again after the
  safety fallback restored the baseline (a sheet is then never labelled with a grade it does not show). This is
  what the venue job reads: its summary carries `lookFlavorReported`, and the leg receipt's
  `look.lookFlavorHonored` is `true` only when the app's own report equals the flavor the leg asked for
  (see [dual-venue-evidence.md](dual-venue-evidence.md)).
* The receipt: `lookAssistFlavor` (non-Classic only). It records the flavor that was **applied**, never the
  merely selected one: `setReceipt` and the venue telemetry read the same holder (`LookAssistFlavorOutcome`),
  which an analysis fills when it lands. After a **safety fallback** restored the baseline sliders (for example
  the global-green-cast guard) the receipt names Classic (the element is then left out of the file), so a
  Cinematic selector never exports a Cinematic label over baseline sliders. A clip with no recorded outcome (Look
  Assist off, or the analysis still pending) keeps the selector's value, which is the clip's setting. Switching
  Look Assist off, or an analysis starting, clears the outcome.

## Tests

* `tests/console/test_look_assist_flavors.cpp`: Classic equals master's preset on a 5808-line grid (golden hash
  dumped from an unchanged master tree); the table; Cinematic = Classic + table (clamped), exposure exactly
  Classic's (including a BrightSun display-meter lift), deterministic, never the white balance; laying the flavor
  over a Classic preset is the Cinematic preset; the selector's layers and the unknown-value rule; an unknown
  receipt value resolves to Classic plus a warning; **behavioural**: after a Classic apply, a flavor change makes
  the marker forget the clip so the analysis runs again and grades Cinematic (a mutation that does not clear the
  marker fails it); **behavioural**: a Cinematic selection that ends in the safety fallback records no Cinematic
  flavor on the receipt, a normal Cinematic success records it (a mutation that stamps the selector fails the
  source pin on `setReceipt`; one that records a fallback as applied fails the holder test); the receipt element is read and written only for a non-Classic flavor; every preset call in
  both consumers passes the flavor; the scene verdict stays flavor-blind; the GUI selector and the environment
  both reach the analysis.
* `tests/pipeline/test_look_assist_flavors.cpp`: on the tracked fixture frames, Classic reproduces master's
  receipt sliders, applied line (but for the appended field) and rendered-picture sha256
  (`tests/fixtures/look_assist_flavor_classic_baseline.txt`); Cinematic changes only the documented sliders, keeps
  the white balance and the headless picture, and is a different, deterministic picture once the sliders are
  applied; an unknown environment value is Classic with a warning; the receipt element sits below the
  environment. With `MLVAPP_FLAVOR_SHEET_DIR` set, `LookAssistFlavorsFixture.ContactSheets` writes raw | classic |
  cinematic renders of the tracked fixtures (fixture renders only) for model judging. A Film column there was
  deferred (not shipped); Film's fixture picture is covered by `FilmIsADifferentGradedPictureFromCinematic` instead.
* Distinctness (LOOK-ASSIST-FLAVOR-DISTINCT-1): `LookAssistFlavorDistinctness.EveryPairOfFlavorsIsVisiblyDifferentInEveryScene`
  pins mean dE00 >= 3.5 for every pair in every test scene; every graded flavor is Classic plus its own row on the whole
  grid (`EveryGradedFlavorIsClassicPlusItsOwnTableOnTheWholeGrid`) and the tone tables above are the code's
  (`TheDocumentedFlavorToneTablesAreTheCodeTables`). ARRI Alexa: the selector (`AlexaIsOneMoreSpellingOfTheSameSelector`),
  the curve's ownership and lean (`TheAlexaCurveIsOwnedOnlyByItsGradeAndLeansWarmWithinTheCastSafety`), the GUI selector
  (`TheGuiSelectorOffersKodakVision3_50DAndArriAlexa`) and the GPU parity cases `look_assist_alexa_night_real_frame` and
  `look_assist_alexa_shade_real_frame`.
* Film grade (film-v3): the documented table is the code's and Film's tone is its own row; the selector accepts `film`;
  the curve built through `processingSetGCurve` keeps `|r + b - 2 default| <= 2` on every reachable entry, G never a
  whole code below the default, and Y the lift / shoulder line (`FilmV3CurveIsTealGoldWithANeutralLean`); the neutral
  ramp's blue-amber lean is within 1.5 / 255 at every scene (`FilmV3RampLeanIsNeutral`); v3, v2 and v1 are three
  different curves (`FilmV3IsNotV2`); a neutral leans toward green, never magenta, and every pixel moves within the
  documented bound (`FilmV3NeutralLeansGreenNeverMagenta`); v3's split is at least 3x v1's and 0.70x v2's
  (`FilmV3IsMateriallyStrongerThanV1`); skin keeps its hue (`FilmV3SkinPatchesKeepTheirHue`); blacks lift and whites
  roll, every table monotonic (`FilmV3LiftsBlacksAndRollsWhites`); the v3 tables and the legacy v2 and v1 tables are
  pinned by sha256 and sampled values (`FilmCurveIsPinned`, `FilmV2CurveIsPinned`, `FilmV1CurveIsPinned`); a v2 or v1
  curve on an old receipt is still Film's own (`AV2LaidCurveIsStillRestoredByLookAssistOff`, `AV2ReceiptReRunAsFilmLaysV3`,
  `AV1LaidCurveIsStillRestoredByLookAssistOff`, `AV1ReceiptReRunAsFilmLaysV3`); a user curve is kept and reported; the baseline
  round trip leaves a re-run-as-Classic receipt identical to a Classic-only one; a user's edit of the laid curve
  survives a Classic re-run and Look Assist off, with the element gone (`AUserEditOfTheFilmCurveIsKeptAndRetiresFilmsOwnership`,
  `AUserEditAfterTheFilmGradeIsKeptByAClassicReRunAndByLookAssistOff`); Look Assist off changes nothing;
  the white balance is Classic's on the fixtures; the CUDA display shader and the CPU direct8 route both take the
  Film curves, Y line included (`EngineAnchoredLookAssistFlavorsMatchEngineWithReceiptSCurve`, cases
  `look_assist_film_v3_night_real_frame` and `look_assist_film_v3_shade_real_frame`).
* Kodak Vision3 50D (vision50d-v1): the console tests (selector, receipt, table, T7 preset, decisions, T8 ownership, GUI
  selector, result lines), suite `LookAssistVision50dGrade` (T1..T6), the fixture gates and headless ownership cases in
  `LookAssistFlavorsFixture`, and the GPU parity cases `look_assist_vision50d_night_real_frame` and
  `look_assist_vision50d_shade_real_frame`. Listed by name in [look-assist-vision50d.md](look-assist-vision50d.md).

## M16-1243 cast: #286 findings (measure-only, closed unmerged)

PR #286 (LOOK-ASSIST-M16-CAST-6, branch `product/LOOK-ASSIST-M16-CAST-6`, head `0142c7fc`, stacked on #283 / #282 /
#280) measured why Look Assist leaves a purple / magenta cast and floor blocks on the benchmark clip M16-1243. It was
measure-only: its probes (`MLVAPP_LOOK_ASSIST_DISO_MATCH_TRACE`) sit in the `match_exposures` hot loop, and with the
variable unset the picture was unchanged. **It is closed unmerged (owner ruling 2026-10-13, CoS #286 ACK) and its probes
are not salvaged**: card M16-CAST-PROBES-SALVAGE-1 is retired, and its "land them behind a switch" option went with the
colour goal. This section is the record of what it found. Nothing here describes shipped behaviour.

**Source of every number below:** the one Bachelor trace leg, receipt `908aea7b-768b-4951-b58c-0ff44d47149d`
(`.claude-state\dual-venue\receipts\DUAL-VENUE-EVIDENCE-1\m16-1243-look-scale2-trace\bachelor\`; leg
`m16-1243-look-scale2-trace`, CPU scale-2 classic, build `0142c7fc`, HEALTHY, 1743 s of arms, source 603/600, scale
honoured), three frames (f0, f374, f749). The tables were produced by `analyse.py` into
`.claude-state\fleet-runs\lane-LOOK-ASSIST-M16-CAST-6-r3-20261007T0240Z\analyse.txt`, and the lane's own account is that
run's `summary.md` (r1 and r2 ended BLOCKED-REDIRECT on the C: disk floor and measured nothing). The levels and OLS P2
numbers for the unmodified recon first came from CAST-5's leg, receipt `201a0492` (PR #283).

### What each probe or arm did

| name | what it is |
|---|---|
| **P2r** (`dualiso_robust_fieldratio`) | A robust per-channel field-ratio fit beside P2's OLS on the same doubly valid samples: Theil's split-sample estimator on at most 20k samples, plus binned-median slopes in bands B1 (128..1024), B2 (..4096), B3 (..0.9 x clip). |
| **Q0** (`dualiso_q0_estimate`) | Fit-free: the median of (Gr-black)/(Gb-black) per ISO field inside each hardware row pair. A = log2(m_dark / m_bright), also split by Gr column x mod 8. |
| **X0** (llrawproc) | An isolated run that skips every pre-dual-ISO step (dark frame, vertical stripes, focus / bad pixels, pattern noise) and tells the recon no dark frame was subtracted. The trace logs `pre_steps=2 pre_applied=2` on the clip, which the lane read as vertical stripes being the only step the receipt-less open enables (5D Mark III, MainWindow.cpp:14753-14758). |
| **R0** | The reference render: the recon as it is, no arm override. |
| **A11** | CAST-5's per-channel field-match arm (#283); not restated here. |
| **A11g / A11b / A11s** (the split A11 arms) | A11g: G1 (Gr) only. A11b: B only. A11s: slopes with the global black delta (the global `bd`). |
| **A11r** | A11 with P2r's band-2 (B2) factors. |

Each arm rendered at three balances: **LA** (Look Assist's own white-balance decision made on that arm's own render),
**PIN** (3.80 / 6724 / 0) and **AS** (as-shot). A thread-local capture of the HQ recon's 16-bit Bayer output (linear,
before white balance) over R0's overexposed map gave SEAM and BLOCK. OLIVE, PSH, LAV and MEANBR are display metrics on
R0's fixed masks. NEUTRAL (the cast inside hand-picked neutral boxes, bar <= 8) was computed offline from the PNGs. Neutral
pass was defined in advance as NEUTRAL <= 8 on every neutral box, |MEANBR| <= 10, and OLIVE <= max(1.5 x R0's OLIVE,
R0's OLIVE + 2 pp). The PR body does not define LAV and PSH beyond "display metrics on R0's masks"; their code is in
`analyse.py` of the r3 run dir.

### Measured result: the field asymmetry (receipt `908aea7b`), R0 -> X0

| frame | P2 G1 ev | P2 B ev / bd | P2r G1 Theil-Sen ev (G2 beside it) | Q0 A | dark G1 / G2 p99.99 under X0 |
|---|---|---|---|---|---|
| f0 | 4.966 -> 3.979 | 3.765 / -50.67 -> 3.980 / 20.52 | 4.993 -> 3.983 (3.989 -> 3.986) | -0.229 -> 0.000 | 3913 / 3916 |
| f374 | 5.002 -> 3.984 | 3.718 / -86.11 -> 3.984 / 20.63 | 4.985 -> 3.982 (3.982 -> 3.979) | -0.931 -> 0.000 | 3324 / 3318 |
| f749 | 4.953 -> 3.979 | 3.908 / -52.16 -> 3.980 / 20.38 | 4.992 -> 3.986 (3.989 -> 3.988) | -0.910 -> 0.002 | 7997 / 8014 |

R and G2 stay at about 3.98 EV throughout. Q0 shows the asymmetry sits in the **bright** field (bright Gr reads 1.17 /
1.91 / 1.88 x Gb on f0 / f374 / f749; the dark field is symmetric) and is uniform across x mod 8 (A -0.22 / -0.23 /
-0.23 / -0.24 at columns 1 / 3 / 5 / 7 on f0, similar on the others), so the sub-lattice clause did not fire. R0's dark
Gr top tail is about 1.86x Gb (p99.99 5540 vs 3923 on f0); under X0 it matches (3913 vs 3916). `noise_samples=0`
(noise defaults to 8.00): recorded, not fixed. P1's map is 1808x2268 on every frame, so M16-1243 takes no GBRG row skip.

### Measured result: the arms at LA (receipt `908aea7b`)

Per frame f0 / f374 / f749 (LA balance, temp/tint, was R0 6000/0, 6500/0, 6000/0 and X0 6000/0, 6342/0, 6000/0):

| arm | SEAM | BLOCK | PSH | OLIVE | NEUTRAL | MEANBR |
|---|---|---|---|---|---|---|
| R0 | 0.558 / 0.556 / 0.530 | 1.111 / 1.139 / 0.898 | 23.2 / 18.6 / 23.7 | 17.2 / 10.4 / 0.9 | 36.9 / 38.8 / 47.4 | 25.5 / 41.4 / 39.5 |
| A11 | 0.995 / 0.602 / 1.354 | 0.155 / 0.153 / 0.623 | 0.3 / 0.3 / 0.5 | 93.7 / 84.0 / 88.6 | 41.1 / 42.1 / 21.9 | -40.6 / -9.5 / -43.7 |
| A11g | 0.438 / 0.486 / 0.436 | 0.178 / 0.182 / 0.596 | 38.4 / 28.6 / 41.1 | 17.8 / 10.6 / 0.8 | 41.8 / 40.8 / 34.6 | 22.1 / 37.3 / 35.7 |
| A11b | 0.987 / 0.677 / 1.606 | 1.119 / 1.078 / 0.928 | 0.0 / 0.0 / 0.1 | 88.1 / 76.7 / 84.5 | 37.0 / 47.4 / 53.4 | -14.6 / 18.0 / -17.5 |
| A11s | 0.336 / 0.449 / 0.452 | 0.252 / 0.282 / 0.592 | 61.1 / 55.5 / 60.0 | 16.5 / 9.0 / 0.0 | 42.8 / 43.0 / 38.4 | 23.8 / 38.9 / 35.0 |
| A11r | 0.738 / 0.494 / 0.613 | 0.876 / 0.287 / 0.586 | 0.3 / 28.8 / 30.5 | 85.4 / 11.8 / 11.0 | 35.4 / 38.7 / 8.8 | -27.5 / 12.8 / -1.6 |
| **X0** | **0.040 / 0.035 / 0.197** | **0.108 / 0.176 / 0.143** | 3.8 / 0.3 / 6.8 | 26.8 / 13.9 / 23.3 | **12.2 / 12.4 / 15.9** | -9.8 / 7.7 / 2.0 |

The PIN and AS columns for every arm are in `analyse.txt` and were in the PR body; they are not repeated here.

What the eyeball added (lane's own look at the LA montages and full frames; the skin, neutral and the other PIN crops
were generated but not all viewed): R0 is violet on dark clothing and shadows, with a lilac floor and teal stair-step
blocks on f374 and purple blotches on f749; A11 removes most blocks but turns the whole frame olive / orange-yellow
(f0, f749); A11g reduces the teal blocks but leaves a lilac-purple or blue-lavender floor; A11b is green / teal;
A11s is strongly violet (the worst PSH); A11r is a muted grey-mauve with faint lilac blocks on f374. **X0 is the only
arm without the purple / magenta cast**: a neutral grey floor, navy / black clothing, clean whites, with a slight cool
green-grey tilt on the f749 floor. Numbers and eyeball agreed.

### What was concluded

* **Decision row B (a bug card), on 3 of 3 frames.** R0 |Q0 A| was 0.23 / 0.93 / 0.91 and P2r's G1 sat 1.00 EV off G2
  on all three; under X0 |A| was <= 0.002 and P2r's G1 was within 0.004 EV of G2. The probes agree with each other (Q0
  is fit-free and sees what P2 / P2r see), so the asymmetry is not a probe artefact.
* **The cause is the pre-dual-ISO vertical-stripe correction.** On dual-ISO frames it rates the odd (Gr) columns of each
  RG row against a green of the next row, which with `is_bright=0110` is in the other ISO field (stripes.c:225-277); the
  ratio is clamped to +-1 EV (stripes.c:102) and applied where `pb < white && pa > black + 64` (stripes.c:417-424). That is a
  field-dependent gain on exactly the two odd-column channels, Gr (G1) and B, about 1 EV on bright-field Gr. The r1
  code-reading prediction was confirmed by the leg. It also explains the earlier "levels contradict one gain on G1"
  premise (it came from the stripes step).
* **No per-channel field match was needed, and none of the split A11 arms is a fix.** No arm passed the F numerics on any
  frame, and every arm failed Neutral at LA (the nearest miss is A11r on f749 at NEUTRAL 8.8, against 35.4 on f0 and
  38.7 on f374). X0 got closest but is not a Neutral pass yet: NEUTRAL 12.2 / 12.4 / 15.9 against <= 8, and OLIVE 26.8 / 13.9 /
  23.3 against R0's 17.2 / 10.4 / 0.9. That residual was left to the fix card's own measure.
* The recon has no per-channel field match (one global ev / bd in dualiso.c `compute_match_exposure_scalars`, a
  channel-mixed histogram match, and scalars only on the GPU-prep path); that finding stands but was not acted on.
* **Successor:** LOOK-ASSIST-DUALISO-VSTRIPES-1 (PR #295, queued 2026-10-07T06:52Z). Its r1 ended PARTIAL with the cast gone on
  M16-1243 (R0 byte-identical to X0 on 6/6 renders, eyeball neutral) and later rounds re-pinned fixtures; this section does not
  record that card's final outcome (not recorded here).

### Known gaps in the #286 record

* The 13 mutation tests, the console suite and the three-agent adversarial step were not run (disk floor in r1, out of scope in
  r3, no Agent tool in a headless lane). The mutants were staged in the r1 run dir's `tools\mutate.ps1`.
* The PR title still reads "BLOCKED disk, leg pending"; the body was updated to DONE row B in r3.
* r1 and r2 receipts do not exist (no leg ran); r3's `908aea7b` is the only trace-leg receipt.
