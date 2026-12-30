// CONSOLE-RUNNER-EMPTY-SELECTION-FAILS-1: a test selection of console_tests that selects nothing, or another number of tests than the
// caller expects, ends the run with a code of its own.
#include "../common/minitest.h"
#include "../common/selection_rows.h"

// Refused selections only: a run of console_tests that is not refused takes a snapshot of the user's Playback settings and writes it
// back (PlaybackSettingsSnapshot in test_main.cpp).
TEST(WrongTestSelection, EndsTheRunWithItsOwnCode)
{
    if (qEnvironmentVariableIsSet(selection_rows::kChildVariable)) SKIP_TEST("this run was started by this test");
    ASSERT_EQ(0, selection_rows::count_wrong(selection_rows::refused(
        QStringLiteral("PlaybackRgb16ToRgb8.AHelperModeIsOnlyTheFirstArgument"),
        QStringLiteral("PlaybackRgb16ToRgb8.TheHelperModeIsReadBeforeQtEditsTheArguments"))));
}
