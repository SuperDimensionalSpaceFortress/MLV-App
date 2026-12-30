// CONSOLE-RUNNER-EMPTY-SELECTION-FAILS-1: a test selection of console_tests that selects nothing, or another number of tests than the
// caller expects, ends the run with a code of its own.
#include "../common/minitest.h"
#include "../common/repo_paths.h"
#include "../common/selection_rows.h"

#include <QFile>

// Refused selections only: a run of console_tests that is not refused takes a snapshot of the user's Playback settings and writes it
// back (PlaybackSettingsSnapshot in test_main.cpp).
TEST(WrongTestSelection, EndsTheRunWithItsOwnCode)
{
    if (selection_rows::this_is_a_child()) SKIP_TEST("this run was started by this test");
    ASSERT_EQ(0, selection_rows::count_wrong(selection_rows::refused(
        QStringLiteral("PlaybackRgb16ToRgb8.AHelperModeIsOnlyTheFirstArgument"),
        QStringLiteral("PlaybackRgb16ToRgb8.TheHelperModeIsReadBeforeQtEditsTheArguments"))));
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

// The matcher both programs use.
TEST(WrongTestSelection, AFilterIsAListWithExclusions)
{
    const auto selects = [](const char * filter, const char * suite, const char * name) {
        return minitest::test_matches_filter({ suite, name, nullptr }, minitest::parse_test_filter(filter));
    };
    ASSERT_TRUE(selects("A.One:B.Two", "A", "One") && selects("A.One:B.Two", "B", "Two"));
    ASSERT_FALSE(selects("A.One:B.Two", "A", "Two"));
    ASSERT_TRUE(selects("A.*:B.Two", "A", "Two"));
    ASSERT_TRUE(selects("A_*", "A", "Two"));
    ASSERT_FALSE(selects("A.*-A.Two", "A", "Two"));
    ASSERT_TRUE(selects("A.*-A.Two", "A", "One"));
    ASSERT_TRUE(selects("-A.Two", "B", "Two"));
    ASSERT_FALSE(selects("A.One,B.Two", "A", "One") || selects("A.One,B.Two", "B", "Two"));
    ASSERT_TRUE(selects("A.One:", "A", "One") && selects(":A.One", "A", "One"));
    ASSERT_FALSE(selects("A.One:", "A", "Two") || selects(":", "A", "One"));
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
    const char * const argv[] = { "program", "--gtest_filter", "--expect-selected", "--gtest_filter=*" };
    minitest::SelectionOptions selection;
    for (int index = 1; index < 4; ++index) ASSERT_TRUE(minitest::take_selection_option(4, argv, &index, &selection));
    ASSERT_EQ(std::string("*"), selection.filter());
    std::ostringstream said; // not the real stderr: the line must not stand in the log of a green suite
    std::streambuf * const real = std::cerr.rdbuf(said.rdbuf());
    const int exit_code = minitest::check_selection(selection);
    std::cerr.rdbuf(real);
    ASSERT_EQ(minitest::kSelectedNoTestExitCode, exit_code);
    ASSERT_EQ(std::string("[ERROR] filter selected no test: --expect-selected\n"), said.str());
}
