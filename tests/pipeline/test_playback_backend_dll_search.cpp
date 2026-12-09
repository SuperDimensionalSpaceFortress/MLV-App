// PLAYBACK-BACKEND-SETTING-UI-1 r10 (fable B1 on da7f8727): the default start's CUDA probe loaded igpu_recon_cuda.dll by
// bare name (LoadLibraryA), so Windows searched the working directory and PATH, and a DLL of that name planted there was
// loaded (its DllMain run) on every Auto start of a release that ships none. The loader now takes the default DLL ONLY from
// the application directory, by absolute path, with LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS so
// its own dependencies never resolve from the working directory or PATH either.
//
// Every load is observed through ntdll's DLL load notification (LdrRegisterDllNotification), so a DLL that is loaded and
// freed again inside the probe is still seen. The planted DLLs are copies of MinGW runtime DLLs this test binary already
// has loaded (libwinpthread-1.dll, libgcc_s_seh-1.dll): real DLLs on every host that runs this suite, harmless to load.

#include "../common/minitest.h"

#include "../../platform/qt/AutomationSettings.h"
#include "../../platform/qt/PlaybackBackend.h"
#include "../../src/mlv/llrawproc/llrawproc.h"

#include <QByteArray>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QList>
#include <QString>
#include <QStringList>
#include <QUuid>

#include <algorithm>
#include <cstring>
#include <string>

#ifdef _WIN32
#include <windows.h>

extern "C" int llrpResetGpuExportBackendForTesting(void);

#define ASSERT_QSTR_EQ(EXPECTED, ACTUAL) \
    ASSERT_EQ(std::string(QString(EXPECTED).toStdString()), std::string(QString(ACTUAL).toStdString()))

namespace
{

// ntdll's documented notification types (LdrRegisterDllNotification, winternl-style).
struct NtUnicodeString
{
    USHORT Length;          // bytes, without a terminator
    USHORT MaximumLength;
    PWSTR Buffer;
};

struct DllLoadedData
{
    ULONG Flags;
    const NtUnicodeString *FullDllName;
    const NtUnicodeString *BaseDllName;
    PVOID DllBase;
    ULONG SizeOfImage;
};

typedef VOID (CALLBACK *DllNotificationFn)(ULONG reason, const DllLoadedData *data, PVOID context);
typedef LONG (NTAPI *RegisterDllNotificationFn)(ULONG flags, DllNotificationFn fn, PVOID context, PVOID *cookie);
typedef LONG (NTAPI *UnregisterDllNotificationFn)(PVOID cookie);

constexpr ULONG kReasonLoaded = 1;   // LDR_DLL_NOTIFICATION_REASON_LOADED
constexpr int kSlots = 128;
constexpr int kSlotChars = 1024;

// Written under the loader lock: fixed slots, no allocation.
wchar_t g_loadedPaths[kSlots][kSlotChars];
volatile LONG g_loadedCount = 0;

VOID CALLBACK onDllNotification(ULONG reason, const DllLoadedData *data, PVOID)
{
    if (reason != kReasonLoaded || !data || !data->FullDllName || !data->FullDllName->Buffer) return;
    const LONG slot = InterlockedIncrement(&g_loadedCount) - 1;
    if (slot < 0 || slot >= kSlots) return;
    const int chars = std::min<int>(data->FullDllName->Length / static_cast<int>(sizeof(wchar_t)), kSlotChars - 1);
    std::memcpy(g_loadedPaths[slot], data->FullDllName->Buffer, static_cast<size_t>(chars) * sizeof(wchar_t));
    g_loadedPaths[slot][chars] = 0;
}

// Records every DLL the process maps while it lives.
struct LoadWatch
{
    PVOID cookie = nullptr;
    UnregisterDllNotificationFn unregister = nullptr;

    LoadWatch()
    {
        g_loadedCount = 0;
        const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        if (!ntdll) return;
        const RegisterDllNotificationFn reg =
            reinterpret_cast<RegisterDllNotificationFn>(reinterpret_cast<void *>(GetProcAddress(ntdll, "LdrRegisterDllNotification")));
        unregister =
            reinterpret_cast<UnregisterDllNotificationFn>(reinterpret_cast<void *>(GetProcAddress(ntdll, "LdrUnregisterDllNotification")));
        if (reg && reg(0, &onDllNotification, nullptr, &cookie) != 0) cookie = nullptr;
    }
    ~LoadWatch()
    {
        if (cookie && unregister) unregister(cookie);
    }
    bool active() const { return cookie != nullptr; }

