"""CONFORM-LEG-PLAYSECONDS-WITHIN-CLIP-1 -- a tracked leg spec never asks for more footage than its clip has.

DEFECT (HUB-TICK 20261110T0014Z, D12): legs/m16-1456-conform-{windowed,fullscreen}-s1.json asked for
``playSeconds: 25`` of M16-1456, whose source is 969 frames at 59.94 fps = 16.17 s. Since the clip-length gate
(tools/profiling/gui-smoke-length-gate.ps1, Test-GuiSmokeClipLength: ``remaining < WindowSeconds`` is CLIP_TOO_SHORT)
every such leg is refused before Play (receipt outcome INVALID SMOKE_RUN_FAILED), and a whole Bachelor bench
produced no usable leg. Nothing in the repo compared a leg's window with its clip, so the spec sat in tree
unnoticed for a month.

THE GUARD: for every clip whose source length the repo TRACKS, every tracked leg spec for that clip has
``playSeconds`` (+ the start offset, if the spec carries one) <= the clip's source seconds. The gate measures the
window in SOURCE seconds at the clip's NATIVE fps, conformed or not (docs/playback-clip-length-rule.md), so the
native-fps length is the right bound for a conform leg too.

KNOWN LENGTHS are frame counts at the header fps, taken from the facts the repo already pins in
test_playback_clip_length_gate.py (test_a_conformed_high_frame_rate_clip_is_gated_in_source_seconds_at_its_native_fps:
"969 frames at 59.94 fps (M16-1456's shape) ... 1667 frames (M16-1457's)"). No footage is read. A clip with no
tracked length is SKIPPED and named in the output; a length is never invented.

LOOK-ASSIST-GRADE-REFERENCE-CORPUS-1 r2 (adversary pass 3 A1, A2, A4, A8): the guards read a spec the way the runner does
and bound it by what the gate counts. (1) Keys: Invoke-VenueLeg.ps1 reads the spec with PowerShell ConvertFrom-Json and
PSObject property access, which bind names case-insensitively (`Look.PairedSeekFrames` IS look.pairedSeekFrames) and
refuse keys that differ only by case; spec_get does the same, and a case-duplicate key is flagged. (2) Window: the gate
sums every part of a spanned clip (gui-smoke-length-gate.ps1:195-243, compared at :321/:335), so the window is bounded by
KNOWN_CLIP_PLAYED_FRAMES (two-part M16-1457: 2859 frames = 47.70 s), not by the first part's 1667 header frames.
(3) playSeconds: Invoke-VenueLeg.ps1:339-340 defaults it to 25 and runs [int] on it (half to even, a numeric string
converts), so the guard judges that integer; a value [int] cannot convert is flagged. (4) The inventory is files only.
"""

from __future__ import annotations

import json
import random
import re
import shutil
import tempfile
import unicodedata
import unittest
from fractions import Fraction
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
LEGS = ROOT / "tools" / "profiling" / "dual-venue" / "legs"

# clipId -> (video frames in the MLVI header / VIDF blocks, native fps). Only what the repo itself pins.
KNOWN_CLIP_SOURCE = {
    "M16-1243": (937, 23.976),   # test_playback_clip_length_gate.py:177 (937 VIDF blocks are indexed) and :205-206 (39.08 s at 23.976 fps)
    "M16-1456": (969, 59.94),
    "M16-1457": (1667, 59.94),
}


# clipId -> the frames the APP loads and can seek to, and the frames the clip-length gate counts: every part of a spanned clip, as the repo pins them. Both
# the listed seeks and the play window are bounded by this count, not by the first part's header: two-part M16-1457 is 1667 header frames but 2859 played
# (test_playback_clip_length_gate.py:212 "counted 1671 frames where the app plays 2859", :949 total_frames=2859; gui-smoke-length-gate.ps1:195-243 sums
# every probed part). M16-1456 has no pinned whole-clip count, so its one pinned length (969) stands: conservative, never invented.
KNOWN_CLIP_PLAYED_FRAMES = {
    "M16-1243": 937,    # test_playback_clip_length_gate.py:177 (937 VIDF blocks are indexed)
    "M16-1456": 969,    # the only pinned length (KNOWN_CLIP_SOURCE)
    "M16-1457": 2859,   # test_playback_clip_length_gate.py:212 and :949
}

# Invoke-VenueLeg.ps1:339: a spec with no playSeconds plays 25 s.
RUNNER_DEFAULT_PLAY_SECONDS = 25
_INT32_MAX = 2**31 - 1


class AmbiguousKey(ValueError):
    """Two keys of one JSON object differ only by case; PowerShell ConvertFrom-Json refuses the spec ("keys with different casing")."""


def spec_get(obj: object, key: str, default: object = None) -> object:
    """Read `key` of a JSON object as the runner does: PowerShell binds property names case-insensitively, so `Look` and `PAIREDSEEKFRAMES` are look
    and pairedSeekFrames. Raises AmbiguousKey when two keys match (the runner's ConvertFrom-Json refuses such a spec). A non-object reads as `default`."""
    if not isinstance(obj, dict):
        return default
    hits = [k for k in obj if isinstance(k, str) and k.lower() == key.lower()]
    if len(hits) > 1:
        raise AmbiguousKey(f"keys {sorted(hits)} differ only by case (ConvertFrom-Json refuses the spec)")
    return obj[hits[0]] if hits else default


def _leg_name(spec: dict) -> object:
    try:
        return spec_get(spec, "legId")
    except AmbiguousKey:
        return "?"


def clip_seconds(clip_id: str) -> float:
    """The seconds the clip-length gate counts: every part's frames at the clip's native fps."""
    return KNOWN_CLIP_PLAYED_FRAMES[clip_id] / KNOWN_CLIP_SOURCE[clip_id][1]


