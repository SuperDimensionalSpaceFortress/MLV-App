// CI-SELF-HOSTED-CONSOLE-AND-CURSOR-ROWS-1: the receipt of a console_tests run (tests/common/run_receipt.h). Every row starts this
// program again, in the child mode --run-receipt-child of test_main.cpp, which puts three tests of its own in the place of the real
// ones and never takes the snapshot of the user's Playback settings.
#include "../common/minitest.h"
#include "../common/run_receipt.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QProcessEnvironment>
#include <QTemporaryDir>

#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <stdexcept>

#ifdef Q_OS_WIN
#include <windows.h>
#endif

// test_main.cpp
int end_of_suite(int failed, const std::string & hash_output_path, const QString & golden_input_path, run_receipt::Writer & receipt);

namespace {

std::string g_child_mode;

// Outside the code pages that a test host uses, so that a path which goes through one is lost.
const QString kReceiptName = QStringLiteral("receipt \u674e.txt");

// This process is gone, as when somebody ends it from outside: no handler, no destructor, no flush. On Windows _Exit() is not enough:
// the C runtime writes its buffers out when it is unloaded.
[[noreturn]] void end_without_warning(int code)
{
#ifdef Q_OS_WIN
    TerminateProcess(GetCurrentProcess(), static_cast<UINT>(code));
#endif
    std::_Exit(code);
}

void child_passes() { ASSERT_TRUE(true); }
void child_first()
{
#ifdef Q_OS_WIN
    if (g_child_mode == "record_refused") {
        // From here on the progress line cannot be written. The handle stays open: the lock goes with the process.
        const HANDLE file = CreateFileW(reinterpret_cast<const wchar_t *>(kReceiptName.utf16()), GENERIC_READ,
                                        FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
        ASSERT_TRUE(file != INVALID_HANDLE_VALUE);
        ASSERT_TRUE(LockFile(file, 0, 0, static_cast<DWORD>(run_receipt::kLineSize), 0) != 0);
    }
#endif
}
void child_second()
{
    if (g_child_mode == "fail" || g_child_mode == "golden_bad" || g_child_mode == "hash_bad") {
        ASSERT_EQ(1, 2);
    }
    if (g_child_mode == "exit") {
        std::exit(86); // as find_repo_root() does when it refuses
    }
    if (g_child_mode == "exit_zero") {
        std::exit(0);
    }
    if (g_child_mode == "killed" || g_child_mode == "record_refused") {
        std::cout << "a line without its end";
        end_without_warning(37);
    }
}

struct Ended
{
    int exit_code = -1;
    QString out;
    QString err;
    bool has_file = false;
    QByteArray text;
    QJsonObject progress;
    QJsonObject terminal;
};

QJsonObject line_of(const QByteArray & file, int line)
{
    const QList<QByteArray> lines = file.split('\n');
    return lines.size() > line + 1 ? QJsonDocument::fromJson(lines.at(line)).object() : QJsonObject();
}

// Runs this program with these arguments and a receipt of its own, in a folder of its own: without one nothing is started.
Ended run_child(const QStringList & arguments, const QByteArray & standard_input = QByteArray(), const QByteArray & already_there = QByteArray())
{
    QTemporaryDir folder;
    if (!folder.isValid()) {
        return Ended();
    }
    const QString path = QDir(folder.path()).filePath(kReceiptName);
    if (!already_there.isEmpty()) {
        QFile file(path);
        if (!file.open(QIODevice::WriteOnly) || file.write(already_there) != already_there.size()) {
            return Ended();
        }
    }
    QProcess child;
    QProcessEnvironment environment = QProcessEnvironment::systemEnvironment();
    environment.insert(QString::fromLatin1(run_receipt::kPathVariable), path);
    environment.insert(QString::fromLatin1(run_receipt::kIdVariable), QStringLiteral("row-7"));
    child.setProcessEnvironment(environment);
    child.setWorkingDirectory(folder.path());
    child.start(QCoreApplication::applicationFilePath(), arguments);
    Ended ended;
    if (!child.waitForStarted(30000)) {
        return ended;
    }
    child.write(standard_input);
    child.closeWriteChannel();
    if (!child.waitForFinished(120000)) {
        child.kill();
        child.waitForFinished();
        return ended;
    }
    ended.exit_code = child.exitCode();
    ended.out = QString::fromLocal8Bit(child.readAllStandardOutput());
    ended.err = QString::fromLocal8Bit(child.readAllStandardError());
    QFile file(path);
    ended.has_file = file.open(QIODevice::ReadOnly);
    ended.text = ended.has_file ? file.readAll() : QByteArray();
    ended.progress = line_of(ended.text, 0);
    ended.terminal = line_of(ended.text, 1);
    return ended;
}

Ended run_mode(const char * mode)
{
    return run_child({ QStringLiteral("--run-receipt-child"), QString::fromLatin1(mode) });
}

std::string text_of(const QJsonObject & record, const char * key)
{
    return record.value(QLatin1String(key)).toVariant().toString().toStdString();
}

} // namespace

// Called by main() for --run-receipt-child <mode>, after it took the receipt from the environment.
int run_receipt_child(const std::string & mode, run_receipt::Writer & receipt)
{
    g_child_mode = mode;
    minitest::registry() = { { "Row", "First", &child_first }, { "Row", "Second", &child_second }, { "Row", "Third", &child_passes } };
    std::cout << "RUN_RECEIPT_CHILD variables_left="
              << qEnvironmentVariableIsSet(run_receipt::kPathVariable) + qEnvironmentVariableIsSet(run_receipt::kIdVariable) << "\n";
    if (mode == "no_output") {
        // A stream that takes nothing: one that is open for reading.
#ifdef Q_OS_WIN
        const char * const nothing = "NUL";
#else
        const char * const nothing = "/dev/null";
#endif
        if (std::freopen(nothing, "r", stdout) == nullptr) {
            return 91;
        }
    }
    if (mode == "teardown") {
        qAddPostRoutine([]() { end_without_warning(38); }); // the process is gone while main() takes Qt down
    }
    const int failed = minitest::run_all();
    if (mode == "throw") {
        throw std::runtime_error("thrown \"behind\" the tests");
    }
    QString golden;
    std::string hashes;
    QTemporaryDir folder;
    if (!folder.isValid()) {
        return 90;
    }
    if (mode.compare(0, 7, "golden_") == 0 || mode == "hash_bad") {
        golden = QDir(folder.path()).filePath(QStringLiteral("golden.json"));
        QFile file(golden);
        if (!file.open(QIODevice::WriteOnly)) {
            return 90;
        }
        file.write(mode == "golden_ok" ? "{}" : "{\"a\":\"b\"}"); // this child recorded no artifact
    }
    if (mode == "hash_is_receipt") {
        hashes = kReceiptName.toStdString(); // run_child() starts this program in the folder of the receipt
    }
    if (mode == "hash_bad") {
        hashes = QDir(folder.path()).filePath(QStringLiteral("no-such-folder/hashes.json")).toStdString();
    }
    return end_of_suite(failed, hashes, golden, receipt);
}

// The reason and the exit code of every end that main() chooses, with the order between them: 2 before 3 before 1.
TEST(RunReceipt, EveryControlledEndHasItsReasonAndKeepsItsCode)
{
    struct Row { const char * mode; int exit_code; const char * reason; const char * failed; const char * first_failed; const char * golden; };
    const Row rows[] = {
        { "pass", 0, "success", "0", "", "not_reached" },
        { "golden_ok", 0, "success", "0", "", "matched" },
        { "fail", 1, "failed_tests", "1", "Row.Second", "not_reached" },
        { "golden_bad", 3, "golden_mismatch", "1", "Row.Second", "not_reached" },
        { "hash_bad", 2, "hash_output_error", "1", "Row.Second", "not_reached" },
        { "hash_is_receipt", 2, "hash_output_error", "0", "", "not_reached" },
    };
    int wrong = 0;
    for (const Row & row : rows) {
        const Ended ended = run_mode(row.mode);
        const bool right = ended.exit_code == row.exit_code && text_of(ended.terminal, "reason") == row.reason &&
            ended.terminal.value(QStringLiteral("exitCode")).toInt(-1) == row.exit_code && text_of(ended.terminal, "failed") == row.failed &&
            text_of(ended.terminal, "firstFailed") == row.first_failed && text_of(ended.terminal, "golden") == row.golden &&
            text_of(ended.terminal, "run") == "row-7" && text_of(ended.terminal, "entered") == "3" && text_of(ended.terminal, "skipped") == "0" &&
            ended.text.size() == static_cast<int>(2 * run_receipt::kLineSize) &&
            text_of(ended.progress, "test") == "Row.Third" && text_of(ended.progress, "phase") == "teardown" &&
            ended.terminal.value(QStringLiteral("outputTaken")).toBool() &&
            ended.out.contains(QStringLiteral("[TERMINAL] reason=%1 exit=%2 ").arg(QLatin1String(row.reason)).arg(row.exit_code)) &&
            ended.out.contains(QStringLiteral("variables_left=0")) &&
            ended.err.contains(QStringLiteral("[FAIL] Row.Second")) == (row.failed[0] == '1');
        std::cout << "[RUN-RECEIPT] mode=" << row.mode << " exit=" << ended.exit_code << " reason=" << text_of(ended.terminal, "reason")
                  << " right=" << right << "\n";
        if (!right) ++wrong;
    }
    ASSERT_EQ(0, wrong);
}

// An end that main() does not choose: the last entered test stays on record, and no code is claimed.
TEST(RunReceipt, AnEndBelowMainIsNotASuccess)
{
    for (const auto & row : { std::make_pair("exit", 86), std::make_pair("exit_zero", 0) }) {
        const Ended ended = run_mode(row.first);
        ASSERT_EQ(row.second, ended.exit_code);
        ASSERT_EQ(std::string("exit_called"), text_of(ended.terminal, "reason"));
        ASSERT_TRUE(ended.terminal.value(QStringLiteral("exitCode")).isNull());
        ASSERT_EQ(std::string("Row.Second"), text_of(ended.progress, "test"));
        ASSERT_EQ(std::string("test"), text_of(ended.terminal, "phase"));
    }
    const Ended thrown = run_mode("throw");
    ASSERT_NE(0, thrown.exit_code);
    ASSERT_EQ(std::string("unexpected_exception"), text_of(thrown.terminal, "reason"));
    ASSERT_EQ(std::string("thrown \"behind\" the tests"), text_of(thrown.terminal, "detail"));
}

// The process is gone in the middle of a line: no terminal record, and what was printed before the last test was entered is out.
TEST(RunReceipt, AnEndWithoutWarningLeavesTheLastEnteredTest)
{
    const Ended ended = run_mode("killed");
    ASSERT_EQ(37, ended.exit_code);
    ASSERT_TRUE(ended.has_file);
    ASSERT_TRUE(ended.terminal.isEmpty());
    ASSERT_EQ(std::string("Row.Second"), text_of(ended.progress, "test"));
    ASSERT_EQ(std::string("test"), text_of(ended.progress, "phase"));
    ASSERT_EQ(std::string("2"), text_of(ended.progress, "entered"));
    ASSERT_TRUE(ended.out.contains(QStringLiteral("[PASS] Row.First")));
    ASSERT_FALSE(ended.out.contains(QStringLiteral("a line without its end"))); // what this test printed itself was not taken
    ASSERT_FALSE(ended.out.contains(QStringLiteral("[TERMINAL]")));
}

// A file that is already there is somebody's: the golden, a hash file, the receipt of an older run. It is not touched.
TEST(RunReceipt, AnExistingFileIsNeverWritten)
{
    const Ended ended = run_child({ QStringLiteral("--run-receipt-child"), QStringLiteral("pass") }, QByteArray(), "{\"a\":\"b\"}");
    ASSERT_EQ(0, ended.exit_code);
    ASSERT_EQ(std::string("{\"a\":\"b\"}"), ended.text.toStdString());
    ASSERT_TRUE(ended.err.startsWith(QStringLiteral("[ERROR] the run receipt is not a new file")));
    ASSERT_TRUE(ended.out.contains(QStringLiteral("variables_left=0")));
}

#ifdef Q_OS_WIN
// The line of Row.Second cannot be written: the file must not go on naming Row.First as the last test.
TEST(RunReceipt, ALineThatCannotBeWrittenLeavesNoOlderTest)
{
    const Ended ended = run_mode("record_refused");
    ASSERT_EQ(37, ended.exit_code);
    ASSERT_TRUE(ended.has_file);
    ASSERT_EQ(std::string(), ended.text.toStdString());
    ASSERT_TRUE(ended.err.contains(QStringLiteral("[ERROR] the run receipt ends at test 2")));
}
#endif

// Nothing is called a success before Qt is down: gone in between, the run has no terminal record.
TEST(RunReceipt, AnEndDuringTheTeardownIsNotASuccess)
{
    const Ended ended = run_mode("teardown");
    ASSERT_EQ(38, ended.exit_code);
    ASSERT_TRUE(ended.has_file);
    ASSERT_TRUE(ended.terminal.isEmpty());
    ASSERT_EQ(std::string("teardown"), text_of(ended.progress, "phase"));
}

// Standard output takes nothing: the receipt still says how the run ended, and that its output is not complete.
TEST(RunReceipt, TheReceiptOutlivesAClosedOutput)
{
    const Ended ended = run_mode("no_output");
    ASSERT_EQ(0, ended.exit_code);
    ASSERT_EQ(std::string("success"), text_of(ended.terminal, "reason"));
    ASSERT_TRUE(ended.terminal.value(QStringLiteral("outputTaken")).isBool());
    ASSERT_FALSE(ended.terminal.value(QStringLiteral("outputTaken")).toBool());
    ASSERT_FALSE(ended.out.contains(QStringLiteral("[TERMINAL]")));
}

// The real main(): a refused selection keeps its code and its one line, and says so in the receipt.
TEST(RunReceipt, ARefusedSelectionKeepsItsCodeAndItsLine)
{
    const QString known = QStringLiteral("--gtest_filter=PlaybackRgb16ToRgb8.AHelperModeIsOnlyTheFirstArgument");
    const Ended none = run_child({ QStringLiteral("--gtest_filter=NoSuchSuite.NoSuchTest"), QStringLiteral("--check-golden") });
    ASSERT_EQ(7, none.exit_code);
    ASSERT_EQ(std::string("[ERROR] filter selected no test: NoSuchSuite.NoSuchTest"), none.err.trimmed().toStdString());
    ASSERT_EQ(std::string("selection_refused"), text_of(none.terminal, "reason"));
    ASSERT_EQ(std::string("0"), text_of(none.terminal, "entered"));
    const Ended other = run_child({ known, QStringLiteral("--expect-selected=2") });
    ASSERT_EQ(8, other.exit_code);
    ASSERT_EQ(std::string("selection_refused"), text_of(other.terminal, "reason"));
    ASSERT_EQ(std::string("8"), text_of(other.terminal, "exitCode"));
}

// A helper of the tests that gets the variables all the same writes no receipt, and its output is what it was.
TEST(RunReceipt, AHelperWritesNoReceipt)
{
    const Ended helper = run_child({ QStringLiteral("--pipeline-match-helper") }, "PIPELINE-DATA\n");
    ASSERT_EQ(0, helper.exit_code);
    ASSERT_FALSE(helper.has_file);
    ASSERT_EQ(std::string(), helper.out.toStdString());
    ASSERT_EQ(std::string("PIPELINE-DATA-VERIFIED"), helper.err.trimmed().toStdString());
}

// While a real run keeps a receipt, no child of a test can find it.
TEST(RunReceipt, TheVariablesAreGoneWhileTestsRun)
{
    ASSERT_FALSE(qEnvironmentVariableIsSet(run_receipt::kPathVariable));
    ASSERT_FALSE(QProcessEnvironment::systemEnvironment().contains(QString::fromLatin1(run_receipt::kPathVariable)));
}
