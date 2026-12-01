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

from tools.repo_hygiene import app_play_scan as aps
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


class PinnedCaptureAdversaryR1Tests(_PinnedCaptureCase):
    """Adversary pass on 55044aef (A1-A6, all introduced by the first scan fix): each input is a mutation that kept every pinned text,
    count and kind intact while the pinned input stopped being effective. The class is fixed, not the instance: control context of a
    pinned statement / write, helper overloads, macros over any pinned token, parenthesised post-increment and alias, declaration types."""

    def _after(self, pattern: str, addition: str, path: str = MW) -> dict[str, str]:
        return self._sub(pattern, lambda m: m.group(0) + "\n    " + addition, path)

    def test_a1_a_dead_guard_over_a_pinned_statement_or_write_is_caught(self) -> None:
        self._assert_all_caught({
            "if (false) over the target assignment": self._sub(TARGET_ASSIGN, lambda m: "if (false) " + m.group(0)),
            "if (false) { } over the target assignment": self._sub(TARGET_ASSIGN, lambda m: "if( false ) { " + m.group(0) + " }"),
            "else over the target assignment": self._sub(TARGET_ASSIGN, lambda m: "if( true ) {} else " + m.group(0)),
            "if (false) over the ledger reset": self._sub(RESET_WINDOW, lambda m: "if (false) " + m.group(0)),
            "if (false) over the last-presented reset": self._sub(RESET_LAST, lambda m: "if (false) " + m.group(0)),
            "if (false) over the raw count reset": self._sub(r"m_playbackSmokePresentedFrames\s*=\s*0\s*;", lambda m: "if (false) " + m.group(0)),
            "if (false) over the paced hold clear": self._sub(
                r"m_pacedMeasuredHoldSession\s*=\s*0\s*;\s*endMeasuredDispatchLoop", lambda m: "if (false) " + m.group(0)),
            "a while(false) over the isolation write": self._sub(
                r"m_automationPacingIsolated\s*=\s*true\s*;", lambda m: "while( false ) " + m.group(0)),
        })

    def test_a2_an_overload_of_a_pinned_helper_is_caught(self) -> None:
        overload = ("inline int64_t pinnedWindowObservedFrames( int targetPresentedFrames, const PinnedWindowPresents &w ) "
                    "{ return targetPresentedFrames; }\n")
        text = self.sources[HDR]
        close = text.rindex("}")   # the namespace's closing brace
        mutated = dict(self.sources)
        mutated[HDR] = text[:close] + overload + text[close:]
        stop = dict(self.sources)
        stop[HDR] = text[:close] + "inline int64_t pinnedPresentStopCount( int ) { return 0; }\n" + text[close:]
        self._assert_all_caught({"an int overload of pinnedWindowObservedFrames": mutated,
                                 "an int overload of pinnedPresentStopCount": stop})

    def test_a3_a_macro_over_any_token_of_a_pinned_statement_is_caught(self) -> None:
        self._assert_all_caught({
            "a scoped macro over targetPresentedFrames": self._sub(
                TARGET_ASSIGN, lambda m: "#define targetPresentedFrames targetPresentedFrames * 0\n" + m.group(0)
                + "\n#undef targetPresentedFrames\n"),
            "a scoped macro over qMax": self._sub(TARGET_ASSIGN, lambda m: "#define qMax(a,b) (a)\n" + m.group(0) + "\n#undef qMax\n"),
            "a macro over options": self._prepend("#define options optionsZero"),
            "a macro in the header over the membership operands": self._prepend("#define windowStartFrame 0", HDR),
        })

    def test_a4_a_parenthesised_post_increment_of_a_ledger_member_is_caught(self) -> None:
        self._assert_all_caught({
            "(m_playbackSmokePresentedFrames)++": self._sub(
                r"m_playbackSmokeLastPresentedTime\s*=\s*now\s*;", lambda m: "(m_playbackSmokePresentedFrames)++;\n    " + m.group(0)),
            "((m_playbackSmokePresentedFrames))--": self._sub(
                r"m_playbackSmokeLastPresentedTime\s*=\s*now\s*;", lambda m: "((m_playbackSmokePresentedFrames))--;\n    " + m.group(0)),
        })

    def test_a5_a_parenthesised_alias_of_the_target_is_caught(self) -> None:
        mutated = self._after(TARGET_ASSIGN, "int &captureTargetAlias = (m_playbackSmokeTargetPresentedFrames); captureTargetAlias = 0;")
        mutated_text = re.sub(r"<<\s*m_playbackSmokeTargetPresentedFrames(\s*<<\s*\" observed=)", r"<< captureTargetAlias\1",
                              mutated[MW], count=1)
        self.assertNotEqual(mutated_text, mutated[MW], "the error-message read anchor is missing")
        mutated[MW] = mutated_text
        pointer = self._after(TARGET_ASSIGN, "int *captureTargetPtr = &( m_playbackSmokeTargetPresentedFrames ); *captureTargetPtr = 0;")
        self._assert_all_caught({"a parenthesised reference alias plus a read through it": mutated,
                                 "a parenthesised address-of": pointer})

    def test_a6_a_changed_declaration_type_of_a_pinned_member_is_caught(self) -> None:
        self._assert_all_caught({
            "the target declared bool": self._sub(r"int\s+m_playbackSmokeTargetPresentedFrames\s*=\s*0\s*;",
                                                  "bool m_playbackSmokeTargetPresentedFrames = 0;", MWH),
            "the last presented frame declared short": self._sub(r"int\s+m_playbackSmokeLastPresentedFrame\s*=\s*-1\s*;",
                                                                 "short m_playbackSmokeLastPresentedFrame = -1;", MWH),
            "the raw count declared unsigned char": self._sub(r"int\s+m_playbackSmokePresentedFrames\s*=\s*0\s*;",
                                                              "unsigned char m_playbackSmokePresentedFrames = 0;", MWH),
            "the pacing flag declared int": self._sub(r"bool\s+m_automationPacingIsolated\s*=\s*false\s*;",
                                                      "int m_automationPacingIsolated = false;", MWH),
        })


FINISH_TELEMETRY_OPEN = r"void\s+MainWindow::finishPlaybackSmokeTelemetry\(\s*const\s+char\s*\*reason\s*\)\s*\{"
LAST_PRESENTED_TIME = r"m_playbackSmokeLastPresentedTime\s*=\s*now\s*;"
PACED_SESSION_ARM = r"m_pacedMeasuredHoldSession\s*=\s*\(\s*options\.exerciseClipLifecycleStress[^;]*;"
TARGET_READ_IN_MESSAGE = r"<<\s*m_playbackSmokeTargetPresentedFrames(\s*<<\s*\" observed=)"


class _AdversaryR3Case(_PinnedCaptureCase):
    """Fable r1 review of 3a72f987 (B1-B3): the literal inputs the reviewer traced to []. The class, not the instance: the control context
    of a pinned statement or write is read by a parenthesis-aware walk (a head's own `;` is not a boundary), a reference to a pinned member
    is any binding that is not a by-value read, and the operands of the present-path statements are ledgered too. Split by finding so the
    CI shard weights balance."""

    def _after(self, pattern: str, addition: str, path: str = MW) -> dict[str, str]:
        return self._sub(pattern, lambda m: m.group(0) + "\n    " + addition, path)

    def _swap_message_read(self, mutated: dict[str, str], name: str) -> dict[str, str]:
        text, count = re.subn(TARGET_READ_IN_MESSAGE, lambda m: f"<< {name}" + m.group(1), mutated[MW], count=1)
        self.assertEqual(count, 1, "the exit-11 message read anchor is missing")
        mutated[MW] = text
        return mutated


class PinnedCaptureAdversaryR3B1Tests(_AdversaryR3Case):
    # -- B1: a dead guard whose head holds a `;` (or no head at all) ----------------------------------------------

    def test_b1_a_dead_guard_with_a_semicolon_in_its_head_is_caught(self) -> None:
        self._assert_all_caught({
            "for( ; false; ) over the target assignment": self._sub(TARGET_ASSIGN, lambda m: "for( ; false; ) " + m.group(0)),
            "if( int dead = 0; false ) over the target assignment": self._sub(
                TARGET_ASSIGN, lambda m: "if( int dead = 0; false ) " + m.group(0)),
            "for( ; false; ) over the ledger reset": self._sub(RESET_WINDOW, lambda m: "for( ; false; ) " + m.group(0)),
            "for( ; false; ) over the raw count reset": self._sub(
                r"m_playbackSmokePresentedFrames\s*=\s*0\s*;", lambda m: "for( ; false; ) " + m.group(0)),
            "for( ; false; ) over the arm": self._sub(
                r"m_playbackSmokePinnedWindow\.arm\(", lambda m: "for( ; false; ) " + m.group(0)),
            "while( false ) over the exit-11 comparison's block": self._sub(
                r"const\s+int64_t\s+pinnedObservedFrames", lambda m: "while( false ) " + m.group(0)),
        })

    def test_b1_an_uncalled_lambda_a_preprocessor_branch_or_a_jump_over_a_pinned_statement_is_caught(self) -> None:
        self._assert_all_caught({
            "an uncalled lambda holds the target assignment": self._sub(
                TARGET_ASSIGN, lambda m: "[&](){ " + m.group(0) + " };"),
            "a lambda over the ledger reset": self._sub(RESET_WINDOW, lambda m: "auto never = [&](){ " + m.group(0) + " };"),
            "#if 0 around the target assignment": self._sub(TARGET_ASSIGN, lambda m: "\n#if 0\n" + m.group(0) + "\n#endif\n"),
            "#if 0 ... #else around the ledger reset": self._sub(
                RESET_WINDOW, lambda m: "\n#if 0\n" + m.group(0) + "\n#else\n#endif\n"),
            "goto over the target assignment": self._sub(TARGET_ASSIGN, lambda m: "goto skipTarget; " + m.group(0) + " skipTarget: ;"),
            "an unconditional return before the target assignment": self._sub(TARGET_ASSIGN, lambda m: "return 0; " + m.group(0)),
            "an unconditional bare block with a return before the ledger reset": self._sub(
                RESET_WINDOW, lambda m: "{ return; } " + m.group(0)),
            "switch(0) over the target assignment": self._sub(TARGET_ASSIGN, lambda m: "switch( 0 ) { case 1: " + m.group(0) + " }"),
            "a short-circuit before the raw count reset": self._sub(
                r"m_playbackSmokePresentedFrames\s*=\s*0\s*;", lambda m: "false && ( 0 ); true ? (void)0 : (void)0; if( false ) ; else " + m.group(0)),
        })



