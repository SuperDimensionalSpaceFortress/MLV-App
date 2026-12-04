"""Tests for ATTR3-PRESENTMON-BLIND-OVERRIDE-2 (with ATTR3-OVERRIDE-NULL-CADENCE-FIELDS-1 folded in): the DISPLAY_ASLEEP / PresentMon-blind override reads only the
MEASURED session's records, and an overridden leg publishes the app's own cadence.

CLASS: a verdict that overrules a measuring tool must stand on evidence tied to the interval that was measured, never on "the last matching line of the whole log".
Source: fable r1 key on #185 at 3c23c441 (2026-09-28); design-GPU-WINDOW-FATE-TELEMETRY-FAIL-PATH-1-20261129T2358Z ruled both siblings still real.

  1. the override read the LAST playback_smoke.gpu_window_swaps line and the LAST playback_smoke.foreground line of the WHOLE app log, so one new-frame swap from any session
     (a warm-up, a contact-sheet capture pass opened after the measured interval) overruled PresentMon's verified zero. Both reads now take the record whose session= field is
     the measured session id; no such record means no override and the typed refusal OVERRIDE_REFUSED_NO_SESSION_EVIDENCE, never a fallback to another session's line;
  2. an overridden leg wrote MEASUREMENT_CAPTURED with an empty presentMonStats and only newFrameSwapCount. It now also carries appCadence (the app's own
     new_frame_swap_fps / new_frame_max_gap_ms / new_frame_p95_gap_ms from the measured session's line; source="app-gpu_window_swaps"); a field the line lacks is null with a reason.

The job's own override branch is EXECUTED (the real text sliced out of the generator's template, run in pwsh against the module's real functions). Every rule has a mutation test.
"""

from __future__ import annotations

import json
import random
import tempfile
import unicodedata
import unittest
from fractions import Fraction
from pathlib import Path

from tools.repo_hygiene.test_dual_venue_evidence import GENERATOR, lf, requires_windows_pwsh, run_pwsh
from tools.repo_hygiene.test_dve_leg_terminals import MODULE, TEMPLATE, _slice

SLICE_START = "$displayAsleepForegroundVerification = Get-AttrCudaForegroundVerification -LogText $rawLog"
SLICE_END = "if ($displayReport.status -ne 'OK' -and -not $displayAsleepOverridden) {"
RECEIPT_START = "Save-Json ([ordered]@{\n    result = $(if ($FixtureRehearsal) { 'FIXTURE_REHEARSAL_CAPTURED' } else { 'MEASUREMENT_CAPTURED' })"
REFUSAL = "OVERRIDE_REFUSED_NO_SESSION_EVIDENCE"
SOURCE = "app-gpu_window_swaps"
SCOPED_READ = "-MeasuredSessionId $measuredSmokeSessionId"
SWAP_READ = "$earlyAppSwapTelemetry = Get-AttrCudaMeasuredSessionSwapTelemetry -LogText $rawLog " + SCOPED_READ
FOREGROUND_READ = "$displayAsleepForegroundVerification = Get-AttrCudaMeasuredSessionForegroundVerification -LogText $rawLog " + SCOPED_READ
RECEIPT_SWAP_READ = "$appSwapTelemetry = Get-AttrCudaMeasuredSessionSwapTelemetry -LogText $rawLog " + SCOPED_READ
RECEIPT_SWAP_GUARD = "if ($displayAsleepOverridden) { " + RECEIPT_SWAP_READ + " }"
SESSION_FILTER = ("if ($sessionMatch.Count -eq 1 -and ($sessionMatch[0].Groups['s'].Value -cmatch '^[0-9]+\\z') -and\n"
                  "                [string]::Equals($sessionMatch[0].Groups['s'].Value, $MeasuredSessionId, [StringComparison]::Ordinal)) {")
# r6: the second, structural half of the identity rule -- a kept record always starts 'name session=<id>' (never a bare record name)
IDENTITY_GUARD = ("                if (-not (($keptTokens.Count -ge 2) -and [string]::Equals([string]$keptTokens[1], ('session=' + $MeasuredSessionId), "
                  "[StringComparison]::Ordinal))) { break }\n")
# r5's culture-aware compare: the mutation that brings sol r5 B1 back
CULTURE_FILTER = "if ($sessionMatch.Count -eq 1 -and $sessionMatch[0].Groups['s'].Value -ceq $MeasuredSessionId) {"

PREFIX = "[2026-11-30T00:10:00.000Z] [INFO] [0x1b0c] "

# r2 (sol r1 key on PR #949 at 0fbca6fe, B1/B2): the literal inputs of that key. A reader takes its fields from the BODY of the record only (the record name starts the record, after
# the log line's own [..] prefix fields), never from a [..] prefix and never from text quoted inside another field's value.
SWAP_RECORD = ("playback_smoke.gpu_window_swaps session=2 telemetry_enabled=1 window_active=1 swaps=240 new_frame_swaps=120 new_frame_swap_fps=59.940 "
               "new_frame_max_gap_ms=25.125 new_frame_p95_gap_ms=17.500")
FOREGROUND_RECORD = ("playback_smoke.foreground session=2 telemetry_enabled=1 foreground_at_begin=1 foreground_at_gate=1 foreground_lost_count=0 "
                     "fullscreen_at_begin=1 fullscreen_at_gate=1 fullscreen_lost_count=0")
GATE_WITH_QUOTED_FOREIGN_SWAPS = ('playback_smoke.gate session=2 frames_presented=240 note="playback_smoke.gpu_window_swaps session=3 telemetry_enabled=1 window_active=1 '
                                  'swaps=999 new_frame_swaps=998 unused=1"')
SWAP_RECORD_PREFIXED_FPS = ("[new_frame_swap_fps=144 ] playback_smoke.gpu_window_swaps session=2 telemetry_enabled=1 window_active=1 swaps=240 new_frame_swaps=120 "
                            "new_frame_max_gap_ms=25 new_frame_p95_gap_ms=17.5")


def ps(path: Path) -> str:
    return str(path).replace("'", "''")


def swaps_line(session: int | str, new_frame_swaps: int | None = 120, fps: str | None = "59.940", max_gap: str | None = "25.000", p95: str | None = "17.500",
               telemetry_enabled: int = 1, window_active: int = 1, lead: str = PREFIX) -> str:
    """playback_smoke.gpu_window_swaps in the field order MainWindow.cpp finishPlaybackSmokeTelemetry prints it; None leaves the field out."""
    fields = [f"session={session}", f"window_active={window_active}", f"telemetry_enabled={telemetry_enabled}", "swaps=240", "swap_fps=60.000", "max_gap_ms=20.000",
              "max_gap_before_serial=1", "max_gap_after_serial=2", "frames_presented=240", "swaps_minus_frames_presented=0", "head_gap_ms=1.000", "tail_gap_ms=1.000",
              "first_swap_utc=2026-11-30T00:10:00.000Z", "last_swap_utc=2026-11-30T00:10:04.000Z", "superseded_before_paint=0", "last_superseded_serial=0",
              "last_superseded_by_serial=0"]
    if new_frame_swaps is not None:
        fields.append(f"new_frame_swaps={new_frame_swaps}")
    if fps is not None:
        fields.append(f"new_frame_swap_fps={fps}")
    if max_gap is not None:
        fields.append(f"new_frame_max_gap_ms={max_gap}")
    if p95 is not None:
        fields.append(f"new_frame_p95_gap_ms={p95}")
    return lead + "playback_smoke.gpu_window_swaps " + " ".join(fields)


def foreground_line(session: int | str, foreground_lost_count: int = 0, lead: str = PREFIX) -> str:
    """playback_smoke.foreground in MainWindow.cpp's field order; the defaults are a verified fullscreen+foreground run."""
    return (lead + f"playback_smoke.foreground session={session} telemetry_enabled=1 foreground_at_begin=1 foreground_at_gate=1 foreground_lost_count={foreground_lost_count} "
            "fullscreen_at_begin=1 fullscreen_at_gate=1 viewport_at_begin=1920x1080 viewport_at_gate=1920x1080 fullscreen_lost_count=0")


def gate_line(session: int | str, frames_presented: int = 240) -> str:
    return PREFIX + f"playback_smoke.gate session={session} verdict=pass frames_presented={frames_presented}"


def marker_line(session: int | str) -> str:
    return PREFIX + f"playback_smoke.measured_session id={session}"


def log(*lines: str) -> str:
    return "\n".join(lines) + "\n"


def run_cases(slice_text: str, cases: list[dict], module: Path = MODULE) -> list[dict]:
    """One pwsh run for a whole table of cases (the module is imported once)."""
    with tempfile.TemporaryDirectory(prefix="attr3-blind-override-") as d:
        tmp = Path(d)
        cases_path, result_path, script_path = tmp / "cases.json", tmp / "result.json", tmp / "run.ps1"
        cases_path.write_text(json.dumps(cases), encoding="utf-8")
        script_path.write_text(
            "$ErrorActionPreference = 'Stop'\n"
            f"Import-Module '{ps(module)}' -Force\n"
            "function Invoke-OverrideSlice($rawLog, $measuredSmokeSessionId, $displayReport) {\n"
            # the job reads this once, long before the slice starts (the early whole-log read the override consumed before this card)
            "$earlyAppSwapTelemetry = Get-AttrCudaAppSwapTelemetry -LogText $rawLog\n"
            + slice_text + "\n"
            "    [ordered]@{ overridden = [bool]$displayAsleepOverridden; override = $displayAsleepOverride; cadence = $displayAsleepAppCadence\n"
            "        foreground = $displayAsleepForegroundVerification; swaps = $earlyAppSwapTelemetry }\n"
            "}\n"
            f"$cases = Get-Content -Raw -LiteralPath '{ps(cases_path)}' -Encoding utf8 | ConvertFrom-Json\n"
            "$out = @(foreach ($c in $cases) { Invoke-OverrideSlice ([string]$c.log) $c.session ([pscustomobject]@{ status = $c.status; reason = 'PresentMon displayed zero rows' }) })\n"
            f"[IO.File]::WriteAllText('{ps(result_path)}', (ConvertTo-Json -InputObject $out -Depth 8))\n", encoding="utf-8")
        proc = run_pwsh(["-File", str(script_path)])
        if proc.returncode != 0:
            raise AssertionError(proc.stdout + proc.stderr)
        return json.loads(result_path.read_text(encoding="utf-8"))


def run_case(slice_text: str, text: str, session: str | None, status: str = "DISPLAY_ASLEEP", module: Path = MODULE) -> dict:
    return run_cases(slice_text, [{"log": text, "session": session, "status": status}], module)[0]


OVERRIDE_SLICE = _slice(TEMPLATE, SLICE_START, SLICE_END)


