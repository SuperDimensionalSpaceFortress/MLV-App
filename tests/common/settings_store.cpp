#include "settings_store.h"

#include <cstdlib>
#include <iostream>

#ifdef _WIN32

#include "bounded_wait.h"

#include <windows.h>
#include <winternl.h>

#include <atomic>
#include <cstring>
#include <cwchar>
#include <vector>

namespace {

constexpr wchar_t kUsers[] = L"\\REGISTRY\\USER\\";
constexpr wchar_t kOrganisation[] = L"\\Software\\magiclantern";  // the app uses this name and the next one
constexpr wchar_t kOrganisationEnd[] = L".MLVApp";
constexpr size_t kPathChars = 1024;

using NtQueryKeyFn = NTSTATUS(NTAPI *)(HANDLE, int, PVOID, ULONG, PULONG);
using NtOpenKeyFn = NTSTATUS(NTAPI *)(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES);
using NtOpenKeyExFn = NTSTATUS(NTAPI *)(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES, ULONG);
using NtCreateKeyFn = NTSTATUS(NTAPI *)(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES, ULONG, PUNICODE_STRING, ULONG, PULONG);

NtQueryKeyFn g_query_key = nullptr;
NtOpenKeyFn g_open_key = nullptr;
NtOpenKeyExFn g_open_key_ex = nullptr;
NtCreateKeyFn g_create_key = nullptr;

HKEY g_stand_in = nullptr;
HKEY g_container = nullptr;
HKEY g_own = nullptr;
bool g_store_exists = false;
std::wstring g_run_name;
std::wstring g_own_path;
std::wstring g_real_path;

wchar_t g_watched[kPathChars];  // full path of the user's own key for kOrganisation
size_t g_watched_length = 0;
std::atomic<int> g_registry_opens{0};
std::atomic<int> g_real_opens{0};

bool same_text(const wchar_t * a, const wchar_t * b, size_t length)
{
    return CompareStringOrdinal(a, static_cast<int>(length), b, static_cast<int>(length), TRUE) == CSTR_EQUAL;
}

// Full path of an open key, cut at kPathChars. No allocation: it also runs inside a registry call of any thread.
size_t key_path(HANDLE key, wchar_t * out)
{
    alignas(8) unsigned char buffer[sizeof(ULONG) + kPathChars * sizeof(wchar_t)];
    ULONG needed = 0;
    const NTSTATUS status = g_query_key(key, 3 /* KeyNameInformation */, buffer, sizeof(buffer), &needed);
    if (status < 0 && status != static_cast<NTSTATUS>(0x80000005) /* STATUS_BUFFER_OVERFLOW: cut */) {
        return 0;
    }
    ULONG bytes = 0;
    std::memcpy(&bytes, buffer, sizeof(bytes));
    size_t length = bytes / sizeof(wchar_t);
    if (length > kPathChars) length = kPathChars;
    std::memcpy(out, buffer + sizeof(ULONG), length * sizeof(wchar_t));
    return length;
}

// True for the user's own key of the app, or a key below it.
bool is_watched(const wchar_t * path, size_t length)
{
    if (length < g_watched_length || !same_text(path, g_watched, g_watched_length)) return false;
    size_t at = g_watched_length;
    const size_t end = std::wcslen(kOrganisationEnd);
    if (length - at >= end && same_text(path + at, kOrganisationEnd, end)) at += end;
    return at == length || path[at] == L'\\';
}

void note_open(NTSTATUS status, PHANDLE opened, POBJECT_ATTRIBUTES attributes)
{
    g_registry_opens.fetch_add(1);
    wchar_t path[kPathChars];
    size_t length = 0;
    if (status >= 0 && opened && *opened) {
        length = key_path(*opened, path);
    }
    if (length == 0 && attributes && attributes->ObjectName) {
        // An open that failed still asked for the key: put the name together from the request.
        if (attributes->RootDirectory) {
            length = key_path(attributes->RootDirectory, path);
        }
        const wchar_t * name = attributes->ObjectName->Buffer;
        const size_t name_length = attributes->ObjectName->Length / sizeof(wchar_t);
        if (length > 0 && length < kPathChars) path[length++] = L'\\';
        for (size_t i = 0; i < name_length && length < kPathChars; ++i) {
            if (name[i] == L'\\' && length > 0 && path[length - 1] == L'\\') continue;
            path[length++] = name[i];
        }
    }
    if (is_watched(path, length)) g_real_opens.fetch_add(1);
}

NTSTATUS NTAPI watched_open_key(PHANDLE key, ACCESS_MASK access, POBJECT_ATTRIBUTES attributes)
{
    const NTSTATUS status = g_open_key(key, access, attributes);
    note_open(status, key, attributes);
    return status;
}

NTSTATUS NTAPI watched_open_key_ex(PHANDLE key, ACCESS_MASK access, POBJECT_ATTRIBUTES attributes, ULONG options)
{
    const NTSTATUS status = g_open_key_ex(key, access, attributes, options);
    note_open(status, key, attributes);
    return status;
}

NTSTATUS NTAPI watched_create_key(PHANDLE key, ACCESS_MASK access, POBJECT_ATTRIBUTES attributes, ULONG title,
                                  PUNICODE_STRING key_class, ULONG options, PULONG disposition)
{
    const NTSTATUS status = g_create_key(key, access, attributes, title, key_class, options, disposition);
    note_open(status, key, attributes);
    return status;
}

// Points one function that `module` imports at `replacement`, for this process only.
void replace_import(HMODULE module, void * function, void * replacement)
{
    if (!module || !function) return;
    auto * const base = reinterpret_cast<unsigned char *>(module);
    const auto * const dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(base);
    const auto * const nt = reinterpret_cast<const IMAGE_NT_HEADERS *>(base + dos->e_lfanew);
    const IMAGE_DATA_DIRECTORY & directory = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (directory.VirtualAddress == 0) return;
    for (auto * import = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR *>(base + directory.VirtualAddress);
         import->FirstThunk != 0; ++import) {
        for (auto * slot = reinterpret_cast<void **>(base + import->FirstThunk); *slot != nullptr; ++slot) {
            if (*slot != function) continue;
            DWORD protection = 0;
            if (!VirtualProtect(slot, sizeof(*slot), PAGE_READWRITE, &protection)) continue;
            *slot = replacement;
            VirtualProtect(slot, sizeof(*slot), protection, &protection);
        }
    }
}

void arm_guard()
{
    const std::wstring watched = kUsers + g_real_path + kOrganisation;
    if (watched.size() > kPathChars) return;  // guard_complaint() says that the guard is not armed
    std::memcpy(g_watched, watched.data(), watched.size() * sizeof(wchar_t));
    g_watched_length = watched.size();
    for (const wchar_t * name : { L"kernelbase.dll", L"advapi32.dll" }) {
        const HMODULE module = GetModuleHandleW(name);
        replace_import(module, reinterpret_cast<void *>(g_open_key), reinterpret_cast<void *>(&watched_open_key));
        replace_import(module, reinterpret_cast<void *>(g_open_key_ex), reinterpret_cast<void *>(&watched_open_key_ex));
        replace_import(module, reinterpret_cast<void *>(g_create_key), reinterpret_cast<void *>(&watched_create_key));
    }
}

// Path of an open key below HKEY_USERS, "" when it is not below it.
std::wstring users_path(HKEY key)
{
    wchar_t path[kPathChars];
    const size_t length = key_path(key, path);
    const size_t prefix = std::wcslen(kUsers);
    if (length <= prefix || length >= kPathChars || !same_text(path, kUsers, prefix)) return std::wstring();
    return std::wstring(path + prefix, length - prefix);
}

// <SID>\<kContainer>\<more>: a key that a test run made below its own, never a key of the user.
bool is_stand_in_path(const std::wstring & path)
{
    const size_t sid = path.find(L'\\');
    const std::wstring container = std::wstring(settings_store::kContainer) + L"\\";
    return sid != std::wstring::npos && sid > 0 && path.size() > sid + 1 + container.size()
        && same_text(path.c_str() + sid + 1, container.c_str(), container.size());
}

bool creation_time(HANDLE process, unsigned long long * value)
{
    FILETIME created, exited, kernel, user;
    if (!GetProcessTimes(process, &created, &exited, &kernel, &user)) return false;
    *value = (static_cast<unsigned long long>(created.dwHighDateTime) << 32) | created.dwLowDateTime;
    return true;
}

std::wstring run_name(DWORD pid, unsigned long long created)
{
    wchar_t name[64];
    std::swprintf(name, 64, L"run-%lu-%016llx", pid, created);
    return name;
}

enum class Owner { NotARun, Alive, Gone };

// The process that a key is named after. A process id can come back, so the creation time is part of the name. In doubt
// the process is alive.
Owner owner_of(const std::wstring & name)
{
    unsigned long pid = 0;
    unsigned long long created = 0;
    if (std::swscanf(name.c_str(), L"run-%lu-%16llx", &pid, &created) != 2 || pid == 0 || run_name(pid, created) != name) {
        return Owner::NotARun;
    }
    const HANDLE process = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!process) return GetLastError() == ERROR_INVALID_PARAMETER ? Owner::Gone : Owner::Alive;  // the error: no such id
    unsigned long long now = 0;
    const bool gone = (creation_time(process, &now) && now != created) || WaitForSingleObject(process, 0) == WAIT_OBJECT_0;
    CloseHandle(process);
    return gone ? Owner::Gone : Owner::Alive;
}

