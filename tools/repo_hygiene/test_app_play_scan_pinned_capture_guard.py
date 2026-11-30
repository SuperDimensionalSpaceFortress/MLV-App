"""APP-PLAY-SCAN-PINNED-CAPTURE-GUARD-1: the app-play scan must go red when a pinned capture LOSES ITS INPUTS.

#881 (REFERENCE-FRAME-PRESENTED-COUNT-LOOP-EXIT-1; Grok G7 PR comment 7066092549; adversary pass 6 A5 and pass 7 A6) showed
that ``tools/repo_hygiene/app_play_scan.py`` stayed clean on source mutations that remove the pinned-capture inputs:

* pass 7 A6: the pinned-target membership expression replaced with ``true``, or ``m_playbackSmokeTargetPresentedFrames``
  zeroed before its use;
* pass 6 A5: ``m_sourceAdvance.startFrame`` handed to the pinned count where the presented frame belongs.

Since #881 r8 the membership is a ``PinnedWindowPresents`` ledger (``arm`` / ``notePresent`` in PlaybackFrameRange.h,
driven from ``MainWindow::notePlaybackSmokePresentedFrame``), so each mutation is re-found here BY EXPRESSION on the real
sources, never by line number. Every mutation is applied to an in-memory copy; nothing under platform/qt is written.
"""

from __future__ import annotations

import re
import unittest

from tools.repo_hygiene.app_play_scan import scan_app_play_sources
from tools.repo_hygiene.test_playback_clip_length_gate import _load_play_sources

MW = "platform/qt/MainWindow.cpp"
HDR = "platform/qt/PlaybackFrameRange.h"
MWH = "platform/qt/MainWindow.h"

# Expressions the mutations are anchored on (whitespace-tolerant; the scan test needs updating when one stops matching).
TARGET = r"m_playbackSmokeTargetPresentedFrames"
ARM_GUARD = r"if\(\s*m_playbackSmokeTargetPresentedFrames\s*>\s*0\s*&&\s*m_sourceAdvance\.consumed\(\)\s*>\s*0\s*\)"
ARM_CALL_START = r"pinnedWindowFirstFrame\(\s*m_sourceAdvance\.startFrame\s*\)"
NOTE_PRESENT = r"m_playbackSmokePinnedWindow\.notePresent\(\s*static_cast<int64_t>\(\s*displayFrame\s*\)\s*\)"
LAST_PRESENTED_WRITE = r"m_playbackSmokeLastPresentedFrame\s*=\s*static_cast<int>\(\s*displayFrame\s*\)\s*;"
VERDICT_BIND = r"const\s+playback_frame_range::PinnedWindowPresents\s*&pinnedWindow\s*=\s*m_playbackSmokePinnedWindow;"
VERDICT_COMPARE = r"pinnedObservedFrames\s*!=\s*m_playbackSmokeTargetPresentedFrames"
VERDICT_OBSERVED = r"pinnedWindowObservedFrames\(\s*m_playbackSmokeTargetPresentedFrames\s*,\s*pinnedWindow\s*\)"
STOP_BLOCK = r"if\(\s*m_playbackSmokeTargetPresentedFrames\s*>\s*0\s*&&\s*m_playbackSmokePresentedFrames\s*>="
STOP_COUNT = r"pinnedPresentStopCount\(\s*m_playbackSmokePinnedWindow\s*\)\s*<\s*m_playbackSmokeTargetPresentedFrames"
TARGET_ASSIGN = r"m_playbackSmokeTargetPresentedFrames\s*=\s*qMax\(\s*0\s*,\s*options\.targetPresentedFrames\s*\)\s*;"
UNPACED_HOLD = r"pinnedUnpacedHoldReached\(\s*m_playbackSmokeTargetPresentedFrames\s*,"
PACED_HOLD = r"pacedMeasuredHoldReached\(([^;]*?)m_playbackSmokeTargetPresentedFrames\s*,\s*m_sourceAdvance\.consumed\(\)"
RESET_WINDOW = r"m_playbackSmokePinnedWindow\s*=\s*playback_frame_range::PinnedWindowPresents\(\)\s*;"
RESET_LAST = r"m_playbackSmokeLastPresentedFrame\s*=\s*-1\s*;"


