"""GUI-SMOKE-OVERRUN-ORACLE-SPANNED-COUNT-1 r9 -- the gate counts the parts the app opens, and every receipt counter is read
EXACTLY and decided on the value that read produced (adversary pass 10 A1-A4; Grok CoS G2 and G5, PR #920).

  (A1, the app's part-probe key, is split to its own card GUI-SMOKE-OVERRUN-ORACLE-A1-EXTENSIONLESS-PARTS-1 and has no rows here.)
  A2  the source-frame decision compares the exact values validation produced, not a cast of the original text;
  A3  the runner's presented-frame checks never cast an unreadable or oversized counter (the typed refusal and exit 43 stand);
  A4  the independently derived footage floor is compared exactly, so a requirement one frame below it is refused;
  G2  one differential test: generated counter literals checked against ``fractions.Fraction`` as the exact oracle;
  G5  the synopsis of ``Test-GuiSmokeIntegerLiteral`` says exactly what its pattern accepts.
"""

from __future__ import annotations

import json
import random
import re
import unittest
from fractions import Fraction
from pathlib import Path

from tools.repo_hygiene.test_playback_clip_length_gate import (
    GATE,
    RUNNER,
    _pwsh,
    _q,
    _TmpCase,
    requires_pwsh,
)

RUN_NONCE = "n0123456789abcdef0123456789abcdef"




def _summary_json(**fields: object) -> str:
    base = dict(run_nonce=RUN_NONCE, native_fps=24, pace_fps=24, fps_override=0, wrap_count=0, wrapped=0)
    base.update(fields)
    return json.dumps(base)


def _source_frames(**fields: object) -> dict:
    proc = _pwsh(f". {_q(GATE)}; $s = {_q(_summary_json(**fields))} | ConvertFrom-Json; "
                 f"Get-GuiSmokeSourceFramesVerdict -Summary $s -ExpectedRunNonce {_q(RUN_NONCE)} | ConvertTo-Json -Compress -Depth 4")
    assert proc.returncode == 0, proc.stdout + proc.stderr
    return json.loads(proc.stdout)