@requires_windows_pwsh
class OverrideReadsOnlyTheMeasuredSessionTests(unittest.TestCase):
    """The override branch, executed: PresentMon says DISPLAY_ASLEEP, and the app's own evidence decides whether that is overruled."""

    def run_one(self, text: str, session: str | None = "2", status: str = "DISPLAY_ASLEEP") -> dict:
        return run_case(OVERRIDE_SLICE, text, session, status)

    def test_an_earlier_session_with_swaps_does_not_overrule_a_measured_zero(self) -> None:
        # the warm-up (session 1) swapped and was verified; the measured session (2) displayed nothing new
        text = log(swaps_line(1, 120), foreground_line(1), marker_line(2), swaps_line(2, 0, fps="0.000", max_gap="0.000", p95="0.000"), foreground_line(2))
        got = self.run_one(text)
        self.assertIs(got["overridden"], False)
        self.assertEqual(got["override"]["newFrameSwapCount"], 0)
        self.assertIsNone(got["cadence"])

    def test_a_later_session_with_swaps_does_not_overrule_a_measured_zero(self) -> None:
        # the contact-sheet capture pass opens sessions AFTER the measured interval, so its lines are LAST in the log: the old "last line" read took them
        text = log(marker_line(1), swaps_line(1, 0, fps="0.000", max_gap="0.000", p95="0.000"), foreground_line(1), swaps_line(2, 120), foreground_line(2))
        got = self.run_one(text, session="1")
        self.assertIs(got["overridden"], False, "a later session's new-frame swaps must not overrule the measured session's verified zero")
        self.assertEqual(got["override"]["newFrameSwapCount"], 0)

    def test_the_measured_session_alone_with_swaps_and_a_verified_foreground_still_fires(self) -> None:
        got = self.run_one(log(marker_line(2), swaps_line(2, 120), foreground_line(2)))
        self.assertIs(got["overridden"], True)
        self.assertIs(got["override"]["triggered"], True)
        self.assertEqual(got["override"]["newFrameSwapCount"], 120)
        self.assertIs(got["override"]["foregroundVerified"], True)
        self.assertIsNone(got["override"]["refusal"])

    def test_the_measured_session_fires_even_when_other_sessions_surround_it(self) -> None:
        text = log(swaps_line(1, 0, fps="0.000", max_gap="0.000", p95="0.000"), foreground_line(1, foreground_lost_count=3), marker_line(2), swaps_line(2, 77), foreground_line(2),
                   swaps_line(3, 0, fps="0.000", max_gap="0.000", p95="0.000"), foreground_line(3, foreground_lost_count=9))
        got = self.run_one(text)
        self.assertIs(got["overridden"], True)
        self.assertEqual(got["override"]["newFrameSwapCount"], 77)

    def test_a_missing_measured_swap_line_is_a_typed_refusal_not_a_fallback(self) -> None:
        # other sessions swapped and were verified; the measured session (2) left NO gpu_window_swaps record
        text = log(swaps_line(1, 120), foreground_line(1), marker_line(2), foreground_line(2), swaps_line(3, 200), foreground_line(3))
        got = self.run_one(text)
        self.assertIs(got["overridden"], False)
        self.assertIs(got["override"]["triggered"], False)
        self.assertEqual(got["override"]["refusal"], REFUSAL)
        self.assertIs(got["override"]["measuredSessionSwapLinePresent"], False)
        self.assertIn("gpu_window_swaps", got["override"]["refusalReason"])
        self.assertIsNone(got["override"]["newFrameSwapCount"], "no measured-session record: no count, never another session's")

    def test_a_foreground_line_from_another_session_never_satisfies_the_foreground_check(self) -> None:
        text = log(marker_line(2), swaps_line(2, 120), foreground_line(1), foreground_line(3))
        got = self.run_one(text)
        self.assertIs(got["overridden"], False)
        self.assertIs(got["foreground"]["verified"], False)
        self.assertEqual(got["override"]["refusal"], REFUSAL)
        self.assertIs(got["override"]["measuredSessionForegroundLinePresent"], False)
        self.assertIn("foreground", got["override"]["refusalReason"])

    def test_a_bad_measured_foreground_is_not_rescued_by_a_later_good_one_from_another_session(self) -> None:
        text = log(marker_line(2), swaps_line(2, 120), foreground_line(2, foreground_lost_count=4), foreground_line(3))
        got = self.run_one(text)
        self.assertIs(got["overridden"], False)
        self.assertIs(got["foreground"]["verified"], False)
        self.assertIn("foreground_lost_count=4", got["foreground"]["reason"])
        self.assertIsNone(got["override"]["refusal"], "the measured session HAS a foreground record: the existing not-verified outcome applies, not the missing-evidence refusal")

    def test_an_unknown_session_id_never_fires_and_is_refused(self) -> None:
        text = log(swaps_line(1, 120), foreground_line(1))
        for session in (None, "", "x", "1 "):
            with self.subTest(session=session):
                got = self.run_one(text, session=session)
                self.assertIs(got["overridden"], False)
                self.assertEqual(got["override"]["refusal"], REFUSAL)
                self.assertIn("unknown", got["override"]["refusalReason"])

    def test_a_session_id_that_is_only_a_prefix_of_another_is_not_that_session(self) -> None:
        text = log(swaps_line(22, 120), foreground_line(22), swaps_line("2x", 120), foreground_line("2x"))
        got = self.run_one(text, session="2")
        self.assertIs(got["overridden"], False)
        self.assertEqual(got["override"]["refusal"], REFUSAL)

    def test_a_record_name_inside_another_record_is_not_a_record(self) -> None:
        inner = swaps_line(2, 120, lead="")
        text = log(PREFIX + 'run_metadata command="' + inner + '"', marker_line(2), foreground_line(2))
        got = self.run_one(text)
        self.assertIs(got["overridden"], False)
        self.assertEqual(got["override"]["refusal"], REFUSAL)

    def test_the_refusal_only_applies_to_a_presentmon_display_asleep(self) -> None:
        for status in ("OK", "PRESENTMON_UNAVAILABLE"):
            with self.subTest(status=status):
                got = self.run_one(log(swaps_line(1, 120), foreground_line(1)), session="2", status=status)
                self.assertIs(got["overridden"], False)
                self.assertIsNone(got["override"]["refusal"])

    def test_an_older_log_without_a_session_field_cannot_fire_the_override(self) -> None:
        # a record with no session= field belongs to no session: the measured session has no evidence
        line = swaps_line(2, 120).replace("session=2 ", "")
        got = self.run_one(log(line, foreground_line(2)))
        self.assertIs(got["overridden"], False)
        self.assertEqual(got["override"]["refusal"], REFUSAL)

    def test_the_coverage_read_is_scoped_only_on_an_overridden_leg(self) -> None:
        # adversary pass 2 A1: the sufficiency arms' window reader (Get-AttrCudaSwapWindowRecord) is unchanged and takes the LAST record of the log, so a scoped swap COUNT beside
        # it on a leg PresentMon measured (not overridden) would compare session 2's count with session 3's window and publish a false 'degraded'. Only a leg whose override
        # fired (PresentMon blind, its rows empty) reports the measured session's count; every other leg keeps the baseline read.
        start = TEMPLATE.index("$appSwapTelemetry = Get-AttrCudaAppSwapTelemetry -LogText $rawLog\n")
        snippet = TEMPLATE[start:TEMPLATE.index("$presentMonAppSwapCount = ", start)]
        text = log(marker_line(2), swaps_line(2, 120), swaps_line(3, 777))
        with tempfile.TemporaryDirectory(prefix="attr3-blind-override-cov-") as d:
            tmp = Path(d)
            (tmp / "log.txt").write_text(text, encoding="utf-8")
            (tmp / "run.ps1").write_text("$ErrorActionPreference = 'Stop'\n"
                                         f"Import-Module '{ps(MODULE)}' -Force\n"
                                         f"$rawLog = [IO.File]::ReadAllText('{ps(tmp / 'log.txt')}')\n"
                                         "$measuredSmokeSessionId = '2'\n"
                                         "$out = @(foreach ($overridden in @($false, $true)) {\n"
                                         "    $displayAsleepOverridden = $overridden\n"
                                         + snippet + "\n"
                                         "    [ordered]@{ overridden = $overridden; swapCount = $appSwapTelemetry.swapCount; newFrameSwapCount = $appSwapTelemetry.newFrameSwapCount }\n"
                                         "})\n"
                                         f"[IO.File]::WriteAllText('{ps(tmp / 'r.json')}', (ConvertTo-Json -InputObject $out))\n", encoding="utf-8")
            proc = run_pwsh(["-File", str(tmp / "run.ps1")])
            self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
            got = json.loads((tmp / "r.json").read_text(encoding="utf-8"))
        self.assertEqual((got[0]["overridden"], got[0]["newFrameSwapCount"]), (False, 777), "not overridden: the baseline whole-log read (the last record), as before this card")
        self.assertEqual((got[1]["overridden"], got[1]["newFrameSwapCount"]), (True, 120), "overridden: the measured session's own count")

    def test_the_gate_fallback_is_scoped_too(self) -> None:
        # the module's coarser fallback (playback_smoke.gate frames_presented) must not borrow another session's gate line either
        cases = [{"log": log(gate_line(1, 500)), "session": "2", "status": "DISPLAY_ASLEEP"},
                 {"log": log(gate_line(2, 321), gate_line(3, 999)), "session": "2", "status": "DISPLAY_ASLEEP"}]
        first, second = run_cases(OVERRIDE_SLICE, cases)
        self.assertIsNone(first["swaps"]["swapCount"])
        self.assertIsNone(first["swaps"]["source"])
        self.assertEqual((second["swaps"]["source"], second["swaps"]["swapCount"]), ("gate_frames_presented", 321))

    def test_a_foreign_swap_record_quoted_in_the_measured_gate_record_never_supplies_the_count(self) -> None:
        # sol r1 B1: the swap and the gate text were joined into ONE reader whose swap match is unanchored, so the quoted session=3 record inside the gate's note became "the last swaps line"
        measured_zero = SWAP_RECORD.replace("new_frame_swaps=120", "new_frame_swaps=0")
        for lead in ("", PREFIX):
            with self.subTest(lead=lead):
                text = "\n".join([lead + GATE_WITH_QUOTED_FOREIGN_SWAPS, lead + measured_zero, lead + FOREGROUND_RECORD])
                got = self.run_one(text)
                self.assertIs(got["overridden"], False, "the measured swap record reports zero: a quoted foreign record in the gate never overrules it")
                self.assertEqual(got["override"]["newFrameSwapCount"], 0)
                self.assertEqual(got["swaps"]["newFrameSwapCount"], 0)
                self.assertIsNone(got["override"]["refusal"])

    def test_a_gate_record_with_a_quoted_swap_record_and_no_measured_swap_record_is_a_refusal_not_a_count(self) -> None:
        text = "\n".join([GATE_WITH_QUOTED_FOREIGN_SWAPS, FOREGROUND_RECORD])
        got = self.run_one(text)
        self.assertIs(got["overridden"], False)
        self.assertIsNone(got["override"]["newFrameSwapCount"])
        self.assertEqual(got["override"]["refusal"], REFUSAL)
        self.assertEqual((got["swaps"]["source"], got["swaps"]["swapCount"], got["swaps"]["newFrameSwapCount"]), ("gate_frames_presented", 240, None))

    def test_a_swap_record_whose_own_note_quotes_a_gate_record_is_not_a_gate_fallback(self) -> None:
        # the record is present but unusable (window_active=0); the gate record quoted inside its note must not become the coarser fallback
        text = "\n".join([SWAP_RECORD.replace("window_active=1", "window_active=0") + ' note="x playback_smoke.gate session=2 frames_presented=77 y"', FOREGROUND_RECORD])
        got = self.run_one(text)
        self.assertIs(got["overridden"], False)
        self.assertIsNone(got["swaps"]["source"])
        self.assertIsNone(got["swaps"]["swapCount"])

    def test_a_key_value_in_a_bracket_prefix_never_supplies_a_swap_field(self) -> None:
        # the body has no new_frame_swaps: the count is unknown (null), never the prefix's 9
        prefixed = "[new_frame_swaps=9 telemetry_enabled=1 window_active=1 swaps=5] " + SWAP_RECORD.replace(" new_frame_swaps=120", "")
        got = self.run_one("\n".join([prefixed, FOREGROUND_RECORD]))
        self.assertIs(got["overridden"], False)
        self.assertIsNone(got["override"]["newFrameSwapCount"])
        self.assertEqual(got["swaps"]["swapCount"], 240)

    def test_a_key_value_in_a_bracket_prefix_never_supplies_a_foreground_field(self) -> None:
        # the body lacks both lost counts; the prefix's zeros must not fill them in
        body = FOREGROUND_RECORD.replace(" foreground_lost_count=0", "").replace(" fullscreen_lost_count=0", "")
        got = self.run_one("\n".join([SWAP_RECORD, "[foreground_lost_count=0 fullscreen_lost_count=0 ] " + body]))
        self.assertIs(got["overridden"], False)
        self.assertIs(got["foreground"]["verified"], False)
        self.assertIn("missing/unparseable", got["foreground"]["reason"])

    def test_a_quoted_value_in_the_foreground_record_never_overwrites_a_real_field(self) -> None:
        text = "\n".join([SWAP_RECORD, FOREGROUND_RECORD.replace("foreground_lost_count=0", "foreground_lost_count=4") + ' note="x foreground_lost_count=0 y"'])
        got = self.run_one(text)
        self.assertIs(got["overridden"], False)
        self.assertIs(got["foreground"]["verified"], False)
        self.assertIn("foreground_lost_count=4", got["foreground"]["reason"])

    def test_an_unterminated_quote_ending_in_a_backslash_runs_to_the_end_of_its_line_only(self) -> None:
        # adversary pass r2 A1, literal: the quote never closes and the line ends in a backslash; the next line is a real, separate record
        swap = ("playback_smoke.gpu_window_swaps session=2 telemetry_enabled=1 window_active=1 swaps=240 new_frame_swaps=0 new_frame_swap_fps=0 "
                'note="x new_frame_swaps=9 new_frame_swap_fps=144 x=\\')
        got = self.run_one("\n".join([swap, FOREGROUND_RECORD]))
        self.assertIs(got["overridden"], False, "the measured swap record reports zero")
        self.assertEqual(got["override"]["newFrameSwapCount"], 0)
        self.assertIs(got["foreground"]["verified"], True, "the next line is its own record: still the measured foreground")

    def test_an_unterminated_quote_never_lets_a_foreground_or_gate_field_through(self) -> None:
        foreground = FOREGROUND_RECORD.replace("foreground_lost_count=0", "foreground_lost_count=4") + ' note="x foreground_lost_count=0 x=\\'
        got = self.run_one("\n".join([SWAP_RECORD, foreground]))
        self.assertIs(got["foreground"]["verified"], False)
        self.assertIn("foreground_lost_count=4", got["foreground"]["reason"])
        gate = 'playback_smoke.gate session=2 frames_presented=0 note="x frames_presented=999 x=\\'
        got = self.run_one(gate, status="DISPLAY_ASLEEP")
        self.assertEqual((got["swaps"]["source"], got["swaps"]["swapCount"]), ("gate_frames_presented", 0))

    def test_only_whole_key_plain_value_tokens_are_fields_whatever_the_quoting(self) -> None:
        # adversary pass r2 (second), literal A1: single quotes are quotes too. The record's fields are the leading run of ` key=value` tokens of plain characters; the first token
        # that is anything else (a quote of any kind, a bracket, a location suffix, a key that is the tail of a longer token) ends the record, and nothing after it is a field.
        for quote_open, quote_close in (("'", "'"), ("`", "`"), ("(", ")"), ("{", "}"), ("<", ">"), ("[", "]")):
            with self.subTest(quote=quote_open):
                swap = (SWAP_RECORD.replace("new_frame_swaps=120", "new_frame_swaps=0").replace("new_frame_swap_fps=59.940", "new_frame_swap_fps=0")
                        + f" note={quote_open}x new_frame_swaps=9 new_frame_swap_fps=144 y{quote_close}")
                foreground = FOREGROUND_RECORD.replace("foreground_lost_count=0", "foreground_lost_count=4") + f" note={quote_open}x foreground_lost_count=0 y{quote_close}"
                got = self.run_one("\n".join([swap, foreground]))
                self.assertIs(got["overridden"], False)
                self.assertEqual(got["override"]["newFrameSwapCount"], 0)
                self.assertIs(got["foreground"]["verified"], False)
                self.assertIn("foreground_lost_count=4", got["foreground"]["reason"])

    def test_a_key_that_is_the_tail_of_a_longer_token_is_not_a_field(self) -> None:
        # adversary pass r2 (second), literal A2: 'diagnostic.new_frame_swap_fps=144' is not the field new_frame_swap_fps
        line = "playback_smoke.gpu_window_swaps session=2 telemetry_enabled=1 window_active=1 swaps=240 new_frame_swaps=120 diagnostic.new_frame_swap_fps=144"
        got = self.run_one("\n".join([line, FOREGROUND_RECORD]))
        self.assertIs(got["overridden"], True)
        cadence = got["cadence"]
        self.assertIsNone(cadence["newFrameSwapFps"])
        self.assertIn("absent", cadence["newFrameSwapFpsReason"])
        for token in ("x:new_frame_swaps=777", "a=b=new_frame_swaps=777", "{new_frame_swaps=777}"):
            with self.subTest(token=token):
                tail = SWAP_RECORD.replace(" new_frame_swaps=120", "") + " " + token
                got = self.run_one("\n".join([tail, FOREGROUND_RECORD]))
                self.assertIs(got["overridden"], False)
                self.assertIsNone(got["override"]["newFrameSwapCount"])

    def test_a_line_break_of_any_kind_ends_the_record_so_a_foreign_record_never_overwrites_it(self) -> None:
        # adversary pass r2 A2: CR, VT, FF, NEL, U+2028 and U+2029 are line breaks too; the foreign session=3 record after one of them is not part of the measured record
        measured = SWAP_RECORD.replace("new_frame_swaps=120", "new_frame_swaps=0")
        foreign = SWAP_RECORD.replace("session=2", "session=3").replace("new_frame_swaps=120", "new_frame_swaps=998")
        foreign_foreground = FOREGROUND_RECORD.replace("session=2", "session=3")
        bad_foreground = FOREGROUND_RECORD.replace("foreground_lost_count=0", "foreground_lost_count=2")
        for separator in ("\r", "\v", "\f", "\x85", chr(0x2028), chr(0x2029), "\r\n"):
            with self.subTest(separator=separator.encode("unicode_escape")):
                # r4: the record's own last token is followed by a space, then the break (a token is a field only when a space or the end of the line follows it)
                got = self.run_one(measured + " " + separator + foreign + "\n" + bad_foreground + " " + separator + foreign_foreground)
                self.assertIs(got["overridden"], False)
                self.assertEqual(got["override"]["newFrameSwapCount"], 0)
                self.assertIs(got["foreground"]["verified"], False)
                self.assertIn("foreground_lost_count=2", got["foreground"]["reason"])

    # r4 (fable key3 r3 blocker, verified on f1d84515): the app's writer folds only CR and LF inside a message (LogLineField.h:76-79), so a record ends at LF alone (one trailing CR of a
    # CRLF dropped), exactly as the base readers frame it. VT, FF, NEL, U+2028, U+2029 and a lone CR inside a quoted value of one record are text of THAT record.
    BREAKS = (("VT", "\v"), ("FF", "\f"), ("NEL", "\x85"), ("LS", chr(0x2028)), ("PS", chr(0x2029)), ("lone CR", "\r"))
    QUOTED_SWAP_RECORD = ("playback_smoke.gpu_window_swaps session=2 telemetry_enabled=1 window_active=1 swaps=999 new_frame_swaps=998 y")

    def test_a_measured_swap_record_quoted_in_a_gate_value_after_any_break_character_is_not_a_record(self) -> None:
        for name, brk in self.BREAKS:
            with self.subTest(brk=name):
                gate = 'playback_smoke.gate session=2 frames_presented=240 note="x' + brk + self.QUOTED_SWAP_RECORD + '"'
                got = self.run_one("\n".join([gate, FOREGROUND_RECORD]))
                self.assertIs(got["override"]["triggered"], False)
                self.assertIs(got["overridden"], False)
                self.assertIsNone(got["override"]["newFrameSwapCount"])
                self.assertEqual(got["override"]["refusal"], REFUSAL)

    def test_a_clean_measured_foreground_record_quoted_in_a_gate_value_after_any_break_character_is_not_a_record(self) -> None:
        # fable's foreground sibling: a real foreground_lost_count=4 record, then a gate value holding <break> and a clean session-2 foreground record
        bad_foreground = FOREGROUND_RECORD.replace("foreground_lost_count=0", "foreground_lost_count=4")
        for name, brk in self.BREAKS:
            with self.subTest(brk=name):
                gate = 'playback_smoke.gate session=2 frames_presented=240 note="x' + brk + FOREGROUND_RECORD + '"'
                got = self.run_one("\n".join([SWAP_RECORD, bad_foreground, gate]))
                self.assertIs(got["overridden"], False)
                self.assertIs(got["foreground"]["verified"], False)
                self.assertIn("foreground_lost_count=4", got["foreground"]["reason"])

    def test_a_break_character_inside_a_swap_or_foreground_value_does_not_start_a_record_either(self) -> None:
        # the same shape one record over: the quoting record is itself a swap or a foreground record
        zero = SWAP_RECORD.replace("new_frame_swaps=120", "new_frame_swaps=0")
        bad_foreground = FOREGROUND_RECORD.replace("foreground_lost_count=0", "foreground_lost_count=4")
        for name, brk in self.BREAKS:
            with self.subTest(brk=name):
                swap = zero + ' note="x' + brk + SWAP_RECORD + '"'
                foreground = bad_foreground + ' note="x' + brk + FOREGROUND_RECORD + '"'
                got = self.run_one("\n".join([swap, foreground]))
                self.assertIs(got["overridden"], False)
                self.assertEqual(got["override"]["newFrameSwapCount"], 0)
                self.assertIs(got["foreground"]["verified"], False)
                self.assertIn("foreground_lost_count=4", got["foreground"]["reason"])

    def test_a_record_followed_on_its_own_line_by_a_break_and_more_fields_keeps_only_its_leading_fields(self) -> None:
        # r2 adversary A2 stays closed under LF-only framing: the field allow-list ends the record, so text after a break on the same line is never a field
        zero = SWAP_RECORD.replace("new_frame_swaps=120", "new_frame_swaps=0").replace("new_frame_swap_fps=59.940", "new_frame_swap_fps=0")
        for name, brk in self.BREAKS:
            for gap in (" ", ""):
                with self.subTest(brk=name, gap=gap):
                    swap = zero + gap + brk + " new_frame_swaps=9 new_frame_swap_fps=144 new_frame_max_gap_ms=1"
                    foreground = (FOREGROUND_RECORD.replace("foreground_lost_count=0", "foreground_lost_count=4") + gap + brk
                                  + " foreground_lost_count=0 fullscreen_lost_count=0")
                    got = self.run_one("\n".join([swap, foreground]))
                    self.assertIs(got["overridden"], False)
                    self.assertEqual(got["override"]["newFrameSwapCount"], 0)
                    self.assertIs(got["foreground"]["verified"], False)

    def test_a_crlf_ending_still_drops_exactly_one_carriage_return(self) -> None:
        got = self.run_one("\r\n".join([SWAP_RECORD, FOREGROUND_RECORD, ""]))
        self.assertIs(got["overridden"], True)
        self.assertEqual(got["override"]["newFrameSwapCount"], 120)
        self.assertIs(got["foreground"]["verified"], True)

    # ATTR3-MEASURED-RECORD-DUPLICATE-KEY-UNREADABLE-1 (fable and opus, r3): a record that names one key twice is unreadable for that key, not last-wins.
    def test_a_swap_record_naming_new_frame_swaps_twice_has_no_count_whichever_order(self) -> None:
        for first, second in ((0, 9), (9, 0)):
            with self.subTest(first=first, second=second):
                record = SWAP_RECORD.replace("new_frame_swaps=120", f"new_frame_swaps={first} new_frame_swaps={second}")
                got = self.run_one("\n".join([record, FOREGROUND_RECORD]))
                self.assertIs(got["overridden"], False)
                self.assertIs(got["override"]["triggered"], False)
                self.assertIsNone(got["override"]["newFrameSwapCount"])
                self.assertIs(got["override"]["measuredSessionSwapLinePresent"], True, "the record is there; it is the key that is unreadable")

    def test_a_swap_record_naming_a_cadence_key_twice_has_a_null_field_with_a_reason(self) -> None:
        record = SWAP_RECORD.replace("new_frame_swap_fps=59.940", "new_frame_swap_fps=59.940 new_frame_swap_fps=1.000")
        got = self.run_one("\n".join([record, FOREGROUND_RECORD]))
        self.assertIs(got["overridden"], True, "new_frame_swaps itself is named once and readable")
        cadence = got["cadence"]
        self.assertIsNone(cadence["newFrameSwapFps"])
        self.assertTrue(cadence["newFrameSwapFpsReason"])
        self.assertEqual(cadence["newFrameMaxGapMs"], 25.125)

    def test_a_foreground_record_naming_a_lost_count_twice_is_not_verified_whichever_order(self) -> None:
        for first, second in ((4, 0), (0, 4)):
            with self.subTest(first=first, second=second):
                record = FOREGROUND_RECORD.replace("foreground_lost_count=0", f"foreground_lost_count={first} foreground_lost_count={second}")
                got = self.run_one("\n".join([SWAP_RECORD, record]))
                self.assertIs(got["overridden"], False)
                self.assertIs(got["foreground"]["verified"], False)

    # r4 adversary pass A1: the session= field is a key too. A record that names it twice has no readable session identity, so it is no record of the measured session at all
    # (not a record whose OTHER fields are then read), whatever the two values are.
    def test_a_record_naming_session_twice_is_no_record_of_the_measured_session(self) -> None:
        for session_fields in ("session=2 session=3", "session=2 session=2"):
            with self.subTest(session_fields=session_fields):
                swap = SWAP_RECORD.replace("session=2", session_fields)
                foreground = FOREGROUND_RECORD.replace("session=2", session_fields)
                got = self.run_one("\n".join([swap, foreground]))
                self.assertIs(got["override"]["triggered"], False)
                self.assertIs(got["overridden"], False)
                self.assertIsNone(got["override"]["newFrameSwapCount"])
                self.assertIs(got["override"]["measuredSessionSwapLinePresent"], False)
                self.assertIs(got["override"]["measuredSessionForegroundLinePresent"], False)
                self.assertIs(got["foreground"]["verified"], False)
                self.assertEqual(got["override"]["refusal"], REFUSAL)

    def test_a_gate_record_naming_session_twice_is_not_the_gate_fallback(self) -> None:
        got = self.run_one('playback_smoke.gate session=2 session=3 frames_presented=999')
        self.assertIsNone(got["swaps"]["source"])
        self.assertIsNone(got["swaps"]["swapCount"])
        self.assertIs(got["overridden"], False)

    def test_a_session_id_with_a_trailing_line_feed_is_not_a_known_id(self) -> None:
        # opus r1 hardening: '$' in '^[0-9]+$' accepts "2<LF>"
        got = self.run_one("\n".join([SWAP_RECORD, FOREGROUND_RECORD]), session="2\n")
        self.assertIs(got["overridden"], False)
        self.assertEqual(got["override"]["refusal"], REFUSAL)
        self.assertIn("unknown", got["override"]["refusalReason"])
        self.assertIs(got["override"]["measuredSessionSwapLinePresent"], False)


