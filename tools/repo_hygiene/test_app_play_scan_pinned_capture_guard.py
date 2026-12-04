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

import random
import re
import unittest

from tools.repo_hygiene import app_play_reviewed_text as art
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


# two places between pinned regions: after the present region of notePlaybackSmokePresentedFrame, and after the target assignment
GAP_IN_NOTE = r"const\s+auto\s+avgSmokeMs\s*=\s*\[this\]"
GAP_IN_SMOKE = 'forceLoopOffForAutomation( "gui-smoke-measured" );'
SMOKE_GAP = re.escape(GAP_IN_SMOKE)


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
        """Refused by the reviewed-text pin itself. Only a row that is a ``#define`` or a line splice may be left to the whole scan."""
        for name, mutated in mutations.items():
            with self.subTest(name):
                problems = art.scan_reviewed_text(mutated)
                if not problems and "macro" in name:
                    problems = scan_app_play_sources(mutated)
                self.assertTrue(problems, f"the scan did not go red on: {name}")

    def _assert_statements_refused(self, statements, pattern: str) -> None:
        """Each statement alone, inserted before ``pattern``."""
        for statement in statements:
            with self.subTest(statement[:90]):
                self.assertTrue(art.scan_reviewed_text(self._insert_before(pattern, statement)), f"accepted: {statement[:160]}")

    def _in_function(self, function_signature: str, old: str, new: str) -> dict[str, str]:
        """``old`` replaced by ``new`` at its first occurrence AFTER the named function's signature."""
        text = self.sources[MW]
        found = text.index(old, text.index(function_signature))
        mutated = dict(self.sources)
        mutated[MW] = text[:found] + new + text[found + len(old):]
        return mutated


class PinnedCaptureControlTests(_PinnedCaptureCase):
    # -- the unmutated tree stays clean -----------------------------------------------------------------------

    def test_the_header_the_membership_lives_in_is_scanned(self) -> None:
        self.assertIn(HDR, self.sources)
        self.assertIn("sourceFrameInsideAdmittedWindow", self.sources[HDR])

    def test_the_unmutated_real_sources_scan_clean(self) -> None:
        self.assertEqual(scan_app_play_sources(self.sources), [])

    def test_every_pinned_file_is_scanned_and_every_pin_is_read(self) -> None:
        self.assertEqual(sorted(path for path in art.PIN_PATHS if path not in self.sources), [])
        pins = art.pinned()
        entries, counts = art.current(self.sources)
        for group, found in entries.items():
            self.assertEqual(sorted(found), sorted(pins[group]), group)
        self.assertEqual(counts, pins["callees"])
        self.assertEqual(art.build(self.sources), pins)

    # -- edits that change no code, and edits outside the pinned text, pass -----------------------------------

    def test_a_comment_or_whitespace_edit_inside_pinned_text_passes(self) -> None:
        mutated = self._sub(ARM_GUARD, lambda m: "// a new comment; m_playbackSmokeActive = false;\n\n\t  " + m.group(0).replace(" ", "\n        ")
                            + " /* another { } return; */ ")
        self.assertNotEqual(mutated[MW], self.sources[MW])
        mutated[HDR] = self._sub(r"return\s+counterStartFrame\s*\+\s*1\s*;", "return   counterStartFrame+1 /* one past */ ;", HDR)[HDR]
        self.assertEqual(scan_app_play_sources(mutated), [])

    def test_an_edit_outside_the_pinned_text_passes(self) -> None:
        mutated = self._insert_before(GAP_IN_NOTE, "const int unrelatedTelemetryValue = 3; Q_UNUSED( unrelatedTelemetryValue );")
        mutated[MW] = mutated[MW].replace(GAP_IN_SMOKE, GAP_IN_SMOKE + "\n    qInfo().noquote() << QStringLiteral( \"new %1\" ).arg( 1 );", 1)
        self.assertEqual(scan_app_play_sources(mutated), [])

    def test_whitespace_that_changes_tokens_is_a_change(self) -> None:
        """`++m` and `+ +m` differ only by a space, and so do a directive line and the same line joined to the next one."""
        self.assertTrue(art.scan_reviewed_text(self._sub(r"\+\+m_playbackSmokePresentedFrames;", "+ +m_playbackSmokePresentedFrames;")))
        self.assertNotEqual(art.canonical("#define A\nB"), art.canonical("#define A B\n"))
        self.assertNotEqual(art.canonical("a - - b"), art.canonical("a -- b"))
        self.assertNotEqual(art.canonical('f( "a b" )'), art.canonical('f( "a  b" )'))
        self.assertEqual(art.canonical("a/**/=b ; // c"), art.canonical("a = b;"))

    def test_the_finding_names_the_change_and_the_re_pin_command(self) -> None:
        problems = art.scan_reviewed_text(self._sub(LAST_PRESENTED_WRITE, "m_playbackSmokeLastPresentedFrame = 0;"))
        self.assertTrue(any("`present`" in p and "m_playbackSmokeLastPresentedFrame = 0 ;" in p and art.REPIN_COMMAND in p for p in problems), problems)
        lost = art.scan_reviewed_text(self._sub(TARGET_ASSIGN, "m_playbackSmokeTargetPresentedFrames = 0;"))
        self.assertTrue(any("`smoke-target`: its last text is gone" in p and art.REPIN_COMMAND in p for p in lost), lost)

    def test_the_re_pin_report_prints_the_diff_and_the_new_entry_and_writes_nothing(self) -> None:
        before = art.PIN_FILE.read_bytes()
        report = "\n".join(art.repin_report(self._sub(LAST_PRESENTED_WRITE, "m_playbackSmokeLastPresentedFrame = qMax( 0, 1 );"), self.sources))
        self.assertIn("-m_playbackSmokeLastPresentedFrame = static_cast < int > ( displayFrame ) ;", report)
        self.assertIn("+m_playbackSmokeLastPresentedFrame = qMax ( 0 , 1 ) ;", report)
        self.assertIn('"regions": {"present": {"sha256": "', report)
        self.assertIn("=== callees qMax", report)
        self.assertEqual(art.repin_report(self.sources, self.sources), [])
        self.assertEqual(art.PIN_FILE.read_bytes(), before)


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


