// CONSOLE-RUNNER-EMPTY-SELECTION-FAILS-1: a test selection of pipeline_tests that selects nothing, or another number of tests than the
// caller expects, ends the run with a code of its own. A right one runs, and the summary line says how many tests it selected and how
// many of them it executed.
#include "../common/minitest.h"
#include "../common/selection_rows.h"

// A skipped test for the row that counts one. It checks nothing by itself.
TEST(SelectionRowsChild, HasOneTestThatSkipsItself)
{
    if (qEnvironmentVariableIsSet(selection_rows::kChildVariable)) SKIP_TEST("this run was started by the rows");
}

TEST(WrongTestSelection, EndsTheRunWithItsOwnCode)
{
    const QString known = QStringLiteral("BatchRunnerCli.AnOutputNamedLikeAReservedPartialIsRefused");
    const QString other = QStringLiteral("BatchRunnerCli.AStandInMarkHasABoundedSize");
    const QString skipped = QStringLiteral("SelectionRowsChild.HasOneTestThatSkipsItself");
    const QString filter = QStringLiteral("--gtest_filter=");
    const QString expect = QStringLiteral("--expect-selected");
    QList<selection_rows::Row> rows = selection_rows::refused(known, other);
    rows << selection_rows::Row{ { filter + known, expect + QStringLiteral("=1") }, 0,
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
    // Adversary 17daabaf A1: so does one that names no test of this program, also when a later one is good, and a bad number ends with 8.
    narrowed << selection_rows::Row{ { filter + QStringLiteral("NoSuchSuite.*") }, selection_rows::kSelectedNoTest,
                                     QStringLiteral("[ERROR] filter selected no test: NoSuchSuite.*") };
    narrowed << selection_rows::Row{ { filter + QLatin1Char(':'), filter + other }, selection_rows::kSelectedNoTest,
                                     QStringLiteral("[ERROR] filter selected no test: :") };
    narrowed << selection_rows::Row{ { filter + other, expect + QStringLiteral("=0") }, selection_rows::kSelectedAnotherNumber,
                                     selection_rows::wrong_number(QStringLiteral("0")) };
    for (const QStringList & apart : { QStringList{ filter + other }, QStringList{ filter + other, expect + QStringLiteral("=1") } }) {
        narrowed << selection_rows::Row{ apart, 6, QStringLiteral("[ERROR] The narrowed run selected no test") };
    }
    // The [NARROWED] line repeats the mark, so the mark holds a line end too (adversary 24fb9442 A1).
    const QString mark = QStringLiteral("48x40@25:%1/%2:NoSuchSuite.A\x0b[SUMMARY] tests=1").arg(QString::number(QCoreApplication::applicationPid()), known);
    qputenv("MLVAPP_TEST_ENCODER_STANDIN", mark.toLatin1());
    const int wrong = selection_rows::count_wrong(narrowed);
    qunsetenv("MLVAPP_TEST_ENCODER_STANDIN");
    ASSERT_EQ(0, wrong);
}

// The run of adversary 2c67c72d A1: the title of a window is no filter, so the first filter counts, as before this card.
TEST(SelectionWithAnOptionOfQt, IsReadAfterQtTookIt)
{
    const QString known = QStringLiteral("BatchRunnerCli.AnOutputNamedLikeAReservedPartialIsRefused");
    const QString other = QStringLiteral("BatchRunnerCli.AStandInMarkHasABoundedSize");
    const QString filter = QStringLiteral("--gtest_filter=");
    QList<selection_rows::Row> rows = selection_rows::refused_with_an_option_of_qt(known);
    rows << selection_rows::Row{ { filter + known + QLatin1Char(':') + other, QStringLiteral("-qwindowtitle"), filter + other,
                                   QStringLiteral("--expect-selected=2") }, 0,
                                 QStringLiteral(" skipped=0 failed=0 selected=2 executed=2") };
    ASSERT_EQ(0, selection_rows::count_wrong(rows));
}
