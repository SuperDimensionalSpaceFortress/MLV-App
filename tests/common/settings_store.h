#ifndef MLV_APP_TEST_SETTINGS_STORE_H
#define MLV_APP_TEST_SETTINGS_STORE_H

// CONSOLE-TESTS-RESTORE-PLAYBACK-SETTINGS-1: a settings store of its own for each run of a test program.
//
// The app opens its settings as QSettings( UserScope, org, app ), which is HKEY_CURRENT_USER on Windows whatever
// QSettings::setPath says. take_own_store() therefore points HKEY_CURRENT_USER of THIS process at a key of its own,
//   HKEY_CURRENT_USER\Software\MLVApp-console-tests\run-<pid>-<process creation time>
// and finish() removes that key. Child processes do not inherit the redirection: a child that is this program calls
// take_own_store() itself. Outside Windows the store is a directory, named in the variable that the settings code reads.
//
// A killed run leaves its one key. Each later run removes the keys whose process is gone, at its start and at its end.
//
// The guard (Windows) counts each open of the user's own MLVApp settings, reads included, and finish() fails the run for
// one. It sees every registry call that goes through kernelbase or advapi32, from any module of this process, after
// take_own_store(). It does not see: code that runs before main(), a direct call of ntdll, another program that this one
// starts, and a server process (COM, WMI) that opens the key for it.

#include <string>

namespace settings_store {

constexpr int kRefusedExitCode = 87;  // the run got no store of its own and did not start
constexpr int kReachedExitCode = 4;   // code of the run reached the user's own store

// First statement of main(), before any QSettings object. False with a message: do not run.
bool take_own_store(std::string * error);

// Last statement of main(). Removes the store and returns the exit code of the run.
int finish(int exit_code);

// "" while the guard is armed and nothing reached the user's own store, else what is wrong.
std::string guard_complaint();

// Opens of the user's own MLVApp settings by this process so far.
int real_store_opens();

#ifdef _WIN32
// Names a key below HKEY_USERS that stands in for HKEY_CURRENT_USER of the real user. Only the rows that kill a run set it.
constexpr wchar_t kStandInVariable[] = L"MLVAPP_TEST_SETTINGS_STAND_IN";
constexpr wchar_t kContainer[] = L"Software\\MLVApp-console-tests";

// Key paths below HKEY_USERS: of the user's own HKEY_CURRENT_USER, of the store of this run, and of what
// HKEY_CURRENT_USER is at this moment.
std::wstring real_user_path();
std::wstring own_store_path();
std::wstring current_user_path();

// The name a run's key has, for this process.
std::wstring own_run_name();
#endif

} // namespace settings_store

#endif
