/* CONSOLE-TESTS-RESTORE-PLAYBACK-SETTINGS-1: this program never opens the saved settings of the Windows user that runs it.
 *
 * main() gives each run a settings store of its own (tests/common/settings_store.h). The rows below start this executable
 * again in the --settings-store-child mode, which runs the suites that empty and write the playback settings. The child
 * gets a stand-in for the user's HKEY_CURRENT_USER: a key inside the store of this run. No row opens the real one. */

#include "../common/minitest.h"
#include "../common/repo_paths.h"
#include "../common/settings_store.h"

#include <QFile>
#include <QString>

#include <string>

namespace {

QString readMain()
{
    QFile file(repo_file_path(QStringLiteral("tests/console/test_main.cpp")));
    return file.open(QIODevice::ReadOnly) ? QString::fromUtf8(file.readAll()) : QString();
}

// True when the first statement of main() takes the store and each other way through main() is the one call behind it.
bool mainTakesTheStoreFirst(const QString & source)
{
    const QString text = source.simplified();
    return text.contains(QStringLiteral("int main(int argc, char ** argv) { std::string error; "
                                        "if (!settings_store::take_own_store(&error)) {"))
        && text.contains(QStringLiteral("return settings_store::kRefusedExitCode; } "
                                        "return settings_store::finish(run_console_tests(argc, argv)); }"))
        && text.count(QStringLiteral("run_console_tests(argc, argv)")) == 1;
}

} // namespace

TEST(SettingsStore, MainTakesTheStoreOfTheRunBeforeAnythingElse)
{
    const QString take = QStringLiteral("int main(int argc, char ** argv)\n{\n    std::string error;\n"
                                        "    if (!settings_store::take_own_store(&error)) {\n        say();\n"
                                        "        return settings_store::kRefusedExitCode;\n    }\n");
    const QString rest = QStringLiteral("    return settings_store::finish(run_console_tests(argc, argv));\n}\n");
    ASSERT_TRUE(mainTakesTheStoreFirst(take + rest));
    ASSERT_FALSE(mainTakesTheStoreFirst(QStringLiteral("int main(int argc, char ** argv) { QSettings s; }") + rest));
    ASSERT_FALSE(mainTakesTheStoreFirst(take + QStringLiteral("    QSettings s;\n") + rest));
    ASSERT_FALSE(mainTakesTheStoreFirst(take + QStringLiteral("    return run_console_tests(argc, argv);\n}\n")));

    ASSERT_TRUE(mainTakesTheStoreFirst(readMain()));
}

#ifdef Q_OS_WIN

#include "../../platform/qt/AutomationSettings.h"
#include "../../platform/qt/PlaybackQualityPolicy.h"

#include <QByteArray>
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QProcess>
#include <QProcessEnvironment>
#include <QRegularExpression>
#include <QSettings>
#include <QStringList>

#include <windows.h>

#include <algorithm>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <vector>

namespace {

constexpr wchar_t kAppKey[] = L"Software\\magiclantern.MLVApp\\MLVApp";

QString markerKey() { return QStringLiteral("Playback/SettingsStoreChild"); }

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
        if (child == std::wstring(L"\\") + settings_store::kContainer) continue;
        HKEY opened = nullptr;
        if (RegOpenKeyExW(key, name, 0, KEY_READ, &opened) != ERROR_SUCCESS) continue;
        describe(opened, child, times || child.rfind(L"\\Software\\magiclantern", 0) == 0, out);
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
    explicit StandIn(const wchar_t * name) : name(name)
    {
        RegDeleteTreeW(HKEY_CURRENT_USER, name);
        RegCreateKeyExW(HKEY_CURRENT_USER, name, 0, nullptr, 0, KEY_ALL_ACCESS, nullptr, &key, nullptr);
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
        while (failed < 0 && timer.elapsed() < 120000 && process.state() != QProcess::NotRunning) {
            process.waitForReadyRead(500);
            log += process.readAll();
            failed = reported(log, "SETTINGS_STORE_CHILD ready failed");
        }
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
// Without a stand-in it does nothing: "reach" would open the real settings.
int run_settings_store_child(const std::string & mode)
{
    if (GetEnvironmentVariableW(settings_store::kStandInVariable, nullptr, 0) == 0) return 5;
    int failed = 0;
    for (const char * suite : { "PlaybackQualitySettings.*", "Phase3_*", "ShippingDefaults.*", "PlaybackScopesDuringPlayback.*",
                                "PlaybackSwapInterval.*" }) {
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
    ASSERT_TRUE(settings_store::own_store_path()
                == settings_store::real_user_path() + L"\\" + settings_store::kContainer + L"\\" + settings_store::own_run_name());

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
