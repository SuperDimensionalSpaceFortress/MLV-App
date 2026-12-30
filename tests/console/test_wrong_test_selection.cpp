// CONSOLE-RUNNER-EMPTY-SELECTION-FAILS-1: a test selection of console_tests that selects nothing, or another number of tests than the
// caller expects, ends the run with a code of its own.
#include "../common/minitest.h"
#include "../common/repo_paths.h"
#include "../common/selection_rows.h"

#include <QFile>
#include <QRegularExpression>

namespace {

// How a run with these arguments ends, by the calls main() makes, in a program that holds A.One, A.Two and B.Two.
struct Outcome {
    int exit_code;
    std::string runs; // the names of the tests that run, each with a space behind it
    std::string says; // on stderr
};

// Puts three tests in the place of this program's own while it lives. A swap keeps the loop of run_all() over the registry valid.
struct ThreeTests {
    std::vector<minitest::TestCase> tests{ { "A", "One", nullptr }, { "A", "Two", nullptr }, { "B", "Two", nullptr } };
    std::string filter;
    ThreeTests() { swap(); }
    ~ThreeTests() { swap(); }
    void swap()
    {
        minitest::registry().swap(tests);
        minitest::active_filter().swap(filter);
    }
};

Outcome outcome_of(const std::vector<std::string> & arguments)
{
    std::vector<const char *> argv{ "program" };
    for (const std::string & argument : arguments) argv.push_back(argument.c_str());
    const int argc = static_cast<int>(argv.size());

    const ThreeTests three;
    minitest::SelectionOptions selection;
    for (int index = 1; index < argc; ++index) minitest::take_selection_option(argc, argv.data(), &index, &selection);
    minitest::apply_filter(selection.filter());
    std::ostringstream said; // not the real stderr: the line must not stand in the log of a green suite
    std::streambuf * const real = std::cerr.rdbuf(said.rdbuf());
    const int exit_code = minitest::check_selection(selection);
    std::cerr.rdbuf(real);

    std::string runs;
    for (const minitest::TestCase & test : minitest::registry()) {
        if (exit_code == 0 && minitest::is_selected(test)) runs += std::string(test.suite) + "." + test.name + " ";
    }
    return { exit_code, runs, said.str() };
}

} // namespace

// Refused selections only: a run of console_tests that is not refused takes a snapshot of the user's Playback settings and writes it
// back (PlaybackSettingsSnapshot in test_main.cpp).
TEST(WrongTestSelection, EndsTheRunWithItsOwnCode)
{
    if (selection_rows::this_is_a_child()) SKIP_TEST("this run was started by this test");
    ASSERT_EQ(0, selection_rows::count_wrong(selection_rows::refused(
        QStringLiteral("PlaybackRgb16ToRgb8.AHelperModeIsOnlyTheFirstArgument"),
        QStringLiteral("PlaybackRgb16ToRgb8.TheHelperModeIsReadBeforeQtEditsTheArguments"))));
}

TEST(SelectionWithAnOptionOfQt, IsReadAfterQtTookIt)
{
    if (selection_rows::this_is_a_child()) SKIP_TEST("this run was started by a test");
    ASSERT_EQ(0, selection_rows::count_wrong(selection_rows::refused_with_an_option_of_qt(
        QStringLiteral("PlaybackRgb16ToRgb8.AHelperModeIsOnlyTheFirstArgument"))));
}

// Adversary 697df81e A2: the variable of the children, set by hand, must not make the tests above skip themselves and end with 0.
TEST(SelectionRowsChild, IsOnlyAProcessThatTheRowsStarted)
{
    const char * const variable = selection_rows::kChildVariable;
    const bool was_set = qEnvironmentVariableIsSet(variable);
    const QByteArray before = qgetenv(variable);
    int wrong = 0;
    for (const QByteArray & by_hand : { QByteArray("1"), QByteArray("0"), QByteArray(""), QByteArray("yes"),
                                        QByteArray::number(QCoreApplication::applicationPid()) }) {
        qputenv(variable, by_hand);
        if (selection_rows::this_is_a_child()) ++wrong;
    }
    qputenv(variable, QByteArray::number(parentProcessId())); // what a child of the rows finds
    if (!selection_rows::this_is_a_child()) ++wrong;
    if (was_set) qputenv(variable, before); else qunsetenv(variable);
    ASSERT_EQ(0, wrong);
}