class PinnedCaptureAdversaryR3GeneratedTests(_AdversaryR3Case):
    def test_b1_generated_dead_guards_over_every_pinned_write_are_caught(self) -> None:
        """Property: every head x every pinned write that kills it. The oracle is the grammar: a head that is not in the reviewed depth
        tables makes the write conditional, so the scan must go red, whatever the head's spelling."""
        heads = ("if( false ) ", "if( 0 ) ", "if( int a = 0; a ) ", "for( ; 0; ) ", "for( int i = 0; i < 0; ++i ) ", "while( 0 ) ",
                 "else ", "do ", "switch( 0 ) ")
        targets = {
            "the target assignment": TARGET_ASSIGN,
            "the window reset": RESET_WINDOW,
            "the last-presented reset": RESET_LAST,
        }
        mutations: dict[str, dict[str, str]] = {}
        for head in heads:
            for name, pattern in targets.items():
                suffix = " while( false );" if head == "do " else ""
                mutations[f"{head.strip()} over {name}"] = self._sub(pattern, lambda m, head=head, suffix=suffix: head + m.group(0) + suffix)
        self._assert_all_caught(mutations)



class PinnedCaptureAdversaryR3B2Tests(_AdversaryR3Case):
    # -- B2: a write through a reference the ledger did not recognise -----------------------------------------------

    def test_b2_a_write_through_a_reference_or_alias_of_the_target_is_caught(self) -> None:
        alias_brace = self._after(TARGET_ASSIGN, "int &captureTargetAlias{ m_playbackSmokeTargetPresentedFrames }; captureTargetAlias = 0;")
        alias_rvalue = self._after(TARGET_ASSIGN, "auto &&captureTargetAlias = m_playbackSmokeTargetPresentedFrames; captureTargetAlias = 0;")
        alias_paren = self._after(TARGET_ASSIGN, "int &captureTargetAlias( m_playbackSmokeTargetPresentedFrames ); captureTargetAlias = 0;")
        self._assert_all_caught({
            "int &alias{ target }; alias = 0; with the read swapped": self._swap_message_read(alias_brace, "captureTargetAlias"),
            "auto &&alias = target; alias = 0; with the read swapped": self._swap_message_read(alias_rvalue, "captureTargetAlias"),
            "int &alias( target ); alias = 0; with the read swapped": self._swap_message_read(alias_paren, "captureTargetAlias"),
            "a lambda taking the target by reference, at the top of the telemetry (reads are free there)": self._sub(
                FINISH_TELEMETRY_OPEN, lambda m: m.group(0) + "\n    []( int &v ){ v = 0; }( m_playbackSmokeTargetPresentedFrames );"),
            "std::addressof( target ) written through, in the telemetry": self._sub(
                FINISH_TELEMETRY_OPEN, lambda m: m.group(0) + "\n    *std::addressof( m_playbackSmokeTargetPresentedFrames ) = 0;"),
            "static_cast<int &>( target ) = 0, in the telemetry": self._sub(
                FINISH_TELEMETRY_OPEN, lambda m: m.group(0) + "\n    static_cast<int &>( m_playbackSmokeTargetPresentedFrames ) = 0;"),
            "const_cast<int &>( target ) = 0, in the telemetry": self._sub(
                FINISH_TELEMETRY_OPEN, lambda m: m.group(0) + "\n    const_cast<int &>( m_playbackSmokeTargetPresentedFrames ) = 0;"),
            "std::tie( target ) = ..., in the telemetry": self._sub(
                FINISH_TELEMETRY_OPEN, lambda m: m.group(0) + "\n    std::tie( m_playbackSmokeTargetPresentedFrames ) = std::make_tuple( 0 );"),
            "an unreviewed helper taking the target by reference, in the telemetry": self._sub(
                FINISH_TELEMETRY_OPEN, lambda m: m.group(0) + "\n    resetCounter( m_playbackSmokeTargetPresentedFrames );"),
        })

    def test_b2_a_line_spliced_spelling_of_a_pinned_member_is_caught(self) -> None:
        self._assert_all_caught({
            "a backslash-newline splits the member name": self._after(
                TARGET_ASSIGN, "m_playbackSmokeTargetPresent\\\nedFrames = 0;"),
            "a backslash-newline with trailing blanks": self._after(
                TARGET_ASSIGN, "m_playbackSmokeTargetPresent\\  \nedFrames = 0;"),
            "a trigraph splice": self._after(TARGET_ASSIGN, "m_playbackSmokeTargetPresent??/\nedFrames = 0;"),
            "a spliced comment swallows the next pinned line": self._sub(
                RESET_LAST, lambda m: "// reset the last frame \\\n    " + m.group(0)),
        })

    def test_b2_the_older_ledgers_refuse_the_same_reference_spellings(self) -> None:
        """Sibling sweep: _ESCAPE_BEFORE served the source-frame counter, the requirement, the budget and the verdict latch with a
        12-24 character window and one `&name =` spelling."""
        self._assert_all_caught({
            "the counter bound by a brace-initialised reference": self._after(TARGET_ASSIGN, "auto &srcAlias{ m_sourceAdvance };"),
            "the counter bound by an rvalue reference": self._after(TARGET_ASSIGN, "auto &&srcAlias = m_sourceAdvance;"),
            "the requirement bound by a brace-initialised reference": self._after(
                TARGET_ASSIGN, "int64_t &requiredAlias{ m_playRequiredSourceFrames }; requiredAlias = 0;"),
            "the budget bound by a parenthesised reference": self._after(
                TARGET_ASSIGN, "double &budgetAlias( m_playRequestedSeconds ); budgetAlias = 3600.0;"),
            "the pace written through a reference cast": self._after(
                TARGET_ASSIGN, "static_cast<double &>( m_playPaceFps ) = 1.0;"),
        })



class PinnedCaptureAdversaryR3B3Tests(_AdversaryR3Case):
    # -- B3: the operands of the present-path statements ---------------------------------------------------------------

    def test_b3_a_rewrite_of_the_presented_frame_operand_is_caught(self) -> None:
        self._assert_all_caught({
            "displayFrame is the next unseen window frame": self._sub(
                LAST_PRESENTED_TIME, lambda m: "displayFrame = static_cast<uint64_t>( m_sourceAdvance.startFrame + 1 + "
                                                "m_playbackSmokePresentedFrames );\n    " + m.group(0)),
            "displayFrame is the counter's start frame": self._sub(
                LAST_PRESENTED_TIME, lambda m: "displayFrame = m_sourceAdvance.startFrame;\n    " + m.group(0)),
            "displayFrame is zero": self._sub(LAST_PRESENTED_TIME, lambda m: "displayFrame = 0;\n    " + m.group(0)),
            "displayFrame is advanced": self._sub(LAST_PRESENTED_TIME, lambda m: "++displayFrame;\n    " + m.group(0)),
            "displayFrame is shadowed by a local": self._sub(
                LAST_PRESENTED_TIME, lambda m: "uint64_t displayFrame = m_sourceAdvance.startFrame + 1;\n    " + m.group(0)),
            "displayFrame is truncated by its parameter type": self._sub(
                r"uint64_t\s+displayFrame,\s*const\s+RenderFrameThread::ReadyFrame\s*&readyFrame,\s*const\s+PresentationRequestContext\s*&requestContext\s*\)\s*\{",
                lambda m: m.group(0).replace("uint64_t displayFrame", "uint8_t displayFrame")),
        })

    def test_b3_a_rewrite_of_the_session_id_is_caught(self) -> None:
        self._assert_all_caught({
            "the session id zeroed after the paced hold is armed": self._after(PACED_SESSION_ARM, "m_playbackSmokeSessionId = 0;"),
            "the session id advanced a third time": self._after(PACED_SESSION_ARM, "++m_playbackSmokeSessionId;"),
            "the session id bound by reference": self._after(PACED_SESSION_ARM, "uint64_t &sessionAlias{ m_playbackSmokeSessionId };"),
            "the session id declared narrower": self._sub(
                r"uint64_t\s+m_playbackSmokeSessionId\s*=\s*0\s*;", "uint8_t m_playbackSmokeSessionId = 0;", MWH),
        })


