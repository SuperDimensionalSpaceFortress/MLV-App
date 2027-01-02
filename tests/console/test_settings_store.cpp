/* CONSOLE-TESTS-RESTORE-PLAYBACK-SETTINGS-1: this program never opens the saved settings of the Windows user that runs it.
 *
 * main() gives each run a settings store of its own (tests/common/settings_store.h). The rows below start this executable
 * again in the --settings-store-child mode, which runs the suites that empty and write the playback settings. The child
 * gets a stand-in for the user's HKEY_CURRENT_USER: a key inside the store of this run. No row opens the real one. */

#include "../common/bounded_wait.h"
#include "../common/minitest.h"
#include "../common/repo_paths.h"
#include "../common/settings_store.h"

#include <QFile>
#include <QRegularExpression>
#include <QString>

#include <algorithm>
#include <iostream>
#include <string>
#include <vector>

namespace {

// How long a row waits for a child that runs its suites, and for one read of its output.
constexpr int kReadyLimitMs = 120000;
constexpr int kReadyReadMs = 500;

QString readMain()
{
    QFile file(repo_file_path(QStringLiteral("tests/console/test_main.cpp")));
    return file.open(QIODevice::ReadOnly) ? QString::fromUtf8(file.readAll()) : QString();
}

// main() without its comments, in one line.
QString mainText(const QString & source)
{
    QString text = source.mid(std::max<qsizetype>(0, source.indexOf(QStringLiteral("int main("))));
    return text.remove(QRegularExpression(QStringLiteral("//[^\\n]*"))).simplified();
}

// True when nothing but the lines of `front` stands before main() takes the store, and a helper mode or the tests run right behind it.
bool mainTakesTheStoreFirst(const QString & source, const QString & front)
{
    const QString text = mainText(source);
    return text.startsWith(front + QStringLiteral(" std::string error; if (!settings_store::take_own_store(&error)) {"))
        && text.endsWith(QStringLiteral("return settings_store::kRefusedExitCode; } code = helper ? helper() : run_suite(options); } "
                                        "return settings_store::finish(code); }"))
        && text.count(QStringLiteral("helper()")) == 1 && text.count(QStringLiteral("run_suite(")) == 1;
}

} // namespace

// What stands before the store is written out here, because the guard does not see it: a line added there has to be added here, by
// somebody who knows that it opens no settings. WrongTestSelection.IsRefusedBeforeTheSettingsStoreIsTaken runs both orders.
TEST(SettingsStore, MainTakesTheStoreBeforeATestOrAHelperRuns)
{
    const QString start = QStringLiteral("int main(int argc, char ** argv) {");
    const QString take = QStringLiteral(" std::string error;\n if (!settings_store::take_own_store(&error)) { // why\n  say();\n"
                                        "  return settings_store::kRefusedExitCode;\n }\n");
    const QString run = QStringLiteral(" code = helper ? helper() : run_suite(options);\n }\n");
    const QString rest = QStringLiteral(" return settings_store::finish(code);\n}\n");
    ASSERT_TRUE(mainTakesTheStoreFirst(start + take + run + rest, start));
    ASSERT_FALSE(mainTakesTheStoreFirst(start + QStringLiteral(" QSettings s;") + take + run + rest, start));
    ASSERT_FALSE(mainTakesTheStoreFirst(start + take + QStringLiteral(" QSettings s;\n") + run + rest, start));
    ASSERT_FALSE(mainTakesTheStoreFirst(start + run + take + rest, start));
    ASSERT_FALSE(mainTakesTheStoreFirst(start + take + run + QStringLiteral(" return code;\n}\n"), start));

    ASSERT_TRUE(mainTakesTheStoreFirst(readMain(), start + QStringLiteral(
        " int code = 0; {"
        " const std::string mode = console_helper_mode(argc, argv);"
        " const bool has_value = argc > 2;"
        " const std::string value = has_value ? argv[2] : \"\";"
        " test_runtime::force_single_threaded_pipeline();"
        " QCoreApplication app(argc, argv);"
        " const std::function<int()> helper = find_helper(mode, has_value, value);"
        " SuiteOptions options;"
        " if (!helper) {"
        " options = read_suite_options(argc, argv);"
        " minitest::apply_filter(options.selection.filter());"
        " const int selection_exit = minitest::check_selection(options.selection);"
        " if (selection_exit != 0) { return selection_exit; }"
        " }")));
}

