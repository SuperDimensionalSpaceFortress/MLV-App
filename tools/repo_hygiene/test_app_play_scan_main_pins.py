"""app_play_scan's main.cpp pins refuse a main.cpp that disagrees with them (fable key3 B6, catalogue LR-01).

IN-APP-BATCH-PROCESSING-1 widened the pinned ``automationRun`` statement with ``|| hasReceiptParityFlag(argc, argv)``.
A pin nobody has seen fail proves nothing, so these tests feed ``_scan_main_pins`` the real main.cpp (no problems), then
the same file with the parity clause removed (the merge-base text), with the pinned statement duplicated, and with the
settings store opened after CrashForensics::install, and require a refusal each time.
"""
from __future__ import annotations

import unittest
from pathlib import Path

from tools.repo_hygiene import app_play_scan

REPO = Path(__file__).resolve().parents[2]
MAIN_CPP = REPO / "platform" / "qt" / "main.cpp"
PARITY_CLAUSE = "|| hasReceiptParityFlag(argc, argv)"


class MainPinsRefuseADisagreeingMainCpp(unittest.TestCase):
    def setUp(self) -> None:
        self.text = MAIN_CPP.read_text(encoding="utf-8", errors="replace")

    def _automation_run_statement(self) -> tuple[int, int]:
        start = self.text.index("const bool automationRun")
        end = self.text.index(";", start) + 1
        return start, end

    def test_the_real_main_cpp_passes(self) -> None:
        self.assertEqual([], app_play_scan._scan_main_pins(self.text))

    def test_automation_run_without_the_receipt_parity_clause_is_refused(self) -> None:
        start, end = self._automation_run_statement()
        statement = self.text[start:end]
        self.assertEqual(1, statement.count(PARITY_CLAUSE), "the head statement carries the parity clause once")
        mutated = self.text[:start] + statement.replace(PARITY_CLAUSE, "") + self.text[end:]
        problems = app_play_scan._scan_main_pins(mutated)
        self.assertTrue(any("const bool automationRun" in p and "occurs 0x" in p for p in problems), problems)

    def test_a_duplicated_pinned_statement_is_refused(self) -> None:
        start, end = self._automation_run_statement()
        mutated = self.text[:end] + "\n    " + self.text[start:end] + self.text[end:]
        problems = app_play_scan._scan_main_pins(mutated)
        self.assertTrue(any("const bool automationRun" in p and "occurs 2x" in p for p in problems), problems)

    def test_settings_store_opened_after_crash_forensics_is_refused(self) -> None:
        isolate = "automation_settings::isolate("
        install = "CrashForensics::install("
        self.assertIn(isolate, self.text)
        self.assertIn(install, self.text)
        swapped = self.text.replace(isolate, "\0ISOLATE\0").replace(install, isolate).replace("\0ISOLATE\0", install)
        problems = app_play_scan._scan_main_pins(swapped)
        self.assertTrue(any("BEFORE CrashForensics::install" in p for p in problems), problems)


if __name__ == "__main__":
    unittest.main()