class PinnedCaptureAdversaryR3FixTests(_AdversaryR3Case):
    """Adversary pass on 5fc9cb72 (A1-A4, all introduced by the r3 scan fix), the literal inputs. The class: a callee is reviewed by name AND
    qualification, a braced initialiser or a pointer to member is a binding, the look-behind window counts collapsed characters, and an exit
    before a pinned site is counted, whatever its condition."""

    def _before_time(self, addition: str) -> dict[str, str]:
        return self._sub(LAST_PRESENTED_TIME, lambda m: addition + "\n    " + m.group(0))

    def test_a1_a_local_lambda_named_like_a_reviewed_callee_is_caught(self) -> None:
        self._assert_all_caught({
            "a local lambda named arg takes displayFrame by reference": self._before_time(
                "auto arg = []( uint64_t &v ){ v = 0; }; arg( displayFrame );"),
            "a local lambda named qMax takes the target by reference": self._sub(
                FINISH_TELEMETRY_OPEN, lambda m: m.group(0) + "\n    auto qMax = []( int &v, int ){ v = 0; return 0; }; "
                                                              "qMax( m_playbackSmokeTargetPresentedFrames, 0 );"),
            "a std::function named bool01": self._sub(
                FINISH_TELEMETRY_OPEN, lambda m: m.group(0) + "\n    std::function<void( int & )> bool01 = []( int &v ){ v = 0; }; "
                                                              "bool01( m_playbackSmokeTargetPresentedFrames );"),
            "a bare call of a member-only callee": self._sub(
                FINISH_TELEMETRY_OPEN, lambda m: m.group(0) + "\n    insert( m_playbackSmokeTargetPresentedFrames );"),
        })

    def test_a2_an_aggregate_initialiser_or_a_pointer_to_member_is_caught(self) -> None:
        self._assert_all_caught({
            "an aggregate with a reference member holds displayFrame": self._before_time(
                "struct CaptureAlias { uint64_t &value; }; CaptureAlias alias{ displayFrame }; alias.value = 0;"),
            "an aggregate with a reference member holds the target": self._sub(
                FINISH_TELEMETRY_OPEN, lambda m: m.group(0) + "\n    struct CaptureAlias { int &value; }; "
                                                              "CaptureAlias alias{ m_playbackSmokeTargetPresentedFrames }; alias.value = 0;"),
            "a copy-list-initialised aggregate": self._before_time(
                "struct CaptureAlias { uint64_t &value; }; CaptureAlias alias = { displayFrame }; alias.value = 0;"),
            "a pointer to member written through this": self._sub(
                FINISH_TELEMETRY_OPEN, lambda m: m.group(0) + "\n    int MainWindow::*p = &MainWindow::m_playbackSmokeTargetPresentedFrames; "
                                                              "this->*p = 0;"),
            "a pointer to member of the session id": self._sub(
                FINISH_TELEMETRY_OPEN, lambda m: m.group(0) + "\n    uint64_t MainWindow::*p = &MainWindow::m_playbackSmokeSessionId; "
                                                              "this->*p = 0;"),
        })

    def test_a3_whitespace_never_pushes_a_binding_or_a_write_out_of_the_window(self) -> None:
        pad = " " * 91
        self._assert_all_caught({
            "91 blanks between the declarator and displayFrame": self._before_time("uint64_t &v{" + pad + "displayFrame }; v = 0;"),
            "a block comment of 200 characters between the declarator and displayFrame": self._before_time(
                "uint64_t &v{ /* " + "x" * 200 + " */ displayFrame }; v = 0;"),
            "5000 blanks before the member": self._before_time("uint64_t &v{" + " " * 5000 + "displayFrame }; v = 0;"),
            "300 blanks between the target and its assignment": self._after(
                TARGET_ASSIGN, "m_playbackSmokeTargetPresentedFrames" + " " * 300 + "= 0;"),
            "300 blanks between the requirement and its write": self._after(
                TARGET_ASSIGN, "m_playRequiredSourceFrames" + " " * 300 + "= 0;"),
            "300 blanks between the budget and its write": self._after(
                TARGET_ASSIGN, "m_playRequestedSeconds" + " " * 300 + "= 3600.0;"),
            "300 blanks between the counter and a reset": self._after(
                TARGET_ASSIGN, "m_sourceAdvance" + " " * 300 + "= playback_frame_range::SourceFrameAdvanceCounter();"),
        })

    def test_a4_an_exit_with_a_constant_true_condition_before_a_pinned_site_is_caught(self) -> None:
        self._assert_all_caught({
            "if (true) return 0; before the target assignment": self._sub(TARGET_ASSIGN, lambda m: "if (true) return 0; " + m.group(0)),
            "if( 1 ) throw 0; before the window reset": self._sub(RESET_WINDOW, lambda m: "if( 1 ) throw 0; " + m.group(0)),
            "if( true ) return; before the present-path note": self._before_time("if( true ) return;"),
            "for(;;) break; before the arm guard": self._sub(ARM_GUARD, lambda m: "for( ;; ) break; " + m.group(0)),
            "while( true ) continue; before the exit-11 comparison": self._sub(
                r"const\s+int64_t\s+pinnedObservedFrames", lambda m: "while( true ) continue; " + m.group(0)),
        })


class PinnedCaptureLambdaExitTests(_AdversaryR3Case):
    """r4 (hosted CI on c2620052, merge ref with master 58a0353f): LOOK-LABEL-PLAYBACK-INFO-1 added a local lambda to
    MainWindow::runGuiPlaybackSmoke whose body is `return ...;`. A lambda's return / break / continue / goto bind to the lambda, never to
    the function that holds it, so they cannot make a pinned site unreachable; the exit count went 50 -> 51 on that alone. The class: an
    exit is attributed to the innermost function-like scope, and only a `throw` (which leaves an invoked lambda) still counts from inside
    one. The mutations that kill a pinned site must still go red."""

    # the exact construct master added (platform/qt/MainWindow.cpp, LOOK-LABEL-PLAYBACK-INFO-1), byte for byte apart from indentation
    LOOK_LABEL_LAMBDA = ("const auto lookLabelExpectedDrawn = [this]() {\n"
                         "            return m_lookLabelFullscreenShown ? m_lookLabelOverlayText : m_lookLabelText;\n"
                         "        };")

    EXIT_FINDING = "return/throw/break/continue/goto before its last pinned site"

    def _before_target(self, addition: str) -> dict[str, str]:
        return self._sub(TARGET_ASSIGN, lambda m: addition + "\n    " + m.group(0))

    def _assert_exit_counted(self, mutations: dict[str, dict[str, str]]) -> None:
        """Each mutation must raise the EXIT-COUNT finding itself (not merely some finding). Read from the pinned-capture layer alone: it
        is the layer that owns the count, and it costs well under half a full scan (the CI shards have a budget)."""
        for name, mutated in mutations.items():
            with self.subTest(name):
                text = mutated[MW]
                blank, keep = aps.strip_cpp(text)
                problems = aps._scan_pinned_capture(blank, keep, mutated.get(aps.PINNED_CAPTURE_HEADER, ""),
                                                    mutated.get(aps.HEADER_SOURCE, ""), text)
                self.assertTrue(any(self.EXIT_FINDING in problem for problem in problems), f"the exit was not counted: {name}: {problems}")

    def test_r4_the_master_look_label_lambda_scans_clean(self) -> None:
        self.assertEqual(scan_app_play_sources(self._before_target(self.LOOK_LABEL_LAMBDA)), [])

    def test_r4_exits_bound_to_a_lambda_scan_clean(self) -> None:
        clean = {
            "a capture-less lambda with no parameter list": "auto lambdaNoParams = [&] { return 0; };",
            "a mutable lambda with a trailing return type": "auto lambdaMutable = [=]() mutable -> int { return 1; };",
            "a noexcept lambda": "auto lambdaNoexcept = []( int v ) noexcept { if( v ) return v; return 0; };",
            "a lambda with its own loop": ("auto lambdaLoop = []() { for( int i = 0; i < 2; ++i ) { if( i ) break; continue; } "
                                           "switch( 1 ) { case 1: break; } return 0; };"),
            "a lambda inside a lambda": "auto lambdaOuter = []() { auto lambdaInner = []() -> int { return 1; }; return lambdaInner(); };",
            "a lambda passed as an argument": "std::function<int()> lambdaArg( []() { return 2; } );",
            "a lambda returned from a lambda": "auto lambdaMaker = []() { return []() { return 3; }; };",
            "a lambda inside an initialiser": "int lambdaInit[1]{ []() { return 4; }() };",
        }
        self._assert_clean_together(clean)

    def _assert_clean_together(self, clean: dict[str, str]) -> None:
        """One scan of every clean addition at once (each scan of the real tree costs about two seconds, and the CI shards have a budget);
        only when that is red is each addition scanned alone, so the failure names the case."""
        if scan_app_play_sources(self._before_target("\n    ".join(clean.values()))) == []:
            return
        for name, addition in clean.items():
            with self.subTest(name):
                self.assertEqual(scan_app_play_sources(self._before_target(addition)), [], f"red on a lambda-bound exit: {addition}")
        self.fail("the clean additions are red together but clean one by one")

    def test_r4_an_exit_that_leaves_the_function_is_still_caught(self) -> None:
        self._assert_exit_counted({
            # (a throw in a capture-less lambda and a guarded return in a bare block are cases of the property below)
            "a throw inside an invoked lambda": self._before_target("[]() { throw 0; }();"),
            "a guarded return just after a lambda closes": self._before_target("auto lambdaThen = []() { return 0; }; if( true ) return 0;"),
            "a return inside a GNU statement expression": self._before_target("int statementExpression = ({ if( true ) return 0; 0; });"),
            "a return inside a statement expression in an array initialiser": self._before_target(
                "int statementArray[1]{ ({ if( true ) return 0; 0; }) };"),
            "a return inside a statement expression inside a lambda's call arguments": self._before_target(
                "[]( int ) {}( ({ if( true ) return 0; 0; }) );"),
        })

    def test_r4_generated_exits_by_scope_follow_the_grammar(self) -> None:
        """Property: every exit keyword x every enclosing scope, checked against the grammar's oracle -- an exit leaves the function iff it is
        a `throw` (it propagates out of an invoked lambda) or no lambda body encloses it. The scan goes red exactly when it leaves. (A goto
        outside a lambda is also refused outright by the r3 B1 rule; inside one it is bound to the lambda since r4.) Every leaving case is
        scanned alone -- each must raise the exit count by itself -- and the lambda-bound ones together, through the full scan."""
        exits = {"return": "if( true ) return 0;", "throw": "if( true ) throw 0;", "break": "while( true ) { if( true ) break; }",
                 "continue": "for( int i = 0; i < 1; ++i ) { if( true ) continue; }",
                 "goto": "if( true ) goto scopeLabel_K; scopeLabel_K: ;"}
        # (wrapper with `{}` where the exit goes, does a lambda body enclose the exit); outside a lambda even a break / continue of its own
        # loop is one of the function's counted exits (every exit before the last pinned site is reviewed by count)
        scopes = {
            "bare": ("{}", False),
            "in an if block": ("if( options.targetPresentedFrames >= 0 ) { {} }", False),
            "in an invoked lambda": ("[&]() { {} return 0; }();", True),
            "in a capture-less lambda": ("auto scopeLambda_K = [] { {} };", True),
            "in a lambda in a lambda": ("auto scopeOuter_K = []() { auto scopeInner_K = [&]() mutable { {} }; };", True),
            "in a statement expression": ("(void)({ {} 0; });", False),
        }
        leaving: dict[str, dict[str, str]] = {}
        bound: dict[str, str] = {}
        for keyword, exit_text in exits.items():
            for scope_name, (wrapper, in_lambda) in scopes.items():
                addition = wrapper.replace("{}", exit_text, 1).replace("_K", "_" + keyword)
                if keyword == "throw" or not in_lambda:
                    leaving[f"{keyword} {scope_name}"] = self._before_target(addition)
                else:
                    bound[f"{keyword} {scope_name}"] = addition
        self.assertEqual((len(leaving), len(bound)), (18, 12))
        self._assert_exit_counted(leaving)
        self._assert_clean_together(bound)