namespace {

// What a loop did on a clock that only its own calls move.
struct Waited
{
    bool ok = false;
    long long ms = 0;
    int calls = 0;
    int pauses = 0;
    bool operator==(const Waited & other) const
    {
        return ok == other.ok && ms == other.ms && calls == other.calls && pauses == other.pauses;
    }
};

// Loops that are wrong by one try, one pause or one read. The sweeps below have to tell each of them from the real one.
enum class Loop { Real, OneTryMore, PauseAfterTheLast, BoundIncluded, BoundNotLooked, LastReadNotUsed };

// A store that something holds until `free_at`, and a removal that takes `cost` ms.
Waited removal(Loop loop, int tries, int pause_ms, long long cost, long long free_at)
{
    Waited w;
    const auto attempt = [&] { const bool is_free = w.ms >= free_at; w.ms += cost; ++w.calls; return is_free; };
    const auto pause = [&] { w.ms += pause_ms; ++w.pauses; };
    w.ok = bounded_wait::try_times(loop == Loop::OneTryMore ? tries + 1 : tries, attempt, pause);
    if (loop == Loop::PauseAfterTheLast && !w.ok) pause();
    return w;
}

// The same by arithmetic: try k (from 0) starts at k * (cost + pause).
Waited removalExpected(int tries, int pause_ms, long long cost, long long free_at)
{
    const long long period = cost + pause_ms;
    const long long k = (free_at + period - 1) / period;
    Waited w;
    w.ok = k < tries;
    w.calls = w.ok ? static_cast<int>(k) + 1 : tries;
    w.pauses = w.calls - 1;
    w.ms = w.calls * cost + w.pauses * static_cast<long long>(pause_ms);
    return w;
}

// A child that says it is ready at `ready_at` or ends at `ends_at`; each read of its output takes `read` ms.
Waited readiness(Loop loop, long long limit, long long read, long long ready_at, long long ends_at)
{
    Waited w;
    const auto elapsed = [&] {
        if (loop == Loop::BoundNotLooked) return 0LL;
        return loop == Loop::BoundIncluded ? w.ms - 1 : w.ms;
    };
    const auto step = [&] {
        w.ms += read;
        ++w.calls;
        w.ok = ready_at <= w.ms && ready_at <= ends_at;
        if (loop == Loop::LastReadNotUsed && w.ms >= limit) w.ok = false;
        return w.ok || ends_at <= w.ms || w.calls > 1000000;
    };
    bounded_wait::poll_below(limit, elapsed, step);
    return w;
}

// The same by arithmetic: reads end at each multiple of `read`, and the last one is the first to end at the limit or later.
Waited readinessExpected(long long limit, long long read, long long ready_at, long long ends_at)
{
    const long long last = (limit + read - 1) / read;
    const long long event = (std::max(1LL, std::min(ready_at, ends_at)) + read - 1) / read;
    Waited w;
    w.ok = ready_at <= ends_at && event <= last;
    w.calls = static_cast<int>(std::min(event, last));
    w.ms = w.calls * read;
    return w;
}

} // namespace