    // Every DLL loaded from under dir, ';'-joined ("" = none).
    std::string loadedUnder(const QString &dir) const
    {
        const QString prefix = QDir::toNativeSeparators(QDir::cleanPath(dir)).toLower() + QLatin1Char('\\');
        const LONG loaded = g_loadedCount;
        const LONG count = std::min<LONG>(loaded, kSlots);
        QStringList hits;
        for (LONG i = 0; i < count; ++i)
        {
            const QString path = QString::fromWCharArray(g_loadedPaths[i]);
            if (QDir::toNativeSeparators(path).toLower().startsWith(prefix)) hits << path;
        }
        return hits.join(QLatin1Char(';')).toStdString();
    }
};

QString exeDir()
{
    wchar_t path[4096];
    const DWORD n = GetModuleFileNameW(nullptr, path, 4096);
    if (n == 0 || n >= 4096) return QString();
    return QFileInfo(QString::fromWCharArray(path, static_cast<int>(n))).absolutePath();
}

QString loadedModulePath(const wchar_t *name)
{
    const HMODULE module = GetModuleHandleW(name);
    if (!module) return QString();
    wchar_t path[4096];
    const DWORD n = GetModuleFileNameW(module, path, 4096);
    if (n == 0 || n >= 4096) return QString();
    return QString::fromWCharArray(path, static_cast<int>(n));
}

const char *const kDllPathNames[] = {"MLVAPP_GPU_PLAYBACK_RECON_DLL", "MLVAPP_GPU_RECON_DLL", "MLVAPP_GPU_EXPORT_DLL"};

// A fresh temp root, the working directory, PATH and the DLL-path variables restored, the loader reset both ways, and every
// file planted beside the test binary removed again.
struct DllSearchScope
{
    struct Entry { QByteArray name; bool wasSet; QByteArray value; };
    QList<Entry> saved;
    QString root;
    QString previousCwd;
    std::wstring previousPath;
    bool pathWasSet = false;
    QStringList plantedBesideExe;

    DllSearchScope()
    {
        for (const char *name : kDllPathNames)
        {
            saved.append({QByteArray(name), qEnvironmentVariableIsSet(name), qgetenv(name)});
            qunsetenv(name);
        }
        root = QDir::tempPath() + QStringLiteral("/mlvapp-dll-search-") + QUuid::createUuid().toString(QUuid::WithoutBraces);
        QDir().mkpath(root);
        previousCwd = QDir::currentPath();
        wchar_t buffer[32768];
        const DWORD n = GetEnvironmentVariableW(L"PATH", buffer, 32768);
        pathWasSet = n > 0 && n < 32768;
        if (pathWasSet) previousPath.assign(buffer, n);
        llrpSetGpuCudaSuppressed(0);
        llrpResetGpuExportBackendForTesting();
    }
    ~DllSearchScope()
    {
        llrpResetGpuExportBackendForTesting();
        QDir::setCurrent(previousCwd);
        SetEnvironmentVariableW(L"PATH", pathWasSet ? previousPath.c_str() : nullptr);
        for (const QString &file : plantedBesideExe) QFile::remove(file);
        QDir(root).removeRecursively();
        for (const Entry &e : saved)
        {
            if (e.wasSet) qputenv(e.name.constData(), e.value);
            else qunsetenv(e.name.constData());
        }
    }

    QString dir(const QString &leaf) const
    {
        const QString path = QDir(root).filePath(leaf);
        QDir().mkpath(path);
        return path;
    }
};

QString besideExe()
{
    return QDir(exeDir()).filePath(QStringLiteral("igpu_recon_cuda.dll"));
}

} // namespace

// (a) none beside the exe, one in the working directory: nothing is loaded and the backend is not installed.
TEST(PlaybackBackendDllSearch, AMarkerInTheWorkingDirectoryIsNeverLoadedWhenNoneIsBesideTheExe)
{
    DllSearchScope scope;
    if (QFileInfo::exists(besideExe())) SKIP_TEST("a backend DLL is deployed beside the test binary");
    const QString marker = loadedModulePath(L"libwinpthread-1.dll");
    if (marker.isEmpty()) SKIP_TEST("libwinpthread-1.dll is not loaded (static MinGW runtime)");
    const QString cwd = scope.dir(QStringLiteral("cwd"));
    ASSERT_TRUE(QFile::copy(marker, QDir(cwd).filePath(QStringLiteral("igpu_recon_cuda.dll"))));
    ASSERT_TRUE(QDir::setCurrent(cwd));

    LoadWatch watch;
    ASSERT_TRUE(watch.active());
    double ms = 0.0;
    ASSERT_EQ(0, llrpGpuPlaybackReconProbeBackend("cuda", &ms));
    ASSERT_EQ(std::string(), watch.loadedUnder(scope.root));
    ASSERT_EQ(0, llrpGpuPlaybackReconBackendInstalled());

    // the default start reads it as not installed, and still loads nothing from the working directory
    struct OpenGlProbeGuard
    {
        ~OpenGlProbeGuard() { playback_backend::setOpenGlProbeForTesting(nullptr); }
    } openGlGuard;
    playback_backend::setOpenGlProbeForTesting([](QString *reason) {
        if (reason) *reason = QString::fromLatin1(playback_backend::kReasonNoHardwareOpenGl);
        return playback_backend::Probe::OpenGl::Unavailable;
    });
    automation_settings::isolate(scope.dir(QStringLiteral("settings")));
    playback_backend::applyAtStartup(false, false);
    automation_settings::releaseForTest();
    ASSERT_EQ(std::string(), watch.loadedUnder(scope.root));
    ASSERT_TRUE(playback_backend::sessionProbe().cuda == playback_backend::Probe::Cuda::Unavailable);
    ASSERT_QSTR_EQ(QStringLiteral("not installed"), playback_backend::sessionProbe().reason);
    ASSERT_QSTR_EQ(QStringLiteral("CPU (Auto: not installed)"), playback_backend::sessionDecision().label);
}