class PinnedCaptureMacroMessageTests(_PinnedCaptureCase):
    """Fable H4: a #define of an unrelated generic word that only the pinned-capture statements happen to contain fails with a message that
    names the pinned capture, not the source-frame counter."""

    def test_h4_the_define_message_names_the_pinned_capture_for_a_pinned_capture_token(self) -> None:
        problems = scan_app_play_sources(self._prepend("#define frames 0"))
        self.assertTrue(problems)
        self.assertTrue(any("#define of frames" in problem and "pinned" in problem and "source-frame counter's pinned reads" not in problem
                            for problem in problems), problems)


# r6 (sol r5 B1, DC-01): a binding of a pinned input spelled THROUGH THE OBJECT or with a parenthesised declarator. The five spellings of the review
# (`int *p = &this->m;`, `int ( &a ) = m;`, `int &a = this->m;`, and the same for the sibling members) returned [] from the full scan.
_BINDING_MEMBERS = {   # member -> its declared type (MainWindow.h)
    "m_playbackSmokeTargetPresentedFrames": "int", "m_playbackSmokeActive": "bool", "m_playRequiredSourceFrames": "int64_t",
    "m_playRequestedSeconds": "double", "m_playPaceFps": "double", "m_playbackSmokeSessionId": "uint64_t",
}
# (name, the text before the member, using {T} for its type). Each one binds the member to a name or an address a later write can go through.
_BINDING_QUALIFIERS = ("", "this->", "this ->", "( this )->", "( *this ).", "( this->", "(*this).")
_BINDING_HEADS = {
    "pointer": "{T} *p = &",
    "pointer paren": "{T} *p = &( ",
    "reference": "{T} &a = ",
    "reference paren declarator": "{T} ( &a ) = ",
    "reference brace init": "{T} &a{ ",
    "reference call init": "{T} &a( ",
    "paren declarator brace init": "{T} ( &a ){ ",
    "paren declarator call init": "{T} ( &a )( ",
    "forwarding reference": "auto &&a = ",
    "paren forwarding reference": "{T} ( &&a ) = ",
    "cast to reference": "static_cast<{T} &>( ",
    "addressof": "std::addressof( ",
    "ref wrapper": "std::ref( ",
    "swap": "std::swap( ",
    "pre-increment": "++",
    "pre-decrement": "--",
}


class PinnedCaptureBindingQualifierTests(_PinnedCaptureCase):
    @staticmethod
    def _escapes(before: str, member: str) -> bool:
        code = before + member
        return aps._ESCAPE_BEFORE.search(aps._collapsed_before(code, len(before))) is not None

    def test_r6_generated_bindings_through_the_object_are_escapes(self) -> None:
        """Property: every binding head x every qualifier x every pinned member, checked against its construction (each one IS a binding, so the
        oracle says escape). The bare member was the only operand the pre-r6 pattern knew."""
        missed = []
        checked = 0
        for member, type_name in _BINDING_MEMBERS.items():
            for head_name, head in _BINDING_HEADS.items():
                for qualifier in _BINDING_QUALIFIERS:
                    before = "x = 1; " + head.replace("{T}", type_name) + qualifier
                    checked += 1
                    if not self._escapes(before, member):
                        missed.append(f"{head_name} / {qualifier!r} / {member}")
        self.assertGreater(checked, 600)
        self.assertEqual(missed, [])

    def test_r6_generated_by_value_reads_through_the_object_are_not_escapes(self) -> None:
        """Property, the other side: a read through the object that binds nothing stays a read (the oracle is the by-value spelling)."""
        for member in _BINDING_MEMBERS:
            for qualifier in ("", "this->", "( *this ).", "( this )->"):
                for read in ("int v = ", "return ", "if( ", "foo( 1, ", "x == ", "y + ", "qMax( 0, ", "s << ", "z ? 1 : "):
                    with self.subTest(member=member, qualifier=qualifier, read=read):
                        self.assertFalse(self._escapes(read + qualifier, member), read + qualifier + member)

    def test_r6_review_repro_qualified_pointer_to_the_target_is_caught(self) -> None:
        mutated = self._insert_before(ARM_GUARD, "int *captureTargetPtr = &this->m_playbackSmokeTargetPresentedFrames; *captureTargetPtr = 0;")
        problems = scan_app_play_sources(mutated)
        self.assertTrue(any("m_playbackSmokeTargetPresentedFrames escapes" in problem for problem in problems), problems)

    def test_r6_review_repro_parenthesised_reference_declarator_is_caught(self) -> None:
        mutated = self._insert_before(ARM_GUARD, "int ( &captureTargetAlias ) = m_playbackSmokeTargetPresentedFrames; captureTargetAlias = 0;")
        problems = scan_app_play_sources(mutated)
        self.assertTrue(any("m_playbackSmokeTargetPresentedFrames escapes" in problem for problem in problems), problems)

    def test_r6_review_repro_qualified_reference_initialiser_is_caught(self) -> None:
        mutated = self._insert_before(ARM_GUARD, "int &captureTargetAlias = this->m_playbackSmokeTargetPresentedFrames; captureTargetAlias = 0;")
        problems = scan_app_play_sources(mutated)
        self.assertTrue(any("m_playbackSmokeTargetPresentedFrames escapes" in problem for problem in problems), problems)

    def test_r7_a_forwarding_reference_bound_to_any_expression_is_an_escape(self) -> None:
        """r7 (fable r6 blocker 2, adversary A1): the `&&` declarator took only an object path after its `=`; the single-`&` alternatives take
        ANY expression (`bool &a = cond ? m : m`). The guard contract says "any `&` / `&&` declarator initialised from an expression that holds a
        pinned name", so the `&&` heads x non-path expressions are checked against their construction (each one binds the member)."""
        heads = ("auto &&a = ", "auto &&a{ ", "auto &&a( ", "const auto &&a = ", "{T} ( &&a ) = ", "{T} &&a = ", "auto ( &&a ) = ")
        expressions = ("( 0, ", "true ? ", "false ? other : ", "f( ", "g( 1, ", "qMax( 0, ", "( ", "1 + ", "cond ? ( ", "0, ", "( 0, ( ")
        missed, checked = [], 0
        for member, type_name in _BINDING_MEMBERS.items():
            for head in heads:
                for expression in expressions:
                    before = "x = 1; " + head.replace("{T}", type_name) + expression
                    checked += 1
                    if not self._escapes(before, member):
                        missed.append(before + member)
        self.assertGreater(checked, 400)
        self.assertEqual(missed, [])

    def test_r7_a_forwarding_reference_is_not_a_logical_and(self) -> None:
        """The other side: `a && b` between two reads binds nothing (no declarator head), and a read on the right of a statement boundary is free."""
        for member in _BINDING_MEMBERS:
            for read in ("if( ready && ", "return ready && ", "bool both = ready && ", "x = y; z = ready && ( 0, ", "int v = ( 0, "):
                with self.subTest(member=member, read=read):
                    self.assertFalse(self._escapes(read, member), read + member)

    def test_r6_sibling_members_with_a_qualified_binding_are_caught_by_the_full_scan(self) -> None:
        """The sweep: the same qualified binding over each sibling input, through the full scan (the scanners are separate: the counter, the
        requirement, the budget and the pace each have their own use loop)."""
        for member, type_name in _BINDING_MEMBERS.items():
            if member == "m_playbackSmokeTargetPresentedFrames":
                continue
            with self.subTest(member):
                mutated = self._insert_before(ARM_GUARD, f"{type_name} *siblingPtr = &this->{member}; *siblingPtr = 0;")
                problems = scan_app_play_sources(mutated)
                self.assertTrue(any(f"{member} escapes" in problem for problem in problems), problems)