// Every timing input of the two loops, on both sides of its bound, against the answer by arithmetic. No real waiting.
TEST(SettingsStore, EachBoundedWaitEndsExactlyAtItsBound)
{
    // Removing the store: when it becomes free, how long a try takes, how many tries, how far apart.
    int points = 0, wrong = 0, seen_more = 0, seen_pause = 0;
    for (const int tries : { 1, 2, 10, 20, 40, 80 }) {
        for (const int pause_ms : { 1, 25, 50, 100 }) {
            for (const long long cost : { 0, 1, 49, 50, 51, 500, 680, 750 }) {
                const long long last_start = (tries - 1) * (cost + pause_ms);
                std::vector<long long> free_at = { last_start - 1, last_start, last_start + 1, last_start + cost + pause_ms };
                for (long long at = 0; at <= 1200; at += 25) free_at.push_back(at);
                for (const long long at : free_at) {
                    if (at < 0) continue;
                    const Waited expected = removalExpected(tries, pause_ms, cost, at);
                    ++points;
                    if (!(removal(Loop::Real, tries, pause_ms, cost, at) == expected)) ++wrong;
                    if (!(removal(Loop::OneTryMore, tries, pause_ms, cost, at) == expected)) ++seen_more;
                    if (!(removal(Loop::PauseAfterTheLast, tries, pause_ms, cost, at) == expected)) ++seen_pause;
                }
            }
        }
    }
    ASSERT_EQ(0, wrong);
    ASSERT_TRUE(seen_more > 0);
    ASSERT_TRUE(seen_pause > 0);

    // Waiting for a child: when it is ready, when it ends, how long a read takes, the limit. The limits n, 2n and 4n also
    // pin that the number of reads grows with the limit and no faster.
    int read_points = 0, read_wrong = 0, seen_included = 0, seen_unlooked = 0, seen_unused = 0;
    const long long never = 1000000000LL;
    for (const long long limit : { 500LL, 30000LL, 60000LL, 120000LL }) {
        for (const long long read : { 25LL, 499LL, 500LL, 501LL, 680LL, 750LL }) {
            std::vector<long long> ready_at = { 0, 1, read, limit - 1, limit, limit + 1, limit + read, never };
            for (long long at = limit > 1000 ? limit - 1000 : 0; at <= limit + 1000; at += 25) ready_at.push_back(at);
            for (const long long ready : ready_at) {
                for (const long long ends : { never, ready, ready + 1, ready > 0 ? ready - 1 : never, limit - 1, limit, limit + 1 }) {
                    const Waited expected = readinessExpected(limit, read, ready, ends);
                    ++read_points;
                    if (!(readiness(Loop::Real, limit, read, ready, ends) == expected)) ++read_wrong;
                    if (!(readiness(Loop::BoundIncluded, limit, read, ready, ends) == expected)) ++seen_included;
                    if (!(readiness(Loop::LastReadNotUsed, limit, read, ready, ends) == expected)) ++seen_unused;
                }
            }
            if (!(readiness(Loop::BoundNotLooked, limit, read, limit + 2 * read, never)
                  == readinessExpected(limit, read, limit + 2 * read, never))) {
                ++seen_unlooked;
            }
        }
    }
    ASSERT_EQ(0, read_wrong);
    ASSERT_TRUE(seen_included > 0);
    ASSERT_TRUE(seen_unused > 0);
    ASSERT_EQ(24, seen_unlooked);
    std::cout << "SETTINGS_STORE_WAITS removal_points=" << points << " ready_points=" << read_points << "\n";

#ifdef Q_OS_WIN
    // The values that the two loops run with: at most 20 tries and 950 ms of pauses; 120 s and the rest of one read.
    ASSERT_EQ(20, settings_store::kRemoveTries);
    ASSERT_EQ(50, settings_store::kRemovePauseMs);
#endif
    ASSERT_EQ(120000, kReadyLimitMs);
    ASSERT_EQ(500, kReadyReadMs);
}

#ifdef Q_OS_WIN

#include "../../platform/qt/AutomationSettings.h"
#include "../../platform/qt/PlaybackQualityPolicy.h"

#include <QByteArray>
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QProcess>
#include <QProcessEnvironment>
#include <QSettings>
#include <QStringList>

#include <windows.h>

#include <cstdlib>
#include <memory>

