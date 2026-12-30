#ifndef TESTS_COMMON_SELECTION_ROWS_H
#define TESTS_COMMON_SELECTION_ROWS_H

// CONSOLE-RUNNER-EMPTY-SELECTION-FAILS-1: rows that start the test program they are built into again, with a test selection. Shared by
// console_tests and pipeline_tests, so that one selection means the same in both.

#include "minitest.h"

#include <QCoreApplication>
#include <QList>
#include <QProcess>
#include <QProcessEnvironment>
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

// 1 in every child. The test that starts the rows skips itself there, so a selection that by mistake runs everything still ends.
const char kChildVariable[] = "MLVAPP_TEST_SELECTION_CHILD";
inline bool this_is_a_child() { return qgetenv(kChildVariable) == "1"; }

// Written out, not taken from minitest.h: callers outside these programs read the numbers.
const int kSelectedNoTest = 7;
const int kSelectedAnotherNumber = 8;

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
    rows << Row{ { filter + known, expect, QStringLiteral("2") }, kSelectedAnotherNumber,
                 QStringLiteral("[ERROR] --expect-selected 2, but 1 selected by the filter: ") + known };
    rows << Row{ { filter + both, expect + QStringLiteral("=3") }, kSelectedAnotherNumber,
                 QStringLiteral("[ERROR] --expect-selected 3, but 2 selected by the filter: ") + both };
    rows << Row{ { filter + known, expect, QStringLiteral("1"), expect, QStringLiteral("2") }, kSelectedAnotherNumber,
                 QStringLiteral("[ERROR] --expect-selected 2, but 1 selected by the filter: ") + known };
    const QString bad = QStringLiteral("[ERROR] --expect-selected needs a whole number above 0, not: ");
    for (const char * value : { "0", "-1", "1.0", "one" }) {
        rows << Row{ { filter + known, expect, QString::fromLatin1(value) }, kSelectedAnotherNumber, bad + QString::fromLatin1(value) };
    }
    rows << Row{ { filter + known, expect + QLatin1Char('=') }, kSelectedAnotherNumber, bad };
    rows << Row{ { filter + known, expect }, kSelectedAnotherNumber, bad + expect };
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
    // Adversary e962da8a A2, A3, A4: a filter that names nothing is refused also when a later one is good. The good one stands last, so
    // that a runner that does not refuse runs one test and not the whole program.
    for (const QString & bad_filter : QStringList{ QString(), QStringLiteral(":"), QStringLiteral("-"), QStringLiteral(":-NoSuchSuite.NoSuchTest"),
                                                   QStringLiteral("NoSuchSuite.*"), QStringLiteral("NoSuchSuite.A:NoSuchSuite.B") }) {
        rows << Row{ { filter + bad_filter, filter + known, expect + QStringLiteral("=1") }, kSelectedNoTest, none + bad_filter };
    }
    rows << Row{ { QStringLiteral("--gtest_filter"), QString(), filter + known }, kSelectedNoTest, none };
    // Adversary 17daabaf A2: the Qt application removes its own options from argv, and then 1 stood behind --expect-selected.
    const QString of_qt = QStringLiteral("-qmljsdebugger=port:3768");
    rows << Row{ { expect, of_qt, QStringLiteral("1"), filter + known }, kSelectedAnotherNumber, bad + of_qt };
    return rows;
}

// Runs every row and prints one line for each; returns how many ended in another way than the row says.
inline int count_wrong(const QList<Row> & rows)
{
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
        for (const QString & text : QString::fromLocal8Bit(child.readAll()).split(QLatin1Char('\n'))) {
            const QString line = text.endsWith(QLatin1Char('\r')) ? text.chopped(1) : text;
            const bool summary = line.startsWith(QStringLiteral("[SUMMARY] tests="));
            ran = ran || summary || line.startsWith(QStringLiteral("[PASS] "));
            said = said || (row.exitCode != 0 ? line == row.says : summary && line.endsWith(row.says));
        }
        const bool right = exit_code == row.exitCode && said && ran == (row.exitCode == 0);
        std::printf("[SELECTION-ROW] args=[%s]: exit=%d expected=%d said=%d ran=%d right=%d\n",
                    row.arguments.join(QLatin1Char(' ')).replace(QLatin1Char('\n'), QLatin1Char(' ')).toLocal8Bit().constData(), exit_code, row.exitCode, said ? 1 : 0, ran ? 1 : 0,
                    right ? 1 : 0);
        std::fflush(stdout);
        if (!right) ++wrong;
    }
    return wrong;
}

} // namespace selection_rows

#endif