// (b) the same with the marker in a PATH directory (and an empty working directory).
TEST(PlaybackBackendDllSearch, AMarkerOnPathIsNeverLoadedWhenNoneIsBesideTheExe)
{
    DllSearchScope scope;
    if (QFileInfo::exists(besideExe())) SKIP_TEST("a backend DLL is deployed beside the test binary");
    const QString marker = loadedModulePath(L"libwinpthread-1.dll");
    if (marker.isEmpty()) SKIP_TEST("libwinpthread-1.dll is not loaded (static MinGW runtime)");
    const QString onPath = scope.dir(QStringLiteral("on-path"));
    ASSERT_TRUE(QFile::copy(marker, QDir(onPath).filePath(QStringLiteral("igpu_recon_cuda.dll"))));
    ASSERT_TRUE(QDir::setCurrent(scope.dir(QStringLiteral("cwd"))));
    const std::wstring path = QDir::toNativeSeparators(onPath).toStdWString() + L";" + scope.previousPath;
    ASSERT_TRUE(SetEnvironmentVariableW(L"PATH", path.c_str()) != 0);

    LoadWatch watch;
    ASSERT_TRUE(watch.active());
    double ms = 0.0;
    ASSERT_EQ(0, llrpGpuPlaybackReconProbeBackend("cuda", &ms));
    ASSERT_EQ(std::string(), watch.loadedUnder(scope.root));
    ASSERT_EQ(0, llrpGpuPlaybackReconBackendInstalled());
}

// (c) the backend DLL IS beside the exe, and imports a DLL that exists only in the working directory: that dependency is
// never loaded (the app-directory DLL then fails to load: unavailable). X is a copy of libgcc_s_seh-1.dll whose import of
// libwinpthread-1.dll is renamed to mlvplantdep-r10.dll (same length); the planted dependency is a copy of libwinpthread.
TEST(PlaybackBackendDllSearch, APlantedDependencyInTheWorkingDirectoryIsNotLoadedWithTheAppDirDll)
{
    DllSearchScope scope;
    const QString target = besideExe();
    if (QFileInfo::exists(target)) SKIP_TEST("a backend DLL is deployed beside the test binary");
    const QString gcc = loadedModulePath(L"libgcc_s_seh-1.dll");
    const QString pthread = loadedModulePath(L"libwinpthread-1.dll");
    if (gcc.isEmpty() || pthread.isEmpty()) SKIP_TEST("the MinGW runtime DLLs are not loaded (static MinGW runtime)");

    QFile in(gcc);
    ASSERT_TRUE(in.open(QIODevice::ReadOnly));
    QByteArray image = in.readAll();
    in.close();
    const QByteArray from("libwinpthread-1.dll");
    const QByteArray to("mlvplantdep-r10.dll");
    ASSERT_EQ(from.size(), to.size());
    ASSERT_TRUE(image.contains(from));
    image.replace(from, to);
    QFile out(target);
    ASSERT_TRUE(out.open(QIODevice::WriteOnly));
    scope.plantedBesideExe << target;
    ASSERT_EQ(static_cast<qint64>(image.size()), out.write(image));
    out.close();

    const QString cwd = scope.dir(QStringLiteral("cwd"));
    ASSERT_TRUE(QFile::copy(pthread, QDir(cwd).filePath(QStringLiteral("mlvplantdep-r10.dll"))));
    ASSERT_TRUE(QDir::setCurrent(cwd));

    ASSERT_EQ(1, llrpGpuPlaybackReconBackendInstalled());
    LoadWatch watch;
    ASSERT_TRUE(watch.active());
    double ms = 0.0;
    ASSERT_EQ(0, llrpGpuPlaybackReconProbeBackend("cuda", &ms));
    ASSERT_EQ(std::string(), watch.loadedUnder(scope.root));
}