class PinnedCaptureMacroMessageTests(_PinnedCaptureCase):
    """Fable H4: a #define of an unrelated generic word that only the pinned-capture statements happen to contain fails with a message that
    names the pinned capture, not the source-frame counter."""

    def test_h4_the_define_message_names_the_pinned_capture_for_a_pinned_capture_token(self) -> None:
        problems = scan_app_play_sources(self._prepend("#define frames 0"))
        self.assertTrue(problems)
        self.assertTrue(any("#define of frames" in problem and "pinned" in problem and "source-frame counter's pinned reads" not in problem
                            for problem in problems), problems)


class PinnedCaptureLambdaExitTests(_PinnedCaptureCase):
    """r4: every exit keyword in every scope. Until r9 an exit inside a lambda was clean, which took a scope analysis. The pin has none: an added
    exit is refused both inside pinned text and between two pinned regions, where the guard text of every exit is pinned."""

    def test_every_added_exit_is_refused_in_pinned_text_and_between_regions(self) -> None:
        exits = {"return": "if( true ) return 0;", "throw": "if( true ) throw 0;", "break": "while( true ) { if( true ) break; }",
                 "continue": "for( int i = 0; i < 1; ++i ) { if( true ) continue; }", "goto": "if( true ) goto scopeLabel; scopeLabel: ;"}
        scopes = ("{}", "if( options.targetPresentedFrames >= 0 ) { {} }", "[&]() { {} return 0; }();", "(void)({ {} 0; });")
        statements = [scope.replace("{}", text, 1) for text in exits.values() for scope in scopes]
        statements += ["int statementArray[1]{ ({ if( true ) return 0; 0; }) };", "[]( int ) {}( ({ if( true ) return 0; 0; }) );",
                       "auto safe = []() noexcept(true) { return 0; }; if( true ) return;"]
        self._assert_statements_refused(statements, SMOKE_GAP)
        self._assert_statements_refused(statements[::5], TARGET_ASSIGN)

    def test_an_edited_guard_of_an_existing_exit_between_regions_is_refused(self) -> None:
        for old in ("if( measuredState != playback_frame_range::PlayStopState::Reached", "if( !windowedSmoke &&"):
            self.assertIn(old, self.sources[MW])
            for constant in ("true || ", "-1 || ", "+1 || ", "0x1p0 || ", "!0u || ", "1 == 1 || "):
                with self.subTest(old=old, constant=constant):
                    mutated = self._in_function("int MainWindow::runGuiPlaybackSmoke(", old, old.replace("if( ", "if( " + constant))
                    self.assertTrue(art.scan_reviewed_text(mutated))

    def test_a_block_or_a_directive_around_a_region_is_refused(self) -> None:
        stop = r"if\(\s*m_playbackSmokeTargetPresentedFrames\s*>\s*0\s*\n\s*&&\s*m_playbackSmokePresentedFrames\s*>="
        loop = r"beginMeasuredDispatchLoop\(\)\s*;"
        for pattern in (stop, loop):
            for opener in ("if( false )", "while( false )", "if( true ) {} else", "switch( 0 )", "label:", "#if 0\n", "%:if 0\n", "??=if 0\n",
                           "\f#if 0\n", "\v#if 0\n", "if( false ) {", "auto never = [&]() {", "( 0, [&]() {"):
                with self.subTest(pattern=pattern[:30], opener=opener):
                    self.assertTrue(art.scan_reviewed_text(self._insert_before(pattern, opener)))
        wrapped = self._sub(r"(?s)(beginMeasuredDispatchLoop\(\)\s*;.*?endMeasuredDispatchLoop\(\)\s*;)", lambda m: "int x = 0; if( x ) { int y = 0; " + m.group(0) + " }")
        self.assertTrue(art.scan_reviewed_text(wrapped))
        self.assertTrue(art.scan_reviewed_text(self._prepend("#if 0")))