@requires_pwsh
class DecisionIsOnTheExactValuesTests(unittest.TestCase):
    """A2 and A4: the source-frame decision and the footage floor compare what the exact reader produced."""

    def test_a2_a_one_frame_shortage_past_2_53_in_decimal_text_is_refused(self) -> None:
        verdict = _source_frames(source_advanced="9007199254741040.0", required_source_frames="9007199254741041.0")
        self.assertTrue(verdict["invalid"], verdict)
        self.assertIn("the engine advanced", json.dumps(verdict["failures"]))

    def test_a2_the_same_counters_equal_are_clean(self) -> None:
        verdict = _source_frames(source_advanced="9007199254741041.0", required_source_frames="9007199254741041.0")
        self.assertFalse(verdict["invalid"], verdict)

    def test_a2_a_requirement_read_as_exponent_text_is_decided_exactly(self) -> None:
        verdict = _source_frames(source_advanced="9007199254740989e0", required_source_frames=9007199254740990)
        self.assertTrue(verdict["invalid"], verdict)

    def test_a4_a_requirement_one_frame_below_the_footage_floor_is_refused(self) -> None:
        # native 900719925474100 fps is HFR (floor 10 s): the floor is 9007199254741000 frames; a double cast of 9007199254740999 rounds up to it.
        verdict = _source_frames(source_advanced=9007199254740999, required_source_frames=9007199254740999,
                                 native_fps=900719925474100, pace_fps=900719925474100)
        self.assertTrue(verdict["invalid"], verdict)
        self.assertIn("is under ceil(", json.dumps(verdict["failures"]))

    def test_a4_a_requirement_at_the_footage_floor_is_clean(self) -> None:
        verdict = _source_frames(source_advanced=9007199254741000, required_source_frames=9007199254741000,
                                 native_fps=900719925474100, pace_fps=900719925474100)
        self.assertFalse(verdict["invalid"], verdict)

    def test_a4_an_ordinary_requirement_below_the_floor_is_still_refused(self) -> None:
        verdict = _source_frames(source_advanced=479, required_source_frames=479)
        self.assertTrue(verdict["invalid"], verdict)
        self.assertFalse(_source_frames(source_advanced=480, required_source_frames=480)["invalid"])

    def _overrun_verdict(self, window: int, **fields: object) -> dict:
        base = dict(run_nonce=RUN_NONCE, source_advanced=1200, required_source_frames=1200, native_fps=24, pace_fps=24, fps_override=0,
                    wrapped=0, wrap_count=0, clip_seconds=50, total_frames=1200, presented_frames=1000, first_presented_frame=0,
                    last_presented_frame=1199)
        base.update(fields)
        proc = _pwsh(f". {_q(GATE)}; $s = {_q(json.dumps(base))} | ConvertFrom-Json; "
                     f"Get-GuiSmokeLoopVerdict -Summary $s -WindowSeconds {window} -ClipFrames 1200 -ExpectedRunNonce {_q(RUN_NONCE)} "
                     "-RequireWindowStop $true | ConvertTo-Json -Compress -Depth 4")
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        return json.loads(proc.stdout)

    def test_r10_a1_a_requirement_past_the_window_is_not_a_clean_play(self) -> None:
        # 1200 source frames at 24 fps is 50 s; a receipt that requires 1200 for a 25 s window has enlarged its own window.
        verdict = self._overrun_verdict(25)
        self.assertTrue(verdict["invalid"], verdict)
        self.assertIn("PLAY_OVERRAN_WINDOW", json.dumps(verdict["failures"]))

    def test_r10_a1_the_requirement_of_the_window_asked_for_is_clean(self) -> None:
        self.assertFalse(self._overrun_verdict(25, source_advanced=600, required_source_frames=600, presented_frames=600,
                                               last_presented_frame=599)["invalid"])
        # one frame of slack for the fps the app prints to 3 decimals; two is a different window
        self.assertFalse(self._overrun_verdict(25, source_advanced=601, required_source_frames=601, presented_frames=600,
                                               last_presented_frame=599)["invalid"])
        self.assertTrue(self._overrun_verdict(25, source_advanced=602, required_source_frames=602, presented_frames=600,
                                              last_presented_frame=599)["invalid"])

    def _profile_summary(self, metadata: dict) -> dict:
        import tempfile
        with tempfile.TemporaryDirectory(prefix="profile-receipt-") as tmp:
            receipt = Path(tmp) / "receipt.json"
            receipt.write_text(json.dumps({"metadata": metadata}), encoding="utf-8")
            proc = _pwsh(f". {_q(GATE)}; $s = Get-GuiSmokeProfileReceiptSummary -Path {_q(receipt)}; "
                         f"Get-GuiSmokeSourceFramesVerdict -Summary $s -ExpectedRunNonce {_q(RUN_NONCE)} | ConvertTo-Json -Compress -Depth 4")
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        return json.loads(proc.stdout)

    def test_r10_a2_a_profile_receipt_fraction_the_json_parser_rounded_is_refused(self) -> None:
        # ConvertFrom-Json reads 479.99999999999999999999999999999 as the double 480; only the receipt's own text knows it was a fraction.
        metadata = dict(run_nonce=RUN_NONCE, native_fps=24, pace_fps=24, fps_override_active=False, play_wrap_count=0,
                        programmatic_play_admitted=1, required_source_frames=480)
        import tempfile
        for field, literal in (("source_advanced", "479.99999999999999999999999999999"),
                               ("required_source_frames", "480.00000000000000000000000000001")):
            with self.subTest(field):
                with tempfile.TemporaryDirectory(prefix="profile-receipt-") as tmp:
                    body = dict(metadata, source_advanced=480)
                    raw = json.dumps({"metadata": body}).replace(f'"{field}": 480', f'"{field}": {literal}')
                    self.assertIn(literal, raw)
                    receipt = Path(tmp) / "receipt.json"
                    receipt.write_text(raw, encoding="utf-8")
                    proc = _pwsh(f". {_q(GATE)}; $s = Get-GuiSmokeProfileReceiptSummary -Path {_q(receipt)}; "
                                 f"Get-GuiSmokeSourceFramesVerdict -Summary $s -ExpectedRunNonce {_q(RUN_NONCE)} | ConvertTo-Json -Compress -Depth 4")
                self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
                verdict = json.loads(proc.stdout)
                self.assertTrue(verdict["invalid"], verdict)
                self.assertIn("is not an exact integer", json.dumps(verdict["failures"]))

    def _profile_verdict_from_text(self, raw: str) -> dict:
        import tempfile
        with tempfile.TemporaryDirectory(prefix="profile-receipt-") as tmp:
            receipt = Path(tmp) / "receipt.json"
            receipt.write_text(raw, encoding="utf-8")
            proc = _pwsh(f". {_q(GATE)}; $s = Get-GuiSmokeProfileReceiptSummary -Path {_q(receipt)}; "
                         f"Get-GuiSmokeSourceFramesVerdict -Summary $s -ExpectedRunNonce {_q(RUN_NONCE)} | ConvertTo-Json -Compress -Depth 4")
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        return json.loads(proc.stdout)

    _RECEIPT_TAIL = (f'"run_nonce":"{RUN_NONCE}","native_fps":24,"pace_fps":24,"fps_override_active":false,"play_wrap_count":0,'
                     '"programmatic_play_admitted":1')

    def test_r10b_a1_an_escaped_key_still_reads_its_own_text(self) -> None:
        # "sourceadvanced" is the key source_advanced once decoded; a text scan for the plain name never sees it.
        raw = ('{"metadata":{"source\\u0061dvanced":479.99999999999999999999999999999,"required_source_frames":480,' + self._RECEIPT_TAIL + '}}')
        # Whether this PowerShell's ConvertFrom-Json decodes the escaped key (then the count is the rounded double and the JSON-text read
        # refuses it) or keeps it undecoded (then the field is absent), the receipt is refused: it is never a clean 480.
        verdict = self._profile_verdict_from_text(raw)
        self.assertTrue(verdict["invalid"], verdict)

    def test_r10b_a2_a_same_named_key_outside_metadata_is_not_the_receipt_count(self) -> None:
        raw = ('{"metadata":{"source_advanced":480.0,"required_source_frames":480,' + self._RECEIPT_TAIL + '},"extra":{"source_advanced":0.5}}')
        self.assertFalse(self._profile_verdict_from_text(raw)["invalid"])
        raw = ('{"extra":{"source_advanced":0.5},"metadata":{"source_advanced":479.99999999999999999999999999999,"required_source_frames":480,'
               + self._RECEIPT_TAIL + '}}')
        self.assertTrue(self._profile_verdict_from_text(raw)["invalid"])

    def test_r10b_a2_the_admission_flag_is_read_from_its_own_metadata_text(self) -> None:
        raw = ('{"metadata":{"source_advanced":480,"required_source_frames":480,"run_nonce":"' + RUN_NONCE + '","native_fps":24,"pace_fps":24,'
               '"fps_override_active":false,"play_wrap_count":0,"programmatic_play_admitted":1.0},"extra":{"programmatic_play_admitted":0.5}}')
        self.assertFalse(self._profile_verdict_from_text(raw)["invalid"])

    def test_r10_a2_an_ordinary_profile_receipt_is_still_clean(self) -> None:
        verdict = self._profile_summary(dict(run_nonce=RUN_NONCE, source_advanced=480, required_source_frames=480, native_fps=23.976,
                                             pace_fps=23.976, fps_override_active=False, play_wrap_count=0, programmatic_play_admitted=1))
        self.assertFalse(verdict["invalid"], verdict)

    def _mutant_source_frames(self, old: str, new: str, **fields: object) -> dict:
        text = GATE.read_text(encoding="utf-8").replace("\r\n", "\n")
        self.assertEqual(text.count(old), 1, f"mutation anchor missing: {old}")
        mutant = Path(self._mutant_dir) / "gate-mutant.ps1"
        mutant.write_text(text.replace(old, new), encoding="utf-8")
        proc = _pwsh(f". {_q(mutant)}; $s = {_q(_summary_json(**fields))} | ConvertFrom-Json; "
                     f"Get-GuiSmokeSourceFramesVerdict -Summary $s -ExpectedRunNonce {_q(RUN_NONCE)} | ConvertTo-Json -Compress -Depth 4")
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        return json.loads(proc.stdout)

    def test_a2_the_rebind_to_the_exact_values_is_mutation_tested(self) -> None:
        import tempfile
        with tempfile.TemporaryDirectory(prefix="rebind-mut-") as tmp:
            self._mutant_dir = tmp
            # Each rebind is tested on the rows that tell it apart: with one side left as text the decision still casts it through a double.
            rows = (dict(source_advanced="9007199254741040.0", required_source_frames="9007199254741041.0"),
                    dict(source_advanced="9007199254741041.0", required_source_frames="9007199254741041.0"),
                    dict(source_advanced="9007199254741043.0", required_source_frames="9007199254741042.0"),
                    dict(source_advanced="9007199254741041.0", required_source_frames="9007199254741040.0"))
            for old in ("if ($advancedRead.present -and $advancedRead.ok) { $advanced = $advancedRead.value }",
                        "if ($requiredRead.present -and $requiredRead.ok) { $required = $requiredRead.value }"):
                with self.subTest(old):
                    differing = [row for row in rows if self._mutant_source_frames(old, "", **row)["invalid"] != _source_frames(**row)["invalid"]]
                    self.assertTrue(differing, "the mutant read every row as the real gate does")

    def test_a4_the_exact_floor_compare_is_mutation_tested(self) -> None:
        import tempfile
        with tempfile.TemporaryDirectory(prefix="floor-mut-") as tmp:
            self._mutant_dir = tmp
            row = dict(source_advanced=9007199254740999, required_source_frames=9007199254740999,
                       native_fps=900719925474100, pace_fps=900719925474100)
            self.assertTrue(_source_frames(**row)["invalid"])
            mutant = self._mutant_source_frames("[Numerics.BigInteger]$requiredRead.value -lt [Numerics.BigInteger][Math]::Min(",
                                                "[double]$requiredRead.value -lt [double][Math]::Min(", **row)
            self.assertFalse(mutant["invalid"], "a double compare rounds the requirement up to the floor")

    def test_a4_a_rate_whose_floor_overflows_a_64_bit_count_is_refused_not_thrown(self) -> None:
        verdict = _source_frames(source_advanced=9223372036854775807, required_source_frames=9223372036854775807,
                                 native_fps=1e300, pace_fps=1e300)
        self.assertTrue(verdict["invalid"], verdict)