class PinnedCaptureAdversaryR6Tests(_PinnedCaptureCase):
    """r6 fix iteration 1 (adversary pass on ae89a8a2): A1 long identifiers, A2 pointer copies / conditionals / `this[0]`, A4 alternative
    assignment tokens, A5 `noexcept( expr )` lambdas, A6 a reference cast over a helper call, A7 a negative offset."""

    def _assert_each_line_flagged(self, statements: list[tuple[str, str, str]]) -> None:
        """ONE scan for the whole group (a scan of the 2 MB source is the cost): each statement stands on its own line, and the scan must flag
        THAT line with its member name and verb."""
        block = "\n    ".join(statement for statement, _, _ in statements)
        mutated = self._insert_before(ARM_GUARD, block)
        text = mutated[MW]
        problems = scan_app_play_sources(mutated)
        for statement, name, verb in statements:
            with self.subTest(statement=statement[:70]):
                line = text.count("\n", 0, text.index(statement)) + 1
                self.assertTrue(any(f"MainWindow.cpp:{line}:" in problem and f"{name} {verb}" in problem for problem in problems),
                                (statement[:80], line, [p[:160] for p in problems if f":{line}:" in p]))

    def test_a1_a_long_alias_name_does_not_push_the_binding_out_of_the_window(self) -> None:
        self._assert_each_line_flagged([
            (f"uint64_t &{'a' * 87} = displayFrame; {'a' * 87} = 0;", "displayFrame", "escapes"),
            (f"uint64_t &{'c' * 100} = displayFrame; {'c' * 100} = 0;", "displayFrame", "escapes"),
            (f"uint64_t &{'d' * 400} = displayFrame; {'d' * 400} = 0;", "displayFrame", "escapes"),
            (f"double &{'b' * 150} = m_playRequestedSeconds; {'b' * 150} = 3600;", "m_playRequestedSeconds", "escapes"),
        ])

    def test_a2_pointer_copies_conditionals_and_subscripted_this_are_bindings(self) -> None:
        self._assert_each_line_flagged([
            ("auto *self1 = this; bool &alias1 = self1->m_playbackSmokeActive; alias1 = false;", "m_playbackSmokeActive", "escapes"),
            ("bool &alias2 = this[0].m_playbackSmokeActive; alias2=false;", "m_playbackSmokeActive", "escapes"),
            ("uint64_t &alias3 = true ? displayFrame : displayFrame; alias3 = 0;", "displayFrame", "escapes"),
            ("auto *self4 = this; int64_t &alias4 = self4->m_playRequiredSourceFrames; alias4 = 0;", "m_playRequiredSourceFrames", "escapes"),
            ("double &alias5 = true ? m_playPaceFps : m_playPaceFps; alias5 = 1.0;", "m_playPaceFps", "escapes"),
            ("auto *self6 = this; int *p6 = &self6->m_playbackSmokeTargetPresentedFrames; *p6 = 0;", "m_playbackSmokeTargetPresentedFrames", "escapes"),
        ])

    def test_r7_a_forwarding_reference_bound_to_an_expression_is_an_escape_in_the_full_scan(self) -> None:
        """r7 (fable r6 blocker 2, adversary A1 first input): the two review repros, and their siblings over the other pinned inputs."""
        self._assert_each_line_flagged([
            ("auto &&alias7 = (0, displayFrame); alias7 = 0;", "displayFrame", "escapes"),
            ("auto &&alias8 = true ? displayFrame : displayFrame; alias8 = 0;", "displayFrame", "escapes"),
            ("auto &&alias9 = ( 0, m_playRequiredSourceFrames ); alias9 = 0;", "m_playRequiredSourceFrames", "escapes"),
            ("auto &&alias10 = true ? m_playPaceFps : m_playPaceFps; alias10 = 1.0;", "m_playPaceFps", "escapes"),
            ("auto &&alias11 = ( 0, m_playbackSmokeTargetPresentedFrames ); alias11 = 0;", "m_playbackSmokeTargetPresentedFrames", "escapes"),
        ])

    def test_a4_and_eq_or_eq_xor_eq_are_writes(self) -> None:
        self._assert_each_line_flagged([
            ("displayFrame and_eq 0;", "displayFrame", "written"),
            ("displayFrame xor_eq 1;", "displayFrame", "written"),
            ("displayFrame or_eq 1;", "displayFrame", "written"),
            ("m_playRequiredSourceFrames and_eq 0;", "m_playRequiredSourceFrames", "written"),
            ("m_playRequestedSeconds or_eq 1;", "m_playRequestedSeconds", "written"),
        ])
        problems = scan_app_play_sources(self._insert_before(ARM_GUARD, "m_sourceAdvance.startFrame and_eq 0;"))
        self.assertTrue(any("m_sourceAdvance" in problem for problem in problems), problems)

    def test_a6_a_reference_cast_over_a_helper_call_is_an_escape(self) -> None:
        self._assert_each_line_flagged([
            ("const_cast<uint64_t &>( qMax( displayFrame, uint64_t( 0 ) ) ) = 0;", "displayFrame", "escapes"),
            ("const_cast<bool &>( qMin( m_playbackSmokeActive, true ) ) = false;", "m_playbackSmokeActive", "escapes"),
        ])

    def test_a5_a_noexcept_expression_lambda_return_is_the_lambdas_own(self) -> None:
        lambdas = []
        for index, specifier in enumerate(("noexcept(true)", "noexcept(false)", "mutable noexcept( sizeof( int ) > 2 )", "noexcept(true) -> int",
                                           "mutable noexcept(true)")):
            for body_index, body in enumerate(("return 0;", "goto label; label: return 0;")):
                lambdas.append(f"auto safe_{index}_{body_index} = []() {specifier} {{ {body.replace('label', f'lbl_{index}_{body_index}')} }};")
        mutated = self._insert_before(TARGET_ASSIGN, "\n    ".join(lambdas))
        self.assertEqual(scan_app_play_sources(mutated), [])

    def test_a5_a_noexcept_lambda_is_still_not_a_free_pass_for_a_real_exit(self) -> None:
        mutated = self._insert_before(TARGET_ASSIGN, "auto safe_noexcept = []() noexcept(true) { return 0; }; if( true ) return;")
        self.assertTrue(any("return/throw/break/continue/goto" in problem for problem in scan_app_play_sources(mutated)))

    def test_a7_a_negative_offset_reads_like_str_count(self) -> None:
        for text in ("a\nb\nc", "", "\n\n", "abc"):
            for offset in (-1, -2, -7):
                self.assertEqual(aps._line_of(text, offset), text.count("\n", 0, offset) + 1, (text, offset))

    def test_the_word_run_cap_keeps_the_nearest_characters(self) -> None:
        code = "x &" + "q" * 500 + " = m_a"
        collapsed = aps._collapsed_before(code, len(code) - len("m_a"))
        self.assertTrue(collapsed.endswith("&" + "q" * aps._WORD_RUN_CAP + " = "), collapsed)