# member -> its declared type (MainWindow.h)
_BINDING_MEMBERS = {
    "m_playbackSmokeTargetPresentedFrames": "int", "m_playbackSmokeActive": "bool", "m_playRequiredSourceFrames": "int64_t",
    "m_playRequestedSeconds": "double", "m_playPaceFps": "double", "m_playbackSmokeSessionId": "uint64_t",
}
_BINDING_QUALIFIERS = ("", "this->", "this ->", "( this )->", "( *this ).", "( this->", "(*this).", "self->", "this[0].")
_BINDING_HEADS = ("{T} *p = &", "{T} *p = &( ", "{T} &a = ", "{T} ( &a ) = ", "{T} &a{ ", "{T} &a( ", "{T} ( &a ){ ", "{T} ( &a )( ", "auto &&a = ",
                  "{T} ( &&a ) = ", "static_cast<{T} &>( ", "std::addressof( ", "std::ref( ", "std::swap( ", "++", "--",
                  "auto &&a = ( 0, ", "auto &&a = cond ? ", "const auto &&a( g( 1, ", "{T} *p = &( 0, ", "{T} *p = &( true ? ")


class PinnedCaptureBindingQualifierTests(_PinnedCaptureCase):
    def test_every_generated_binding_of_every_member_is_a_finding_between_regions(self) -> None:
        """r6, r7: every binding head x qualifier x member. The oracle is the construction: each one names the member once more. All bindings of
        one member go into one scan, and the finding must report every one of them as a new piece."""
        for member, type_name in _BINDING_MEMBERS.items():
            statements = [f"x{index} = 1; " + head.replace("{T}", type_name) + qualifier + member + " ); "
                          for index, (head, qualifier) in enumerate((h, q) for h in _BINDING_HEADS for q in _BINDING_QUALIFIERS)]
            mutated = self._insert_before(SMOKE_GAP, "\n    ".join(statements))
            problems = [p for p in art.scan_reviewed_text(mutated) if f"`{member} @ {MW}`" in p]
            base = len(art.name_pieces(art.canonical(self.sources[MW]), member))
            with self.subTest(member):
                self.assertEqual(len(problems), 1)
                self.assertIn(f"({base + len(statements)} pieces, reviewed {base};", problems[0])

    def test_an_existing_read_between_regions_turned_into_a_write_is_refused(self) -> None:
        """The count of a name does not change here; the statement text does."""
        text = self.sources[MW]
        code_start = re.search(GAP_IN_NOTE, text).start()
        for member, write in (("m_playbackSmokePresentedFrames", "m_playbackSmokePresentedFrames = 0"), ("displayFrame", "displayFrame = 0"),
                              ("m_playbackSmokeSessionId", "++m_playbackSmokeSessionId")):
            found = re.compile(rf"\(\s*{member}\s*\)").search(text, code_start)
            self.assertIsNotNone(found, member)
            mutated = dict(self.sources)
            mutated[MW] = text[:found.start()] + f"( {write} )" + text[found.end():]
            with self.subTest(member):
                self.assertTrue(art.scan_reviewed_text(mutated))