@requires_pwsh
class RunnerPresentedCounterTests(unittest.TestCase):
    """A3: the runner's own presented-frame checks never cast a counter the exact reader refused."""

    @staticmethod
    def _runner_text() -> str:
        return RUNNER.read_text(encoding="utf-8")

    def _validation_failures(self, presented: str, first: str, last: str) -> list:
        text = self._runner_text()
        start = text.index("if (-not $LaunchOnlyProbe) {\n    if ($null -eq $presentedFrames) {")
        block = text[start:text.index("if ($FailOnColorArtifact -and", start)]
        proc = _pwsh(f". {_q(GATE)}; $ErrorActionPreference = 'Stop'; $LaunchOnlyProbe = $false; $validationFailures = @(); "
                     f"$presentedFrames = {presented}; $firstPresentedFrame = {first}; $lastPresentedFrame = {last}; "
                     "$skippedOrUnpresentedRatio = 0.0; $MaxSkippedOrUnpresentedRatio = 0.5; "
                     f"{block}\n,@($validationFailures) | ConvertTo-Json -Compress")
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        return json.loads(proc.stdout)

    def _displayed_frame_advanced(self, first: str, last: str) -> bool:
        text = self._runner_text()
        head = "displayedFrameAdvanced = "
        start = text.index(head) + len(head)
        expression = text[start:text.index("\n    skippedOrUnpresentedRatio = $skippedOrUnpresentedRatio", start)]
        proc = _pwsh(f"$ErrorActionPreference = 'Stop'; . {_q(GATE)}; $firstPresentedFrame = {first}; $lastPresentedFrame = {last}; "
                     f"$advanced = {expression}\n$advanced")
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        return proc.stdout.strip() == "True"

    def test_a3_a_presented_count_past_signed_32_does_not_throw(self) -> None:
        self.assertEqual(self._validation_failures("2147483648", "0", "1"), [])

    def test_a3_an_oversized_presented_count_is_named_not_thrown(self) -> None:
        failures = self._validation_failures("9223372036854775808", "0", "1")
        self.assertEqual(len(failures), 1, failures)
        self.assertIn("presented_frames=9223372036854775808", failures[0])

    def test_a3_an_unreadable_presented_count_is_named_not_cast(self) -> None:
        failures = self._validation_failures("'bad'", "0", "1")
        self.assertEqual(len(failures), 1, failures)
        self.assertIn("presented_frames=bad", failures[0])

    def test_a3_an_unreadable_endpoint_is_named_not_cast(self) -> None:
        failures = self._validation_failures("600", "'bad'", "1")
        self.assertEqual(len(failures), 1, failures)
        self.assertIn("first_presented_frame=bad", failures[0])

    def test_a3_the_ordinary_checks_are_unchanged(self) -> None:
        self.assertEqual(self._validation_failures("600", "0", "640"), [])
        self.assertIn("at least 2 presented frames", self._validation_failures("1", "0", "640")[0])
        self.assertIn("did not advance", self._validation_failures("600", "5", "5")[0])

    def test_a3_the_result_flag_never_casts_an_unreadable_endpoint(self) -> None:
        self.assertFalse(self._displayed_frame_advanced("'bad'", "1"))
        self.assertFalse(self._displayed_frame_advanced("9223372036854775808", "1"))
        self.assertTrue(self._displayed_frame_advanced("0", "640"))
        self.assertFalse(self._displayed_frame_advanced("7", "7"))

    def test_a3_the_loop_verdict_still_refuses_an_oversized_presented_count(self) -> None:
        # The typed refusal that exit 43 follows from: 2147483648 frames presented from a 1200-frame clip is a wrap.
        proc = _pwsh(f". {_q(GATE)}; $s = [pscustomobject]@{{ presented_frames = 2147483648; first_presented_frame = 0; last_presented_frame = 1; "
                     "wrapped = 0; wrap_count = 0; source_advanced = 600; required_source_frames = 600; native_fps = 24; pace_fps = 24; "
                     f"fps_override = 0; clip_seconds = 50; total_frames = 1200; run_nonce = {_q(RUN_NONCE)} }}; "
                     f"Get-GuiSmokeLoopVerdict -Summary $s -WindowSeconds 25 -ClipFrames 1200 -ExpectedRunNonce {_q(RUN_NONCE)} "
                     "-RequireWindowStop $true | ConvertTo-Json -Compress -Depth 4")
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        verdict = json.loads(proc.stdout)
        self.assertTrue(verdict["invalid"], verdict)
        self.assertIn("INVALID_LOOPED", json.dumps(verdict["failures"]))


