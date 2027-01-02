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
// A killed run leaves its one key. Each later run removes the keys whose process is gone, at its start and at its end. A
// key that holds the key of a live run (a child that outlived its parent) stays until that run is gone too.
//
// The guard (Windows) counts each request to open the user's own MLVApp settings, for reading or writing and whether the
// key exists or not, and finish() fails the run for one. It sees every registry call that goes through kernelbase or
// advapi32, from any module of this process, after take_own_store(). It does not see: code that runs before that call (static
// objects, and what main() does in front of it), a direct call of ntdll, another program that this one starts, a server
// process (COM, WMI) that opens the key for it, and the machine-wide settings (HKEY_LOCAL_MACHINE), where QSettings looks for
// a value that the user's store does not have.

#include <string>

namespace settings_store {

constexpr int kRefusedExitCode = 87;    // the run got no store of its own and did not start
constexpr int kReachedExitCode = 88;    // the guard complained; it replaces the exit code of the run
constexpr int kStoreLeftExitCode = 89;  // the run passed, but its store could not be removed

// Called by main() before any QSettings object, test or helper mode. Only code that opens no settings may run in front of it.
// False with a message: do not run.
bool take_own_store(std::string * error);

// Last statement of main(). Removes the store and returns the exit code of the run. A run that ends in std::exit() skips
// it; its store is removed all the same.
int finish(int exit_code);

// "" while the guard is armed and nothing reached the user's own store, else what is wrong.
std::string guard_complaint();

// Requests to open the user's own MLVApp settings by this process so far.
int real_store_opens();

#ifdef _WIN32
constexpr wchar_t kContainer[] = L"Software\\MLVApp-console-tests";

// Names a key below HKEY_USERS that stands in for HKEY_CURRENT_USER of the real user: <SID>\<kContainer>\<more>, any other
// key is refused. Only the rows that kill a run set it.
constexpr wchar_t kStandInVariable[] = L"MLVAPP_TEST_SETTINGS_STAND_IN";

// The value that marks the key of a run. Its data is the name of the key.
constexpr wchar_t kMark[] = L"MLVAppConsoleTestsRun";

// Removing the store of a run: that many tries, that far apart. A run that cannot remove it does this twice, in finish() and
// when the process ends.
constexpr int kRemoveTries = 20;
constexpr int kRemovePauseMs = 50;

// Key paths below HKEY_USERS: of the user's own HKEY_CURRENT_USER, of the store of this run, and of what
// HKEY_CURRENT_USER is at this moment.
std::wstring real_user_path();
std::wstring own_store_path();
std::wstring current_user_path();

// The path that the registry itself has for an existing key below HKEY_USERS, "" when it cannot be opened. An open ignores
// upper and lower case; the path keeps the spelling each key was made with, so HKEY_CURRENT_USER can hold "Software" on one
// machine and "SOFTWARE" on another. The three paths above are spelled that way too.
std::wstring registered_path(const std::wstring & path);

// The name a run's key has, for this process.
std::wstring own_run_name();
#endif

} // namespace settings_store

#endif