class PinnedCaptureAdversaryR6Tests(_PinnedCaptureCase):
    """r6 and r7: long identifiers, pointer copies, conditionals, alternative assignment tokens, a reference cast over a call."""

    def test_the_review_inputs_are_refused_between_regions(self) -> None:
        self._assert_statements_refused([
            *(f"uint64_t &{letter * size} = displayFrame; {letter * size} = 0;" for letter, size in (("a", 87), ("c", 100), ("d", 400))),
            f"double &{'b' * 150} = m_playRequestedSeconds; {'b' * 150} = 3600;",
            "int *captureTargetPtr = &this->m_playbackSmokeTargetPresentedFrames; *captureTargetPtr = 0;",
            "auto *self1 = this; bool &alias1 = self1->m_playbackSmokeActive; alias1 = false;",
            "bool &alias2 = this[0].m_playbackSmokeActive; alias2=false;", "uint64_t &alias3 = true ? displayFrame : displayFrame; alias3 = 0;",
            "auto *self4 = this; int64_t &alias4 = self4->m_playRequiredSourceFrames; alias4 = 0;",
            "double &alias5 = true ? m_playPaceFps : m_playPaceFps; alias5 = 1.0;",
            "auto &&alias7 = (0, displayFrame); alias7 = 0;", "auto &&alias8 = true ? displayFrame : displayFrame; alias8 = 0;",
            "auto &&alias9 = ( 0, m_playRequiredSourceFrames ); alias9 = 0;", "auto &&alias11 = ( 0, m_playbackSmokeTargetPresentedFrames ); alias11 = 0;",
            "displayFrame and_eq 0;", "displayFrame xor_eq 1;", "m_playRequiredSourceFrames and_eq 0;", "m_playRequestedSeconds or_eq 1;",
            "m_sourceAdvance.startFrame and_eq 0;", "const_cast<uint64_t &>( qMax( displayFrame, uint64_t( 0 ) ) ) = 0;",
            "const_cast<bool &>( qMin( m_playbackSmokeActive, true ) ) = false;"], GAP_IN_NOTE)


