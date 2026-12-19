"""Static-analysis guard for FocusPixelMapManager's async non-blocking design.

This is a SUPPLEMENT to the C++ behavior tests in
tests/console/test_download_manager.cpp, not a replacement for them: this
script checks source text shape (no processEvents()/QEventLoop/SyncDownloadWaiter,
and each async entry point cancels any prior in-flight operation before starting).
"""
from pathlib import Path
import re
import unittest


ROOT = Path(__file__).resolve().parents[2]
FPM_CPP = ROOT / "platform/qt/FocusPixelMapManager.cpp"

ASYNC_ENTRY_POINTS = (
    "checkMapAvailabilityAsync",
    "downloadMapAsync",
    "downloadAllMapsAsync",
    "checkUpdatesAsync",
    "installUpdatesAsync",
)


class FocusPixelMapManagerNoProcessEventsTests(unittest.TestCase):
    def test_no_process_events_or_nested_event_loop_polling(self):
        source = FPM_CPP.read_text(encoding="utf-8")
        self.assertNotIn("processEvents", source)
        self.assertNotIn("QEventLoop", source)
        self.assertNotIn("SyncDownloadWaiter", source)

    def test_each_public_entry_point_acquires_the_operation_guard_before_work(self):
        source = FPM_CPP.read_text(encoding="utf-8")

        for name in ASYNC_ENTRY_POINTS:
            match = re.search(
                r"FocusPixelMapManager::" + re.escape(name) + r"\s*\([^)]*\)\s*\{(.*?)\n\}",
                source,
                re.DOTALL,
            )
            self.assertIsNotNone(match, f"could not locate function body for {name}")
            body = match.group(1)

            guard_match = re.search(
                r"if\s*\(\s*m_operationInProgress\s*\)\s*cancel\s*\(\s*\)\s*;", body
            )
            self.assertIsNotNone(
                guard_match, f"{name} does not guard re-entry via if( m_operationInProgress ) cancel();"
            )
            leading = body[: guard_match.start()]
            self.assertEqual(
                0,
                leading.count(";"),
                f"{name} does work before cancelling an in-progress operation",
            )

    def test_async_timer_and_generation_used_instead_of_manual_polling(self):
        source = FPM_CPP.read_text(encoding="utf-8")
        self.assertIn("m_timeoutTimer", source)
        self.assertIn("m_generation", source)


if __name__ == "__main__":
    unittest.main()