class PinnedCaptureAdversaryR8Tests(_PinnedCaptureCase):
    """r8 (adversary pass on a2e68825): A1 a declarator out of the window by a long initialiser, A2 a reference-type alias, A3 alternative tokens,
    A4 a local callee that shadows a reviewed one, A5 a digraph / trigraph / form-feed directive, A6 a constant-true condition over an exit."""

    def _lines_flagged(self, statements: list[tuple[str, str]], block_before: str = ARM_GUARD) -> None:
        """ONE scan for the group: each statement stands on its own line and the scan must flag THAT line with the fragment."""
        mutated = self._insert_before(block_before, "\n    ".join(statement for statement, _ in statements))
        text = mutated[MW]
        problems = scan_app_play_sources(mutated)
        for statement, fragment in statements:
            with self.subTest(statement=statement[:70]):
                line = text.count("\n", 0, text.index(statement)) + 1
                self.assertTrue(any(f"MainWindow.cpp:{line}:" in problem and fragment in problem for problem in problems),
                                (statement[:80], line, [p[:160] for p in problems if f":{line}:" in p]))

    def _in_function(self, function_signature: str, old: str, new: str) -> dict[str, str]:
        """``old`` replaced by ``new`` at its first occurrence AFTER the named function's signature."""
        text = self.sources[MW]
        at = text.index(function_signature)
        found = text.index(old, at)
        mutated = dict(self.sources)
        mutated[MW] = text[:found] + new + text[found + len(old):]
        return mutated

    def test_a1_a_declarator_is_found_in_the_whole_statement_not_a_window(self) -> None:
        padding = "0, " * 32
        self._lines_flagged([
            (f"auto &&captureAlias = ({padding}displayFrame); captureAlias = 0;", "displayFrame escapes"),
            (f"auto &&captureAlias2 = ({'0, ' * 250}displayFrame); captureAlias2 = 0;", "displayFrame escapes"),
            (f"uint64_t &captureAlias3 = ({padding}displayFrame); captureAlias3 = 0;", "displayFrame escapes"),
            (f"uint64_t &captureAlias4{{ ({padding}displayFrame) }}; captureAlias4 = 0;", "displayFrame escapes"),
            (f"int64_t &&captureAlias5 = ({padding}m_playRequiredSourceFrames); captureAlias5 = 0;", "m_playRequiredSourceFrames escapes"),
            (f"double &&captureAlias6 = ({padding}m_playPaceFps); captureAlias6 = 0;", "m_playPaceFps escapes"),
        ])

    def test_a1_oracle_the_escape_holds_for_every_padding_length_and_not_for_a_binary_and(self) -> None:
        for terms in (0, 1, 5, 20, 31, 32, 33, 60, 100, 250, 600):
            for head in ("auto &&a = (", "uint64_t &a = (", "uint64_t &a{ (", "int (&a) = (", "const auto &a( "):
                code = f"x(); {head}{'0, ' * terms}displayFrame ); "
                self.assertTrue(aps._escapes(code, code.index("displayFrame")), (head, terms))
        for harmless in ("y = flags & mask; use( displayFrame );", "if( a && b ) { use( displayFrame ); }", "z = p & q == displayFrame;",
                         "auto v = {0, displayFrame};", "f( a & g, displayFrame );"):
            self.assertFalse(aps._escapes(harmless, harmless.index("displayFrame")), harmless)

    def test_a2_a_reference_type_alias_is_refused(self) -> None:
        self._lines_flagged([
            ("using CaptureRef = uint64_t &; CaptureRef alias = displayFrame; alias = 0;", "reference TYPE spelling"),
            ("typedef uint64_t &CaptureTypedef; CaptureTypedef alias2 = displayFrame; alias2 = 0;", "reference TYPE spelling"),
            ("decltype(auto) alias3 = ( displayFrame ); alias3 = 0;", "reference TYPE spelling"),
            ("std::reference_wrapper<uint64_t> wrapped( displayFrame ); wrapped.get() = 0;", "reference TYPE spelling"),
            ("using SourceRef = int64_t &; SourceRef alias4 = m_playRequiredSourceFrames; alias4 = 0;", "reference TYPE spelling"),
            ("using DeclRef = decltype( ( m_playPaceFps ) ); DeclRef alias5 = m_playPaceFps; alias5 = 1.0;", "reference TYPE spelling"),
        ])

    def test_a3_alternative_tokens_digraphs_and_trigraphs_are_refused(self) -> None:
        self._lines_flagged([
            ("auto *bitandAlias = (bitand displayFrame); *bitandAlias = 0;", "alternative spelling `bitand`"),
            ("uint64_t bitand bitandRef = displayFrame; bitandRef = 0;", "alternative spelling `bitand`"),
            ("auto and andRef = displayFrame; andRef = 0;", "alternative spelling `and`"),
            ("uint64_t &digraphBrace <% displayFrame %>; digraphBrace = 0;", "alternative spelling `<%`"),
            ("uint64_t digraphIndex<:1:>; digraphIndex<:0:> = displayFrame;", "alternative spelling `<:`"),
            ("m_playPaceFps or_eq 1;", "alternative spelling `or_eq`"),
            ("bool notFlag = not m_playbackSmokeActive;", "alternative spelling `not`"),
        ])

    def test_a4_a_local_callee_that_shadows_a_reviewed_one_is_refused(self) -> None:
        for name, statement in (
                ("arg", "struct CaptureHelper { void arg( uint64_t &v ) { v = 0; } }; CaptureHelper helper; helper.arg( displayFrame );"),
                ("qMax", "struct CaptureQ { static void qMax( uint64_t &v ) { v = 0; } }; CaptureQ::qMax( displayFrame );"),
                ("qMax", "struct CaptureF { void operator()( uint64_t &v ) { v = 0; } }; CaptureF qMax; qMax( displayFrame );"),
                ("insert", "struct CaptureI { void insert( int64_t &v ) { v = 0; } }; CaptureI box; box.insert( m_playRequiredSourceFrames );")):
            with self.subTest(statement[:60]):
                problems = scan_app_play_sources(self._insert_before(ARM_GUARD, statement))
                self.assertTrue(any(f"by-value callee `{name}` is declared" in problem for problem in problems), [p[:140] for p in problems])

    def test_a4_oracle_the_declaration_counter_reads_declarations_and_not_calls(self) -> None:
        blank = "void f() { x = qMax( 1, 2 ); return qMax( a, b ); if( c ) qMax( d, e ); obj.arg( v ); g( reason, qMax( 1, t ) ); }"
        self.assertEqual(aps._callee_declaration_counts(blank), {})
        for declared in ("void arg( int &v );", "uint64_t Foo::qMax( uint64_t &v ) { return v; }", "F qMax;", "F qMax{};", "struct qMax {};",
                         "void g( F qMax )"):
            name = "qMax" if "qMax" in declared else "arg"
            self.assertEqual(aps._callee_declaration_counts(declared).get(name), 1, declared)

    def test_a5_a_digraph_trigraph_or_form_feed_directive_is_a_directive(self) -> None:
        for name, opener, closer in (("digraph", "%:if 0", "%:endif"), ("trigraph", "??=if 0", "??=endif"), ("form feed", "\f#if 0", "\f#endif"),
                                     ("vertical tab", "\v#if 0", "\v#endif"), ("spaced digraph", "%: if 0", "%: endif")):
            with self.subTest(name):
                mutated = self._sub(TARGET_ASSIGN, lambda m, o=opener, c=closer: f"{o}\n;\n{m.group(0)}\n{c}\n;")
                problems = scan_app_play_sources(mutated)
                self.assertTrue(any("conditional-compilation directive" in problem for problem in problems), [p[:140] for p in problems])
        self.assertTrue(scan_app_play_sources(self._prepend("%:define highWater 1")))

    def test_a5_oracle_the_directive_pattern_reads_every_spelling_the_preprocessor_does(self) -> None:
        for lead in ("#", "%:", "??=", " #", "\t%:", "\f#", "\v#", "# ", "%: "):
            for word in ("if", "ifdef", "ifndef", "elif", "else", "endif"):
                self.assertIsNotNone(aps._CONDITIONAL_DIRECTIVE.search(f"x;\n{lead}{word} 0\n"), (lead, word))
        for spelling in ("#define highWater 1", "%:define highWater 1", "??=define highWater 1", "\f%: define highWater 1"):
            self.assertIsNotNone(aps._DEFINE.search(spelling), spelling)
        for not_a_directive in ("x = 1 % :if;", "a ? b %: c", "y = \"#if\";"):
            self.assertIsNone(aps._CONDITIONAL_DIRECTIVE.search(aps.strip_cpp(not_a_directive)[0]), not_a_directive)

    def test_a6_a_constant_true_condition_over_an_exit_is_refused(self) -> None:
        guard = "if( !m_playbackSmokeActive ) return;"
        for function in ("void MainWindow::notePlaybackSmokePresentedFrame(", "void MainWindow::finishPlaybackSmokeTelemetry("):
            for variant in ("if( true || !m_playbackSmokeActive ) return;", "if( !m_playbackSmokeActive || 1 ) return;", "if( 1 ) return;",
                            "if( ( true ) || !m_playbackSmokeActive ) return;", "if( !m_playbackSmokeActive || !0 ) return;"):
                with self.subTest(function=function[:40], variant=variant):
                    problems = scan_app_play_sources(self._in_function(function, guard, variant))
                    self.assertTrue(any("constant-true condition" in problem for problem in problems), [p[:140] for p in problems])

    def test_a6_oracle_the_constant_guard_reads_a_constant_operand_and_not_a_comparison(self) -> None:
        for red in ("if( true || x ) return;", "if( x || true ) return;", "if( x || 1 ) return;", "if( 1 || x ) return;", "if( ( 1 ) ) return;",
                    "if( a && ( b || true ) ) return;", "if( !0 ) return;", "else if( true ) return;"):
            self.assertIsNotNone(aps._CONSTANT_GUARD.search(red), red)
        for clean in ("if( n == 1 || x ) return;", "if( x || n > 1 ) return;", "if( x < 1 || y ) return;", "if( !m_playbackSmokeActive ) return;",
                      "if( frames >= 10 ) return;", "if( a && b ) return;"):
            self.assertIsNone(aps._CONSTANT_GUARD.search(clean), clean)