class PinnedCaptureAdversaryR8Tests(_PinnedCaptureCase):
    """r8 (adversary passes 7 and 8): every input, refused by the pin."""

    def test_pass_7_and_8_statements_are_refused_between_regions(self) -> None:
        terms = "0, "
        statements = [
            f"auto &&captureAlias = ({terms * 32}displayFrame); captureAlias = 0;", f"auto &&captureAlias2 = ({terms * 250}displayFrame); captureAlias2 = 0;",
            f"uint64_t &captureAlias3 = ({terms * 32}displayFrame); captureAlias3 = 0;", f"uint64_t &captureAlias4{{ ({terms * 32}displayFrame) }}; captureAlias4 = 0;",
            f"int64_t &&captureAlias5 = ({terms * 32}m_playRequiredSourceFrames); captureAlias5 = 0;", f"double &&captureAlias6 = ({terms * 32}m_playPaceFps); captureAlias6 = 0;",
            "using CaptureRef = uint64_t &; CaptureRef alias = displayFrame; alias = 0;", "typedef uint64_t &CaptureTypedef; CaptureTypedef alias2 = displayFrame; alias2 = 0;",
            "decltype(auto) alias3 = ( displayFrame ); alias3 = 0;", "std::reference_wrapper<uint64_t> wrapped( displayFrame ); wrapped.get() = 0;",
            "using SourceRef = int64_t &; SourceRef alias4 = m_playRequiredSourceFrames; alias4 = 0;",
            "using DeclRef = decltype( ( m_playPaceFps ) ); DeclRef alias5 = m_playPaceFps; alias5 = 1.0;",
            "auto *bitandAlias = (bitand displayFrame); *bitandAlias = 0;", "uint64_t bitand bitandRef = displayFrame; bitandRef = 0;",
            "auto and andRef = displayFrame; andRef = 0;", "uint64_t &digraphBrace <% displayFrame %>; digraphBrace = 0;",
            "uint64_t digraphIndex<:1:>; digraphIndex<:0:> = displayFrame;", "m_playPaceFps or_eq 1;", "bool notFlag = not m_playbackSmokeActive;",
            "struct CaptureHelper { void arg( uint64_t &v ) { v = 0; } }; CaptureHelper helper; helper.arg( displayFrame );",
            "struct CaptureQ { static void qMax( uint64_t &v ) { v = 0; } }; CaptureQ::qMax( displayFrame );",
            "struct CaptureF { void operator()( uint64_t &v ) { v = 0; } }; CaptureF qMax; qMax( displayFrame );",
            "struct CaptureI { void insert( int64_t &v ) { v = 0; } }; CaptureI box; box.insert( m_playRequiredSourceFrames );",
            "struct CaptureHelper { void (arg)( uint64_t &v ) { v = 0; } }; CaptureHelper helper; helper.arg( displayFrame );",
            "struct CaptureFn { void operator()( uint64_t &v ) { v=0; } }; CaptureFn unused, qMax; qMax(displayFrame);",
            "struct CaptureFn2 { void operator()( uint64_t &v ) { v=0; } }; CaptureFn2 unused2, *qMax = nullptr; qMax(displayFrame);",
            "auto &&captureAlias = ( [] {}(), displayFrame ); captureAlias = 0;", "auto &&captureAlias2 = ( [] { helper(); }(), displayFrame ); captureAlias2 = 0;",
            f"auto &&captureAlias3 = ({terms * 1100}displayFrame); captureAlias3 = 0;", f"uint64_t &captureAlias4 = ({terms * 7500}displayFrame); captureAlias4 = 0;",
            "int64_t &&captureAlias5 = ( [] {}(), m_playRequiredSourceFrames ); captureAlias5 = 0;", "uint64_t *captureP = &( 0, displayFrame ); *captureP = 0;",
            "uint64_t *captureP2 = &( true ? displayFrame : displayFrame ); *captureP2 = 0;", f"uint64_t *captureP3 = &( {terms * 40}displayFrame ); *captureP3 = 0;",
            "int64_t *captureP4 = &( 0, m_playRequiredSourceFrames ); *captureP4 = 0;", "double *captureP5 = &( true ? m_playPaceFps : m_playPaceFps ); *captureP5 = 1.0;",
            "using CaptureRef = uint64_t (&); CaptureRef alias = displayFrame; alias = 0;", "using CaptureRef2 = uint64_t ( & ); CaptureRef2 alias2 = displayFrame; alias2 = 0;",
            "using CaptureRef3 = uint64_t && ; CaptureRef3 alias3 = displayFrame;"]
        self._assert_statements_refused(statements, GAP_IN_NOTE)
        self.assertTrue(art.scan_reviewed_text(self._insert_before(ARM_GUARD, "\n".join(statements))))

    def test_a_shadowing_declaration_alone_is_refused(self) -> None:
        """No protected member is named: the declaration of an accepted helper's name is the only change."""
        self._assert_statements_refused([
            "struct CaptureHelper { void arg( uint64_t &v ) { v = 0; } };", "struct CaptureHelper { void ((arg))( uint64_t &v ) { v = 0; } };",
            "struct CaptureI { void insert( int64_t &v ) { v = 0; } };", "F qMax;", "F unused, qMax;", "F unused, ( qMax );", "F a, *qMax = {};", "F a, &qMax = b;",
            "uint64_t (*qMin)( int );", "auto bool01 = []( bool &v ) { v = false; };", "struct PlaybackGateCounters { int &a; };",
            "template<class ...arg> void g( arg... );", "void" + " " * 121 + "arg( int &v );", "bool ::bool01( bool &value );"], GAP_IN_NOTE)

    def test_a_directive_in_any_spelling_around_pinned_text_is_refused(self) -> None:
        for opener, closer in (("%:if 0", "%:endif"), ("??=if 0", "??=endif"), ("\f#if 0", "\f#endif"), ("\v#if 0", "\v#endif"), ("%: if 0", "%: endif")):
            with self.subTest(repr(opener)):
                self.assertTrue(art.scan_reviewed_text(self._sub(TARGET_ASSIGN, lambda m, o=opener, c=closer: f"{o}\n;\n{m.group(0)}\n{c}\n;")))
        self.assertTrue(scan_app_play_sources(self._prepend("%:define highWater 1")))

    def test_a_constant_true_condition_over_an_exit_is_refused(self) -> None:
        guard = "if( !m_playbackSmokeActive ) return;"
        constants = ("0x1", "01", "1U", "1.0", "0b1", "2L", "0x10", "1", "!0", "-1", "+1", "0x1p0", "!0u", "true", "( true )", "1 == 1")
        for function in ("void MainWindow::notePlaybackSmokePresentedFrame(", "void MainWindow::finishPlaybackSmokeTelemetry("):
            for variant in [f"if( !m_playbackSmokeActive || {c} ) return;" for c in constants] + ["if( true || !m_playbackSmokeActive ) return;", "if( 1 ) return;"]:
                with self.subTest(function=function[:40], variant=variant):
                    self.assertTrue(art.scan_reviewed_text(self._in_function(function, guard, variant)))

    def test_a_line_splice_or_a_header_alias_is_refused(self) -> None:
        spliced_helper = ("inline int64_t pinnedWindowObservedFra\\\nmes( int targetPresentedFrames, const PinnedWindowPre\\\nsents &w ) "
                          "{ return targetPresentedFrames; }")
        spliced_writer = "public: void captureReset(){ m_playbackSmokeTargetPresent\\\nedFrames=0; }"
        for path, text in ((HDR, spliced_helper), (MWH, spliced_writer)):
            with self.subTest(path):
                self.assertTrue(art.scan_reviewed_text(self._prepend(text, path)))
        # a reference alias in MainWindow.h does nothing until it is used; its use names the operand
        mutated = self._insert_before(GAP_IN_NOTE, "CaptureRef alias = displayFrame; alias = 0;")
        mutated[MWH] = "using CaptureRef = uint64_t (&);\n" + mutated[MWH]
        self.assertTrue(art.scan_reviewed_text(mutated))
        self.assertTrue(art.scan_reviewed_text(self._prepend("inline void z( MainWindow *w ) { w->m_playbackSmokeActive = false; }", MWH)))


