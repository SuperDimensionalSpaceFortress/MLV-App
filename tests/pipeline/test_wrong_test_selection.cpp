// CONSOLE-RUNNER-EMPTY-SELECTION-FAILS-1: a test selection of pipeline_tests that selects nothing, or another number of tests than the
// caller expects, ends the run with a code of its own. A right one runs, and the summary line says how many tests it selected and how
// many of them it executed.
#include "../common/minitest.h"
#include "../common/selection_rows.h"

TEST(WrongTestSelection, EndsTheRunWithItsOwnCode)
{
    if (selection_rows::this_is_a_child()) SKIP_TEST("this run was started by this test");
    const QString known = QStringLiteral("BatchRunnerCli.AnOutputNamedLikeAReservedPartialIsRefused");
    const QString other = QStringLiteral("BatchRunnerCli.AStandInMarkHasABoundedSize");
    const QString skipped = QStringLiteral("WrongTestSelection.EndsTheRunWithItsOwnCode"); // this test, in a child
    const QString filter = QStringLiteral("--gtest_filter=");
    const QString expect = QStringLiteral("--expect-selected");
    QList<selection_rows::Row> rows = selection_rows::refused(known, other);
    rows << selection_rows::Row{ { filter + known, expect, QStringLiteral("1") }, 0,
                                 QStringLiteral(" skipped=0 failed=0 selected=1 executed=1") };
    rows << selection_rows::Row{ { filter + known + QLatin1Char(':') + other, expect + QStringLiteral("=2") }, 0,
                                 QStringLiteral(" skipped=0 failed=0 selected=2 executed=2") };
    rows << selection_rows::Row{ { filter + known + QLatin1Char(':') + skipped }, 0,
                                 QStringLiteral(" skipped=1 failed=0 selected=2 executed=1") };
    rows << selection_rows::Row{ { filter + known + QLatin1Char(':'), expect + QStringLiteral("=1") }, 0, // adversary 9d8d9422 A3
                                 QStringLiteral(" skipped=0 failed=0 selected=1 executed=1") };
    ASSERT_EQ(0, selection_rows::count_wrong(rows));
}