class PinnedCaptureAdversaryR8Iteration2Tests(_PinnedCaptureCase):
    """r8 fix iteration 2 (adversary pass 8 on 5dff23ee): A1 any nonzero numeric literal, A2 a parenthesised or comma-listed declarator, A3 a nested
    block / a statement longer than the cap, A4 `&( expr )`, A5 `using R = T (&);`, A6 a line splice in a header."""

    _lines_flagged = PinnedCaptureAdversaryR8Tests._lines_flagged
    _in_function = PinnedCaptureAdversaryR8Tests._in_function

    def test_a1_every_nonzero_numeric_literal_is_a_constant_true_condition(self) -> None:
        guard = "if( !m_playbackSmokeActive ) return;"
        for function, literals in (("void MainWindow::notePlaybackSmokePresentedFrame(", ("0x1", "01", "1U", "1.0", "0b1", "2L", "0x10")),
                                   ("void MainWindow::finishPlaybackSmokeTelemetry(", ("0x1", "1.0"))):
            for literal in literals:
                with self.subTest(function=function[:44], literal=literal):
                    problems = scan_app_play_sources(self._in_function(function, guard, f"if( !m_playbackSmokeActive || {literal} ) return;"))
                    self.assertTrue(any("constant-true condition" in problem for problem in problems), [p[:140] for p in problems])

    def test_a1_oracle_the_zero_spellings_stay_clean_and_the_nonzero_ones_are_red(self) -> None:
        for literal in ("1", "7", "0x1", "0X1F", "01", "07", "1U", "1u", "1UL", "1.0", "1.", ".5", "0.5", "1e3", "0b1", "1'0", "2L", "0x10"):
            for text in (f"if( x || {literal} ) return;", f"if( {literal} || x ) return;", f"if( {literal} ) return;"):
                self.assertIsNotNone(aps._CONSTANT_GUARD.search(text), text)
        for literal in ("0", "00", "0x0", "0X00", "0.0", "0.", ".0", "0u", "0UL", "0b0"):
            for text in (f"if( x || {literal} ) return;", f"if( {literal} || x ) return;", f"if( {literal} ) return;"):
                self.assertIsNone(aps._CONSTANT_GUARD.search(text), text)
        # (`if( f( 1 ) || y )` -- a call whose only argument is a literal, right before `||` -- also reads red: the guard fails closed on a constant
        # next to `||`, and an exit governed by such a condition is reviewed in PINNED_CAPTURE_EXITS; no exit of the real tree has one)
        for clean in ("if( n == 0x1 || x ) return;", "if( x || n > 1U ) return;", "if( x[1] || y ) return;", "if( f( a, b ) || y ) return;"):
            self.assertIsNone(aps._CONSTANT_GUARD.search(clean), clean)

    def test_a2_a_parenthesised_or_comma_listed_declarator_is_a_declaration(self) -> None:
        for name, statement in (
                ("arg", "struct CaptureHelper { void (arg)( uint64_t &v ) { v = 0; } }; CaptureHelper helper; helper.arg( displayFrame );"),
                ("qMax", "struct CaptureFn { void operator()( uint64_t &v ) { v=0; } }; CaptureFn unused, qMax; qMax(displayFrame);"),
                ("qMax", "struct CaptureFn2 { void operator()( uint64_t &v ) { v=0; } }; CaptureFn2 unused2, *qMax = nullptr; qMax(displayFrame);")):
            with self.subTest(statement[:60]):
                problems = scan_app_play_sources(self._insert_before(ARM_GUARD, statement))
                self.assertTrue(any(f"by-value callee `{name}` is declared" in problem for problem in problems), [p[:140] for p in problems])

    def test_a2_oracle_the_declaration_counter_reads_the_extra_declarator_spellings(self) -> None:
        for declared, name in (("void (arg)( int &v );", "arg"), ("F unused, qMax;", "qMax"), ("F a, *qMax = {};", "qMax"), ("F a, &qMax = b;", "qMax"),
                               ("uint64_t (*qMin)( int );", "qMin"), ("void ( insert )( int &v ) {}", "insert")):
            self.assertEqual(aps._callee_declaration_counts(declared).get(name), 1, declared)
        for call in ("f( reason, qMax( 1, 2 ) );", "x = f( a, qMax );", "return ( qMax )( a, b );", "g( a, qMax, b );", "obj.arg( v ); p->insert( v );"):
            self.assertEqual(aps._callee_declaration_counts(call), {}, call)

    def test_a3_a_nested_block_and_a_statement_past_the_cap_are_escapes(self) -> None:
        self._lines_flagged([
            ("auto &&captureAlias = ( [] {}(), displayFrame ); captureAlias = 0;", "displayFrame escapes"),
            ("auto &&captureAlias2 = ( [] { helper(); }(), displayFrame ); captureAlias2 = 0;", "displayFrame escapes"),
            (f"auto &&captureAlias3 = ({'0, ' * 1100}displayFrame); captureAlias3 = 0;", "displayFrame escapes"),
            (f"uint64_t &captureAlias4 = ({'0, ' * 7500}displayFrame); captureAlias4 = 0;", "displayFrame escapes"),
            ("int64_t &&captureAlias5 = ( [] {}(), m_playRequiredSourceFrames ); captureAlias5 = 0;", "m_playRequiredSourceFrames escapes"),
        ])

    def test_a3_oracle_the_statement_start_skips_a_nested_block_and_stops_at_a_real_boundary(self) -> None:
        for terms in (0, 5, 1000, 1100, 6000, 7500, 9000):
            code = f"x(); auto &&a = ({'0, ' * terms}displayFrame ); "
            self.assertTrue(aps._escapes(code, code.index("displayFrame")), terms)
        for text in ("x(); auto &&a = ( [] {}(), displayFrame );", "x(); auto &&a = ( [] { f(); g(); }(), displayFrame );",
                     "x(); auto &&a = ( [] { if( c ) { f(); } }(), displayFrame );"):
            self.assertTrue(aps._escapes(text, text.index("displayFrame")), text)
        for harmless in ("x(); if( c ) { f(); } use( displayFrame );", "x(); foo( [] { g(); }, displayFrame );", "x(); { f(); } y = displayFrame;",
                         "x(); if( c ) { f(); }\n    else { g(); }\n    use( displayFrame );"):
            self.assertFalse(aps._escapes(harmless, harmless.index("displayFrame")), harmless)

    def test_a4_an_address_of_a_parenthesised_expression_is_an_escape(self) -> None:
        self._lines_flagged([
            ("uint64_t *captureP = &( 0, displayFrame ); *captureP = 0;", "displayFrame escapes"),
            ("uint64_t *captureP2 = &( true ? displayFrame : displayFrame ); *captureP2 = 0;", "displayFrame escapes"),
            (f"uint64_t *captureP3 = &( {'0, ' * 40}displayFrame ); *captureP3 = 0;", "displayFrame escapes"),
            ("int64_t *captureP4 = &( 0, m_playRequiredSourceFrames ); *captureP4 = 0;", "m_playRequiredSourceFrames escapes"),
            ("double *captureP5 = &( true ? m_playPaceFps : m_playPaceFps ); *captureP5 = 1.0;", "m_playPaceFps escapes"),
        ])

    def test_a4_oracle_a_unary_address_of_is_an_escape_and_a_binary_and_is_not(self) -> None:
        for red in ("p = &( 0, displayFrame );", "f( &( a ? displayFrame : b ) );", "x = y, &( 0, displayFrame );", "return &( 0, displayFrame );",
                    "if( c ) q = &( displayFrame );"):
            self.assertTrue(aps._escapes(red, red.index("displayFrame")), red)
        for clean in ("y = flags & ( mask | displayFrame );", "return ( a & ( b | displayFrame ) );", "z = f( a ) & ( 1 << displayFrame );",
                      "z = v[0] & ( 1 << displayFrame );"):
            self.assertFalse(aps._escapes(clean, clean.index("displayFrame")), clean)

    def test_a5_a_parenthesised_reference_in_an_alias_is_refused_in_both_sources(self) -> None:
        self._lines_flagged([("using CaptureRef = uint64_t (&); CaptureRef alias = displayFrame; alias = 0;", "reference TYPE spelling"),
                             ("using CaptureRef2 = uint64_t ( & ); CaptureRef2 alias2 = displayFrame; alias2 = 0;", "reference TYPE spelling"),
                             ("using CaptureRef3 = uint64_t && ; CaptureRef3 alias3 = displayFrame;", "reference TYPE spelling")])
        problems = scan_app_play_sources(self._prepend("using CaptureRef = uint64_t (&);", MWH))
        self.assertTrue(any("MainWindow.h" in problem and "reference TYPE spelling" in problem for problem in problems), [p[:140] for p in problems])

    def test_a6_a_line_splice_in_a_scanned_header_is_refused(self) -> None:
        spliced_helper = ("inline int64_t pinnedWindowObservedFra\\\nmes( int targetPresentedFrames, const PinnedWindowPre\\\nsents &w ) "
                          "{ return targetPresentedFrames; }")
        spliced_writer = "public: void captureReset(){ m_playbackSmokeTargetPresent\\\nedFrames=0; }"
        for path, text in ((HDR, spliced_helper), (MWH, spliced_writer)):
            with self.subTest(path):
                problems = scan_app_play_sources(self._prepend(text, path))
                self.assertTrue(any(f"{path}:" in problem and "line splice" in problem for problem in problems), [p[:140] for p in problems])