class PinnedCaptureAdversaryR9Tests(_PinnedCaptureCase):
    """Adversary pass 9 on 221a97a1 (A1-A5): each input returned [] there, and the pin refuses each one."""

    GUARD = "if( !m_playbackSmokeActive ) return;"
    NOTE = "void MainWindow::notePlaybackSmokePresentedFrame("

    def pass_9_inputs(self) -> dict[str, dict[str, str]]:
        def after_guard(addition: str) -> dict[str, str]:
            return self._in_function(self.NOTE, self.GUARD, self.GUARD + "\n    " + addition)
        body = self._in_function(self.NOTE, self.GUARD, "{ uint64_t displayFrame(0);\n    " + self.GUARD)
        end = body[MW].index("\n}\n", body[MW].index("{ uint64_t displayFrame(0);"))
        body[MW] = body[MW][:end] + "\n}" + body[MW][end:]
        helper = "static QString bool01( bool value )\n{\n"
        self.assertEqual(self.sources[MW].count(helper), 1)
        by_reference = "static QString bool01( const bool &value )\n{\n    const_cast<bool &>( value ) = false;\n"
        called = after_guard("bool01( m_playbackSmokeActive );")
        called[MW] = called[MW].replace(helper, by_reference)
        alone = dict(self.sources)
        alone[MW] = alone[MW].replace(helper, by_reference)
        shadow = "{ void operator()( uint64_t &v ) { v = 0; } };"
        return {
            **{f"A1 {constant}": self._in_function(self.NOTE, self.GUARD, f"if( !m_playbackSmokeActive || {constant} ) return;")
               for constant in ("-1", "+1", "0x1p0", "!0u")},
            "A2": after_guard("auto &&alias = ( int{0} + 0, " + "0, " * 40 + "displayFrame ); alias = 0;"),
            "A3 ((arg))": after_guard("struct Capture { void ((arg))(uint64_t &v) { v=0; } }; Capture c; c.arg(displayFrame);"),
            "A3 (qMax)": after_guard(f"struct F {shadow} F unused, (qMax); qMax(displayFrame);"),
            "A3 121 spaces": after_guard("struct Capture { void" + " " * 121 + "arg(uint64_t &v) { v=0; } }; Capture c; c.arg(displayFrame);"),
            "A4": body, "A5 called": called, "A5 the helper alone": alone,
        }

    def test_pass_9_inputs_are_refused(self) -> None:
        self._assert_all_caught(self.pass_9_inputs())