std::vector<std::wstring> subkeys(HKEY key)
{
    std::vector<std::wstring> names;
    wchar_t name[256];
    for (DWORD index = 0;; ++index) {
        DWORD length = 256;
        if (RegEnumKeyExW(key, index, name, &length, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS) return names;
        names.push_back(name);
    }
}

bool holds_live_run(HKEY key)
{
    for (const std::wstring & name : subkeys(key)) {
        if (owner_of(name) == Owner::Alive) return true;
        HKEY child = nullptr;
        if (RegOpenKeyExW(key, name.c_str(), 0, KEY_READ, &child) != ERROR_SUCCESS) return true;  // in doubt it stays
        const bool live = holds_live_run(child);
        RegCloseKey(child);
        if (live) return true;
    }
    return false;
}

// True for the mark of a run, and for an empty key: a run that was killed before it wrote its mark.
bool is_marked(HKEY key, const std::wstring & name)
{
    DWORD keys = 0, values = 0;
    if (RegQueryInfoKeyW(key, nullptr, nullptr, nullptr, &keys, nullptr, nullptr, &values, nullptr, nullptr, nullptr, nullptr)
        != ERROR_SUCCESS) {
        return false;
    }
    if (keys == 0 && values == 0) return true;
    wchar_t mark[64];
    DWORD size = sizeof(mark);
    return RegGetValueW(key, nullptr, settings_store::kMark, RRF_RT_REG_SZ, nullptr, mark, &size) == ERROR_SUCCESS && name == mark;
}

void remove_leftovers()
{
    for (const std::wstring & name : subkeys(g_container)) {
        HKEY key = nullptr;
        if (owner_of(name) != Owner::Gone || RegOpenKeyExW(g_container, name.c_str(), 0, KEY_READ, &key) != ERROR_SUCCESS) continue;
        const bool leftover = is_marked(key, name) && !holds_live_run(key);
        RegCloseKey(key);
        if (leftover) RegDeleteTreeW(g_container, name.c_str());  // a refusal is no loss: the next run tries again
    }
}

// HKEY_CURRENT_USER stays on the removed key: an open by a late destructor fails, it does not reach the user's store.
bool remove_own_store()
{
    if (!g_store_exists) return true;
    const auto remove = [] {
        const LSTATUS code = RegDeleteTreeW(g_container, g_run_name.c_str());
        g_store_exists = code != ERROR_SUCCESS && code != ERROR_FILE_NOT_FOUND;
        return !g_store_exists;
    };
    return bounded_wait::try_times(settings_store::kRemoveTries, remove, [] { Sleep(settings_store::kRemovePauseMs); });
}

bool refuse(std::string * error, const char * step, LSTATUS code)
{
    if (error) *error = std::string(step) + " failed, error " + std::to_string(code);
    return false;
}

} // namespace