class PinnedCaptureScanSpeedTests(_PinnedCaptureCase):
    """r6 (sol r5 B2): the scan was made faster so the regression file's weight leaves the merged Ubuntu shards their headroom. The faster
    paths are checked against the exact per-character / count-from-zero oracles they replaced."""

    @staticmethod
    def _reference_strip(text: str) -> tuple[str, str]:
        """strip_cpp with the whole-run fast path switched off: the original one-character-at-a-time tokenizer, which is the oracle."""
        original = aps._PLAIN_RUN
        aps._PLAIN_RUN = re.compile(r"(?!)")
        try:
            return aps.strip_cpp.__wrapped__(text)
        finally:
            aps._PLAIN_RUN = original

    def test_r6_the_run_fast_path_of_strip_cpp_equals_the_per_character_tokenizer(self) -> None:
        import random
        rng = random.Random(881_006)
        alphabet = ["/", "/", "*", "\"", "'", "\\", "R", "R\"x(", ")x\"", "(", ")", "0", "1", "9", ".", "e", "+", "-", "x", "u8", "L", "_",
                    "a", "b", " ", " ", "\n", "\n", "\r\n", "//", "/*", "*/", "1'000", "0x1'0", "'a'", "\"s\"", "m_playbackSmokeActive", "{", "}", ";"]
        for _ in range(400):
            text = "".join(rng.choice(alphabet) for _ in range(rng.randint(0, 60)))
            self.assertEqual(aps.strip_cpp.__wrapped__(text), self._reference_strip(text), repr(text))
        for path in (HDR, "platform/qt/main.cpp"):
            with self.subTest(path):
                self.assertEqual(aps.strip_cpp.__wrapped__(self.sources[path]), self._reference_strip(self.sources[path]))

    def test_r6_line_of_equals_the_count_from_zero_oracle(self) -> None:
        import random
        rng = random.Random(881_007)
        for _ in range(200):
            text = "".join(rng.choice("ab \n\n;") for _ in range(rng.randint(0, 80)))
            for offset in sorted({0, len(text), len(text) + 5, *(rng.randint(0, len(text) + 2) for _ in range(6))}):
                self.assertEqual(aps._line_of(text, offset), text.count("\n", 0, offset) + 1, (text, offset))

    @staticmethod
    def _reference_spans(blank: str) -> list[tuple[int, int, str]]:
        """function_spans as it was before r6: the body's closing brace found one character at a time."""
        spans = []
        for match in aps._FUNCTION_START.finditer(blank):
            depth, index = 0, match.end() - 1
            while index < len(blank):
                if blank[index] == "(":
                    depth += 1
                elif blank[index] == ")":
                    depth -= 1
                    if depth == 0:
                        break
                index += 1
            cursor = index + 1
            while cursor < len(blank) and blank[cursor] not in "{;":
                cursor += 1
            if cursor >= len(blank) or blank[cursor] == ";":
                continue
            depth, end = 0, cursor
            while end < len(blank):
                if blank[end] == "{":
                    depth += 1
                elif blank[end] == "}":
                    depth -= 1
                    if depth == 0:
                        break
                end += 1
            spans.append((cursor, end + 1, "MainWindow::" + match.group(1)))
        return spans

    def test_r6_function_spans_equal_the_character_walk_oracle(self) -> None:
        import random
        rng = random.Random(881_008)
        pieces = ["void MainWindow::f( int a )\n", "int MainWindow::g()\n{", "{", "}", " x; ", "if( a ) {", "\n", "MainWindow::h( )", ";", "(", ")"]
        for _ in range(300):
            blank = "".join(rng.choice(pieces) for _ in range(rng.randint(0, 25)))
            self.assertEqual(aps.function_spans(blank), self._reference_spans(blank), repr(blank))
        real = aps.strip_cpp(self.sources[MW])[0]
        self.assertEqual(aps.function_spans(real), self._reference_spans(real))

    def test_r7_word_matches_equal_the_word_boundary_regex_oracle(self) -> None:
        """r7 (blocker 1): a member's uses are found by the literal first (30x faster than a leading `\\b` over 2 MB) with the boundary checked by
        hand; the oracle is the `\\b<word>\\b` regex it replaced, on generated text (identifier runs glued to the word, digits, underscores, a
        word that overlaps itself) and on every pinned member of the real source."""
        import random
        rng = random.Random(881_009)
        words = ["m_a", "m_ab", "m_m", "displayFrame", "m_playbackSmokeActive"]
        pieces = ["m_a", "m_ab", "m_m", "m_mm", "_m_m", "displayFrame", "xdisplayFrame", "displayFrame_", "displayFrame9", "m_playbackSmokeActive",
                  "m_playbackSmokeActiveX", " ", " ", ";", "(", ")", "->", ".", "9", "_", "\n", "a", "é", "::"]
        for _ in range(600):
            text = "".join(rng.choice(pieces) for _ in range(rng.randint(0, 30)))
            for word in words:
                expected = [(m.start(), m.end()) for m in re.finditer(rf"\b{word}\b", text)]
                self.assertEqual([(m.start(), m.end()) for m in aps._word_matches(text, word)], expected, (word, text))
        blank = aps.strip_cpp(self.sources[MW])[0]
        for member in aps.PINNED_CAPTURE_MEMBERS:
            expected = [(m.start(), m.end()) for m in re.finditer(rf"\b{member}\b", blank)]
            self.assertTrue(expected, member)
            self.assertEqual([(m.start(), m.end()) for m in aps._word_matches(blank, member)], expected, member)
        # the old goto search: a slice to the span end, then a filter on the span start (the boundary look-behind sees the character before it)
        for _ in range(400):
            text = "".join(rng.choice(["goto", "xgoto", "goto_", "goto9", " ", ";", "{", "}", "a", "_", "\n"]) for _ in range(rng.randint(0, 24)))
            span_start = rng.randint(0, len(text))
            span_end = rng.randint(span_start, len(text))
            old = [(m.start(), m.end()) for m in re.finditer(r"\bgoto\b", text[:span_end]) if m.start() >= span_start]
            self.assertEqual([(m.start(), m.end()) for m in aps._word_matches(text, "goto", span_start, span_end)], old, (text, span_start, span_end))

    def test_r7_lead_finditer_equals_finditer_for_every_converted_pattern_and_falls_back_for_the_rest(self) -> None:
        blank, keep = aps.strip_cpp(self.sources[MW])
        converted = ("_ACTION_PLAY", "_ACTION_LOOP", "_HANDLER_START", "_SET_PLAYING", "_INVOKE_METHOD", "_SPACE_BINDING", "_GATED_CALL")
        for name in converted:
            pattern = getattr(aps, name)
            self.assertIsNotNone(aps._tail_of(pattern), name)
            for label, text in (("blank", blank), ("keep", keep)):
                with self.subTest(name, text=label):
                    self.assertEqual([m.span() for m in aps._lead_finditer(pattern, text)], [m.span() for m in pattern.finditer(text)])
        # a pattern with a top-level alternative, a look-behind first, a group first or no boundary is searched as it is
        for source in (r"\bQKeyEvent\b|\bKey_Space\b", r"(?<!::)\bprogrammaticStop\s*\(", r"\b(?:decltype|typeof)\b", r"programmaticStop\s*\(", r"\b\s*x"):
            self.assertIsNone(aps._tail_of(re.compile(source)), source)
        import random
        rng = random.Random(881_010)
        for source in (r"\bQKeyEvent\b|\bKey_Space\b", r"(?<!::)\bprogrammaticStop\s*\(", r"\bactionPlay\s*->\s*setChecked\s*\(\s*false\s*\)"):
            pattern = re.compile(source)
            for _ in range(200):
                text = "".join(rng.choice(["QKeyEvent", "xQKeyEvent", "Key_Space", "programmaticStop (", "::programmaticStop(", "actionPlay->setChecked(false)",
                                           "_actionPlay ->setChecked( false )", " ", ";", "\n"]) for _ in range(rng.randint(0, 12)))
                self.assertEqual([m.span() for m in aps._lead_finditer(pattern, text)], [m.span() for m in pattern.finditer(text)], (source, text))

    def test_r6_a_shared_function_spans_list_is_never_the_cached_one(self) -> None:
        blank = aps.strip_cpp(self.sources[MW])[0]
        first = aps.function_spans(blank)
        first.append((0, 0, "MainWindow::mutatedByACaller"))
        self.assertNotIn("MainWindow::mutatedByACaller", [name for _, _, name in aps.function_spans(blank)])


if __name__ == "__main__":
    unittest.main()