# ---------------------------------------------------------------------------------------------------
# G2: the differential test. The oracle is fractions.Fraction, written from the documented grammar, not from the code under test.
# ---------------------------------------------------------------------------------------------------
_GRAMMAR = re.compile(r"^\s*([+-]?)([0-9]*)(?:\.([0-9]*))?(?:[eE]([+-]?[0-9]{1,4}))?\s*$")
INT64_MIN, INT64_MAX = -(2 ** 63), 2 ** 63 - 1


def oracle(text: str) -> tuple:
    """(is_integer_literal, value) for a counter text: the exact rational the text spells, or (False, None) when it spells none."""
    match = _GRAMMAR.match(text)
    if match is None or len(match.group(2)) + len(match.group(3) or "") == 0:
        return False, None
    sign, whole, fraction, exponent = match.group(1), match.group(2), match.group(3) or "", match.group(4)
    value = Fraction(int((whole + fraction) or "0"), 10 ** len(fraction)) * Fraction(10) ** int(exponent or "0")
    if sign == "-":
        value = -value
    return value.denominator == 1, value


def generated_literals() -> list:
    rng = random.Random(920)
    wholes = ["0", "1", "6", "600", "648", "9007199254740991", "9007199254740992", "9007199254740993", "9007199254741041",
              "9223372036854775807", "9223372036854775808", "9223372036854775810", "18446744073709551616",
              "59999999999999999999999999999999", "123456789012345678901234567890123456789", "", "00", "000600"]
    fractions_ = ["", ".", ".0", ".000", ".5", ".50", ".0000000000000000000000000000000", ".0000000000000000000000000000001",
                  ".99999999999999999999999999999", ".00000000000000000000"]
    exponents = ["", "e0", "e2", "E2", "e+2", "e-2", "e-29", "e-30", "e29", "e0000", "e-0001", "e9999", "e-9999", "e00000", "e12345", "e", "e+", "ee1"]
    signs = ["", "+", "-"]
    pads = ["", " "]
    literals = {"", ".", "e5", "+", "-", "abc", "1 2", "0x10", "1,5", "NaN", "Infinity", "-0", "+0", "0.0", "1e-1", "1.5", "64800e-2", "64801e-2",
                "6.48e2", "599.99999999999999999999999999999", "59999999999999999999999999999999e-29", "-9223372036854775808",
                "-9223372036854775809", "9223372036854775807.0000000000000000000000000000000", "0e-9999", "0e9999", "1e400"}
    for _ in range(1800):
        literals.add(rng.choice(pads) + rng.choice(signs) + rng.choice(wholes) + rng.choice(fractions_) + rng.choice(exponents) + rng.choice(pads))
    return sorted(literals)