namespace {

constexpr wchar_t kAppKey[] = L"Software\\magiclantern.MLVApp\\MLVApp";

QString markerKey() { return QStringLiteral("Playback/SettingsStoreChild"); }

// Two names of one registry key: the registry ignores upper and lower case.
bool sameKey(const std::wstring & a, const std::wstring & b)
{
    return CompareStringOrdinal(a.c_str(), static_cast<int>(a.size()), b.c_str(), static_cast<int>(b.size()), TRUE) == CSTR_EQUAL;
}

// True when `own` is exactly the key of `run` in the container below `software`, letter case included. `software` has to be the
// user's key Software, in the spelling that the registry has for it.
bool isStoreOfRun(const std::wstring & own, const std::wstring & user, const std::wstring & software, const std::wstring & run)
{
    const std::wstring name = L"Software";
    const std::wstring container = settings_store::kContainer;
    return container.compare(0, name.size() + 1, name + L"\\") == 0
        && software.compare(0, user.size() + 1, user + L"\\") == 0 && sameKey(software, user + L"\\" + name)
        && own == software + container.substr(name.size()) + L"\\" + run;
}

// Everything below an open key: names, types, data, and for the app's own settings the time of the last write too, which
// also shows a write that put the same value back. The keys of the test runs themselves are left out.
void describe(HKEY key, const std::wstring & path, bool times, std::wstring * out)
{
    FILETIME written = {};
    RegQueryInfoKeyW(key, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, &written);
    *out += L"[" + path + L"]";
    if (times) *out += std::to_wstring(written.dwHighDateTime) + L":" + std::to_wstring(written.dwLowDateTime);
    *out += L"\n";
    for (DWORD index = 0;; ++index) {
        wchar_t name[256];
        unsigned char data[512];
        DWORD name_length = 256, size = sizeof(data), type = 0;
        if (RegEnumValueW(key, index, name, &name_length, nullptr, &type, data, &size) != ERROR_SUCCESS) break;
        *out += std::wstring(name) + L"=" + std::to_wstring(type) + L":";
        for (DWORD i = 0; i < size; ++i) *out += std::to_wstring(data[i]) + L",";
        *out += L"\n";
    }
    for (DWORD index = 0;; ++index) {
        wchar_t name[256];
        DWORD length = 256;
        if (RegEnumKeyExW(key, index, name, &length, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS) break;
        const std::wstring child = path + L"\\" + name;
        if (sameKey(child, std::wstring(L"\\") + settings_store::kContainer)) continue;
        HKEY opened = nullptr;
        if (RegOpenKeyExW(key, name, 0, KEY_READ, &opened) != ERROR_SUCCESS) continue;
        const std::wstring app = L"\\Software\\magiclantern";
        describe(opened, child, times || sameKey(child.substr(0, app.size()), app), out);
        RegCloseKey(opened);
    }
}

std::vector<std::wstring> subkeys(HKEY key)
{
    std::vector<std::wstring> names;
    for (DWORD index = 0;; ++index) {
        wchar_t name[256];
        DWORD length = 256;
        if (RegEnumKeyExW(key, index, name, &length, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS) return names;
        names.push_back(name);
    }
}

// A key that a child takes for the HKEY_CURRENT_USER of the real user, with saved playback settings in it.
struct StandIn
{
    // `software` is the spelling of its key Software; the calls below find that key in any spelling.
    explicit StandIn(const wchar_t * name, const wchar_t * software = L"Software") : name(name)
    {
        RegDeleteTreeW(HKEY_CURRENT_USER, name);
        RegCreateKeyExW(HKEY_CURRENT_USER, name, 0, nullptr, 0, KEY_ALL_ACCESS, nullptr, &key, nullptr);
        HKEY made = nullptr;
        if (RegCreateKeyExW(key, software, 0, nullptr, 0, KEY_READ, nullptr, &made, nullptr) == ERROR_SUCCESS) RegCloseKey(made);
        set(kAppKey, L"lastUsedDirectory", L"C:/clips");
        const std::wstring playback = std::wstring(kAppKey) + L"\\Playback";
        for (const wchar_t * value : { L"QualityMode", L"PreviewMode", L"ScaleFactorOverride", L"PreviewResolution", L"AutoTargetFps",
                                       L"ShowQualityIndicator", L"VSync", L"ScopesDuringPlayback" }) {
            set(playback.c_str(), value, L"1");
        }
        set(L"Software\\SomethingElse", L"value", L"kept");
    }

    ~StandIn()
    {
        RegCloseKey(key);
        RegDeleteTreeW(HKEY_CURRENT_USER, name.c_str());
    }

    void set(const wchar_t * subkey, const wchar_t * value, const wchar_t * data)
    {
        RegSetKeyValueW(key, subkey, value, REG_SZ, data, static_cast<DWORD>((std::wcslen(data) + 1) * sizeof(wchar_t)));
    }

    std::wstring contents() const
    {
        std::wstring text;
        describe(key, std::wstring(), false, &text);
        return text;
    }

    // The keys of the runs on this stand-in.
    std::vector<std::wstring> runs() const
    {
        HKEY container = nullptr;
        if (RegOpenKeyExW(key, settings_store::kContainer, 0, KEY_READ, &container) != ERROR_SUCCESS) return {};
        const std::vector<std::wstring> names = subkeys(container);
        RegCloseKey(container);
        return names;
    }

    std::wstring path() const { return settings_store::current_user_path() + L"\\" + name; }

    std::wstring name;
    HKEY key = nullptr;
};

// The number in the complete text "<name>=<number>" of a log, -1 without one.
int reported(const QByteArray & log, const char * name)
{
    const QRegularExpression pattern(QString::fromLatin1(name) + QStringLiteral("=(\\d+)[ \\r\\n]"));
    const QRegularExpressionMatch match = pattern.match(QString::fromLocal8Bit(log));
    return match.hasMatch() ? match.captured(1).toInt() : -1;
}

// This executable in the --settings-store-child mode, on the stand-in with this path ("": on none).
struct Child
{
    Child(const StandIn & standIn, const char * mode) : Child(standIn.path(), mode) {}

    Child(const std::wstring & standInPath, const char * mode)
    {
        const QString variable = QString::fromWCharArray(settings_store::kStandInVariable);
        QProcessEnvironment environment = QProcessEnvironment::systemEnvironment();
        if (standInPath.empty()) environment.remove(variable);
        else environment.insert(variable, QString::fromStdWString(standInPath));
        process.setProcessEnvironment(environment);
        process.setProcessChannelMode(QProcess::MergedChannels);
        process.start(QCoreApplication::applicationFilePath(),
                      QStringList() << QStringLiteral("--settings-store-child") << QString::fromLatin1(mode));
    }

    ~Child()
    {
        if (process.state() == QProcess::NotRunning) return;
        process.kill();
        process.waitForFinished(30000);
    }

    // The child has run its suites without a failure, holds its settings changed, and waits.
    bool ready()
    {
        QElapsedTimer timer;
        timer.start();
        int failed = -1;
        bounded_wait::poll_below(kReadyLimitMs, [&] { return timer.elapsed(); }, [&] {
            process.waitForReadyRead(kReadyReadMs);
            log += process.readAll();
            failed = reported(log, "SETTINGS_STORE_CHILD ready failed");
            return failed >= 0 || process.state() == QProcess::NotRunning;
        });
        if (failed == 0) return true;
        std::cout << log.toStdString() << "\n";
        return false;
    }

    int end()
    {
        process.write("go\n");
        if (!process.waitForFinished(120000)) return -1;
        log += process.readAll();
        return process.exitStatus() == QProcess::NormalExit ? process.exitCode() : -2;
    }

    QProcess process;
    QByteArray log;
};

// Lets nobody, or everybody, open a key. Its owner can change that at any time.
bool setAccess(HKEY key, bool everybody)
{
    alignas(DWORD) ACL nobody;
    SECURITY_DESCRIPTOR descriptor;
    return InitializeAcl(&nobody, sizeof(nobody), ACL_REVISION)
        && InitializeSecurityDescriptor(&descriptor, SECURITY_DESCRIPTOR_REVISION)
        && SetSecurityDescriptorDacl(&descriptor, TRUE, everybody ? nullptr : &nobody, FALSE)
        && RegSetKeySecurity(key, DACL_SECURITY_INFORMATION, &descriptor) == ERROR_SUCCESS;
}

// Opens a key below the user's own HKEY_CURRENT_USER for reading, past the redirection. Here that is the stand-in.
void openPastTheStore(const wchar_t * subkey)
{
    HKEY key = nullptr;
    const std::wstring path = settings_store::real_user_path() + L"\\" + subkey;
    if (RegOpenKeyExW(HKEY_USERS, path.c_str(), 0, KEY_READ, &key) == ERROR_SUCCESS) RegCloseKey(key);
}

} // namespace

// Called by main() in test_main.cpp for --settings-store-child <mode>. What the modes do besides "finish":
//   reach       opens the app's settings of the user, which the guard must see
//   reach-fail  the same, in a run that fails for another reason too
//   near        opens another program's key whose name starts like the app's
//   exit        ends in std::exit(), not in a return to main()
//   locked      leaves a key in its store that it cannot remove (volatile, so a restart of Windows removes it)
//   place       runs the row that says where the store is, instead of the suites
// Without a stand-in it does nothing: "reach" would open the real settings.
int run_settings_store_child(const std::string & mode)
{
    if (GetEnvironmentVariableW(settings_store::kStandInVariable, nullptr, 0) == 0) return 5;
    std::vector<const char *> suites = { "PlaybackQualitySettings.*", "Phase3_*", "ShippingDefaults.*", "PlaybackScopesDuringPlayback.*",
                                         "PlaybackSwapInterval.*" };
    if (mode == "place") suites = { "SettingsStore.EachWayToTheSettingsEndsInTheStoreOfThisRun" };
    int failed = 0;
    for (const char * suite : suites) {
        minitest::set_filter(suite);
        failed += minitest::run_all();
    }
    const QString own = QString::number(QCoreApplication::applicationPid());
    {
        const std::unique_ptr<QSettings> settings = automation_settings::openAppSettings();
        settings->setValue(markerKey(), own);
        settings->sync();
    }
    if (mode == "reach" || mode == "reach-fail") openPastTheStore(kAppKey);
    if (mode == "near") openPastTheStore(L"Software\\magiclantern-tools\\Settings");
    if (mode == "locked") {
        HKEY key = nullptr;
        if (RegCreateKeyExW(HKEY_CURRENT_USER, L"locked", 0, nullptr, REG_OPTION_VOLATILE, KEY_ALL_ACCESS, nullptr, &key, nullptr)
                != ERROR_SUCCESS || !setAccess(key, false)) {
            ++failed;
        }
        RegCloseKey(key);
    }
    std::cout << "SETTINGS_STORE_CHILD ready failed=" << failed << std::endl;
    std::string line;
    std::getline(std::cin, line);
    const bool kept = automation_settings::openAppSettings()->value(markerKey()).toString() == own;
    std::cout << "SETTINGS_STORE_CHILD done own_value_kept=" << (kept ? 1 : 0)
              << " real_store_opens=" << settings_store::real_store_opens() << std::endl;
    if (mode == "exit") std::exit(0);
    return failed == 0 && mode != "reach-fail" ? 0 : 1;
}

TEST(SettingsStore, AChildRunsOnlyOnAStandInOfATestRun)
{
    Child none(std::wstring(), "finish");
    ASSERT_EQ(5, none.end());
    ASSERT_FALSE(none.log.contains("SETTINGS_STORE_CHILD"));

    // No such key exists. The name alone decides, before the program opens or makes anything there.
    const std::wstring own = settings_store::own_store_path();
    const std::wstring elsewhere = own.substr(0, own.find(L'\\')) + L"\\Software\\MLVApp-console-tests-absent-"
                                 + std::to_wstring(GetCurrentProcessId());
    Child outside(elsewhere, "finish");
    ASSERT_EQ(settings_store::kRefusedExitCode, outside.end());
    ASSERT_TRUE(outside.log.contains("[ERROR] SETTINGS_STORE REFUSED: stand-in name failed"));
}

TEST(SettingsStore, ARunEndedByForceLeavesTheUsersSettingsAlone)
{
    StandIn user(L"stand-in-killed");
    const std::wstring before = user.contents();
    ASSERT_TRUE(before.find(L"ScopesDuringPlayback") != std::wstring::npos);

    Child run(user, "finish");
    ASSERT_TRUE(run.ready());
    run.process.kill();
    ASSERT_TRUE(run.process.waitForFinished(30000));
    ASSERT_TRUE(before == user.contents());
}

TEST(SettingsStore, TwoRunsSideBySideDoNotSeeEachOther)
{
    StandIn user(L"stand-in-side-by-side");
    const std::wstring before = user.contents();

    // The second run starts while the first holds its settings changed, and ends after it.
    Child first(user, "finish");
    ASSERT_TRUE(first.ready());
    Child second(user, "finish");
    ASSERT_TRUE(second.ready());
    ASSERT_EQ(0, first.end());
    ASSERT_EQ(0, second.end());
    ASSERT_TRUE(first.log.contains("own_value_kept=1"));
    ASSERT_TRUE(second.log.contains("own_value_kept=1"));
    ASSERT_TRUE(before == user.contents());
}

TEST(SettingsStore, ARunThatReachesTheUsersSettingsFails)
{
    StandIn user(L"stand-in-guard");
    Child clean(user, "finish");
    ASSERT_TRUE(clean.ready());
    ASSERT_EQ(0, clean.end());
    ASSERT_EQ(0, reported(clean.log, "real_store_opens"));

    // One open for reading, which changes nothing in the store. A run that fails anyway still says it with this exit code.
    for (const char * mode : { "reach", "reach-fail" }) {
        Child reaching(user, mode);
        ASSERT_TRUE(reaching.ready());
        ASSERT_EQ(settings_store::kReachedExitCode, reaching.end());
        ASSERT_EQ(1, reported(reaching.log, "real_store_opens"));
        ASSERT_TRUE(reaching.log.contains("[ERROR] SETTINGS_STORE code of this run opened the user's own MLVApp settings"));
    }

    // The key of another program.
    Child neighbour(user, "near");
    ASSERT_TRUE(neighbour.ready());
    ASSERT_EQ(0, neighbour.end());
    ASSERT_EQ(0, reported(neighbour.log, "real_store_opens"));
}

TEST(SettingsStore, EachEndOfARunRemovesItsStoreOrFails)
{
    StandIn user(L"stand-in-end");
    Child leaving(user, "exit");
    ASSERT_TRUE(leaving.ready());
    ASSERT_EQ(size_t(1), user.runs().size());
    ASSERT_EQ(0, leaving.end());
    ASSERT_EQ(size_t(0), user.runs().size());

    Child locked(user, "locked");
    const bool ready = locked.ready();
    const int code = locked.end();
    const std::vector<std::wstring> left = user.runs();
    for (const std::wstring & name : left) {
        HKEY key = nullptr;
        const std::wstring path = std::wstring(settings_store::kContainer) + L"\\" + name + L"\\locked";
        if (RegOpenKeyExW(user.key, path.c_str(), 0, WRITE_DAC, &key) != ERROR_SUCCESS) continue;
        setAccess(key, true);
        RegCloseKey(key);
    }
    ASSERT_TRUE(ready);
    ASSERT_EQ(settings_store::kStoreLeftExitCode, code);
    ASSERT_EQ(size_t(1), left.size());

    // The next run can remove it.
    Child next(user, "finish");
    ASSERT_TRUE(next.ready());
    ASSERT_EQ(0, next.end());
    ASSERT_EQ(size_t(0), user.runs().size());
}

TEST(SettingsStore, EachWayToTheSettingsEndsInTheStoreOfThisRun)
{
    ASSERT_EQ(std::string(), settings_store::guard_complaint());
    const std::wstring own = settings_store::own_store_path(), user = settings_store::real_user_path();
    const std::wstring run = settings_store::own_run_name(), software = settings_store::registered_path(user + L"\\Software");
    const bool in_place = isStoreOfRun(own, user, software, run);
    if (!in_place) {
        // Without the first name of each path, the account number of the user.
        const auto shown = [](const std::wstring & path) {
            const size_t at = path.find(L'\\');
            return at == std::wstring::npos ? std::string() : QString::fromStdWString(path.substr(at)).toStdString();
        };
        std::cout << "SETTINGS_STORE_PLACE own=" << shown(own) << " user=" << shown(user) << " software=" << shown(software)
                  << " run=" << QString::fromStdWString(run).toStdString() << std::endl;
    }
    ASSERT_TRUE(in_place);

    const auto stored = [](const wchar_t * name) {
        const std::wstring path = settings_store::own_store_path() + L"\\" + kAppKey;
        return RegGetValueW(HKEY_USERS, path.c_str(), name, RRF_RT_ANY, nullptr, nullptr, nullptr) == ERROR_SUCCESS;
    };
    ASSERT_FALSE(stored(L"storeRowProduct"));
    ASSERT_FALSE(stored(L"storeRowRaw"));
    {
        const std::unique_ptr<QSettings> product = automation_settings::openAppSettings();
        product->setValue(QStringLiteral("storeRowProduct"), 1);
        QSettings raw(QSettings::UserScope, PlaybackQualitySettings::kOrganization(), PlaybackQualitySettings::kApplication());
        raw.setValue(QStringLiteral("storeRowRaw"), 1);
        product->sync();
        raw.sync();
        ASSERT_TRUE(stored(L"storeRowProduct"));
        ASSERT_TRUE(stored(L"storeRowRaw"));
        raw.remove(QStringLiteral("storeRowProduct"));
        raw.remove(QStringLiteral("storeRowRaw"));
    }
    ASSERT_FALSE(stored(L"storeRowRaw"));
    ASSERT_EQ(std::string(), settings_store::guard_complaint());
}

// The hosted Windows machine was red in the row above, and so is a user whose key is not spelled "Software".
TEST(SettingsStore, TheStoreIsInPlaceHoweverTheUsersSoftwareKeyIsSpelled)
{
    for (const wchar_t * spelling : { L"Software", L"SOFTWARE", L"software" }) {
        StandIn user(L"stand-in-spelling", spelling);
        ASSERT_TRUE(subkeys(user.key) == std::vector<std::wstring>{ spelling });
        const std::wstring before = user.contents();
        Child run(user, "place");
        ASSERT_TRUE(run.ready());
        ASSERT_TRUE(before == user.contents());
        ASSERT_EQ(0, run.end());
        ASSERT_EQ(0, reported(run.log, "real_store_opens"));
        ASSERT_TRUE(before == user.contents());
        ASSERT_EQ(size_t(0), user.runs().size());
    }

    // What the row above takes for the place of the store: one text for each spelling, and nothing near it.
    const std::wstring upper = L"S-1\\SOFTWARE", tail = L"\\MLVApp-console-tests\\run-1-a";
    ASSERT_TRUE(isStoreOfRun(upper + tail, L"S-1", upper, L"run-1-a"));
    ASSERT_TRUE(isStoreOfRun(L"S-1\\Software" + tail, L"S-1", L"S-1\\Software", L"run-1-a"));
    ASSERT_FALSE(isStoreOfRun(L"S-1\\Software" + tail, L"S-1", upper, L"run-1-a"));
    ASSERT_FALSE(isStoreOfRun(L"S-2\\SOFTWARE" + tail, L"S-1", upper, L"run-1-a"));
    ASSERT_FALSE(isStoreOfRun(L"S-2\\SOFTWARE" + tail, L"S-1", L"S-2\\SOFTWARE", L"run-1-a"));
    ASSERT_FALSE(isStoreOfRun(L"S-1\\Other" + tail, L"S-1", L"S-1\\Other", L"run-1-a"));
    ASSERT_FALSE(isStoreOfRun(upper + L"\\mlvapp-console-tests\\run-1-a", L"S-1", upper, L"run-1-a"));
    ASSERT_FALSE(isStoreOfRun(upper + tail, L"S-1", upper, L"run-1-A"));
    ASSERT_FALSE(isStoreOfRun(upper + tail + L"\\more", L"S-1", upper, L"run-1-a"));
    ASSERT_FALSE(isStoreOfRun(tail, L"S-1", L"", L"run-1-a"));
}

TEST(SettingsStore, TheNextRunRemovesWhatAKilledRunLeftAndNothingElse)
{
    StandIn user(L"stand-in-leftover");
    Child killed(user, "finish");
    ASSERT_TRUE(killed.ready());
    const std::vector<std::wstring> left = user.runs();
    ASSERT_EQ(size_t(1), left.size());
    killed.process.kill();
    ASSERT_TRUE(killed.process.waitForFinished(30000));
    ASSERT_TRUE(user.runs() == left);

    const std::wstring container = std::wstring(settings_store::kContainer) + L"\\";
    const std::wstring live = settings_store::own_run_name();
    // This process id with another creation time: a process that is gone.
    const std::wstring gone = live.substr(0, live.rfind(L'-')) + L"-000000000000000";
    const auto mark = [&](const std::wstring & name) { user.set((container + name).c_str(), settings_store::kMark, name.c_str()); };

    // Kept: the key of a process that runs (this one), names that no run has, a key without the mark of a run, and the key of
    // a killed run that holds the store of a run that goes on.
    std::vector<std::wstring> expected = { live, L"notes", L"run-0-0000000000000001", L"run-1", L"run-4-12ab-copy",
                                           gone + L"1", gone + L"2" };
    for (const std::wstring & name : expected) user.set((container + name).c_str(), L"value", L"kept");
    mark(L"run-0-0000000000000001");
    mark(gone + L"2");
    user.set((container + gone + L"2\\stand-in\\" + container + live).c_str(), L"value", L"kept");

    // Removed: a key with the mark, the same with the store of a run that is gone too, and a run killed before it wrote its mark.
    mark(gone + L"3");
    mark(gone + L"4");
    user.set((container + gone + L"4\\stand-in\\" + container + gone + L"3").c_str(), L"value", L"gone");
    HKEY empty = nullptr;
    ASSERT_EQ(LSTATUS(ERROR_SUCCESS), RegCreateKeyExW(user.key, (container + gone + L"5").c_str(), 0, nullptr, 0, KEY_READ,
                                                      nullptr, &empty, nullptr));
    RegCloseKey(empty);
    ASSERT_EQ(expected.size() + 4, user.runs().size());

    Child next(user, "finish");
    ASSERT_TRUE(next.ready());
    ASSERT_EQ(0, next.end());
    std::vector<std::wstring> kept = user.runs();
    std::sort(kept.begin(), kept.end());
    std::sort(expected.begin(), expected.end());
    ASSERT_TRUE(kept == expected);
}

#else

int run_settings_store_child(const std::string &) { return 5; }

#endif