// What makes the children above harmless. Source text only: no settings store is opened here.
TEST(WrongTestSelection, IsRefusedBeforeThePlaybackSettingsSnapshot)
{
    QFile file(repo_file_path(QStringLiteral("tests/console/test_main.cpp")));
    ASSERT_TRUE(file.open(QIODevice::ReadOnly | QIODevice::Text));
    const QString source = QString::fromUtf8(file.readAll());
    const auto check = source.indexOf(QStringLiteral("const int selection_exit = minitest::check_selection("));
    const auto leave = source.indexOf(QStringLiteral("return selection_exit;"), check);
    const auto snapshot = source.indexOf(QStringLiteral("PlaybackSettingsSnapshot playback_settings_snapshot;"));
    ASSERT_TRUE(check > 0 && check < leave && leave < snapshot);
    // Nor any other object of that class, one without a name included (adversary 9d8d9422 A6).
    const auto start = source.indexOf(QStringLiteral("int main("));
    ASSERT_TRUE(start > 0 && start < check);
    const QString before = source.mid(start, leave - start).remove(QStringLiteral("PlaybackSettingsSnapshot::constructed()"));
    ASSERT_FALSE(before.contains(QStringLiteral("PlaybackSettingsSnapshot")));
}

// The reading both programs use: for each command line the tests that run and the exit code. 7: a filter selects no test. 8: another
// number of tests than expected.
TEST(WrongTestSelection, AFilterIsAListWithExclusions)
{
    const std::string f = "--gtest_filter=";
    const std::string all = "A.One A.Two B.Two ";
    struct Row { std::vector<std::string> arguments; int exit_code; std::string runs; };
    const std::vector<Row> rows = {
        { {}, 0, all },
        // One filter.
        { { f + "A.One" }, 0, "A.One " },
        { { "--gtest_filter", "A.One" }, 0, "A.One " },
        { { f + "A.One:B.Two" }, 0, "A.One B.Two " },
        { { f + "B.Two:A.One:A.One" }, 0, "A.One B.Two " },
        { { f + "A.*" }, 0, "A.One A.Two " },
        { { f + "A.*:B.Two" }, 0, all },
        { { f + "A_*" }, 0, "A.One A.Two " },
        { { f + "*" }, 0, all },
        // A name that does not exist: alone it is refused, beside one that does it adds nothing. The number shows that it is missing.
        { { f + "No.Such" }, 7, "" },
        { { f + "No.*" }, 7, "" },
        { { f + "A.One:No.Such" }, 0, "A.One " },
        { { f + "No.Such:A.One" }, 0, "A.One " },
        { { f + "A.One:No.Such", "--expect-selected=2" }, 8, "" },
        { { f + "A" }, 7, "" },
        { { f + "a.one" }, 7, "" },
        { { f + "*.Two" }, 7, "" }, // a star counts at the end only
        { { f + "A.One,B.Two" }, 7, "" },
        // No value.
        { { f }, 7, "" },
        { { "--gtest_filter", "" }, 7, "" },
        { { "--gtest_filter" }, 7, "" },
        { { "--gtest_filter", "--expect-selected=3" }, 7, "" },
        { { "--gtest_filter", "--check-golden" }, 7, "" },
        // Only a colon; an empty place beside a name is no name.
        { { f + ":" }, 7, "" },
        { { f + "::" }, 7, "" },
        { { f + "A.One:" }, 0, "A.One " },
        { { f + ":A.One" }, 0, "A.One " },
        // A dash: only a filter that starts with it and leaves something out means every other test.
        { { f + "-" }, 7, "" },
        { { f + "-:" }, 7, "" },
        { { f + "-A.Two" }, 0, "A.One B.Two " },
        { { f + "-No.Such" }, 0, all },
        { { f + "-*" }, 7, "" },
        { { f + "A.*-" }, 0, "A.One A.Two " },
        { { f + "A.*-A.Two" }, 0, "A.One " },
        { { f + "A.*:-A.Two" }, 0, "A.One " },
        { { f + "A.*-A.One:A.Two" }, 7, "" },
        { { f + "A.*-A.One-A.Two" }, 0, "A.One A.Two " }, // a second dash is a part of the name that is left out
        // A dash after an empty list.
        { { f + ":-" }, 7, "" },
        { { f + ":-A.Two" }, 7, "" },
        { { f + ":-No.Such" }, 7, "" },
        { { f + "::-No.Such" }, 7, "" },
        // A space is a part of a name.
        { { f + " " }, 7, "" },
        { { f + " A.One" }, 7, "" },
        { { f + "A.One " }, 7, "" },
        { { f + "A.One B.Two" }, 7, "" },
        { { f + "A.One: B.Two" }, 0, "A.One " },
        { { f + " -A.Two" }, 7, "" },
        // Two filters: the last one counts, and each has to select a test.
        { { f + "A.One", f + "B.Two" }, 0, "B.Two " },
        { { f + "A.One:A.Two", f + "B.Two" }, 0, "B.Two " },
        { { f + "B.Two", f + "A.One:A.Two" }, 0, "A.One A.Two " },
        { { f, f + "B.Two" }, 7, "" },
        { { f + "B.Two", f }, 7, "" },
        { { f + "B.Two", "--gtest_filter" }, 7, "" },
        { { f + ":", f + "B.Two" }, 7, "" },
        { { f + "No.Such", f + "B.Two" }, 7, "" },
        { { f + "No.Such", f + "A.One:B.Two" }, 7, "" },
        { { f + "A.One:B.Two", f + "No.Such" }, 7, "" },
        { { f + ":-No.Such", f + "B.Two" }, 7, "" },
        // The expected number.
        { { f + "A.*", "--expect-selected=2" }, 0, "A.One A.Two " },
        { { f + "A.*", "--expect-selected=1" }, 8, "" },
        { { f + "A.*", "--expect-selected", "2" }, 8, "" }, // the number stands behind the = only
        { { "--expect-selected", f + "A.One" }, 8, "" },
        { { "--expect-selected=3" }, 0, all },
        { { "--expect-selected=2" }, 8, "" },
        { { f, "--expect-selected=3" }, 7, "" },
        { { f + "A.One", "--expect-selected=0" }, 8, "" },
    };
    int wrong = 0;
    for (const Row & row : rows) {
        const Outcome outcome = outcome_of(row.arguments);
        // One line when the run is refused, no line when it is not.
        const auto lines = std::count(outcome.says.begin(), outcome.says.end(), '\n');
        if (outcome.exit_code == row.exit_code && outcome.runs == row.runs && lines == (row.exit_code == 0 ? 0 : 1)) continue;
        ++wrong;
        std::cout << "[SELECTION-TABLE] args=[";
        for (const std::string & argument : row.arguments) std::cout << argument << "|";
        std::cout << "] exit=" << outcome.exit_code << " expected=" << row.exit_code << " runs=[" << outcome.runs << "] expected=["
                  << row.runs << "] lines=" << lines << "\n";
    }
    ASSERT_EQ(0, wrong);
    ASSERT_EQ(std::string("[ERROR] filter selected no test: :\n"), outcome_of({ f + ":", f + "No.Such", f + "B.Two" }).says);
}

