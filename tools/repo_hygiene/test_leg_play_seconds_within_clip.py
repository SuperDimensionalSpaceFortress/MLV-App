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
"""

from __future__ import annotations

import json
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
LEGS = ROOT / "tools" / "profiling" / "dual-venue" / "legs"

# clipId -> (video frames in the MLVI header / VIDF blocks, native fps). Only what the repo itself pins.
KNOWN_CLIP_SOURCE = {
    "M16-1243": (937, 23.976),   # test_playback_clip_length_gate.py:177 (937 VIDF blocks are indexed) and :205-206 (39.08 s at 23.976 fps)
    "M16-1456": (969, 59.94),
    "M16-1457": (1667, 59.94),
}


def clip_seconds(clip_id: str) -> float:
    frames, fps = KNOWN_CLIP_SOURCE[clip_id]
    return frames / fps


def start_offset_seconds(spec: dict) -> float:
    """Seconds of footage skipped before Play, when the spec names a start frame (none does today)."""
    start = (spec.get("generatorArgs") or {}).get("startFrame")
    if isinstance(start, int) and not isinstance(start, bool) and start > 0 and spec["clipId"] in KNOWN_CLIP_SOURCE:
        return start / KNOWN_CLIP_SOURCE[spec["clipId"]][1]
    return 0.0


def window_overruns_clip(spec: dict) -> str | None:
    """A message when the spec's play window exceeds the footage left in its clip, else None (unknown clip -> None)."""
    clip_id = spec.get("clipId")
    if clip_id not in KNOWN_CLIP_SOURCE:
        return None
    remaining = clip_seconds(clip_id) - start_offset_seconds(spec)
    window = spec["playSeconds"]
    if window > remaining + 1e-9:
        return (f"{spec.get('legId')}: playSeconds={window} exceeds the {remaining:.2f} s of {clip_id} "
                f"({KNOWN_CLIP_SOURCE[clip_id][0]} frames at {KNOWN_CLIP_SOURCE[clip_id][1]} fps); "
                f"the app refuses it CLIP_TOO_SHORT before Play")
    return None


# clipId -> the frames the APP loads and can seek to (every part of a spanned clip), as the repo pins them. A listed seek is checked against the app's own
# loaded frame count (MainWindow), not the first part's header: two-part M16-1457 is 1667 header frames but 2859 played (test_playback_clip_length_gate.py:212
# "counted 1671 frames where the app plays 2859", :949 total_frames=2859). M16-1456 has no pinned whole-clip count, so its one pinned length (969) stands:
# conservative, never invented.
KNOWN_CLIP_PLAYED_FRAMES = {
    "M16-1243": 937,    # test_playback_clip_length_gate.py:177 (937 VIDF blocks are indexed)
    "M16-1456": 969,    # the only pinned length (KNOWN_CLIP_SOURCE)
    "M16-1457": 2859,   # test_playback_clip_length_gate.py:212 and :949
}


def seek_frames_outside_clip(spec: dict) -> str | None:
    """LOOK-ASSIST-GRADE-REFERENCE-CORPUS-1 r1 (adversary A2): a message when a listed look.pairedSeekFrames target is not a frame of the clip (not an int,
    negative, or >= the frames the app loads, KNOWN_CLIP_PLAYED_FRAMES), else None. The app refuses such a target before the measured Play
    (SEEK_FRAME_OUT_OF_RANGE), and the schema, the play-window guard above and the seek shape refusal all admit it. An unknown clip, or a spec with no list,
    is None (never guessed). r1 pass 2 (A1): checked against the app's loaded count, so frame 1667 of two-part M16-1457 is admitted."""
    clip_id = spec.get("clipId")
    frames = ((spec.get("look") or {}).get("pairedSeekFrames")) or []
    if clip_id not in KNOWN_CLIP_PLAYED_FRAMES or not frames:
        return None
    count = KNOWN_CLIP_PLAYED_FRAMES[clip_id]
    outside = [f for f in frames if not isinstance(f, int) or isinstance(f, bool) or f < 0 or f >= count]
    if outside:
        return f"{spec.get('legId')}: look.pairedSeekFrames {outside} are not frames of {clip_id} ({count} frames, 0..{count - 1})"
    return None