def start_offset_seconds(spec: dict) -> float:
    """Seconds of footage skipped before Play, when the spec names a start frame (none does today)."""
    start = spec_get(spec_get(spec, "generatorArgs"), "startFrame")
    clip_id = spec_get(spec, "clipId")
    if isinstance(start, int) and not isinstance(start, bool) and start > 0 and clip_id in KNOWN_CLIP_SOURCE:
        return start / KNOWN_CLIP_SOURCE[clip_id][1]
    return 0.0


class RunnerConversionUnknown(RuntimeError):
    """pwsh, the one exact oracle of the runner's [int] of a string, is not on PATH or gave no readable answer: the string's window is not judged."""


_RUNNER_INT_OF_STRING: dict[str, int | None] = {}


def runner_int_of_string(text: str) -> int | None:
    """r21 (adversary pass 17 A1): what Invoke-VenueLeg.ps1:340's `[int]$spec.playSeconds` gives for a string playSeconds, asked of pwsh itself after
    ConvertFrom-Json, as the runner reads the spec. PowerShell's string conversion is no Python float(): '0x10', '0b10000' and '16l' are 16, '1kb' is 1024,
    '' is 0, '1,6' is 16 under the host culture, and '1_0' throws. None when the runner's [int] throws; RunnerConversionUnknown when pwsh cannot answer."""
    if text not in _RUNNER_INT_OF_STRING:
        runner_ints_of_strings([text])
    return _RUNNER_INT_OF_STRING[text]