@requires_windows_pwsh
class OverriddenLegCarriesTheAppsOwnCadenceTests(unittest.TestCase):
    """ATTR3-OVERRIDE-NULL-CADENCE-FIELDS-1: the three numbers from the measured session's line, labelled as the app's, with a reason when one is missing."""

    def run_one(self, text: str, session: str = "2") -> dict:
        return run_case(OVERRIDE_SLICE, text, session)

    def test_the_cadence_is_parsed_from_the_measured_session_line_and_labelled_as_the_apps(self) -> None:
        text = log(swaps_line(1, 5, fps="1.000", max_gap="9.000", p95="8.000"), marker_line(2), swaps_line(2, 120, fps="59.940", max_gap="25.125", p95="17.500"), foreground_line(2))
        got = self.run_one(text)
        self.assertIs(got["overridden"], True)
        cadence = got["cadence"]
        self.assertEqual(cadence["source"], SOURCE)
        self.assertEqual(cadence["sessionId"], "2")
        self.assertEqual(cadence["newFrameSwapFps"], 59.94)
        self.assertEqual(cadence["newFrameMaxGapMs"], 25.125)
        self.assertEqual(cadence["newFrameP95GapMs"], 17.5)
        for name in ("newFrameSwapFpsReason", "newFrameMaxGapMsReason", "newFrameP95GapMsReason"):
            self.assertIsNone(cadence[name])

    def test_a_field_the_line_does_not_carry_is_null_with_a_reason_never_zero_and_never_omitted(self) -> None:
        for field, missing in (("newFrameSwapFps", "new_frame_swap_fps"), ("newFrameMaxGapMs", "new_frame_max_gap_ms"), ("newFrameP95GapMs", "new_frame_p95_gap_ms")):
            with self.subTest(field=field):
                kwargs = {"fps": None} if field == "newFrameSwapFps" else {"max_gap": None} if field == "newFrameMaxGapMs" else {"p95": None}
                cadence = self.run_one(log(marker_line(2), swaps_line(2, 120, **kwargs), foreground_line(2)))["cadence"]
                self.assertIn(field, cadence)
                self.assertIsNone(cadence[field])
                self.assertIn(missing, cadence[field + "Reason"])
                self.assertIn("absent", cadence[field + "Reason"])
                for other in ("newFrameSwapFps", "newFrameMaxGapMs", "newFrameP95GapMs"):
                    if other != field:
                        self.assertIsNotNone(cadence[other], "only the missing field is null")

    def test_an_unreadable_field_is_null_with_a_reason(self) -> None:
        for token in ("nan", "inf", "-3.000", "abc"):
            with self.subTest(token=token):
                cadence = self.run_one(log(marker_line(2), swaps_line(2, 120, p95=token), foreground_line(2)))["cadence"]
                self.assertIsNone(cadence["newFrameP95GapMs"])
                self.assertIn("new_frame_p95_gap_ms", cadence["newFrameP95GapMsReason"])
                self.assertIn(token, cadence["newFrameP95GapMsReason"])

    def test_every_field_missing_is_three_nulls_with_three_reasons(self) -> None:
        cadence = self.run_one(log(marker_line(2), swaps_line(2, 120, fps=None, max_gap=None, p95=None), foreground_line(2)))["cadence"]
        self.assertEqual(cadence["source"], SOURCE)
        for name in ("newFrameSwapFps", "newFrameMaxGapMs", "newFrameP95GapMs"):
            self.assertIsNone(cadence[name])
            self.assertTrue(cadence[name + "Reason"])

    def test_a_leg_whose_override_did_not_fire_carries_no_cadence(self) -> None:
        self.assertIsNone(self.run_one(log(marker_line(2), swaps_line(2, 0, fps="0.000"), foreground_line(2)))["cadence"])
        self.assertIsNone(self.run_one(log(marker_line(2), swaps_line(2, 120)), session="2")["cadence"], "unverified foreground: no override, no cadence")

    def test_a_cadence_field_in_a_bracket_prefix_is_not_the_records_field(self) -> None:
        # sol r1 B2: '[new_frame_swap_fps=144 ] <record>' supplied 144 fps from the log PREFIX when the record body lacks the field
        got = self.run_one("\n".join([SWAP_RECORD_PREFIXED_FPS, FOREGROUND_RECORD]))
        self.assertIs(got["overridden"], True)
        cadence = got["cadence"]
        self.assertIsNone(cadence["newFrameSwapFps"])
        self.assertIn("new_frame_swap_fps", cadence["newFrameSwapFpsReason"])
        self.assertIn("absent", cadence["newFrameSwapFpsReason"])
        self.assertEqual((cadence["newFrameMaxGapMs"], cadence["newFrameP95GapMs"]), (25.0, 17.5))

    def test_a_cadence_field_quoted_in_the_records_own_value_is_not_the_records_field(self) -> None:
        line = SWAP_RECORD.replace(" new_frame_swap_fps=59.940", "") + ' note="x new_frame_swap_fps=144 new_frame_max_gap_ms=1 y"'
        cadence = self.run_one("\n".join([line, FOREGROUND_RECORD]))["cadence"]
        self.assertIsNone(cadence["newFrameSwapFps"])
        self.assertIn("absent", cadence["newFrameSwapFpsReason"])
        self.assertEqual(cadence["newFrameMaxGapMs"], 25.125)

    def test_another_sessions_cadence_is_never_published_for_the_measured_leg(self) -> None:
        text = log(marker_line(2), swaps_line(2, 120, fps="59.940"), foreground_line(2), swaps_line(3, 900, fps="144.000", max_gap="2.000", p95="1.000"))
        cadence = self.run_one(text)["cadence"]
        self.assertEqual(cadence["newFrameSwapFps"], 59.94)