namespace settings_store {

bool take_own_store(std::string * error)
{
    const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    const auto find = [ntdll](const char * name) { return reinterpret_cast<void *>(GetProcAddress(ntdll, name)); };
    g_query_key = reinterpret_cast<NtQueryKeyFn>(find("NtQueryKey"));
    g_open_key = reinterpret_cast<NtOpenKeyFn>(find("NtOpenKey"));
    g_open_key_ex = reinterpret_cast<NtOpenKeyExFn>(find("NtOpenKeyEx"));
    g_create_key = reinterpret_cast<NtCreateKeyFn>(find("NtCreateKey"));
    if (!g_query_key) return refuse(error, "NtQueryKey lookup", ERROR_PROC_NOT_FOUND);

    wchar_t stand_in[kPathChars];
    const DWORD stand_in_length = GetEnvironmentVariableW(kStandInVariable, stand_in, kPathChars);
    if (stand_in_length >= kPathChars) return refuse(error, "stand-in name", ERROR_FILENAME_EXCED_RANGE);
    if (stand_in_length > 0) {
        if (!is_stand_in_path(stand_in)) return refuse(error, "stand-in name", ERROR_BAD_PATHNAME);
        LSTATUS code = RegOpenKeyExW(HKEY_USERS, stand_in, 0, KEY_ALL_ACCESS, &g_stand_in);
        if (code != ERROR_SUCCESS) return refuse(error, "stand-in open", code);
        code = RegOverridePredefKey(HKEY_CURRENT_USER, g_stand_in);
        if (code != ERROR_SUCCESS) return refuse(error, "stand-in override", code);
    }

    unsigned long long created = 0;
    if (!creation_time(GetCurrentProcess(), &created)) return refuse(error, "process creation time", GetLastError());
    g_run_name = run_name(GetCurrentProcessId(), created);

    LSTATUS code = RegCreateKeyExW(HKEY_CURRENT_USER, kContainer, 0, nullptr, 0, KEY_ALL_ACCESS, nullptr, &g_container, nullptr);
    if (code != ERROR_SUCCESS) return refuse(error, "container key", code);
    const std::wstring container_path = users_path(g_container);
    const size_t suffix = std::wcslen(kContainer) + 1;
    if (container_path.size() <= suffix) return refuse(error, "container key path", ERROR_BAD_PATHNAME);
    g_real_path = container_path.substr(0, container_path.size() - suffix);
    remove_leftovers();

    code = RegCreateKeyExW(g_container, g_run_name.c_str(), 0, nullptr, 0, KEY_ALL_ACCESS, nullptr, &g_own, nullptr);
    if (code != ERROR_SUCCESS) return refuse(error, "key of this run", code);
    g_store_exists = true;
    std::atexit([] { remove_own_store(); });  // a refusal below, and a test that ends the process with std::exit()
    code = RegSetValueExW(g_own, kMark, 0, REG_SZ, reinterpret_cast<const BYTE *>(g_run_name.c_str()),
                          static_cast<DWORD>((g_run_name.size() + 1) * sizeof(wchar_t)));
    if (code != ERROR_SUCCESS) return refuse(error, "mark of this run", code);
    g_own_path = users_path(g_own);
    arm_guard();
    code = RegOverridePredefKey(HKEY_CURRENT_USER, g_own);
    if (code != ERROR_SUCCESS) return refuse(error, "RegOverridePredefKey", code);
    if (g_own_path.empty() || current_user_path() != g_own_path) return refuse(error, "redirection check", ERROR_BAD_PATHNAME);
    return true;
}

int finish(int exit_code)
{
    const std::string complaint = guard_complaint();
    const bool removed = remove_own_store();
    remove_leftovers();
    if (!removed) std::cerr << "[ERROR] SETTINGS_STORE the store of this run could not be removed" << std::endl;
    if (!complaint.empty()) {
        std::cerr << "[ERROR] SETTINGS_STORE " << complaint << std::endl;
        return kReachedExitCode;
    }
    return exit_code == 0 && !removed ? kStoreLeftExitCode : exit_code;
}

std::string guard_complaint()
{
    const int before = g_registry_opens.load();
    const std::wstring now = current_user_path();
    if (g_registry_opens.load() == before || g_watched_length == 0) return "the guard is not armed";
    if (real_store_opens() > 0) {
        return "code of this run opened the user's own MLVApp settings, times " + std::to_string(real_store_opens());
    }
    if (now != g_own_path) return "HKEY_CURRENT_USER is no longer the store of this run";
    return std::string();
}

int real_store_opens() { return g_real_opens.load(); }

std::wstring real_user_path() { return g_real_path; }
std::wstring own_store_path() { return g_own_path; }
std::wstring own_run_name() { return g_run_name; }

std::wstring registered_path(const std::wstring & path)
{
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_USERS, path.c_str(), 0, KEY_QUERY_VALUE, &key) != ERROR_SUCCESS) return std::wstring();
    const std::wstring registered = users_path(key);
    RegCloseKey(key);
    return registered;
}

