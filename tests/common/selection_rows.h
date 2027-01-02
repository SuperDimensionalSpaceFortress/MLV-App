#ifndef TESTS_COMMON_SELECTION_ROWS_H
#define TESTS_COMMON_SELECTION_ROWS_H

// CONSOLE-RUNNER-EMPTY-SELECTION-FAILS-1: rows that start the test program they are built into again, with a test selection. Shared by
// console_tests and pipeline_tests, so that one selection means the same in both.

#include "minitest.h"

#include <QCoreApplication>
#include <QList>
#include <QProcess>
#include <QProcessEnvironment>
#include <QRegularExpression>
#include <QString>
#include <QStringList>

#include <cstdio>

namespace selection_rows {

struct Row
{
    QStringList arguments;
    int exitCode;
    QString says; // a refused run (exitCode not 0): the whole error line; else the end of the summary line
};

// Set in every child. A child starts no rows, so a selection that by mistake runs everything still ends. A test that has rows to run
// fails there and does not skip itself: with the variable left in a shell it is red, not green without a row.
const char kChildVariable[] = "MLVAPP_TEST_SELECTION_CHILD";

// Written out, not taken from minitest.h: callers outside these programs read the numbers.
const int kSelectedNoTest = 7;
const int kSelectedAnotherNumber = 8;

// The lines of a text as str.splitlines() of Python makes them, the reader with the most line ends that the tools use.
inline QStringList lines_of(const QString & text)
{
    static const QRegularExpression line_end(QStringLiteral("\\r\\n|[\\n\\r\\x0b\\x0c\\x1c-\\x1e\\x{85}\\x{2028}\\x{2029}]"));
    QStringList lines = text.split(line_end);
    if (lines.last().isEmpty()) lines.removeLast();
    return lines;
}

// The line that refuses an --expect-selected with this value; one without = is its own value.
inline QString wrong_number(const QString & value)
{
    return QStringLiteral("[ERROR] write --expect-selected=<number>, a whole number above 0, not: ") + value;
}

// Selections that have to be refused before any test runs. known and other: two tests of this program, quick ones, because a runner
// that does not refuse runs them.
inline QList<Row> refused(const QString & known, const QString & other)
{
    const QString filter = QStringLiteral("--gtest_filter=");
    const QString expect = QStringLiteral("--expect-selected");
    const QString both = known + QLatin1Char(':') + other;
    QList<Row> rows;
    for (const QString & none : QStringList{ QStringLiteral("NoSuchSuite.NoSuchTest"), QStringLiteral("NoSuchSuite.*"),
                                             QStringLiteral("NoSuchSuite.A:NoSuchSuite.B"), known + QLatin1Char(',') + other,
                                             known + QLatin1Char('-') + known, known.toLower() }) {
        rows << Row{ { filter + none }, kSelectedNoTest, QStringLiteral("[ERROR] filter selected no test: ") + none };
    }
    rows << Row{ { QStringLiteral("--gtest_filter"), QStringLiteral("NoSuchSuite.NoSuchTest") }, kSelectedNoTest,
                 QStringLiteral("[ERROR] filter selected no test: NoSuchSuite.NoSuchTest") };
    rows << Row{ { filter + known, expect + QStringLiteral("=2") }, kSelectedAnotherNumber,
                 QStringLiteral("[ERROR] --expect-selected 2, but 1 selected by the filter: ") + known };
    rows << Row{ { filter + both, expect + QStringLiteral("=3") }, kSelectedAnotherNumber,
                 QStringLiteral("[ERROR] --expect-selected 3, but 2 selected by the filter: ") + both };
    rows << Row{ { filter + known, expect + QStringLiteral("=1"), expect + QStringLiteral("=2") }, kSelectedAnotherNumber,
                 QStringLiteral("[ERROR] --expect-selected 2, but 1 selected by the filter: ") + known };
    for (const QString & value : QStringList{ QStringLiteral("0"), QStringLiteral("-1"), QStringLiteral("1.0"), QStringLiteral("one"), QString() }) {
        rows << Row{ { filter + known, expect + QLatin1Char('=') + value }, kSelectedAnotherNumber, wrong_number(value) };
    }
    // The number stands behind the = only, also when the next word is the right one.
    rows << Row{ { filter + known, expect }, kSelectedAnotherNumber, wrong_number(expect) };
    rows << Row{ { filter + known, expect, QStringLiteral("1") }, kSelectedAnotherNumber, wrong_number(expect) };
    // Adversary 9d8d9422 A1, A2: a filter option without its filter takes the next option; a later filter must not hide that.
    const QString none = QStringLiteral("[ERROR] filter selected no test: ");
    rows << Row{ { QStringLiteral("--gtest_filter"), expect + QStringLiteral("=2"), filter + known }, kSelectedNoTest,
                 none + expect + QStringLiteral("=2") };
    rows << Row{ { filter + known, QStringLiteral("--gtest_filter") }, kSelectedNoTest, none + QStringLiteral("--gtest_filter") };
    // A3: an empty place in the list is no name. A list of no name selects nothing.
    rows << Row{ { filter + known + QLatin1Char(':'), expect + QStringLiteral("=2") }, kSelectedAnotherNumber,
                 QStringLiteral("[ERROR] --expect-selected 2, but 1 selected by the filter: ") + known + QLatin1Char(':') };
    rows << Row{ { filter + QLatin1Char(':') }, kSelectedNoTest, none + QLatin1Char(':') };
    // A4: a line break in the filter must not make a second line, here one that reads like a summary.
    rows << Row{ { filter + QStringLiteral("NoSuchSuite.A\n[SUMMARY] tests=1") }, kSelectedNoTest,
                 none + QStringLiteral("NoSuchSuite.A [SUMMARY] tests=1") };
    // Adversary 24fb9442 A1: nor must any other byte that a reader takes for a line end, or a terminal for a command. ASCII only here,
    // because Windows hands other characters to the child in its code page; the UTF-8 ones are in the table of console_tests.
    for (const char byte : { '\x0b', '\x0c', '\x0d', '\x1c', '\x1d', '\x1e', '\x1b', '\x7f' }) {
        rows << Row{ { filter + QStringLiteral("NoSuchSuite.A") + QLatin1Char(byte) + QStringLiteral("[SUMMARY] tests=1") }, kSelectedNoTest,
                     none + QStringLiteral("NoSuchSuite.A [SUMMARY] tests=1") };
    }
    // The same for the other two lines that repeat what the caller wrote. In pipeline_tests [RECEIVED-FILTER] repeats the filter too.
    rows << Row{ { filter + known, expect + QStringLiteral("=1\x0b[SUMMARY] tests=1") }, kSelectedAnotherNumber,
                 wrong_number(QStringLiteral("1 [SUMMARY] tests=1")) };
    rows << Row{ { filter + known + QStringLiteral(":NoSuchSuite.A\x0b[SUMMARY] tests=1"), expect + QStringLiteral("=2") }, kSelectedAnotherNumber,
                 QStringLiteral("[ERROR] --expect-selected 2, but 1 selected by the filter: ") + known + QStringLiteral(":NoSuchSuite.A [SUMMARY] tests=1") };
    // Adversary e962da8a A2, A3, A4: a filter that names nothing is refused also when a later one is good. The good one stands last, so
    // that a runner that does not refuse runs one test and not the whole program.
    for (const QString & bad_filter : QStringList{ QString(), QStringLiteral(":"), QStringLiteral("-"), QStringLiteral(":-NoSuchSuite.NoSuchTest"),
                                                   QStringLiteral("NoSuchSuite.*"), QStringLiteral("NoSuchSuite.A:NoSuchSuite.B") }) {
        rows << Row{ { filter + bad_filter, filter + known, expect + QStringLiteral("=1") }, kSelectedNoTest, none + bad_filter };
    }
    rows << Row{ { QStringLiteral("--gtest_filter"), QString(), filter + known }, kSelectedNoTest, none };
    // The value of another option is no selection.
    rows << Row{ { QStringLiteral("--hash-output"), filter + QStringLiteral("NoSuchSuite.A"), filter + known, expect + QStringLiteral("=2") },
                 kSelectedAnotherNumber, QStringLiteral("[ERROR] --expect-selected 2, but 1 selected by the filter: ") + known };
    return rows;
}

// Refused too. The Qt application takes its own options out of argv, some with the word behind them, before the selection is read.
inline QList<Row> refused_with_an_option_of_qt(const QString & known)
{
    const QString filter = QStringLiteral("--gtest_filter=");
    const QString expect = QStringLiteral("--expect-selected");
    return {
        // Adversary 2c67c72d A1: the second filter belongs to the option of Qt; exit 7 says that it was read as a filter.
        Row{ { filter + known, QStringLiteral("-qmljsdebugger"), filter + QStringLiteral("NoSuchSuite.*"), expect + QStringLiteral("=2") },
             kSelectedAnotherNumber, QStringLiteral("[ERROR] --expect-selected 2, but 1 selected by the filter: ") + known },
        // Adversary 17daabaf A2: without the option of Qt, 1 stands behind --expect-selected.
        Row{ { expect, QStringLiteral("-qmljsdebugger=port:3768"), QStringLiteral("1"), filter + known }, kSelectedAnotherNumber,
             wrong_number(expect) },
    };
}

// Runs every row and prints one line for each; returns how many ended in another way than the row says.
inline int count_wrong(const QList<Row> & rows)
{
    if (qEnvironmentVariableIsSet(kChildVariable)) {
        minitest::fail(__FILE__, __LINE__, "the rows can start", std::string(kChildVariable) + " is set, as in a child of the rows");
    }
    int wrong = 0;
    for (const Row & row : rows) {
        QProcess child;
        QProcessEnvironment environment = QProcessEnvironment::systemEnvironment();
        environment.insert(QString::fromLatin1(kChildVariable), QStringLiteral("1"));
        environment.insert(QStringLiteral("MLVAPP_CRASH_FORENSICS_AUTOINSTALL"), QStringLiteral("0"));
        child.setProcessEnvironment(environment);
        child.setProcessChannelMode(QProcess::MergedChannels);
        child.setStandardInputFile(QProcess::nullDevice());
        child.start(QCoreApplication::applicationFilePath(), row.arguments);
        const bool finished = child.waitForFinished(120000);
        if (!finished) {
            child.kill();
            child.waitForFinished();
        }
        const int exit_code = finished && child.exitStatus() == QProcess::NormalExit ? child.exitCode() : -1;
        bool said = false;
        bool ran = false;
        for (const QString & line : lines_of(QString::fromLocal8Bit(child.readAll()))) {
            const bool summary = line.startsWith(QStringLiteral("[SUMMARY] tests="));
            ran = ran || summary || line.startsWith(QStringLiteral("[PASS] "));
            said = said || (row.exitCode != 0 ? line == row.says : summary && line.endsWith(row.says));
        }
        const bool right = exit_code == row.exitCode && said && ran == (row.exitCode == 0);
        std::printf("[SELECTION-ROW] args=[%s]: exit=%d expected=%d said=%d ran=%d right=%d\n",
                    minitest::in_one_line(row.arguments.join(QLatin1Char(' ')).toStdString()).c_str(), exit_code, row.exitCode, said ? 1 : 0,
                    ran ? 1 : 0, right ? 1 : 0);
        std::fflush(stdout);
        if (!right) ++wrong;
    }
    return wrong;
}

} // namespace selection_rows

#endif