class _PinnedCaptureCase(unittest.TestCase):
    """Shared sources and mutation helpers; the rows below are separate classes so the CI shard weights can balance them."""

    @classmethod
    def setUpClass(cls) -> None:
        cls.sources = _load_play_sources()

    # -- helpers ----------------------------------------------------------------------------------------------

    def _sub(self, pattern: str, replacement, path: str = MW, flags: int = 0) -> dict[str, str]:
        text = self.sources[path]
        mutated_text, count = re.subn(pattern, replacement, text, count=1, flags=flags)
        self.assertEqual(count, 1, f"mutation anchor missing in {path}: the scan test needs updating with the source: {pattern}")
        mutated = dict(self.sources)
        mutated[path] = mutated_text
        return mutated

    def _insert_before(self, pattern: str, statement: str, path: str = MW) -> dict[str, str]:
        return self._sub(pattern, lambda m: statement + "\n    " + m.group(0), path)

    def _prepend(self, text_to_add: str, path: str = MW) -> dict[str, str]:
        mutated = dict(self.sources)
        mutated[path] = text_to_add + "\n" + self.sources[path]
        return mutated

    def _assert_all_caught(self, mutations: dict[str, dict[str, str]]) -> None:
        for name, mutated in mutations.items():
            with self.subTest(name):
                problems = scan_app_play_sources(mutated)
                self.assertTrue(problems, f"the scan did not go red on: {name}")


class PinnedCaptureControlTests(_PinnedCaptureCase):
    # -- the unmutated tree stays clean -----------------------------------------------------------------------

    def test_the_header_the_membership_lives_in_is_scanned(self) -> None:
        self.assertIn(HDR, self.sources)
        self.assertIn("sourceFrameInsideAdmittedWindow", self.sources[HDR])

    def test_the_unmutated_real_sources_scan_clean(self) -> None:
        self.assertEqual(scan_app_play_sources(self.sources), [])


class PinnedCaptureMembershipTests(_PinnedCaptureCase):
    # -- row 1 (pass 7 A6): the membership expression replaced with `true` ------------------------------------

    def test_row1_the_pinned_window_membership_replaced_with_true_is_caught(self) -> None:
        self._assert_all_caught({
            # the arm guard of the present path (the pinned-target membership in MainWindow.cpp)
            "the present path arms the pinned window unconditionally": self._sub(ARM_GUARD, "if( true )"),
            "the present path arms the pinned window never": self._sub(ARM_GUARD, "if( false )"),
            # the membership test itself (PlaybackFrameRange.h)
            "sourceFrameInsideAdmittedWindow returns true": self._sub(
                r"return\s+counterArmed\s*&&\s*requiredSourceFrames\s*>\s*0", "return true || requiredSourceFrames > 0", HDR),
            "notePresent never counts a present as outside": self._sub(
                r"if\(\s*!sourceFrameInsideAdmittedWindow\(\s*sourceFrame\s*,\s*armed\(\)\s*,\s*windowStart\s*,\s*windowFrames\s*\)\s*\)",
                "if( false )", HDR),
            "the lower window bound is dropped": self._sub(r"sourceFrame\s*>=\s*windowStartFrame", "true", HDR),
            "the upper window bound is dropped": self._sub(
                r"static_cast<uint64_t>\(\s*sourceFrame\s*\)\s*-\s*static_cast<uint64_t>\(\s*windowStartFrame\s*\)\s*"
                r"<\s*static_cast<uint64_t>\(\s*requiredSourceFrames\s*\)", "true", HDR),
            # the exit-11 verdict and the present-path stop that read the ledger
            "the exit-11 comparison is neutralised": self._sub(VERDICT_COMPARE, "false"),
            "the present-path stop no longer needs the pinned count": self._sub(STOP_COUNT, "false"),
            "the notePresent call is dead": self._sub(NOTE_PRESENT, "(void)0"),
            "the arm call is dead": self._sub(ARM_GUARD, "if( false && m_sourceAdvance.consumed() > 0 )"),
        })