class LegPlaySecondsWithinClipTests(unittest.TestCase):
    def load_specs(self) -> dict:
        # r1 pass 2 (A2): every spec under legs/, nested folders included (the runner binds any committed blob there by git ls-tree -r); a top-level spec's
        # key is still its file name
        specs = {p.relative_to(LEGS).as_posix(): json.loads(p.read_text(encoding="utf-8")) for p in sorted(LEGS.rglob("*.json"))}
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
        listed = [n for n, s in specs.items() if (s.get("look") or {}).get("pairedSeekFrames")]
        self.assertGreater(len(listed), 0, "the guard checked no listed seek frame")

    def test_the_seek_frame_guard_is_not_vacuous(self) -> None:
        """It flags the r1 M16-1456 list (1124 and 1374 past 969 frames) and the first index past the end, and admits the last frame."""
        r1 = {"legId": "x", "clipId": "M16-1456", "look": {"pairedSeekFrames": [125, 375, 625, 874, 1124, 1374]}}
        self.assertIn("[1124, 1374]", seek_frames_outside_clip(r1) or "")
        self.assertIsNotNone(seek_frames_outside_clip({"legId": "x", "clipId": "M16-1243", "look": {"pairedSeekFrames": [50, 937]}}))
        self.assertIsNone(seek_frames_outside_clip({"legId": "x", "clipId": "M16-1243", "look": {"pairedSeekFrames": [50, 936]}}))
        self.assertIsNone(seek_frames_outside_clip({"legId": "x", "clipId": "M16-9999", "look": {"pairedSeekFrames": [99999]}}))   # an untracked clip is skipped
        self.assertIsNone(seek_frames_outside_clip({"legId": "x", "clipId": "M16-1456", "look": {"pairedSeekFrames": [80, 240, 400, 560, 720, 880]}}))
        # r1 pass 2 A1: two-part M16-1457 seeks inside the 2859 frames the app loads (1667 is a frame), not inside its 1667-frame first part
        self.assertIsNone(seek_frames_outside_clip({"legId": "x", "clipId": "M16-1457", "look": {"pairedSeekFrames": [125, 375, 625, 874, 1124, 1667]}}))
        self.assertIsNotNone(seek_frames_outside_clip({"legId": "x", "clipId": "M16-1457", "look": {"pairedSeekFrames": [125, 2859]}}))
        # r1 pass 2 A4: a negative index names no frame
        self.assertIsNotNone(seek_frames_outside_clip({"legId": "x", "clipId": "M16-1243", "look": {"pairedSeekFrames": [-1, 50]}}))

    def test_the_guards_read_specs_in_nested_legs_folders(self) -> None:
        """r1 pass 2 (A2): a spec committed under legs/<sub>/ is bound by the runner (git ls-tree -r), so both guards must see it."""
        nested = sorted(p.relative_to(LEGS).as_posix() for p in LEGS.rglob("*.json") if p.parent != LEGS)
        self.assertEqual(sorted(k for k in self.load_specs() if "/" in k), nested)
        overrun = {"legId": "m16-1456-grade-corpus-overrun", "clipId": "M16-1456", "playSeconds": 16, "look": {"pairedSeekFrames": [80, 240, 400, 560, 720, 969]}}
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
        self.assertIsNotNone(window_overruns_clip({"legId": "x", "clipId": "M16-1456", "playSeconds": 25}))
        self.assertIsNotNone(window_overruns_clip({"legId": "x", "clipId": "M16-1456", "playSeconds": 17}))
        self.assertIsNone(window_overruns_clip({"legId": "x", "clipId": "M16-1456", "playSeconds": 16}))
        self.assertIsNone(window_overruns_clip({"legId": "x", "clipId": "M16-1457", "playSeconds": 25}))
        self.assertIsNone(window_overruns_clip({"legId": "x", "clipId": "M16-9999", "playSeconds": 3000}))   # an untracked clip is skipped
        self.assertIsNotNone(window_overruns_clip(
            {"legId": "x", "clipId": "M16-1457", "playSeconds": 25, "generatorArgs": {"startFrame": 169}}))
        self.assertIsNone(window_overruns_clip(
            {"legId": "x", "clipId": "M16-1457", "playSeconds": 25, "generatorArgs": {"startFrame": 168}}))


if __name__ == "__main__":
    unittest.main()
