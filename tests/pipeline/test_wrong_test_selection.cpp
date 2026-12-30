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

    // Adversary 553f0e36 A1: the same in a run that its parent test narrowed to known (the mark of test_batch_runner_cli.cpp). A filter
    // that names nothing ends with 7 there too; 6 says that the filter and the mark share no test.
    QList<selection_rows::Row> narrowed;
    for (const QString & nothing : QStringList{ QString(), QStringLiteral(":"), QStringLiteral("-"), QStringLiteral(":-NoSuchSuite.NoSuchTest") }) {
        narrowed << selection_rows::Row{ { filter + nothing }, selection_rows::kSelectedNoTest,
                                         QStringLiteral("[ERROR] filter selected no test: ") + nothing };
    }
    narrowed << selection_rows::Row{ { filter + other }, 6, QStringLiteral("[ERROR] The narrowed run selected no test") };
    const QString mark = QStringLiteral("48x40@25:%1/%2").arg(QString::number(QCoreApplication::applicationPid()), known);
    qputenv("MLVAPP_TEST_ENCODER_STANDIN", mark.toLatin1());
    const int wrong = selection_rows::count_wrong(narrowed);
    qunsetenv("MLVAPP_TEST_ENCODER_STANDIN");
    ASSERT_EQ(0, wrong);
}