// An explicit MLVAPP_GPU_PLAYBACK_RECON_DLL stays the user's own choice: it is loaded as given, wherever it is.
TEST(PlaybackBackendDllSearch, AnExplicitDllPathIsStillLoadedAsTheUsersOwnChoice)
{
    DllSearchScope scope;
    const QString marker = loadedModulePath(L"libwinpthread-1.dll");
    if (marker.isEmpty()) SKIP_TEST("libwinpthread-1.dll is not loaded (static MinGW runtime)");
    const QString mine = QDir(scope.dir(QStringLiteral("mine"))).filePath(QStringLiteral("my_backend.dll"));
    ASSERT_TRUE(QFile::copy(marker, mine));
    qputenv("MLVAPP_GPU_PLAYBACK_RECON_DLL", QDir::toNativeSeparators(mine).toLocal8Bit());
    ASSERT_EQ(-1, llrpGpuPlaybackReconBackendInstalled());

    LoadWatch watch;
    ASSERT_TRUE(watch.active());
    double ms = 0.0;
    ASSERT_EQ(0, llrpGpuPlaybackReconProbeBackend("cuda", &ms));   // no igpu_recon_* symbols: unavailable
    ASSERT_TRUE(watch.loadedUnder(scope.root).find("my_backend.dll") != std::string::npos);
}

extern "C" int llrpGpuReconDllAttributesPresentForTesting(unsigned long attributes, unsigned long last_error);

// r11 (adversary A4 on 115f56f4): GetFileAttributesW failing with ERROR_ACCESS_DENIED on a real application-directory DLL read
// as "not installed", and the GUI disabled CUDA on that. Only an observed absence (file or path not found) or a directory is
// "not there"; any other failure may hide a real DLL, so the loader tries the absolute path and reports a failed load instead.
TEST(PlaybackBackendDllSearch, OnlyAnObservedAbsenceReadsAsNotInstalled)
{
    struct Row { unsigned long attributes; unsigned long error; int present; };
    const Row rows[] = {
        { INVALID_FILE_ATTRIBUTES, ERROR_FILE_NOT_FOUND, 0 },
        { INVALID_FILE_ATTRIBUTES, ERROR_PATH_NOT_FOUND, 0 },
        { INVALID_FILE_ATTRIBUTES, ERROR_ACCESS_DENIED, 1 },
        { INVALID_FILE_ATTRIBUTES, ERROR_SHARING_VIOLATION, 1 },
        { INVALID_FILE_ATTRIBUTES, ERROR_BAD_NETPATH, 1 },
        { FILE_ATTRIBUTE_NORMAL, 0, 1 },
        { FILE_ATTRIBUTE_ARCHIVE | FILE_ATTRIBUTE_READONLY, 0, 1 },
        { FILE_ATTRIBUTE_DIRECTORY, 0, 0 },
    };
    for (const Row &row : rows)
        ASSERT_EQ(row.present, llrpGpuReconDllAttributesPresentForTesting(row.attributes, row.error));
}

extern "C" int llrpGpuReconAppDirDllPresentWithCapacityForTesting(unsigned long cap);

// r11 (adversary A5 on 73f48105): GetModuleFileNameW returning a truncated path (a buffer too small for it) read as "not
// installed". A path that cannot be formed is unknown (-1), not an observed absence; the loader loads only on 1. With the full
// buffer this test binary's directory has no igpu_recon_cuda.dll: an observed absence (0).
TEST(PlaybackBackendDllSearch, APathThatCannotBeFormedIsUnknownNotNotInstalled)
{
    ASSERT_EQ(-1, llrpGpuReconAppDirDllPresentWithCapacityForTesting(0));
    ASSERT_EQ(-1, llrpGpuReconAppDirDllPresentWithCapacityForTesting(4));     // the module path is truncated
    wchar_t self[4096];
    const DWORD selfChars = GetModuleFileNameW(NULL, self, 4096);
    ASSERT_TRUE(selfChars > 0 && selfChars < 4096);
    DWORD dirEnd = 0;
    for (DWORD i = 0; i < selfChars; ++i)
        if (self[i] == L'\\' || self[i] == L'/') dirEnd = i + 1;
    // a buffer that holds the module path (and its NUL) but not <dir>\igpu_recon_cuda.dll (19 characters and a NUL)
    if (selfChars + 1 < dirEnd + 20)
        ASSERT_EQ(-1, llrpGpuReconAppDirDllPresentWithCapacityForTesting(selfChars + 1));
    const QString exeDir = QString::fromWCharArray(self, static_cast<int>(dirEnd));
    if (QFileInfo::exists(exeDir + QStringLiteral("igpu_recon_cuda.dll")))
        SKIP_TEST("an igpu_recon_cuda.dll sits beside this test binary");
    ASSERT_EQ(0, llrpGpuReconAppDirDllPresentWithCapacityForTesting(4096));
}

#endif // _WIN32
