"""Static-analysis guard for FocusPixelMapManager's signal-driven downloads (PR #1140).

This is a SUPPLEMENT to the C++ behavior tests in
tests/console/test_focus_pixel_map_async.cpp and
tests/console/test_download_manager.cpp, not a replacement for them: this
script only checks source text shape (no processEvents(), no nested event
loop, no blocking waiter; every asynchronous entry point cancels an operation
in progress before it starts the next; the timeout timer and generation
counter replace manual polling). It cannot prove the ordering, timeout
or cancellation semantics -- that's what the C++ tests are for.

PR1140-FPM-DIALOG-CANCEL-CLEANUP-1 (adversary 0d187240 A6): PR #1140 replaced the
SyncDownloadWaiter bounded waits (isMapAvailable, downloadMap, downloadAllMaps,
updateAllMaps) with the *Async entry points below, so the guard pins those.
r2: merged with the PR branch's own update (4a118121), whose timer/generation
check is kept below.
"""
from pathlib import Path
import re
import unittest


ROOT = Path(__file__).resolve().parents[2]
FPM_CPP = ROOT / "platform/qt/FocusPixelMapManager.cpp"
FPM_H = ROOT / "platform/qt/FocusPixelMapManager.h"

ASYNC_ENTRY_POINTS = (
    "checkMapAvailabilityAsync",
    "downloadMapAsync",
    "downloadAllMapsAsync",
    "checkUpdatesAsync",
    "installUpdatesAsync",
)

RETIRED_BLOCKING_ENTRY_POINTS = (
    "isMapAvailable",
    "downloadMap",
    "downloadAllMaps",
    "updateAllMaps",
)


def _function_body(source: str, name: str):
    match = re.search(
        r"FocusPixelMapManager::" + re.escape(name) + r"\s*\([^)]*\)\s*\{(.*?)\n\}",
        source,
        re.DOTALL,
    )
    return match.group(1) if match else None


class FocusPixelMapManagerNoProcessEventsTests(unittest.TestCase):
    def test_no_process_events_or_nested_event_loop_polling(self):
        source = FPM_CPP.read_text(encoding="utf-8")
        self.assertNotIn("processEvents", source)
        self.assertNotIn("QEventLoop", source)
        self.assertNotIn("SyncDownloadWaiter", source)

    def test_each_async_entry_point_cancels_an_operation_in_progress_first(self):
        source = FPM_CPP.read_text(encoding="utf-8")
        for name in ASYNC_ENTRY_POINTS:
            with self.subTest(name):
                body = _function_body(source, name)
                self.assertIsNotNone(body, f"could not locate function body for {name}")
                first = next(line.strip() for line in body.splitlines() if line.strip())
                self.assertEqual("if( m_operationInProgress ) cancel();", first,
                                 f"{name} does work before cancelling the operation in progress")

    def test_the_blocking_entry_points_are_gone(self):
        header = FPM_H.read_text(encoding="utf-8")
        source = FPM_CPP.read_text(encoding="utf-8")
        for name in RETIRED_BLOCKING_ENTRY_POINTS:
            with self.subTest(name):
                self.assertIsNone(re.search(r"\b" + re.escape(name) + r"\s*\(", header))
                self.assertIsNone(_function_body(source, name))

    def test_async_timer_and_generation_used_instead_of_manual_polling(self):
        source = FPM_CPP.read_text(encoding="utf-8")
        self.assertIn("m_timeoutTimer", source)
        self.assertIn("m_generation", source)


if __name__ == "__main__":
    unittest.main()