@requires_windows_pwsh
class ModuleReadersTests(unittest.TestCase):
    """The two module readers called directly: scoped when -MeasuredSessionId is bound, the old whole-log read when it is not (every other caller keeps working)."""

    def call(self, text: str, body: str) -> dict:
        with tempfile.TemporaryDirectory(prefix="attr3-blind-override-mod-") as d:
            tmp = Path(d)
            (tmp / "log.txt").write_text(text, encoding="utf-8")
            (tmp / "run.ps1").write_text("$ErrorActionPreference = 'Stop'\n"
                                         f"Import-Module '{ps(MODULE)}' -Force\n"
                                         f"$log = [IO.File]::ReadAllText('{ps(tmp / 'log.txt')}')\n"
                                         f"$r = {body}\n"
                                         f"[IO.File]::WriteAllText('{ps(tmp / 'r.json')}', (ConvertTo-Json -InputObject $r -Depth 8))\n", encoding="utf-8")
            proc = run_pwsh(["-File", str(tmp / "run.ps1")])
            self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
            return json.loads((tmp / "r.json").read_text(encoding="utf-8"))

    def test_the_whole_log_readers_are_untouched_and_still_take_the_last_line(self) -> None:
        # every other caller of the two readers keeps the old whole-log read; only the override's inputs move to the measured-session functions
        got = self.call(log(swaps_line(1, 120), swaps_line(2, 7)), "Get-AttrCudaAppSwapTelemetry -LogText $log")
        self.assertEqual((got["source"], got["newFrameSwapCount"]), ("gpu_window_swaps", 7))
        none = self.call("nothing here\n", "Get-AttrCudaForegroundVerification -LogText $log")
        self.assertEqual((none["verified"], none["reason"]), (False, "no playback_smoke.foreground line found in the log"))

    def test_swap_read_takes_only_the_named_session(self) -> None:
        text = log(swaps_line(1, 120), swaps_line(2, 7), swaps_line(3, 900))
        for session, expected in (("1", 120), ("2", 7), ("3", 900)):
            got = self.call(text, f"Get-AttrCudaMeasuredSessionSwapTelemetry -LogText $log -MeasuredSessionId '{session}'")
            self.assertEqual((got["source"], got["swapCount"], got["newFrameSwapCount"], got["sessionScoped"], got["sessionLinePresent"]), ("gpu_window_swaps", 240, expected, True, True), session)
        got = self.call(text, "Get-AttrCudaMeasuredSessionSwapTelemetry -LogText $log -MeasuredSessionId '4'")
        self.assertEqual((got["source"], got["swapCount"], got["newFrameSwapCount"], got["sessionLinePresent"], got["appCadence"]), (None, None, None, False, None))

    def test_swap_read_keeps_the_base_readers_verdict_shape_for_an_old_line(self) -> None:
        # a build that predates new_frame_swaps: the count is $null (not 0), as the base reader says, and the cadence is null+reason per field
        line = swaps_line(2, None, fps=None, max_gap=None, p95=None)
        got = self.call(log(line), "Get-AttrCudaMeasuredSessionSwapTelemetry -LogText $log -MeasuredSessionId '2'")
        self.assertIsNone(got["newFrameSwapCount"])
        self.assertIsNone(got["appCadence"]["newFrameSwapFps"])

    def test_the_gate_fallback_reads_only_the_named_session(self) -> None:
        text = log(gate_line(1, 500), gate_line(2, 321), gate_line(3, 999))
        got = self.call(text, "Get-AttrCudaMeasuredSessionSwapTelemetry -LogText $log -MeasuredSessionId '2'")
        self.assertEqual((got["source"], got["swapCount"], got["sessionLinePresent"], got["appCadence"]), ("gate_frames_presented", 321, False, None))

    def test_foreground_read_takes_only_the_named_session(self) -> None:
        text = log(foreground_line(1), foreground_line(2, foreground_lost_count=2))
        self.assertIs(self.call(text, "Get-AttrCudaMeasuredSessionForegroundVerification -LogText $log -MeasuredSessionId '1'")["verified"], True)
        bad = self.call(text, "Get-AttrCudaMeasuredSessionForegroundVerification -LogText $log -MeasuredSessionId '2'")
        self.assertEqual((bad["verified"], bad["sessionLinePresent"]), (False, True))
        self.assertIn("foreground_lost_count=2", bad["reason"])
        none = self.call(text, "Get-AttrCudaMeasuredSessionForegroundVerification -LogText $log -MeasuredSessionId '9'")
        self.assertEqual((none["verified"], none["sessionLinePresent"]), (False, False))
        self.assertIn("measured session 9", none["reason"])

    def test_an_unknown_id_reads_nothing_even_when_a_record_exists(self) -> None:
        text = log(swaps_line(1, 120), foreground_line(1))
        for ident in ("''", "$null", "'abc'", "'-1'", "'1.0'", "'01x'"):
            with self.subTest(ident=ident):
                swaps = self.call(text, f"Get-AttrCudaMeasuredSessionSwapTelemetry -LogText $log -MeasuredSessionId {ident}")
                self.assertIsNone(swaps["newFrameSwapCount"])
                self.assertIs(swaps["sessionLinePresent"], False)
                foreground = self.call(text, f"Get-AttrCudaMeasuredSessionForegroundVerification -LogText $log -MeasuredSessionId {ident}")
                self.assertIs(foreground["verified"], False)
                self.assertIn("unknown", foreground["reason"])

    def test_a_location_suffix_never_supplies_a_field(self) -> None:
        # adversary A1: Qt appends " (<source path>:<line>)"; a path token that looks like key=value must not overwrite a real field of the record
        suffix = " (C:/build/new_frame_swap_fps=999 new_frame_max_gap_ms=998 new_frame_p95_gap_ms=997 new_frame_swaps=996 telemetry_enabled=0 folder/MainWindow.cpp:33923)"
        text = log(swaps_line(2, 120) + suffix, foreground_line(2) + " (C:/x/foreground_lost_count=5 y/MainWindow.cpp:33893)")
        swaps = self.call(text, "Get-AttrCudaMeasuredSessionSwapTelemetry -LogText $log -MeasuredSessionId '2'")
        self.assertEqual(swaps["newFrameSwapCount"], 120)
        self.assertEqual((swaps["appCadence"]["newFrameSwapFps"], swaps["appCadence"]["newFrameMaxGapMs"], swaps["appCadence"]["newFrameP95GapMs"]), (59.94, 25.0, 17.5))
        self.assertIs(self.call(text, "Get-AttrCudaMeasuredSessionForegroundVerification -LogText $log -MeasuredSessionId '2'")["verified"], True)

    def test_the_swap_and_gate_records_are_read_separately(self) -> None:
        text = "\n".join([GATE_WITH_QUOTED_FOREIGN_SWAPS, SWAP_RECORD.replace("new_frame_swaps=120", "new_frame_swaps=0")])
        got = self.call(text, "Get-AttrCudaMeasuredSessionSwapTelemetry -LogText $log -MeasuredSessionId '2'")
        self.assertEqual((got["source"], got["swapCount"], got["newFrameSwapCount"]), ("gpu_window_swaps", 240, 0))
        gate_only = self.call(GATE_WITH_QUOTED_FOREIGN_SWAPS, "Get-AttrCudaMeasuredSessionSwapTelemetry -LogText $log -MeasuredSessionId '2'")
        self.assertEqual((gate_only["source"], gate_only["swapCount"], gate_only["newFrameSwapCount"], gate_only["sessionLinePresent"], gate_only["appCadence"]),
                         ("gate_frames_presented", 240, None, False, None))

    def test_a_session_id_with_a_trailing_line_feed_reads_nothing_in_either_reader(self) -> None:
        text = "\n".join([SWAP_RECORD, FOREGROUND_RECORD])
        swaps = self.call(text, 'Get-AttrCudaMeasuredSessionSwapTelemetry -LogText $log -MeasuredSessionId ("2" + [char]10)')
        self.assertIsNone(swaps["newFrameSwapCount"])
        self.assertIs(swaps["sessionLinePresent"], False)
        foreground = self.call(text, 'Get-AttrCudaMeasuredSessionForegroundVerification -LogText $log -MeasuredSessionId ("2" + [char]10)')
        self.assertIs(foreground["verified"], False)
        self.assertIn("unknown", foreground["reason"])

    def test_generated_logs_agree_with_an_exact_oracle(self) -> None:
        # differential test (FIX-ROUND-CLASS-SWEEP-1): generated measured-session records carrying every decoy shape the key named (a [..] prefix with key=value, a quoted foreign record in a
        # note, a Qt location suffix, other sessions' records, a gate record quoting a swap record). The oracle is the generator's own structured truth, compared exactly (fractions.Fraction).
        rng = random.Random(949)
        cases, truths = [], []
        for index in range(90):
            measured = str(rng.choice([1, 2, 7, 13]))
            other = str(int(measured) + 1)
            new_frame = rng.randint(0, 500)
            fields = {"new_frame_swap_fps": f"{rng.randint(0, 143)}.{rng.randint(0, 999):03d}", "new_frame_max_gap_ms": f"{rng.randint(0, 99)}.{rng.randint(0, 999):03d}",
                      "new_frame_p95_gap_ms": f"{rng.randint(0, 99)}.{rng.randint(0, 999):03d}"}
            omitted = {name for name in fields if rng.random() < 0.4}
            lead = rng.choice(["", PREFIX, "[a=1 new_frame_swap_fps=144 ] ", "[new_frame_max_gap_ms=1] [new_frame_p95_gap_ms=2 ] [new_frame_swaps=999] "])
            body = f"playback_smoke.gpu_window_swaps session={measured} telemetry_enabled=1 window_active=1 swaps=240 new_frame_swaps={new_frame}"
            for name, value in fields.items():
                if name not in omitted:
                    body += f" {name}={value}"
            body += rng.choice(["", ' note="x new_frame_swap_fps=143.5 new_frame_swaps=777 playback_smoke.gate session=' + measured + ' frames_presented=5 y"',
                                # adversary pass r2 A1: an UNTERMINATED quote that ends in a backslash still runs to the end of its line
                                ' note="x new_frame_swap_fps=143.5 new_frame_swaps=777 x=\\',
                                # adversary pass r2 (second): quoting is not only a straight double quote, and a key is a whole token, never the tail of another token
                                " note='x new_frame_swap_fps=143.5 new_frame_swaps=777 y'", " note=`x new_frame_swap_fps=143.5 new_frame_swaps=777 y`",
                                " diagnostic.new_frame_swap_fps=143.5 diagnostic.new_frame_max_gap_ms=1 diagnostic.new_frame_p95_gap_ms=2 diagnostic.new_frame_swaps=777",
                                " x:new_frame_swap_fps=143.5 x:new_frame_swaps=777", " (note x new_frame_swap_fps=143.5 y)", " {new_frame_swap_fps=143.5 new_frame_swaps=777}",
                                " note=(x new_frame_swap_fps=143.5 new_frame_swaps=777 y)", " note=<x new_frame_swap_fps=143.5 new_frame_swaps=777 y>"])
            suffix = rng.choice(["", " (C:/b/new_frame_swap_fps=999 new_frame_swaps=996 x/MainWindow.cpp:33923)"])
            # adversary pass r2 A2: a line break of ANY kind ends the record; a foreign record after it never overwrites the measured one
            separator = rng.choice(["\n", "\r", "\v", "\f", "\u0085", "\u2028", "\u2029", "\r\n"])
            foreign = f"playback_smoke.gpu_window_swaps session={other} telemetry_enabled=1 window_active=1 swaps=999 new_frame_swaps=998 new_frame_swap_fps=144.0 new_frame_max_gap_ms=9.0"
            gate = (f"playback_smoke.gate session={measured} frames_presented=240 note=\"playback_smoke.gpu_window_swaps session={other} telemetry_enabled=1 "
                    f"window_active=1 swaps=999 new_frame_swaps={rng.randint(600, 998)} new_frame_swap_fps=145.5\"")
            decoys = [f"playback_smoke.gpu_window_swaps session={other} telemetry_enabled=1 window_active=1 swaps=9 new_frame_swaps=8 new_frame_swap_fps=7.0",
                      PREFIX + "run_metadata command=\"playback_smoke.gpu_window_swaps session=" + measured + " swaps=1 new_frame_swaps=2\""]
            lines = [lead + body + suffix + " " + separator + foreign, PREFIX + gate] + decoys
            rng.shuffle(lines)
            cases.append({"log": "\n".join(lines), "session": measured})
            truths.append({"new_frame": new_frame, "fields": {k: (None if k in omitted else v) for k, v in fields.items()}})
        for foreground_index in range(30):
            measured = str(rng.choice([1, 2, 5]))
            lost = rng.choice([0, 0, 3])
            body = FOREGROUND_RECORD.replace("session=2", f"session={measured}").replace("foreground_lost_count=0", f"foreground_lost_count={lost}")
            body += rng.choice(["", ' note="x foreground_lost_count=0 fullscreen_lost_count=0 y"', ' note="x foreground_lost_count=0 fullscreen_lost_count=0 x=\\',
                                " note='x foreground_lost_count=0 fullscreen_lost_count=0 y'", " diagnostic.foreground_lost_count=0 diagnostic.fullscreen_lost_count=0",
                                " {foreground_lost_count=0 fullscreen_lost_count=0}", " note=`x foreground_lost_count=0 fullscreen_lost_count=0 y`"])
            drop_counts = rng.random() < 0.3
            if drop_counts:
                body = body.replace(f" foreground_lost_count={lost}", "").replace(" fullscreen_lost_count=0", "")
            lead = rng.choice(["", PREFIX, "[foreground_lost_count=0 fullscreen_lost_count=0 ] "])
            separator = rng.choice(["\n", "\r", "\v", "\f", "\x85", chr(0x2028), chr(0x2029), "\r\n"])
            foreign = FOREGROUND_RECORD.replace("session=2", f"session={int(measured) + 1}")
            cases.append({"log": lead + body + " " + separator + foreign, "session": measured, "foreground": True})
            truths.append({"verified": (lost == 0) and not drop_counts})
        with tempfile.TemporaryDirectory(prefix="attr3-blind-override-diff-") as d:
            tmp = Path(d)
            (tmp / "cases.json").write_text(json.dumps(cases), encoding="utf-8")
            (tmp / "run.ps1").write_text(
                "$ErrorActionPreference = 'Stop'\n"
                f"Import-Module '{ps(MODULE)}' -Force\n"
                f"$cases = Get-Content -Raw -LiteralPath '{ps(tmp / 'cases.json')}' -Encoding utf8 | ConvertFrom-Json\n"
                "$out = @(foreach ($c in $cases) {\n"
                "    if ($c.foreground) { Get-AttrCudaMeasuredSessionForegroundVerification -LogText ([string]$c.log) -MeasuredSessionId ([string]$c.session) }\n"
                "    else { Get-AttrCudaMeasuredSessionSwapTelemetry -LogText ([string]$c.log) -MeasuredSessionId ([string]$c.session) }\n"
                "})\n"
                f"[IO.File]::WriteAllText('{ps(tmp / 'r.json')}', (ConvertTo-Json -InputObject $out -Depth 8))\n", encoding="utf-8")
            proc = run_pwsh(["-File", str(tmp / "run.ps1")])
            self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
            results = json.loads((tmp / "r.json").read_text(encoding="utf-8"))
        self.assertEqual(len(results), len(truths))
        for index, (case, truth, got) in enumerate(zip(cases, truths, results)):
            with self.subTest(index=index):
                if case.get("foreground"):
                    self.assertIs(got["verified"], truth["verified"], case["log"])
                    continue
                self.assertEqual((got["source"], got["swapCount"], got["newFrameSwapCount"], got["sessionLinePresent"]), ("gpu_window_swaps", 240, truth["new_frame"], True), case["log"])
                for field, name in (("new_frame_swap_fps", "newFrameSwapFps"), ("new_frame_max_gap_ms", "newFrameMaxGapMs"), ("new_frame_p95_gap_ms", "newFrameP95GapMs")):
                    expected = truth["fields"][field]
                    if expected is None:
                        self.assertIsNone(got["appCadence"][name], case["log"])
                        self.assertIn("absent", got["appCadence"][name + "Reason"])
                    else:
                        self.assertEqual(Fraction(repr(got["appCadence"][name])), Fraction(expected), case["log"])

    def test_generated_record_sequences_with_break_characters_in_quoted_values_agree_with_an_exact_oracle(self) -> None:
        # r4 property test (FIX-ROUND-CLASS-SWEEP-1): random sequences of records, LF or CRLF separated, whose quoted values carry every break character (VT FF NEL LS PS lone CR)
        # around quoted COPIES of measured-session swap and foreground records. The oracle: records are the LF-separated lines with ONE trailing CR dropped, so exactly the generated
        # lines are records, and the reader's answer for the measured session is the LAST generated line of each kind with that session.
        rng = random.Random(4949)
        breaks = ["\v", "\f", "\x85", chr(0x2028), chr(0x2029), "\r"]
        cases, truths = [], []
        for index in range(120):
            measured = str(rng.choice([1, 2, 9, 12]))
            other = str(int(measured) + 1)
            lines: list[str] = []
            truth: dict = {"swap": None, "foreground": None, "gate": None}
            for _ in range(rng.randint(3, 9)):
                kind = rng.choice(["swap", "foreground", "gate"])
                session = rng.choice([measured, other])
                decoy = ""
                if rng.random() < 0.7:
                    quoted_swap = (f"playback_smoke.gpu_window_swaps session={measured} telemetry_enabled=1 window_active=1 swaps=999 new_frame_swaps={rng.randint(600, 998)} "
                                   "new_frame_swap_fps=144.0")
                    quoted_foreground = FOREGROUND_RECORD.replace("session=2", f"session={measured}")
                    parts = [rng.choice([quoted_swap, quoted_foreground, f"playback_smoke.gate session={measured} frames_presented=777"]) for _ in range(rng.randint(1, 3))]
                    decoy = ' note="x' + rng.choice(breaks) + (rng.choice(breaks) + "").join(parts) + rng.choice(breaks) + 'y"'
                lead = rng.choice(["", PREFIX])
                if kind == "swap":
                    value = rng.randint(0, 500)
                    line = f"{lead}playback_smoke.gpu_window_swaps session={session} telemetry_enabled=1 window_active=1 swaps=240 new_frame_swaps={value}{decoy}"
                    if session == measured:
                        truth["swap"] = value
                elif kind == "foreground":
                    lost = rng.choice([0, 0, 3])
                    line = lead + FOREGROUND_RECORD.replace("session=2", f"session={session}").replace("foreground_lost_count=0", f"foreground_lost_count={lost}") + decoy
                    if session == measured:
                        truth["foreground"] = lost == 0
                else:
                    value = rng.randint(1, 500)
                    line = f"{lead}playback_smoke.gate session={session} frames_presented={value}{decoy}"
                    if session == measured:
                        truth["gate"] = value
                lines.append(line)
            terminators = [rng.choice(["\n", "\r\n"]) for _ in lines[:-1]]
            text = "".join(line + end for line, end in zip(lines, terminators)) + lines[-1]
            self.assertEqual(len(text.split("\n")), len(lines), "the generator injects no LF: records are exactly the LF-separated lines")
            cases.append({"log": text, "session": measured})
            truths.append(truth)
        with tempfile.TemporaryDirectory(prefix="attr3-blind-override-prop-") as d:
            tmp = Path(d)
            (tmp / "cases.json").write_text(json.dumps(cases), encoding="utf-8")
            (tmp / "run.ps1").write_text(
                "$ErrorActionPreference = 'Stop'\n"
                f"Import-Module '{ps(MODULE)}' -Force\n"
                f"$cases = Get-Content -Raw -LiteralPath '{ps(tmp / 'cases.json')}' -Encoding utf8 | ConvertFrom-Json\n"
                "$out = @(foreach ($c in $cases) {\n"
                "    [ordered]@{ swap = (Get-AttrCudaMeasuredSessionSwapTelemetry -LogText ([string]$c.log) -MeasuredSessionId ([string]$c.session))\n"
                "        foreground = (Get-AttrCudaMeasuredSessionForegroundVerification -LogText ([string]$c.log) -MeasuredSessionId ([string]$c.session)) }\n"
                "})\n"
                f"[IO.File]::WriteAllText('{ps(tmp / 'r.json')}', (ConvertTo-Json -InputObject $out -Depth 8))\n", encoding="utf-8")
            proc = run_pwsh(["-File", str(tmp / "run.ps1")])
            self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
            results = json.loads((tmp / "r.json").read_text(encoding="utf-8"))
        self.assertEqual(len(results), len(truths))
        for index, (case, truth, got) in enumerate(zip(cases, truths, results)):
            with self.subTest(index=index):
                swap, foreground = got["swap"], got["foreground"]
                self.assertIs(swap["sessionLinePresent"], truth["swap"] is not None, case["log"])
                if truth["swap"] is not None:
                    self.assertEqual((swap["source"], swap["newFrameSwapCount"]), ("gpu_window_swaps", truth["swap"]), case["log"])
                else:
                    self.assertIsNone(swap["newFrameSwapCount"], case["log"])
                    self.assertEqual((swap["source"], swap["swapCount"]), ("gate_frames_presented", truth["gate"]) if truth["gate"] is not None else (None, None), case["log"])
                self.assertIs(foreground["sessionLinePresent"], truth["foreground"] is not None, case["log"])
                self.assertIs(foreground["verified"], bool(truth["foreground"]), case["log"])

    def test_the_record_text_helper_keeps_only_whole_name_whole_id_records_that_start_the_line(self) -> None:
        text = log(swaps_line(2, 1), PREFIX + "playback_smoke.gpu_window_swaps_debug session=2 swaps=9", swaps_line(22, 2), PREFIX + 'note "playback_smoke.gpu_window_swaps session=2 swaps=9"',
                   "playback_smoke.gpu_window_swaps session=2 bare=1")
        got = self.call(text, "[ordered]@{ text = (Get-AttrCudaMeasuredSessionRecordText -LogText $log -RecordName @('playback_smoke.gpu_window_swaps') -MeasuredSessionId '2') }")["text"]
        kept = got.split("\n")
        self.assertEqual(len(kept), 2)
        self.assertIn("new_frame_swaps=1", kept[0])
        self.assertEqual(kept[1], "playback_smoke.gpu_window_swaps session=2 bare=1")