@requires_pwsh
class CounterLiteralDifferentialTests(_TmpCase):
    """G2: Test-GuiSmokeIntegerLiteral and Get-GuiSmokeExactCounter against an exact rational oracle, on generated literals."""

    def test_g2_the_literal_check_and_the_exact_reader_agree_with_fraction(self) -> None:
        literals = generated_literals()
        source = self.tmp / "literals.json"
        source.write_text(json.dumps(literals), encoding="utf-8")
        proc = _pwsh(f". {_q(GATE)}; $in = Get-Content -Raw -LiteralPath {_q(source)} | ConvertFrom-Json; "
                     "$rows = @(foreach ($t in $in) { $r = Get-GuiSmokeExactCounter -Value ([string]$t); "
                     "[pscustomobject]@{ text = [string]$t; literal = [bool](Test-GuiSmokeIntegerLiteral -Text ([string]$t)); "
                     "ok = [bool]$r.ok; value = $(if ($r.ok) { [string]$r.value } else { $null }) } }); "
                     ",$rows | ConvertTo-Json -Compress", timeout=300)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        rows = json.loads(proc.stdout)
        self.assertEqual(len(rows), len(literals))
        disagreements = []
        for row in rows:
            is_integer, value = oracle(row["text"])
            expected_ok = is_integer and INT64_MIN <= value <= INT64_MAX
            if row["literal"] != is_integer:
                disagreements.append(("literal", row["text"], row["literal"], is_integer))
            if row["ok"] != expected_ok or (expected_ok and int(row["value"]) != value):
                disagreements.append(("reader", row["text"], row["ok"], row["value"], expected_ok, str(value)))
        self.assertEqual(disagreements, [], f"{len(disagreements)} of {len(rows)} literals disagree with the exact oracle")
        spelled = [text for text in literals if oracle(text)[0]]
        self.assertGreater(len(spelled), 200, "the generator must produce plenty of integer literals")
        self.assertGreater(len(literals) - len(spelled), 200, "... and plenty of non-integers")

    def test_g5_the_synopsis_states_exactly_what_the_pattern_accepts(self) -> None:
        text = GATE.read_text(encoding="utf-8")
        start = text.index("function Test-GuiSmokeIntegerLiteral {")
        body = text[start:text.index("function Get-GuiSmokeExactCounter {", start)]
        pattern = re.search(r"\[regex\]::Match\(\$Text, '([^']+)'\)", body)
        self.assertIsNotNone(pattern, body)
        self.assertIn("{1,4}", pattern.group(1))
        self.assertNotIn("400 digits", body)
        self.assertIn("exponent of more than four digits", body)


if __name__ == "__main__":
    unittest.main()