TEST(WrongTestSelection, AnExpectedNumberIsAWholeNumberAboveZero)
{
    ASSERT_EQ(1, minitest::parse_expected_selected("1"));
    ASSERT_EQ(7, minitest::parse_expected_selected("007"));
    ASSERT_EQ(999999999, minitest::parse_expected_selected("999999999"));
    for (const char * value : { "", "0", "000", "-1", "+1", " 1", "1 ", "1.0", "1e1", "0x1", "one", "1000000000", "99999999999999999999" }) {
        ASSERT_EQ(0, minitest::parse_expected_selected(value));
    }
}

// A missing filter makes the next option the filter; as a list with exclusions it would select every test.
TEST(WrongTestSelection, AnOptionIsNoFilter)
{
    const Outcome outcome = outcome_of({ "--gtest_filter", "--expect-selected", "--gtest_filter=*" });
    ASSERT_EQ(minitest::kSelectedNoTestExitCode, outcome.exit_code);
    ASSERT_EQ(std::string("[ERROR] filter selected no test: --expect-selected\n"), outcome.says);
}

// Every filter of up to five of these pieces, read a second way: one regular expression says which filters name a test, one says which
// leave it out, and one says which filters mean every other test.
TEST(TestSelectionReading, GeneratedFiltersSelectWhatASecondReadingSays)
{
    struct Name { const char * text; QRegularExpression named; QRegularExpression left_out; };
    std::vector<Name> names;
    for (const char * text : { "A.One", "A.Two", "B.Two" }) {
        const QString name = QString::fromLatin1(text);
        const QString prefix = name.left(2);
        const QString place = QStringLiteral("(%1|%2\\*|%1\\*|\\*)").arg(QRegularExpression::escape(name), QRegularExpression::escape(prefix));
        names.push_back({ text, QRegularExpression(QStringLiteral("^([^-]*:)?%1(:[^-]*)?(-.*)?$").arg(place)),
                          QRegularExpression(QStringLiteral("^[^-]*-(.*:)?%1(:.*)?$").arg(place)) });
        ASSERT_TRUE(names.back().named.isValid() && names.back().left_out.isValid());
    }
    const QRegularExpression every_other(QStringLiteral("^-(?!-):*[^:]"));
    const QRegularExpression an_option(QStringLiteral("^--"));
    ASSERT_TRUE(every_other.isValid());

    const std::vector<std::string> pieces = { "A.One", "A.", "*", ":", "-", " " };
    std::vector<std::string> filters = { "" };
    int wrong = 0;
    int refused = 0;
    for (std::size_t at = 0, end_of_length = 1, length = 0; at < filters.size(); ++at) {
        if (at == end_of_length) {
            end_of_length = filters.size();
            ++length;
        }
        const std::string filter = filters[at];
        if (length < 5) {
            for (const std::string & piece : pieces) filters.push_back(filter + piece);
        }
        const QString text = QString::fromStdString(filter);
        std::string runs;
        for (const Name & name : names) {
            const bool selected = !text.contains(an_option) && (text.contains(every_other) || text.contains(name.named)) &&
                !text.contains(name.left_out);
            if (selected) runs += std::string(name.text) + " ";
        }
        const int exit_code = runs.empty() ? 7 : 0;
        refused += exit_code == 7 ? 1 : 0;
        const Outcome outcome = outcome_of({ "--gtest_filter=" + filter });
        if (outcome.exit_code == exit_code && outcome.runs == runs) continue;
        if (++wrong <= 20) {
            std::cout << "[SELECTION-READING] filter=[" << filter << "] exit=" << outcome.exit_code << " expected=" << exit_code
                      << " runs=[" << outcome.runs << "] expected=[" << runs << "]\n";
        }
    }
    std::cout << "[SELECTION-READING] filters=" << filters.size() << " refused=" << refused << " wrong=" << wrong << "\n";
    ASSERT_EQ(std::size_t(1 + 6 + 36 + 216 + 1296 + 7776), filters.size());
    ASSERT_TRUE(refused > 0 && refused < static_cast<int>(filters.size()));
    ASSERT_EQ(0, wrong);
}