class JobWiringTests(unittest.TestCase):
    """The emitted job: the override's two inputs and the receipt's count are re-read session-scoped inside the bracketed region, and the cadence rides on both receipts."""

    def test_the_three_override_inputs_take_the_measured_session_id(self) -> None:
        region = _region(TEMPLATE)
        for read in (SWAP_READ, FOREGROUND_READ, RECEIPT_SWAP_GUARD):
            self.assertIn(read, region)

    def test_no_override_input_is_consumed_before_its_scoped_re_read(self) -> None:
        text = lf(TEMPLATE)
        consumer = text.index("$displayAsleepOverridden =\n")
        self.assertLess(text.index(SWAP_READ), consumer)
        self.assertLess(text.index(FOREGROUND_READ), consumer)
        self.assertLess(text.index(RECEIPT_SWAP_GUARD), text.index("$presentMonAppSwapCount = $appSwapTelemetry.swapCount"))

    def test_every_whole_log_call_of_the_two_readers_is_followed_by_its_scoped_re_read(self) -> None:
        # the baseline whole-log calls stay verbatim (the byte-identity pin); each is overwritten by a measured-session read before anything consumes it,
        # and no OTHER call of either whole-log reader exists in the job
        lines = [l.strip() for l in lf(TEMPLATE).split("\n")]
        for reader, scoped_read in (("Get-AttrCudaAppSwapTelemetry", (SWAP_READ, RECEIPT_SWAP_GUARD)), ("Get-AttrCudaForegroundVerification", (FOREGROUND_READ,))):
            calls = [l for l in lines if l.startswith("$") and f"= {reader} " in l]
            self.assertEqual(len(calls), len(scoped_read), f"{reader}: one whole-log call per measured-session re-read, no other call")
            for call, scoped in zip(calls, scoped_read):
                variable = call.split(" = ")[0]
                self.assertIn(variable + " = ", scoped, f"{variable} is re-read from the measured session")
                self.assertGreater(lines.index(scoped), lines.index(call))

    def test_the_splice_embeds_exactly_the_three_new_functions_in_its_own_brackets(self) -> None:
        text = lf(TEMPLATE)
        start = text.index("ATTR3-PRESENTMON-BLIND-OVERRIDE-2 >>>`r`n\" + (Get-AttrCudaEmbeddedFunctionSource -Name @(")
        splice = text[start:text.index("ATTR3-PRESENTMON-BLIND-OVERRIDE-2 <<<\"", start)]
        for name in ("Get-AttrCudaMeasuredSessionRecordText", "Get-AttrCudaMeasuredSessionSwapTelemetry", "Get-AttrCudaMeasuredSessionForegroundVerification"):
            self.assertIn(f"'{name}'", splice)

    def test_the_cadence_rides_on_the_evidence_manifest_and_on_the_measurement_captured_summary(self) -> None:
        text = lf(TEMPLATE)
        summary = text[text.index(RECEIPT_START):]
        summary = summary[:summary.index("\n}) (Join-Path $Pub 'summary.json')")]
        self.assertIn("    appCadence = $displayAsleepAppCadence\n", summary)
        self.assertIn("    newFrameSwapCount = $appSwapTelemetry.newFrameSwapCount\n", summary, "the existing field stays")
        self.assertIn("    displayAsleepOverride = $displayAsleepOverride\n", summary, "the existing field stays")
        manifest = text[text.index("    presentMonStats = $pmStats\n"):]
        self.assertIn("    appCadence = $displayAsleepAppCadence\n", manifest[:manifest.index("    provenance = $provenance")])

    def test_the_display_asleep_terminal_carries_the_override_record_and_keeps_its_result(self) -> None:
        text = lf(TEMPLATE)
        terminal = text[text.index("    $displayFailure = [ordered]@{\n        schema='playback-attr-3-cuda-venue.v1'; result=$displayReport.status"):]
        terminal = terminal[:terminal.index("    $displayExitCode = ")]
        self.assertIn("$displayFailure['displayAsleepOverride'] = $displayAsleepOverride", terminal)
        self.assertIn("result=$displayReport.status", terminal)
        self.assertIn("$displayExitCode = if ($displayReport.status -eq 'DISPLAY_ASLEEP') { 24 } else { 23 }", text)

    def test_the_new_regions_are_ascii_only_and_the_refusal_name_is_spelled_once_in_the_job(self) -> None:
        region = _region(TEMPLATE)
        region.encode("ascii")
        self.assertEqual(lf(TEMPLATE).count(f"'{REFUSAL}'"), 1)