class PinnedCaptureZeroedTargetTests(_PinnedCaptureCase):
    # -- row 1 (pass 7 A6): the pinned target zeroed before its use -------------------------------------------

    def test_row1_the_pinned_target_zeroed_before_its_use_is_caught(self) -> None:
        zero = f"{TARGET.replace(chr(92), '')} = 0;"
        self._assert_all_caught({
            "target zeroed before the arm guard": self._insert_before(ARM_GUARD, zero),
            "target zeroed before the exit-11 verdict": self._insert_before(VERDICT_BIND, zero),
            "target zeroed before the present-path stop": self._insert_before(STOP_BLOCK, zero),
            "target zeroed before the unpaced hold": self._insert_before(r"if\(\s*m_automationPacingIsolated\s*&&\s*mlvappPlaybackUnpacedRequested\(\)\s*&&\s*programmaticPlayConsumed\(\)", zero),
            "target multiplied by zero before the arm guard": self._insert_before(ARM_GUARD, f"{TARGET.replace(chr(92), '')} *= 0;"),
            "target assigned a constant instead of the option": self._sub(TARGET_ASSIGN, f"{TARGET.replace(chr(92), '')} = 0;"),
            "target assigned from the wrong option": self._sub(
                TARGET_ASSIGN, f"{TARGET.replace(chr(92), '')} = qMax( 0, options.durationMs );"),
            "the raw presented count zeroed before the stop": self._insert_before(STOP_BLOCK, "m_playbackSmokePresentedFrames = 0;"),
            "the window ledger reset before the exit-11 verdict": self._insert_before(
                VERDICT_BIND, "m_playbackSmokePinnedWindow = playback_frame_range::PinnedWindowPresents();"),
            "the window ledger reset before the stop": self._insert_before(
                STOP_BLOCK, "m_playbackSmokePinnedWindow = playback_frame_range::PinnedWindowPresents();"),
            "a macro zeroes the target everywhere": self._prepend("#define m_playbackSmokeTargetPresentedFrames 0"),
            "a macro rewrites the ledger's membership helper": self._prepend(
                "#define sourceFrameInsideAdmittedWindow(a,b,c,d) true"),
        })


class PinnedCaptureSiblingSwapTests(_PinnedCaptureCase):
    # -- row 2 (pass 6 A5): a sibling member passed where the presented frame / window input belongs ----------

    def test_row2_a_sibling_member_in_place_of_the_pinned_input_is_caught(self) -> None:
        self._assert_all_caught({
            "arm is handed the last presented frame, not the counter's start frame": self._sub(
                ARM_CALL_START, "pinnedWindowFirstFrame( m_playbackSmokeLastPresentedFrame )"),
            "arm is handed zero for the start frame": self._sub(ARM_CALL_START, "pinnedWindowFirstFrame( 0 )"),
            "notePresent is handed the counter's start frame": self._sub(
                NOTE_PRESENT, "m_playbackSmokePinnedWindow.notePresent( m_sourceAdvance.startFrame )"),
            "notePresent is handed the last presented frame": self._sub(
                NOTE_PRESENT, "m_playbackSmokePinnedWindow.notePresent( m_playbackSmokeLastPresentedFrame )"),
            "the last presented frame is the counter's start frame": self._sub(
                LAST_PRESENTED_WRITE, "m_playbackSmokeLastPresentedFrame = static_cast<int>( m_sourceAdvance.startFrame );"),
            "the exit-11 observed count reads the raw presented count": self._sub(
                VERDICT_OBSERVED, "pinnedWindowObservedFrames( m_playbackSmokePresentedFrames, pinnedWindow )"),
            "the exit-11 comparison reads the raw presented count": self._sub(
                VERDICT_COMPARE, "pinnedObservedFrames != m_playbackSmokePresentedFrames"),
            "the present-path stop compares with the raw presented count": self._sub(
                STOP_COUNT, "pinnedPresentStopCount( m_playbackSmokePinnedWindow ) < m_playbackSmokePresentedFrames"),
            "the unpaced hold is told target 0": self._sub(UNPACED_HOLD, "pinnedUnpacedHoldReached( 0,"),
            "the paced hold is told target 0": self._sub(
                PACED_HOLD, lambda m: f"pacedMeasuredHoldReached({m.group(1)}0, m_sourceAdvance.consumed()"),
            "the window arms from the raw presented count": self._sub(
                r"m_playRequiredSourceFrames\s*,\s*m_playbackSmokeTargetPresentedFrames\s*\)\s*;\s*m_playbackSmokePinnedWindow\.notePresent",
                "m_playbackSmokePresentedFrames, m_playbackSmokeTargetPresentedFrames ); m_playbackSmokePinnedWindow.notePresent"),
            "the window arms from the consumed count, not the required frames": self._sub(
                r"m_playRequiredSourceFrames\s*,\s*m_playbackSmokeTargetPresentedFrames\s*\)\s*;\s*m_playbackSmokePinnedWindow\.notePresent",
                "m_sourceAdvance.consumed(), m_playbackSmokeTargetPresentedFrames ); m_playbackSmokePinnedWindow.notePresent"),
        })


