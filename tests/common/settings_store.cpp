#include "settings_store.h"

#include <iostream>

#ifdef _WIN32

#include <windows.h>
#include <winternl.h>

#include <atomic>
#include <cstring>
#include <cwchar>
#include <vector>

namespace {

constexpr wchar_t kUsers[] = L"\\REGISTRY\\USER\\";
constexpr wchar_t kAppStore[] = L"\\Software\\magiclantern";  // the organisation names of the app start so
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
std::wstring g_run_name;
std::wstring g_own_path;
std::wstring g_real_path;

wchar_t g_watched[kPathChars];      // full path prefix of the user's own MLVApp settings
size_t g_watched_length = 0;
std::atomic<int> g_registry_opens{0};
std::atomic<int> g_real_opens{0};

// Full path of an open key, cut at `chars`. No allocation: it also runs inside a registry call of any thread.
size_t key_path(HANDLE key, wchar_t * out, size_t chars)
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
    if (length > chars) length = chars;
    std::memcpy(out, buffer + sizeof(ULONG), length * sizeof(wchar_t));
    return length;
}

void note_open(NTSTATUS status, PHANDLE opened, POBJECT_ATTRIBUTES attributes)
{
    g_registry_opens.fetch_add(1);
    wchar_t path[kPathChars];
    size_t length = 0;
    if (status >= 0 && opened && *opened) {
        length = key_path(*opened, path, kPathChars);
    }
    if (length == 0 && attributes && attributes->ObjectName) {
        // An open that failed still asked for the key: put the name together from the request.
        if (attributes->RootDirectory) {
            length = key_path(attributes->RootDirectory, path, kPathChars);
        }
        const wchar_t * name = attributes->ObjectName->Buffer;
        const size_t name_length = attributes->ObjectName->Length / sizeof(wchar_t);
        if (length > 0 && length < kPathChars) path[length++] = L'\\';
        for (size_t i = 0; i < name_length && length < kPathChars; ++i) {
            if (name[i] == L'\\' && length > 0 && path[length - 1] == L'\\') continue;
            path[length++] = name[i];
        }
    }
    if (length >= g_watched_length
        && CompareStringOrdinal(path, static_cast<int>(g_watched_length), g_watched, static_cast<int>(g_watched_length), TRUE)
               == CSTR_EQUAL) {
        g_real_opens.fetch_add(1);
    }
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
    const std::wstring watched = kUsers + g_real_path + kAppStore;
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
    const size_t length = key_path(key, path, kPathChars);
    const size_t prefix = std::wcslen(kUsers);
    if (length <= prefix || length >= kPathChars
        || CompareStringOrdinal(path, static_cast<int>(prefix), kUsers, static_cast<int>(prefix), TRUE) != CSTR_EQUAL) {
        return std::wstring();
    }
    return std::wstring(path + prefix, length - prefix);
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

// True only when this program made the key `name` for a process that is gone. A process id can come back, so the
// creation time is part of the name. In doubt the answer is false and the key stays.
bool is_leftover(const std::wstring & name)
{
    unsigned long pid = 0;
    unsigned long long created = 0;
    if (std::swscanf(name.c_str(), L"run-%lu-%16llx", &pid, &created) != 2 || run_name(pid, created) != name) return false;
    const HANDLE process = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!process) return GetLastError() == ERROR_INVALID_PARAMETER;  // no process has this id
    unsigned long long now = 0;
    const bool gone = (creation_time(process, &now) && now != created) || WaitForSingleObject(process, 0) == WAIT_OBJECT_0;
    CloseHandle(process);
    return gone;
}

void remove_leftovers()
{
    std::vector<std::wstring> leftovers;
    wchar_t name[256];
    for (DWORD index = 0;; ++index) {
        DWORD length = 256;
        if (RegEnumKeyExW(g_container, index, name, &length, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS) break;
        if (is_leftover(name)) leftovers.push_back(name);
    }
    for (const std::wstring & leftover : leftovers) RegDeleteTreeW(g_container, leftover.c_str());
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
    if (!complaint.empty()) std::cerr << "[ERROR] SETTINGS_STORE " << complaint << std::endl;
    // HKEY_CURRENT_USER stays on the removed key: an open by a late destructor fails, it does not reach the user's store.
    const LSTATUS removed = RegDeleteTreeW(g_container, g_run_name.c_str());
    if (removed != ERROR_SUCCESS) std::cerr << "[settings_store] the key of this run stays, error " << removed << std::endl;
    remove_leftovers();
    return exit_code == 0 && !complaint.empty() ? kReachedExitCode : exit_code;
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

#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

namespace {

QString g_directory;
int g_lock = -1;

QString lock_file(const QString & directory) { return directory + QStringLiteral("/lock"); }

// A live run holds a lock in its directory; the kernel gives the lock back when the process ends, however it ends.
void remove_leftovers()
{
    const QFileInfoList found = QDir(QDir::tempPath()).entryInfoList(
        QStringList() << QStringLiteral("mlvapp-console-tests-settings-*"), QDir::Dirs | QDir::NoSymLinks);
    for (const QFileInfo & entry : found) {
        if (entry.ownerId() != geteuid()) continue;
        const int lock = open(lock_file(entry.absoluteFilePath()).toLocal8Bit().constData(), O_RDWR | O_CLOEXEC);
        if (lock < 0) continue;
        if (flock(lock, LOCK_EX | LOCK_NB) == 0) QDir(entry.absoluteFilePath()).removeRecursively();
        close(lock);
    }
}

} // namespace

namespace settings_store {

bool take_own_store(std::string * error)
{
    remove_leftovers();
    QByteArray name = (QDir::tempPath() + QStringLiteral("/mlvapp-console-tests-settings-XXXXXX")).toLocal8Bit();
    if (!mkdtemp(name.data())) {
        if (error) *error = "mkdtemp failed";
        return false;
    }
    g_directory = QString::fromLocal8Bit(name);
    g_lock = open(lock_file(g_directory).toLocal8Bit().constData(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (g_lock < 0 || flock(g_lock, LOCK_EX | LOCK_NB) != 0) {
        if (error) *error = "the lock of the settings directory failed";
        return false;
    }
#ifdef __APPLE__
    return qputenv("CFFIXED_USER_HOME", name);
#else
    return qputenv("XDG_CONFIG_HOME", name);
#endif
}

int finish(int exit_code)
{
    QDir(g_directory).removeRecursively();
    close(g_lock);
    remove_leftovers();
    return exit_code;
}

std::string guard_complaint() { return std::string(); }
int real_store_opens() { return 0; }

} // namespace settings_store

#endif