class PinnedCapturePropertyTests(_PinnedCaptureCase):
    """Any single-token edit inside a pinned region is refused, whatever the token is."""

    @staticmethod
    def _source_of(code: str) -> str:
        """Source text whose token text is ``code``."""
        return re.sub(r"(?<= )(#|%:)(?= )", r"\n\1", code.replace(f" {art.END_OF_DIRECTIVE} ", "\n")).replace("\x01", " ")

    def test_rebuilt_source_has_the_same_token_text(self) -> None:
        for path in (MW, HDR):
            code = art.canonical(self.sources[path])
            self.assertEqual(art.canonical(self._source_of(code)), code, path)

    def test_seeded_single_token_edits_inside_a_region_are_always_refused(self) -> None:
        rng = random.Random(951_009)
        pool = ["0", "1", "true", "false", "!", "&", "&&", "*", "-", "++", "(", ")", "{", "}", ";", ",", "=", "displayFrame", "auto", "return", "if",
                "x", "qMax", "this", "->", "<%", "bitand", '"s"', "'c'", "1.0", "::", "else"]
        regions = sorted(art.REGIONS)
        seen = set()
        for step in range(70):
            region = regions[step % len(regions)] if step < len(regions) else rng.choice(regions)
            path, function, first, last = art.REGIONS[region]
            code = art.canonical(self.sources[path])
            start, end = art.region_span(code, function, first, last)
            tokens = code[start:end].split()
            at = rng.randrange(len(tokens))
            kind = rng.choice(("delete", "insert", "replace", "duplicate"))
            edited = list(tokens)
            if kind == "delete":
                del edited[at]
            elif kind == "duplicate":
                edited.insert(at, tokens[at])
            elif kind == "insert":
                edited.insert(at, rng.choice(pool))
            else:
                edited[at] = rng.choice([token for token in pool if token != tokens[at]])
            if edited == tokens:
                continue
            seen.add((region, kind))
            mutated = dict(self.sources)
            mutated[path] = self._source_of(code[:start] + " " + " ".join(edited) + code[end:])
            with self.subTest(region=region, kind=kind, at=at, token=tokens[at]):
                self.assertTrue(art.scan_reviewed_text(mutated))
        self.assertGreaterEqual(len({region for region, _ in seen}), len(regions) - 1)


class PinnedCaptureScanSpeedTests(_PinnedCaptureCase):
    """r6: the faster paths of the scan are checked against the exact per-character / count-from-zero versions they replaced."""

    @staticmethod
    def _reference_strip(text: str) -> tuple[str, str]:
        original = aps._PLAIN_RUN
        aps._PLAIN_RUN = re.compile(r"(?!)")
        try:
            return aps.strip_cpp.__wrapped__(text)
        finally:
            aps._PLAIN_RUN = original

    def test_r6_the_run_fast_path_of_strip_cpp_equals_the_per_character_tokenizer(self) -> None:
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
        rng = random.Random(881_007)
        for _ in range(200):
            text = "".join(rng.choice("ab \n\n;") for _ in range(rng.randint(0, 80)))
            for offset in sorted({-1, -7, 0, len(text), len(text) + 5, *(rng.randint(0, len(text) + 2) for _ in range(6))}):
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
        rng = random.Random(881_008)
        pieces = ["void MainWindow::f( int a )\n", "int MainWindow::g()\n{", "{", "}", " x; ", "if( a ) {", "\n", "MainWindow::h( )", ";", "(", ")"]
        for _ in range(300):
            blank = "".join(rng.choice(pieces) for _ in range(rng.randint(0, 25)))
            self.assertEqual(aps.function_spans(blank), self._reference_spans(blank), repr(blank))
        real = aps.strip_cpp(self.sources[MW])[0]
        self.assertEqual(aps.function_spans(real), self._reference_spans(real))

    def test_r6_a_shared_function_spans_list_is_never_the_cached_one(self) -> None:
        blank = aps.strip_cpp(self.sources[MW])[0]
        first = aps.function_spans(blank)
        first.append((0, 0, "MainWindow::mutatedByACaller"))
        self.assertNotIn("MainWindow::mutatedByACaller", [name for _, _, name in aps.function_spans(blank)])


if __name__ == "__main__":
    unittest.main()