std::wstring current_user_path()
{
    // Not the predefined key itself: an open without a subkey gives the same pseudo handle back.
    HKEY software = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, L"Software", 0, nullptr, 0, KEY_READ, nullptr, &software, nullptr) != ERROR_SUCCESS) {
        return std::wstring();
    }
    const std::wstring path = users_path(software);
    RegCloseKey(software);
    const size_t suffix = std::wcslen(L"\\Software");
    return path.size() > suffix ? path.substr(0, path.size() - suffix) : std::wstring();
}

} // namespace settings_store

#else // not Windows

#include <QDir>
#include <QFileInfo>
#include <QString>
#include <QStringList>

#include <cerrno>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

namespace {

QString g_directory;
int g_lock = -1;

// A directory that only this user can write, so what is in it comes from this program.
QString container()
{
    return QDir::tempPath() + QStringLiteral("/mlvapp-console-tests-settings-") + QString::number(geteuid());
}

int locked_file(const QString & path, int how)
{
    const int file = open(path.toLocal8Bit().constData(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (file >= 0 && flock(file, how) != 0) {
        close(file);
        return -1;
    }
    return file;
}

// Held while a store is made or removed, so a store without its lock file is one whose making was cut off.
struct SetupLock
{
    SetupLock() : file(locked_file(container() + QStringLiteral("/setup.lock"), LOCK_EX)) {}
    ~SetupLock() { if (file >= 0) close(file); }
    int file;
};

// A live run holds the lock of its store; the kernel gives the lock back when the process ends, however it ends.
void remove_leftovers()
{
    const QFileInfoList found = QDir(container()).entryInfoList(QStringList() << QStringLiteral("run-*"), QDir::Dirs | QDir::NoSymLinks);
    for (const QFileInfo & entry : found) {
        const QString path = entry.absoluteFilePath();
        const int lock = open((path + QStringLiteral("/lock")).toLocal8Bit().constData(), O_RDWR | O_CLOEXEC | O_NOFOLLOW);
        const bool gone = lock < 0 ? errno == ENOENT : flock(lock, LOCK_EX | LOCK_NB) == 0;
        if (gone) QDir(path).removeRecursively();
        if (lock >= 0) close(lock);
    }
}

bool remove_own_store()
{
    if (g_directory.isEmpty()) return true;
    const SetupLock setup;
    const bool removed = QDir(g_directory).removeRecursively();
    if (g_lock >= 0) close(g_lock);
    g_lock = -1;
    if (removed) g_directory.clear();
    remove_leftovers();
    return removed;
}

bool refuse(std::string * error, const char * step)
{
    if (error) *error = std::string(step) + " failed, error " + std::to_string(errno);
    return false;
}

} // namespace

namespace settings_store {

bool take_own_store(std::string * error)
{
    const QByteArray parent = container().toLocal8Bit();
    struct stat info;
    if (mkdir(parent.constData(), 0700) != 0 && errno != EEXIST) return refuse(error, "settings directory");
    if (lstat(parent.constData(), &info) != 0 || !S_ISDIR(info.st_mode) || info.st_uid != geteuid() || (info.st_mode & 022) != 0) {
        return refuse(error, "settings directory check");
    }
    const SetupLock setup;
    if (setup.file < 0) return refuse(error, "setup lock");
    remove_leftovers();
    QByteArray name = parent + "/run-XXXXXX";
    if (!mkdtemp(name.data())) return refuse(error, "directory of this run");
    g_directory = QString::fromLocal8Bit(name);
    std::atexit([] { remove_own_store(); });
    g_lock = locked_file(g_directory + QStringLiteral("/lock"), LOCK_EX | LOCK_NB);
    if (g_lock < 0) return refuse(error, "lock of this run");
#ifdef __APPLE__
    return qputenv("CFFIXED_USER_HOME", name);  // not tried: no Mac was at hand
#else
    // The second variable names the machine-wide settings, which answer for a value that the store does not have.
    return qputenv("XDG_CONFIG_HOME", name) && qputenv("XDG_CONFIG_DIRS", name + "/system");
#endif
}

int finish(int exit_code)
{
    return !remove_own_store() && exit_code == 0 ? kStoreLeftExitCode : exit_code;
}

std::string guard_complaint() { return std::string(); }
int real_store_opens() { return 0; }

} // namespace settings_store

#endif