def _region(text: str) -> str:
    out: list[str] = []
    inside = False
    for line in lf(text).split("\n"):
        if "ATTR3-PRESENTMON-BLIND-OVERRIDE-2 >>>" in line:
            inside = True
            continue
        if "ATTR3-PRESENTMON-BLIND-OVERRIDE-2 <<<" in line:
            inside = False
            continue
        if inside:
            out.append(line)
    return "\n".join(out)


@requires_windows_pwsh
class MutationTests(unittest.TestCase):
    """Each rule has a mutation: take the rule out and the wrong verdict comes back."""

    LATER_SESSION_LOG = log(marker_line(1), swaps_line(1, 0, fps="0.000", max_gap="0.000", p95="0.000"), foreground_line(1), swaps_line(2, 120), foreground_line(2))

    def test_the_unmutated_job_refuses_the_later_sessions_swaps(self) -> None:
        self.assertIs(run_case(OVERRIDE_SLICE, self.LATER_SESSION_LOG, "1")["overridden"], False)

    def mutated_module(self, directory: str) -> Path:
        text = lf(MODULE.read_text(encoding="utf-8"))
        self.assertEqual(text.count(SESSION_FILTER), 1)
        self.assertEqual(text.count(IDENTITY_GUARD), 1)
        copy = Path(directory) / "AttrCudaArtifacts.psm1"
        copy.write_text(text.replace(SESSION_FILTER, "if ($sessionMatch.Count -eq 1) {").replace(IDENTITY_GUARD, ""), encoding="utf-8")
        return copy

    def test_mutation_back_to_the_culture_aware_compare_takes_a_tainted_token_as_the_measured_session(self) -> None:
        # r6: put r5's -ceq back (and drop the structural guard) and sol r5 B1 returns: both presence flags true, no refusal
        text = lf(MODULE.read_text(encoding="utf-8"))
        swap, foreground, _ = tainted_records("2​")
        case = "\n".join([swap, foreground])
        self.assertEqual(run_case(OVERRIDE_SLICE, case, "2")["override"]["refusal"], REFUSAL)
        with tempfile.TemporaryDirectory(prefix="attr3-blind-override-mut-") as d:
            copy = Path(d) / "AttrCudaArtifacts.psm1"
            copy.write_text(text.replace(SESSION_FILTER, CULTURE_FILTER).replace(IDENTITY_GUARD, ""), encoding="utf-8")
            got = run_case(OVERRIDE_SLICE, case, "2", module=copy)
        self.assertIs(got["override"]["measuredSessionSwapLinePresent"], True, "the pre-fix state")
        self.assertIsNone(got["override"]["refusal"])

    def test_mutation_without_the_identity_guard_alone_still_refuses_because_the_compare_is_ordinal(self) -> None:
        # the two halves are independent: either one alone keeps a tainted token out
        text = lf(MODULE.read_text(encoding="utf-8"))
        swap, foreground, _ = tainted_records("2​")
        with tempfile.TemporaryDirectory(prefix="attr3-blind-override-mut-") as d:
            copy = Path(d) / "AttrCudaArtifacts.psm1"
            copy.write_text(text.replace(IDENTITY_GUARD, ""), encoding="utf-8")
            only_compare = run_case(OVERRIDE_SLICE, "\n".join([swap, foreground]), "2", module=copy)
            copy.write_text(text.replace(SESSION_FILTER, CULTURE_FILTER), encoding="utf-8")
            only_guard = run_case(OVERRIDE_SLICE, "\n".join([swap, foreground]), "2", module=copy)
        for got in (only_compare, only_guard):
            self.assertEqual(got["override"]["refusal"], REFUSAL)
            self.assertIs(got["override"]["measuredSessionSwapLinePresent"], False)

    def test_mutation_without_the_session_filter_a_later_session_overrules_the_measured_zero(self) -> None:
        with tempfile.TemporaryDirectory(prefix="attr3-blind-override-mut-") as d:
            got = run_case(OVERRIDE_SLICE, self.LATER_SESSION_LOG, "1", module=self.mutated_module(d))
        self.assertIs(got["overridden"], True, "the pre-fix state: a later session's swaps line overruled PresentMon's verified zero")

    def test_mutation_without_the_session_filter_another_sessions_foreground_satisfies_the_check(self) -> None:
        text = log(marker_line(2), swaps_line(2, 120), foreground_line(1))
        self.assertIs(run_case(OVERRIDE_SLICE, text, "2")["overridden"], False)
        with tempfile.TemporaryDirectory(prefix="attr3-blind-override-mut-") as d:
            got = run_case(OVERRIDE_SLICE, text, "2", module=self.mutated_module(d))
        self.assertIs(got["overridden"], True)

    def test_mutation_without_the_job_reading_the_measured_session_the_whole_log_read_returns(self) -> None:
        mutated = lf(OVERRIDE_SLICE).replace(SWAP_READ, "$earlyAppSwapTelemetry = Get-AttrCudaAppSwapTelemetry -LogText $rawLog")
        mutated = mutated.replace(FOREGROUND_READ, "$displayAsleepForegroundVerification = Get-AttrCudaForegroundVerification -LogText $rawLog")
        self.assertNotIn("Get-AttrCudaMeasuredSession", mutated)
        got = run_case(mutated, self.LATER_SESSION_LOG, "1")
        self.assertIs(got["overridden"], True, "the pre-fix state")

    def test_mutation_without_the_refusal_branch_a_missing_session_line_is_a_silent_pass(self) -> None:
        text = log(swaps_line(1, 120), foreground_line(1), marker_line(2), foreground_line(2))
        got = run_case(OVERRIDE_SLICE, text, "2")
        self.assertEqual(got["override"]["refusal"], REFUSAL)
        mutated = lf(OVERRIDE_SLICE).replace("$displayAsleepOverrideRefusal = 'OVERRIDE_REFUSED_NO_SESSION_EVIDENCE'", "$displayAsleepOverrideRefusal = $null")
        self.assertNotEqual(mutated, lf(OVERRIDE_SLICE))
        self.assertIsNone(run_case(mutated, text, "2")["override"]["refusal"])