def runner_ints_of_strings(texts: list) -> None:
    """Fill the runner_int_of_string answers for every text not yet known, from ONE pwsh process: each text is put in a spec as playSeconds, read with
    ConvertFrom-Json and converted with [int], one answer line per text. Raises RunnerConversionUnknown (and records nothing) when pwsh is absent, cannot
    start, or any answer is unreadable.
    r21 (adversary pass 18 A3, A4): the specs travel in a temporary JSON file named by an environment variable, never on the command line (a 30,000-character
    value overflowed CreateProcess, WinError 206), and the script makes no .NET method call (ConstrainedLanguage refuses one, and a refusal inside the try
    read as the runner's THROW). The file is read OUTSIDE the try, and the COUNT line proves it was read whole before any answer is believed."""
    todo = sorted({t for t in texts if t not in _RUNNER_INT_OF_STRING})
    if not todo:
        return
    import os
    import subprocess
    pwsh = shutil.which("pwsh")
    if pwsh is None:
        raise RunnerConversionUnknown("pwsh is not on PATH, so the runner's [int] of a string playSeconds cannot be judged")
    script = ("$docs = @(Get-Content -Raw -Encoding utf8 -LiteralPath $env:LEG_PLAY_SECONDS_DOCS | ConvertFrom-Json)\n"
              "'COUNT ' + [string]$docs.Count\n"
              "foreach ($spec in $docs) { try { 'INT ' + [string][int]$spec.playSeconds } catch { 'THROW' } }\n")
    with tempfile.TemporaryDirectory(prefix="leg-play-seconds-") as tmp:
        docs = Path(tmp) / "docs.json"
        docs.write_text(json.dumps([{"playSeconds": t} for t in todo]), encoding="utf-8")
        try:
            proc = subprocess.run([pwsh, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", script], capture_output=True, text=True, encoding="utf-8",
                                  env={**os.environ, "LEG_PLAY_SECONDS_DOCS": str(docs)})
        except OSError as exc:
            raise RunnerConversionUnknown(f"pwsh could not be started: {exc}") from exc
    out = proc.stdout.splitlines()
    answers = out[1:]
    if (proc.returncode != 0 or out[:1] != [f"COUNT {len(todo)}"] or len(answers) != len(todo)
            or not all(line == "THROW" or re.fullmatch(r"INT -?[0-9]+", line) for line in answers)):
        raise RunnerConversionUnknown(f"pwsh gave no readable [int] answers: rc={proc.returncode} lines={len(out)} for {len(todo)} "
                                      f"head={proc.stdout[:80]!r} err={proc.stderr[-200:]!r}")
    for text, line in zip(todo, answers):
        _RUNNER_INT_OF_STRING[text] = None if line == "THROW" else int(line[4:])


def play_seconds_as_run(spec: dict) -> int | None:
    """The whole seconds the runner plays: Invoke-VenueLeg.ps1:339-340 defaults to 25 when the key is absent and runs [int] on the value, which rounds half
    to even (Python's round does too). A present null is [int]$null = 0, and a string is converted by pwsh itself (runner_int_of_string). None when [int]
    cannot convert it (the runner throws). Raises RunnerConversionUnknown when a string cannot be judged."""
    raw = spec_get(spec, "playSeconds", RUNNER_DEFAULT_PLAY_SECONDS)
    if raw is None:
        return 0
    if isinstance(raw, bool):
        return int(raw)
    if isinstance(raw, str):
        return runner_int_of_string(raw)
    if isinstance(raw, int):
        return raw if -_INT32_MAX - 1 <= raw <= _INT32_MAX else None
    if isinstance(raw, float):
        if raw != raw or raw in (float("inf"), float("-inf")):
            return None
        value = round(raw)
        return value if -_INT32_MAX - 1 <= value <= _INT32_MAX else None
    return None


def window_overruns_clip(spec: dict) -> str | None:
    """A message when the spec's play window exceeds the footage left in its clip, else None (unknown clip -> None)."""
    try:
        clip_id = spec_get(spec, "clipId")
        if clip_id not in KNOWN_CLIP_SOURCE:
            return None
        window = play_seconds_as_run(spec)
        if window is None:
            return (f"{_leg_name(spec)}: playSeconds={spec_get(spec, 'playSeconds')!r} is not a number the runner's [int] converts "
                    f"(Invoke-VenueLeg.ps1:340 throws)")
        remaining = clip_seconds(clip_id) - start_offset_seconds(spec)
    except AmbiguousKey as exc:
        return f"{_leg_name(spec)}: {exc}"
    except RunnerConversionUnknown as exc:
        return f"{_leg_name(spec)}: playSeconds={spec_get(spec, 'playSeconds')!r} not judged: {exc}"
    if window > remaining + 1e-9:
        return (f"{_leg_name(spec)}: playSeconds={window} exceeds the {remaining:.2f} s of {clip_id} "
                f"({KNOWN_CLIP_PLAYED_FRAMES[clip_id]} frames at {KNOWN_CLIP_SOURCE[clip_id][1]} fps, every part); "
                f"the app refuses it CLIP_TOO_SHORT before Play")
    return None


def listed_seek_frames(spec: dict) -> list:
    """look.pairedSeekFrames as the runner reads it (case-insensitive keys; PowerShell's @() makes a bare value a one-element list). Raises AmbiguousKey."""
    frames = spec_get(spec_get(spec, "look"), "pairedSeekFrames")
    if frames is None:
        return []
    return frames if isinstance(frames, list) else [frames]


def seek_frames_outside_clip(spec: dict) -> str | None:
    """LOOK-ASSIST-GRADE-REFERENCE-CORPUS-1 r1 (adversary A2): a message when a listed look.pairedSeekFrames target is not a frame of the clip (not an int,
    negative, or >= the frames the app loads, KNOWN_CLIP_PLAYED_FRAMES), else None. The app refuses such a target before the measured Play
    (SEEK_FRAME_OUT_OF_RANGE), and the schema, the play-window guard above and the seek shape refusal all admit it. An unknown clip, or a spec with no list,
    is None (never guessed). r1 pass 2 (A1): checked against the app's loaded count, so frame 1667 of two-part M16-1457 is admitted. r2 (pass 3 A1): keys
    are read case-insensitively, as the runner reads them, and a case-duplicate key is flagged. r21 (adversary pass 18 A2): only a look leg's list reaches
    the app. Invoke-VenueLeg.ps1:332 makes a leg a look leg when `$spec.legType -ceq 'look'` (an absent or other legType is a speed leg), and :346 and
    :690 and Get-DvLegSpecShapeRefusal read look.pairedSeekFrames on a look leg only, so a stray look object on a speed leg is no seek target."""
    try:
        clip_id = spec_get(spec, "clipId")
        if spec_get(spec, "legType") != "look":
            return None
        frames = listed_seek_frames(spec)
    except AmbiguousKey as exc:
        return f"{_leg_name(spec)}: {exc}"
    if clip_id not in KNOWN_CLIP_PLAYED_FRAMES or not frames:
        return None
    count = KNOWN_CLIP_PLAYED_FRAMES[clip_id]
    outside = [f for f in frames if not isinstance(f, int) or isinstance(f, bool) or f < 0 or f >= count]
    if outside:
        return f"{_leg_name(spec)}: look.pairedSeekFrames {outside} are not frames of {clip_id} ({count} frames, 0..{count - 1})"
    return None


PLAIN_SPEC_NAME = re.compile(r"[A-Za-z0-9][A-Za-z0-9._-]*\.json\Z")


def runner_trimmed_name(name: str) -> str:
    """r6 (adversary A1): DualVenueRunner.psm1:726 runs .Trim() on the path git ls-tree prints and only then asks EndsWith('.json'), so a blob named
    `x.json` + U+00A0 (or a space, tab, U+2003, U+3000, ...) IS a spec the runner binds, while a `*.json` glob never lists it. This drops the trailing characters
    .Trim() drops, and a few more (Unicode separators and control characters), so the inventory errs toward listing a file, never toward missing one."""
    end = len(name)
    while end and (name[end - 1].isspace() or unicodedata.category(name[end - 1]) in ("Zs", "Zl", "Zp", "Cc")):
        end -= 1
    return name[:end]


def leg_spec_files(root: Path = LEGS) -> list[Path]:
    """Every leg spec FILE under root, nested folders included, that the runner reads as a `.json` spec: its name ends with .json once the runner's Trim() has
    run (a directory named like a spec, legs/published/v1.json/, is not one)."""
    return sorted(p for p in root.rglob("*") if p.is_file() and runner_trimmed_name(p.name).endswith(".json"))


class LegPlaySecondsWithinClipTests(unittest.TestCase):
    def load_specs(self) -> dict:
        # r1 pass 2 (A2): every spec under legs/, nested folders included (the runner binds any committed blob there by git ls-tree -r); a top-level spec's
        # key is still its file name
        specs = {p.relative_to(LEGS).as_posix(): json.loads(p.read_text(encoding="utf-8")) for p in leg_spec_files()}
        self.assertGreater(len(specs), 0, "no tracked leg specs found")
        return specs

    def test_every_tracked_leg_window_fits_its_clip_where_the_length_is_known(self) -> None:
        specs = self.load_specs()
        offenders = [msg for spec in specs.values() if (msg := window_overruns_clip(spec))]
        self.assertEqual(offenders, [], "\n".join(offenders))
        # Say what was not checked: an unknown clip is skipped, never guessed.
        skipped = sorted({s["clipId"] for s in specs.values()} - set(KNOWN_CLIP_SOURCE))
        for clip in skipped:
            print(f"leg-play-seconds guard: SKIP clip {clip}: no tracked source length in the repo (not checked)")
        checked = sorted(n for n, s in specs.items() if s["clipId"] in KNOWN_CLIP_SOURCE)
        self.assertGreater(len(checked), 0, "the guard checked no leg: KNOWN_CLIP_SOURCE matches no spec")

    def test_every_listed_seek_frame_is_a_frame_of_its_clip(self) -> None:
        """LOOK-ASSIST-GRADE-REFERENCE-CORPUS-1 r1 (adversary A2): every tracked spec's look.pairedSeekFrames lie inside its clip's tracked frame count."""
        specs = self.load_specs()
        offenders = [msg for spec in specs.values() if (msg := seek_frames_outside_clip(spec))]
        self.assertEqual(offenders, [], "\n".join(offenders))
        listed = [n for n, s in specs.items() if listed_seek_frames(s)]
        self.assertGreater(len(listed), 0, "the guard checked no listed seek frame")

    def test_the_seek_frame_guard_is_not_vacuous(self) -> None:
        """It flags the r1 M16-1456 list (1124 and 1374 past 969 frames) and the first index past the end, and admits the last frame."""
        r1 = {"legId": "x", "legType": "look", "clipId": "M16-1456", "look": {"pairedSeekFrames": [125, 375, 625, 874, 1124, 1374]}}
        self.assertIn("[1124, 1374]", seek_frames_outside_clip(r1) or "")
        self.assertIsNotNone(seek_frames_outside_clip({"legId": "x", "legType": "look", "clipId": "M16-1243", "look": {"pairedSeekFrames": [50, 937]}}))
        self.assertIsNone(seek_frames_outside_clip({"legId": "x", "legType": "look", "clipId": "M16-1243", "look": {"pairedSeekFrames": [50, 936]}}))
        self.assertIsNone(seek_frames_outside_clip({"legId": "x", "legType": "look", "clipId": "M16-9999", "look": {"pairedSeekFrames": [99999]}}))   # an untracked clip is skipped
        self.assertIsNone(seek_frames_outside_clip({"legId": "x", "legType": "look", "clipId": "M16-1456", "look": {"pairedSeekFrames": [80, 240, 400, 560, 720, 880]}}))
        # r1 pass 2 A1: two-part M16-1457 seeks inside the 2859 frames the app loads (1667 is a frame), not inside its 1667-frame first part
        self.assertIsNone(seek_frames_outside_clip({"legId": "x", "legType": "look", "clipId": "M16-1457", "look": {"pairedSeekFrames": [125, 375, 625, 874, 1124, 1667]}}))
        self.assertIsNotNone(seek_frames_outside_clip({"legId": "x", "legType": "look", "clipId": "M16-1457", "look": {"pairedSeekFrames": [125, 2859]}}))
        # r1 pass 2 A4: a negative index names no frame
        self.assertIsNotNone(seek_frames_outside_clip({"legId": "x", "legType": "look", "clipId": "M16-1243", "look": {"pairedSeekFrames": [-1, 50]}}))

    def test_the_guards_read_specs_in_nested_legs_folders(self) -> None:
        """r1 pass 2 (A2): a spec committed under legs/<sub>/ is bound by the runner (git ls-tree -r), so both guards must see it."""
        nested = sorted(p.relative_to(LEGS).as_posix() for p in leg_spec_files() if p.parent != LEGS)
        self.assertEqual(sorted(k for k in self.load_specs() if "/" in k), nested)
        overrun = {"legId": "m16-1456-grade-corpus-overrun", "legType": "look", "clipId": "M16-1456", "playSeconds": 16, "look": {"pairedSeekFrames": [80, 240, 400, 560, 720, 969]}}
        self.assertIsNotNone(seek_frames_outside_clip(overrun), "the pass-2 A2 input is flagged wherever it is committed")

    def test_the_hfr_conform_cells_on_m16_1456_play_a_window_the_gate_admits(self) -> None:
        """The two specs of the defect: >= 10 s (HFR floor at >= 50 fps) and inside the 16.17 s source."""
        for mode in ("windowed", "fullscreen"):
            spec = json.loads((LEGS / f"m16-1456-conform-{mode}-s1.json").read_text(encoding="utf-8"))
            self.assertGreaterEqual(spec["playSeconds"], 10, spec["legId"])
            self.assertLessEqual(spec["playSeconds"], int(clip_seconds("M16-1456")), spec["legId"])

    def test_every_clip_a_tracked_leg_names_has_a_tracked_length(self) -> None:
        """Adversary A1 (22f58b19): M16-1243 (106 of the 132 specs) was skipped as 'no tracked length', so a 3000 s window on it passed the guard.
        The repo does pin it (937 VIDF blocks, 39.08 s at 23.976 fps: test_playback_clip_length_gate.py:177 and :205), so no clip a tracked spec
        names may be left unchecked."""
        specs = self.load_specs()
        self.assertEqual(sorted({s["clipId"] for s in specs.values()} - set(KNOWN_CLIP_SOURCE)), [])
        spec = dict(specs["m16-1243-speed.json"], playSeconds=3000)
        self.assertIsNotNone(window_overruns_clip(spec), "a 3000 s window on M16-1243 must be flagged")
        self.assertIsNone(window_overruns_clip(dict(spec, playSeconds=25)))

    def test_the_guard_is_not_vacuous(self) -> None:
        """It flags the pre-fix shape, admits a window that fits, skips an unknown clip and honours a start offset."""
        self.assertIsNotNone(window_overruns_clip({"legId": "x", "legType": "look", "clipId": "M16-1456", "playSeconds": 25}))
        self.assertIsNotNone(window_overruns_clip({"legId": "x", "legType": "look", "clipId": "M16-1456", "playSeconds": 17}))
        self.assertIsNone(window_overruns_clip({"legId": "x", "legType": "look", "clipId": "M16-1456", "playSeconds": 16}))
        self.assertIsNone(window_overruns_clip({"legId": "x", "legType": "look", "clipId": "M16-1457", "playSeconds": 25}))
        self.assertIsNone(window_overruns_clip({"legId": "x", "legType": "look", "clipId": "M16-9999", "playSeconds": 3000}))   # an untracked clip is skipped
        # r2 (pass 3 A2): the gate counts both parts of M16-1457 (2859 frames), so a 25 s window (1498.5 frames) fits from start frame 1360, not 1361
        self.assertIsNotNone(window_overruns_clip(
            {"legId": "x", "legType": "look", "clipId": "M16-1457", "playSeconds": 25, "generatorArgs": {"startFrame": 1361}}))
        self.assertIsNone(window_overruns_clip(
            {"legId": "x", "legType": "look", "clipId": "M16-1457", "playSeconds": 25, "generatorArgs": {"startFrame": 1360}}))


class LegSpecReadAsTheRunnerReadsTests(unittest.TestCase):
    """LOOK-ASSIST-GRADE-REFERENCE-CORPUS-1 r2 (adversary pass 3 A1, A2, A4, A8): the guards read a spec the way Invoke-VenueLeg.ps1 does -- PowerShell
    ConvertFrom-Json binds keys case-insensitively and refuses keys that differ only by case, [int] rounds playSeconds half-to-even -- and bound a clip by the
    frames gui-smoke-length-gate.ps1 counts (every part of a spanned clip)."""

    SEEK_1456 = [80, 240, 400, 560, 720, 969]

    def test_a1_a_seek_list_under_any_key_casing_is_checked(self) -> None:
        """Pass 3 A1: `PairedSeekFrames` or an outer `Look` reaches the app (PowerShell reads 969), so the guard flags 969 under every spelling."""
        for spec in ({"legId": "x", "legType": "look", "clipId": "M16-1456", "look": {"PairedSeekFrames": self.SEEK_1456}},
                     {"legId": "x", "legType": "look", "clipId": "M16-1456", "Look": {"pairedSeekFrames": self.SEEK_1456}},
                     {"LegId": "x", "LEGTYPE": "look", "ClipID": "M16-1456", "LOOK": {"PAIREDSEEKFRAMES": self.SEEK_1456}}):
            with self.subTest(spec=spec):
                self.assertIn("969", seek_frames_outside_clip(spec) or "")
        # PowerShell's @() makes a bare number a one-element list: a scalar 969 is a seek target too
        self.assertIn("969", seek_frames_outside_clip({"legId": "x", "legType": "look", "clipId": "M16-1456", "look": {"pairedSeekFrames": 969}}) or "")
        self.assertIsNone(seek_frames_outside_clip({"legId": "x", "legType": "look", "clipId": "M16-1456", "look": {"pairedSeekFrames": 968}}))

    def test_a1_keys_that_differ_only_by_case_are_flagged(self) -> None:
        """ConvertFrom-Json refuses such a spec ("keys with different casing"); the guard names it instead of reading one of the two."""
        dup_seek = {"legId": "x", "legType": "look", "clipId": "M16-1456", "look": {"pairedSeekFrames": [80], "PairedSeekFrames": [969]}}
        self.assertIn("case", seek_frames_outside_clip(dup_seek) or "")
        dup_look = {"legId": "x", "legType": "look", "clipId": "M16-1456", "look": {"pairedSeekFrames": [80]}, "Look": {"pairedSeekFrames": [80]}}
        self.assertIn("case", seek_frames_outside_clip(dup_look) or "")
        self.assertIn("case", window_overruns_clip({"legId": "x", "legType": "look", "clipId": "M16-1456", "playSeconds": 16, "PlaySeconds": 16}) or "")

    def test_a1_the_window_guard_reads_every_key_case_insensitively(self) -> None:
        self.assertIsNotNone(window_overruns_clip({"LegId": "x", "ClipId": "M16-1456", "PlaySeconds": 25}))
        self.assertIsNotNone(window_overruns_clip({"legId": "x", "legType": "look", "clipId": "M16-1457", "playSeconds": 25, "GeneratorArgs": {"StartFrame": 1361}}))
        self.assertIsNone(window_overruns_clip({"legId": "x", "legType": "look", "clipId": "M16-1457", "playSeconds": 25, "GeneratorArgs": {"StartFrame": 1360}}))

    def test_a1_differential_every_key_casing_reads_as_the_canonical_spelling(self) -> None:
        """Property: for generated casings of every key the guards read, the verdict equals the verdict on the canonical spelling (the oracle)."""
        rng = random.Random(20261216)

        def recase(key: str) -> str:
            return "".join(c.upper() if rng.random() < 0.5 else c.lower() for c in key)

        checked = 0
        for clip in sorted(KNOWN_CLIP_PLAYED_FRAMES):
            count = KNOWN_CLIP_PLAYED_FRAMES[clip]
            for seeks in ([0, count - 1], [count], [5, count + 7], [-1]):
                for play, start in ((16, 0), (25, 0), (48, 0), (25, 1361), (25, 0)):
                    canonical = {"legId": "x", "legType": "look", "clipId": clip, "playSeconds": play, "generatorArgs": {"startFrame": start},
                                 "look": {"pairedSeekFrames": seeks}}
                    for _ in range(8):
                        variant = {recase("legId"): "x", recase("legType"): "look", recase("clipId"): clip, recase("playSeconds"): play,
                                   recase("generatorArgs"): {recase("startFrame"): start}, recase("look"): {recase("pairedSeekFrames"): seeks}}
                        self.assertEqual(seek_frames_outside_clip(variant) is None, seek_frames_outside_clip(canonical) is None, variant)
                        self.assertEqual(window_overruns_clip(variant) is None, window_overruns_clip(canonical) is None, variant)
                        checked += 1
        self.assertGreaterEqual(checked, 400)

    def test_a2_two_part_m16_1457_is_bounded_by_the_frames_the_gate_counts(self) -> None:
        """Pass 3 A2: gui-smoke-length-gate.ps1 sums every part (2859 frames = 47.70 s at 59.94 fps), so a 28 s window fits and 48 s does not."""
        self.assertIsNone(window_overruns_clip({"legId": "m16-1457-28s-look", "clipId": "M16-1457", "playSeconds": 28}))
        self.assertIsNone(window_overruns_clip({"legId": "x", "legType": "look", "clipId": "M16-1457", "playSeconds": 47}))
        self.assertIsNotNone(window_overruns_clip({"legId": "x", "legType": "look", "clipId": "M16-1457", "playSeconds": 48}))
        self.assertAlmostEqual(clip_seconds("M16-1457"), 2859 / 59.94)

    def test_a2_property_the_window_verdict_matches_an_exact_oracle(self) -> None:
        """Property over every known clip, window and start frame: the guard flags exactly when window > (counted frames - start) / fps, in exact
        rational arithmetic (fractions.Fraction; the fps is the decimal the repo pins)."""
        for clip, (_, fps) in sorted(KNOWN_CLIP_SOURCE.items()):
            count = KNOWN_CLIP_PLAYED_FRAMES[clip]
            exact_fps = Fraction(str(fps))
            for play in range(0, 60):
                for start in range(0, count + 50, 37):
                    expected = Fraction(play) > (Fraction(count) - start) / exact_fps
                    spec = {"legId": "x", "clipId": clip, "playSeconds": play, "generatorArgs": {"startFrame": start}}
                    self.assertEqual(window_overruns_clip(spec) is not None, expected, (clip, play, start))

    def test_a4_play_seconds_is_judged_as_the_runner_converts_it(self) -> None:
        """Pass 3 A4: Invoke-VenueLeg.ps1:340 runs [int]$spec.playSeconds (half to even; a numeric string converts), so 16.5 plays 16 s and 17.5
        plays 18 s; a value [int] cannot convert is flagged, never compared raw. r21: a string is converted by pwsh itself (runner_int_of_string)."""
        if shutil.which("pwsh") is None:
            self.skipTest("pwsh is required: the runner's [int] of a string is judged by pwsh")
        runner_ints_of_strings(["16", "17.5", "sixteen"])
        for raw, overrun in ((16.5, False), ("16", False), (16.4, False), (17.5, True), ("17.5", True), (16.6, True)):
            with self.subTest(raw=raw):
                self.assertEqual(window_overruns_clip({"legId": "x", "legType": "look", "clipId": "M16-1456", "playSeconds": raw}) is not None, overrun)
        self.assertIsNotNone(window_overruns_clip({"legId": "x", "legType": "look", "clipId": "M16-1456", "playSeconds": "sixteen"}))
        # an absent playSeconds is the runner's default (Invoke-VenueLeg.ps1:339, 25 s), which overruns 969-frame M16-1456 and fits M16-1243
        self.assertIsNotNone(window_overruns_clip({"legId": "x", "legType": "look", "clipId": "M16-1456"}))
        self.assertIsNone(window_overruns_clip({"legId": "x", "legType": "look", "clipId": "M16-1243"}))

    def test_r21_p18_a2_a_stray_look_on_a_speed_leg_is_no_seek_target(self) -> None:
        """Adversary pass 18 A2: the tracked m16-1243-speed.json plus a stray look {pairedSeek true, pairedSeekFrames [937]} passed the schema, but the seek
        guard called 937 out of range although the runner never sends a speed leg's list (Invoke-VenueLeg.ps1:332, :346, :690). Only legType -ceq 'look' is a
        look leg: an absent legType, "speed" or a non-canonical "Look" is not, and the same list on a real look leg is still flagged (the control)."""
        stray = {"contactSheetFrames": 1, "lookFlavor": "classic", "pairedSeek": True, "pairedSeekFrames": [937]}
        speed = dict(json.loads((LEGS / "m16-1243-speed.json").read_text(encoding="utf-8")), look=stray)
        self.assertEqual(speed["legType"], "speed")
        self.assertIsNone(seek_frames_outside_clip(speed), "the reported input: a speed leg's stray list is never requested")
        absent = {k: v for k, v in speed.items() if k != "legType"}
        for spec in (absent, dict(absent, legType="Look"), dict(absent, legType="LOOK"), dict(absent, legType=None), dict(absent, legType=["look"])):
            with self.subTest(legType=spec.get("legType", "<absent>")):
                self.assertIsNone(seek_frames_outside_clip(spec))
        self.assertIn("937", seek_frames_outside_clip(dict(absent, legType="look")) or "", "the control: a look leg's 937 is out of M16-1243's 937 frames")
        self.assertIn("937", seek_frames_outside_clip(dict(absent, LegType="look")) or "", "a recased legType key binds as the runner binds it")
        self.assertIn("case", seek_frames_outside_clip(dict(absent, legType="look", LegType="speed")) or "", "two casings of legType are refused")

    def test_a8_a_directory_named_like_a_spec_is_not_read(self) -> None:
        """Pass 3 A8: legs/published/v1.json/ is a directory, not a spec; the inventory lists files only."""
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "published" / "v1.json").mkdir(parents=True)
            (root / "published" / "v1.json" / "leaf.json").write_text("{}", encoding="utf-8")
            (root / "top.json").write_text("{}", encoding="utf-8")
            self.assertEqual([p.relative_to(root).as_posix() for p in leg_spec_files(root)], ["published/v1.json/leaf.json", "top.json"])

    def test_r6_a1_a_spec_whose_name_ends_in_whitespace_after_json_is_listed_because_the_runner_binds_it(self) -> None:
        """Adversary A1 (pass 5): legs/published/m16-1456-hidden-look.json + U+00A0. DualVenueRunner.psm1:726 Trim()s the path before EndsWith('.json'), so the
        runner binds the blob; a `*.json` glob never lists it, so the seek, window, schema, native-arm and shipped-list guards never saw it (a 969 seek, a 17 s
        window and a pace criterion all passed). The inventory lists it, and the guards then flag the A1 input."""
        hidden = {"legId": "m16-1456-hidden-look", "legType": "look", "clipId": "M16-1456", "playSeconds": 16, "look": {"pairedSeekFrames": [80, 240, 400, 560, 720, 969]}}
        for suffix in (" ", " ", "　", "   "):   # a plain space or tab cannot be a Windows file name; the runner's Trim() drops these too
            with self.subTest(suffix=repr(suffix)), tempfile.TemporaryDirectory() as tmp:
                root = Path(tmp)
                (root / "published").mkdir()
                (root / "published" / f"hidden.json{suffix}").write_text(json.dumps(hidden), encoding="utf-8")
                (root / "published" / "notes.txt ").write_text("not a spec", encoding="utf-8")
                found = leg_spec_files(root)
                self.assertEqual([p.name for p in found], [f"hidden.json{suffix}"])
                self.assertIn("969", seek_frames_outside_clip(json.loads(found[0].read_text(encoding="utf-8"))) or "")

    def test_r6_a1_the_runner_trim_oracle_agrees_with_pwsh_for_every_whitespace_the_net_trim_drops(self) -> None:
        """Differential: for each code point pwsh's String.Trim() drops, the file `x.json<cp>` is a runner-bound spec and is listed; for a code point it keeps
        (a letter, a digit, a dot, U+200B), it is not. The oracle is pwsh itself, so the Python set can never silently fall short of the runner's."""
        import shutil
        import subprocess
        pwsh = shutil.which("pwsh")
        if pwsh is None:
            self.skipTest("pwsh is required")
        script = ("$out = foreach ($cp in 0..0x2FFF + 0xFEFF) { $s = 'x.json' + [string][char]$cp; if ($s.Trim().EndsWith('.json', [StringComparison]::Ordinal)) { '{0:X}' -f $cp } }\n"
                  "$out -join ','\n")
        proc = subprocess.run([pwsh, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", script], capture_output=True, text=True, timeout=300)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        dropped = [int(h, 16) for h in proc.stdout.strip().split(",") if h]
        self.assertGreater(len(dropped), 20, "pwsh Trim() dropped almost nothing: the probe is broken")
        for cp in dropped:
            self.assertTrue(runner_trimmed_name("x.json" + chr(cp)).endswith(".json"), f"U+{cp:04X} is trimmed by the runner but not by runner_trimmed_name")

    def test_r6_a1_every_file_under_legs_is_a_plainly_named_json_spec(self) -> None:
        """The inventory now sees a trailing-whitespace spec, but ~20 sibling inventories in the evidence tests still glob `*.json`. So the folder itself is
        held to plain names: no file under legs/ may carry whitespace, a control character or anything else beyond [A-Za-z0-9._-] after the stem, or any
        suffix but .json, which makes a runner-bound spec the globs cannot see impossible to commit."""
        names = sorted(p.relative_to(LEGS).as_posix() for p in LEGS.rglob("*") if p.is_file())
        self.assertGreater(len(names), 100)
        self.assertEqual([n for n in names if not PLAIN_SPEC_NAME.match(Path(n).name)], [])
        self.assertEqual([p.relative_to(LEGS).as_posix() for p in leg_spec_files()], names, "every file is a spec the inventory lists")


class PlaySecondsConvertsAsTheRunnerConvertsTests(unittest.TestCase):
    """LOOK-ASSIST-GRADE-REFERENCE-CORPUS-1 r21 (adversary pass 17 A1): play_seconds_as_run modelled the runner's `[int]$spec.playSeconds`
    (Invoke-VenueLeg.ps1:340) with Python's float(), so it called '0x10' unconvertible while the runner plays 16 s, and the same held for '0b10000',
    '1kb', '1,6', '' and a present null (all convert in PowerShell). The oracle here is pwsh itself, reading the spec with ConvertFrom-Json and converting
    it exactly as Invoke-VenueLeg.ps1:339-340 does."""

    @staticmethod
    def _pwsh_oracle(docs: list) -> list:
        """The seconds Invoke-VenueLeg.ps1:339-340 plays for each spec (None when its [int] throws), from ONE pwsh process. r21 (pass 18 A3, A4): the specs
        travel as JSON lines in a temporary file (no command-line limit), each line parsed OUTSIDE the try, with no .NET method call; a parse failure is no
        answer (the oracle fails), never a THROW."""
        import os
        import subprocess
        pwsh = shutil.which("pwsh")
        if pwsh is None:
            raise unittest.SkipTest("pwsh is required")
        script = ("foreach ($line in @(Get-Content -Encoding utf8 -LiteralPath $env:LEG_PLAY_SECONDS_ORACLE)) {\n"
                  "  $spec = $line | ConvertFrom-Json -ErrorAction Stop; $playSeconds = 25\n"
                  "  try { if ($null -ne $spec.PSObject.Properties['playSeconds']) { $playSeconds = [int]$spec.playSeconds }\n"
                  "    'INT ' + [string]$playSeconds } catch { 'THROW' } }\n")
        with tempfile.TemporaryDirectory(prefix="leg-play-seconds-oracle-") as tmp:
            lines = Path(tmp) / "docs.jsonl"
            lines.write_text("\n".join(json.dumps(d) for d in docs) + "\n", encoding="utf-8")
            proc = subprocess.run([pwsh, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", script], capture_output=True, text=True, encoding="utf-8",
                                  env={**os.environ, "LEG_PLAY_SECONDS_ORACLE": str(lines)})
        out = proc.stdout.splitlines()
        if proc.returncode != 0 or len(out) != len(docs):
            raise AssertionError(f"pwsh oracle failed: rc={proc.returncode} lines={len(out)} docs={len(docs)} {proc.stderr[-400:]}")
        return [None if line == "THROW" else int(line[4:]) for line in out]

    def test_r21_p18_a3_a4_a_long_value_is_judged_and_the_transport_makes_no_method_call(self) -> None:
        """Pass 18 A3: "16" plus 30,000 spaces is 16 to the runner, but the guard put it on the command line and CreateProcess failed (WinError 206). Pass 18
        A4: under ConstrainedLanguage the guard's base64 decode (a .NET method call) failed INSIDE the try and was cached as the runner's THROW. Now both
        scripts carry the specs in a file and call no .NET method, so a refused call can never read as THROW."""
        if shutil.which("pwsh") is None:
            self.skipTest("pwsh is required")
        long_value = "16" + " " * 30000
        self.assertEqual(play_seconds_as_run({"legId": "x", "legType": "look", "clipId": "M16-1456", "playSeconds": long_value}), 16)
        self.assertIsNone(window_overruns_clip({"legId": "x", "legType": "look", "clipId": "M16-1456", "playSeconds": long_value}))
        self.assertEqual(self._pwsh_oracle([{"playSeconds": long_value}, {"playSeconds": "x" * 40000}]), [16, None])
        import inspect
        for source in (inspect.getsource(runner_ints_of_strings), inspect.getsource(self._pwsh_oracle)):
            self.assertNotRegex(source, r"\]::|base64", "no .NET static method call and no command-line payload in the pwsh transport")

    def test_p17_a1_the_reported_inputs_play_what_the_runner_plays(self) -> None:
        """'0x10' and '0b10000' are 16 in the runner, which fits 969-frame M16-1456 (16.17 s): the guard must not call them unconvertible."""
        if shutil.which("pwsh") is None:
            self.skipTest("pwsh is required")
        runner_ints_of_strings(["0x10", "0b10000", "1_0", "0x11"])
        for raw in ("0x10", "0b10000"):
            with self.subTest(raw=raw):
                self.assertEqual(play_seconds_as_run({"legId": "x", "legType": "look", "clipId": "M16-1456", "playSeconds": raw}), 16)
                self.assertIsNone(window_overruns_clip({"legId": "x", "legType": "look", "clipId": "M16-1456", "playSeconds": raw}))
        # the sibling (:130): a value the runner really cannot convert is still flagged, and a converted one that overruns is flagged as an overrun
        self.assertIn("[int]", window_overruns_clip({"legId": "x", "legType": "look", "clipId": "M16-1456", "playSeconds": "1_0"}) or "")
        self.assertIn("exceeds", window_overruns_clip({"legId": "x", "legType": "look", "clipId": "M16-1456", "playSeconds": "0x11"}) or "")

    def test_p17_a1_differential_against_the_runner_conversion(self) -> None:
        """Property: for generated playSeconds values of every JSON type (and an absent key), play_seconds_as_run equals what pwsh's ConvertFrom-Json plus
        [int] gives (Invoke-VenueLeg.ps1:339-340), None exactly when the runner throws."""
        rng = random.Random(20261219)
        values: list = [None, True, False, 0, 16, 17, -16, _INT32_MAX, _INT32_MAX + 1, -2**31, -2**31 - 1, 3_000_000_000,
                        16.4, 16.5, 16.6, 17.5, -0.5, 0.5, 2147483647.4, 2147483647.5, -2147483648.5, -2147483648.6, 1e400, -1e400,
                        [], [16], [16, 17], {}, {"a": 1},
                        "", "  ", "16", " 16 ", "+16", "-16", "16.5", "17.5", "1e1", "1E1", "0x10", "0X10", "0b10000", "0xFFFFFFFF", "0x7FFFFFFF",
                        "1kb", "1KB", "1mb", "1gb", "16l", "16n", "16d", "16u", "1,6", "1_0", "nan", "NaN", "Infinity", "-Infinity", "sixteen",
                        "$16", "16s", " 16", "16　", "\t16\n", "0x", "0b", "--16", "1e", ".5", "5.", "0.5e1", "2026-01-01"]
        for _ in range(60):
            n = rng.randint(-40, 3000)
            values.append(rng.choice((str(n), f"{n:#x}" if n >= 0 else str(n), f"{n:#b}" if n >= 0 else str(n), f" {n}", f"{n}.{rng.randint(0, 9)}",
                                      f"{n}e0", f"{n}kb", f"{rng.random() * 40:.3f}")))
            values.append(round(rng.uniform(-2, 40), rng.randint(0, 2)))
        docs = [{"legId": "x", "legType": "look", "clipId": "M16-1456", "playSeconds": v} for v in values] + [{"legId": "x", "legType": "look", "clipId": "M16-1456"}]
        expected = self._pwsh_oracle(docs)
        runner_ints_of_strings([v for v in values if isinstance(v, str)])   # the guard's own path, one pwsh process for every string
        mismatches = [(d.get("playSeconds", "<absent>"), play_seconds_as_run(d), e) for d, e in zip(docs, expected) if play_seconds_as_run(d) != e]
        self.assertEqual(mismatches, [], "(value, guard, runner)")
        self.assertGreaterEqual(len(docs), 150)
        self.assertGreater(sum(e is None for e in expected), 10, "the oracle threw on almost nothing: the probe is broken")


if __name__ == "__main__":
    unittest.main()