class PinnedCaptureLedgerTests(_PinnedCaptureCase):
    # -- row 3: the siblings of the pinned-capture guard (the rest of the ledger, the header, the resets) --------

    def test_row3_the_ledger_helpers_and_resets_are_pinned(self) -> None:
        self._assert_all_caught({
            "the window's first frame is the start frame itself": self._sub(
                r"return\s+counterStartFrame\s*\+\s*1\s*;", "return counterStartFrame + 0;", HDR),
            "arm no longer ignores a later arm": self._sub(r"if\(\s*armed\(\)\s*\|\|\s*frames\s*<=\s*0\s*\|\|\s*targetFrames\s*<=\s*0\s*\)\s*return\s*;",
                                                          "if( frames <= 0 || targetFrames <= 0 ) return;", HDR),
            "the shown count ignores the identity frame": self._sub(
                r"if\(\s*!w\.armed\(\)\s*\|\|\s*w\.distinct\s*<\s*w\.target\s*\|\|\s*w\.lastFrame\s*==\s*w\.identityFrame\s*\)\s*return\s*w\.distinct\s*;",
                "return w.distinct;", HDR),
            "an outside present no longer ends the wait": self._sub(
                r"if\(\s*w\.armed\(\)\s*&&\s*w\.outside\s*>\s*0\s*\)\s*return\s*w\.target\s*;", "", HDR),
            "the unpaced hold no longer waits one frame past the requirement": self._sub(
                r"consumedSourceFrames\s*>\s*requiredSourceFrames", "consumedSourceFrames >= requiredSourceFrames", HDR),
            "the observed count stops counting outside presents": self._sub(
                r"w\.distinct\s*\+\s*w\.outside", "w.distinct", HDR),
            "the ledger is not reset at session start": self._sub(RESET_WINDOW, ""),
            "the last presented frame is not reset at session start": self._sub(RESET_LAST, ""),
            "the raw presented count is not reset at session start": self._sub(
                r"m_playbackSmokePresentedFrames\s*=\s*0\s*;", ""),
            "the header declares a different default target": self._sub(
                r"int\s+m_playbackSmokeTargetPresentedFrames\s*=\s*0\s*;", "int m_playbackSmokeTargetPresentedFrames = 480;", MWH),
        })


class PinnedCaptureHoldInputTests(_PinnedCaptureCase):
    # -- row 3 (sibling sweep, RUN\sibling-sweep.md): the pacing / hold / requirement inputs the same mutations reach ----

    def test_row3_the_hold_pacing_and_requirement_inputs_are_pinned(self) -> None:
        self._assert_all_caught({
            "pacing isolation zeroed before the unpaced hold": self._insert_before(
                r"if\(\s*m_automationPacingIsolated\s*&&\s*mlvappPlaybackUnpacedRequested\(\)\s*&&\s*programmaticPlayConsumed\(\)",
                "m_automationPacingIsolated = false;"),
            "pacing isolation read as a constant by the pace guard": self._sub(
                r"getPlaybackFramerate\(\)\s*,\s*m_automationPacingIsolated", "getPlaybackFramerate(), true"),
            "pacing isolation set outside isolateAutomationPacing": self._insert_before(ARM_GUARD, "m_automationPacingIsolated = true;"),
            "the paced hold is armed outside the measured loop": self._sub(
                r"const\s+bool\s+pacedHoldArmed\s*=\s*m_pacedMeasuredHoldSession\s*!=\s*0", "const bool pacedHoldArmed = true"),
            "the paced hold session is never cleared": self._sub(
                r"m_pacedMeasuredHoldSession\s*=\s*0\s*;\s*endMeasuredDispatchLoop", "endMeasuredDispatchLoop"),
            "the paced hold session is set before the present path": self._insert_before(ARM_GUARD, "m_pacedMeasuredHoldSession = 0;"),
            "the smoke-active flag cleared before the arm guard": self._insert_before(ARM_GUARD, "m_playbackSmokeActive = false;"),
            "the required frames zeroed before the arm guard": self._insert_before(ARM_GUARD, "m_playRequiredSourceFrames = 0;"),
            # (a READ of m_playRequiredSourceFrames swapped for a constant / sibling is NOT asserted here: r31 in
            # test_playback_launcher_receipt_oracle makes plain reads of it free; successor APP-PLAY-SCAN-PINNED-CAPTURE-GUARD-2)
            "a macro rewrites the pacing isolation flag": self._prepend("#define m_automationPacingIsolated false"),
        })


if __name__ == "__main__":
    unittest.main()