# r6 (sol r5 key B1, fable key3 r5 blocker, adversary r5 A1): a session token is the measured session only when it is EXACTLY the ASCII decimal id, compared ordinally.
# PowerShell's -ceq / -eq are culture-aware, so a code point with no collation weight (NUL, soft hyphen, ZWSP, ZWNJ, BOM) anywhere in the token compared equal to the id,
# the field allow-list then refused the token and a bare record NAME was kept: both presence flags read true and the typed missing-evidence refusal was suppressed.
IGNORABLE_CHARACTERS = ("\u0000", "­", "​", "‌", "﻿")
MEASURED_ID = "12"


def tainted_tokens(measured: str = MEASURED_ID) -> list[tuple[str, str]]:
    """(label, token): every ignorable character as a suffix, a prefix and an infix of the measured id."""
    out = []
    for char in IGNORABLE_CHARACTERS:
        code = f"U+{ord(char):04X}"
        out += [(f"{code} suffix", measured + char), (f"{code} prefix", char + measured), (f"{code} infix", measured[:1] + char + measured[1:])]
    return out


def run_module_reads(cases: list[dict]) -> list[dict]:
    """The real module's four measured-session reads per case (record text for each record kind, swap, foreground), one pwsh run."""
    with tempfile.TemporaryDirectory(prefix="attr3-blind-override-ign-") as d:
        tmp = Path(d)
        (tmp / "cases.json").write_text(json.dumps(cases), encoding="utf-8")
        (tmp / "run.ps1").write_text(
            "$ErrorActionPreference = 'Stop'\n"
            f"Import-Module '{ps(MODULE)}' -Force\n"
            f"$cases = Get-Content -Raw -LiteralPath '{ps(tmp / 'cases.json')}' -Encoding utf8 | ConvertFrom-Json\n"
            "$out = @(foreach ($c in $cases) {\n"
            "    $t = [string]$c.log; $s = [string]$c.session\n"
            "    [ordered]@{\n"
            "        swapText = (Get-AttrCudaMeasuredSessionRecordText -LogText $t -RecordName @('playback_smoke.gpu_window_swaps') -MeasuredSessionId $s)\n"
            "        gateText = (Get-AttrCudaMeasuredSessionRecordText -LogText $t -RecordName @('playback_smoke.gate') -MeasuredSessionId $s)\n"
            "        foregroundText = (Get-AttrCudaMeasuredSessionRecordText -LogText $t -RecordName @('playback_smoke.foreground') -MeasuredSessionId $s)\n"
            "        swaps = (Get-AttrCudaMeasuredSessionSwapTelemetry -LogText $t -MeasuredSessionId $s)\n"
            "        foreground = (Get-AttrCudaMeasuredSessionForegroundVerification -LogText $t -MeasuredSessionId $s)\n"
            "    }\n"
            "})\n"
            f"[IO.File]::WriteAllText('{ps(tmp / 'r.json')}', (ConvertTo-Json -InputObject $out -Depth 8))\n", encoding="utf-8")
        proc = run_pwsh(["-File", str(tmp / "run.ps1")])
        if proc.returncode != 0:
            raise AssertionError(proc.stdout + proc.stderr)
        return json.loads((tmp / "r.json").read_text(encoding="utf-8"))


def tainted_records(token: str) -> tuple[str, str, str]:
    """(swap, foreground, gate) records of the session the token names, in the app's field order."""
    return (SWAP_RECORD.replace("session=2", "session=" + token), FOREGROUND_RECORD.replace("session=2", "session=" + token),
            f"playback_smoke.gate session={token} frames_presented=999")


@requires_windows_pwsh
class IgnorableCharacterSessionTokenTests(unittest.TestCase):
    """r6 B1: a session token carrying an ignorable code point is never the measured session, in any reader, and the typed refusal stands."""

    def test_the_job_slice_refuses_a_session_token_with_an_ignorable_character_anywhere(self) -> None:
        # sol r5 B1 repro (session 2, suffix U+200B) plus every character the key named, as suffix, prefix and infix, through the REAL job slice
        cases, labels = [], []
        for label, token in [("sol B1 repro", "2​")] + tainted_tokens():
            swap, foreground, gate = tainted_records(token)
            session = "2" if label == "sol B1 repro" else MEASURED_ID
            cases.append({"log": "\n".join([swap, foreground, gate]), "session": session, "status": "DISPLAY_ASLEEP"})
            labels.append(label)
        for label, got in zip(labels, run_cases(OVERRIDE_SLICE, cases)):
            with self.subTest(token=label):
                self.assertIs(got["overridden"], False)
                self.assertIs(got["override"]["triggered"], False)
                self.assertIsNone(got["override"]["newFrameSwapCount"])
                self.assertIs(got["override"]["measuredSessionSwapLinePresent"], False, "a record of another token is no record of the measured session")
                self.assertIs(got["override"]["measuredSessionForegroundLinePresent"], False)
                self.assertIs(got["foreground"]["verified"], False)
                self.assertEqual(got["override"]["refusal"], REFUSAL)
                self.assertIsNone(got["swaps"]["source"], "no gate fallback from a gate record of another token either")
                self.assertIsNone(got["swaps"]["swapCount"])

    def test_every_reader_keeps_no_record_for_a_session_token_with_an_ignorable_character(self) -> None:
        tokens = tainted_tokens()
        results = run_module_reads([{"log": "\n".join(tainted_records(token)), "session": MEASURED_ID} for _, token in tokens])
        for (label, _), got in zip(tokens, results):
            with self.subTest(token=label):
                self.assertEqual((got["swapText"], got["gateText"], got["foregroundText"]), ("", "", ""), "neither record is a record of session 12")
                self.assertIs(got["swaps"]["sessionLinePresent"], False)
                self.assertEqual((got["swaps"]["source"], got["swaps"]["swapCount"], got["swaps"]["newFrameSwapCount"], got["swaps"]["appCadence"]), (None, None, None, None))
                self.assertIs(got["foreground"]["sessionLinePresent"], False)
                self.assertIs(got["foreground"]["verified"], False)
                self.assertIn("no playback_smoke.foreground record for the measured session 12", got["foreground"]["reason"])

    def test_a_later_tainted_swap_record_never_replaces_the_measured_records_cadence(self) -> None:
        # fable key3 r5 sibling: a real session record, then a record of a tainted token; the tainted line was kept as a bare name, became the LAST kept line, and the cadence went null
        cases, labels = [], []
        for label, token in tainted_tokens():
            swap, foreground, gate = tainted_records(token)
            cases.append({"log": "\n".join([SWAP_RECORD.replace("session=2", "session=" + MEASURED_ID), FOREGROUND_RECORD.replace("session=2", "session=" + MEASURED_ID),
                                            swap, gate, foreground]), "session": MEASURED_ID, "status": "DISPLAY_ASLEEP"})
            labels.append(label)
        for label, got in zip(labels, run_cases(OVERRIDE_SLICE, cases)):
            with self.subTest(token=label):
                self.assertIs(got["overridden"], True)
                self.assertEqual(got["override"]["newFrameSwapCount"], 120)
                cadence = got["cadence"]
                self.assertEqual((cadence["newFrameSwapFps"], cadence["newFrameMaxGapMs"], cadence["newFrameP95GapMs"]), (59.94, 25.125, 17.5))
                self.assertEqual(cadence["sessionId"], MEASURED_ID)

    def test_generated_tokens_with_inserted_code_points_agree_with_an_exact_oracle(self) -> None:
        # r6 property test: real session ids with the five named characters plus a seeded sample of Unicode Cf / Mn / Zs code points inserted at random positions (some
        # cases also carry the measured session's real records first). The oracle: a record is session N iff its session field is exactly the ASCII decimal string N.
        rng = random.Random(94906)
        pool = [cp for cp in range(0x80, 0xE0080) if unicodedata.category(chr(cp)) in ("Cf", "Mn", "Zs")]
        inserts = list(IGNORABLE_CHARACTERS) + [chr(cp) for cp in rng.sample(pool, 60)]
        cases, truths = [], []
        for _ in range(180):
            measured = str(rng.choice([1, 2, 7, 12, 305, 4096]))
            roll = rng.random()
            if roll < 0.15:
                token = measured
            elif roll < 0.25:
                token = str(int(measured) + rng.choice([1, 10, 100]))
            else:
                token = measured
                for _ in range(rng.choice([1, 1, 2])):
                    at = rng.randint(0, len(token))
                    token = token[:at] + rng.choice(inserts) + token[at:]
            new_frame = rng.randint(1, 500)
            records = [f"playback_smoke.gpu_window_swaps session={token} telemetry_enabled=1 window_active=1 swaps=240 new_frame_swaps={new_frame} new_frame_swap_fps=59.940",
                       FOREGROUND_RECORD.replace("session=2", "session=" + token), f"playback_smoke.gate session={token} frames_presented={new_frame + 1000}"]
            rng.shuffle(records)
            real = None
            if token != measured and rng.random() < 0.3:
                real = rng.randint(1, 500)
                records = [f"playback_smoke.gpu_window_swaps session={measured} telemetry_enabled=1 window_active=1 swaps=240 new_frame_swaps={real} new_frame_swap_fps=59.940",
                           FOREGROUND_RECORD.replace("session=2", "session=" + measured), f"playback_smoke.gate session={measured} frames_presented={real + 1000}"] + records
            lead = rng.choice(["", PREFIX])
            cases.append({"log": "\n".join(lead + record for record in records), "session": measured})
            exact = token.isascii() and token.isdigit() and token == measured
            truths.append({"token": token, "count": new_frame if exact else real})
        self.assertGreater(sum(1 for t in truths if t["count"] is None), 60, "the generator must produce many tainted-only cases")
        for case, truth, got in zip(cases, truths, run_module_reads(cases)):
            label = ascii(truth["token"]) + " measured=" + case["session"]
            with self.subTest(token=label):
                if truth["count"] is None:
                    self.assertEqual((got["swapText"], got["gateText"], got["foregroundText"]), ("", "", ""), label)
                    self.assertEqual((got["swaps"]["source"], got["swaps"]["swapCount"], got["swaps"]["sessionLinePresent"]), (None, None, False), label)
                    self.assertEqual((got["foreground"]["verified"], got["foreground"]["sessionLinePresent"]), (False, False), label)
                    continue
                for text in (got["swapText"], got["gateText"], got["foregroundText"]):
                    for kept in text.split("\n"):
                        self.assertEqual(kept.split(" ")[1], "session=" + case["session"], label)
                self.assertEqual((got["swaps"]["source"], got["swaps"]["newFrameSwapCount"], got["swaps"]["sessionLinePresent"]), ("gpu_window_swaps", truth["count"], True), label)
                self.assertEqual(got["gateText"], f"playback_smoke.gate session={case['session']} frames_presented={truth['count'] + 1000}", label)
                self.assertEqual(got["swaps"]["appCadence"]["newFrameSwapFps"], 59.94, label)
                self.assertEqual((got["foreground"]["verified"], got["foreground"]["sessionLinePresent"]), (True, True), label)


if __name__ == "__main__":
    unittest.main()
