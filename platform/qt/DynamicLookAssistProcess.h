#ifndef DYNAMIC_LOOK_ASSIST_PROCESS_H
#define DYNAMIC_LOOK_ASSIST_PROCESS_H

/* PLAYBACK-CUDA-BLUR-UPLOAD-STALL-CODE-1: the Keyframed Look Assist sampler in a child process of the player.
 *
 * Why: on Bachelor (CUDA AMaZE) the shadows/highlights blur upload stalled once per clip for 0.2-0.9 s in 14 of 17 runs
 * whose sampler had run inside the player, and in 0 of 29 runs whose sampler had run in a child. What the graphics driver
 * does with the sampler's work in its process is inferred from that, not observed.
 *
 * What: the child is this same executable, started by the sampler thread. It runs the same DynamicLookAssistSampler with the
 * same job and sends the curve back, so the curve is the in-process one. Anything the child cannot take, or any failure,
 * is reported as a reason and the caller samples in-process, once. Cancellation is not a failure.
 *
 * LOOK-ASSIST-SAMPLER-YIELDS-TO-PLAY-1: while Play is on, the child runs below the normal priority class, unless it has been
 * silent for half of its limit (ChildPriority). */

#include "DynamicLookAssistDelivery.h"

#ifdef Q_OS_WIN
#include "AutomationSettings.h"
#include "DetachedThread.h"
#include "DynamicLookAssistSource.h"

#include <QDir>
#include <QFileInfo>
#include <QProcess>
#include <QProcessEnvironment>
#include <QThreadStorage>
#include <QUuid>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <functional>
#include <list>
#include <memory>
#include <new>
#include <string>
#include <vector>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <io.h>

// The limits are on silence, not on the whole job: a long clip may take as long as it needs while samples keep arriving.
struct DynamicLookAssistProcessOptions
{
    int firstSampleMs = 120000;   // from launch to the first sampled frame (opening and indexing the clip)
    int noProgressMs = 60000;     // from one sampled frame to the next, and from the last one to the exit
    QString program;              // empty: this executable (tests name a missing one)
    std::shared_ptr<const std::atomic<bool>> playing;   // whether Play is on; empty: the child never gives way to it
    BOOL (WINAPI *setPriorityClass)(HANDLE, DWORD) = SetPriorityClass;   // tests replace it
};

/* Those limits, as the player applies them at each look: a sample or an exit counts from when it was seen, and one that is
 * first seen at or after its limit came too late. */
class DynamicLookAssistSilence
{
public:
    DynamicLookAssistSilence(int firstSampleMs, int noProgressMs) : m_firstMs(firstSampleMs), m_nextMs(noProgressMs) {}

    // now, here and below: ms since the launch. How long the next wait may be: at most this long, and not past the limit. Before half of
    // it not past that half either, because a child that gave way gets its class back there.
    int waitMs(qint64 now, int most) const
    {
        const qint64 rest = left(now), half = limit() / 2;
        return int(qBound(qint64(0), rest > half ? rest - half : rest, qint64(most)));
    }

    // The reason to give up, or nothing. Asked before anything that was read by now is used, so that nothing late counts.
    QString late(qint64 now) const
    {
        if (left(now) > 0) return {};
        return m_records ? QStringLiteral("no_progress_timeout") : QStringLiteral("first_sample_timeout");
    }

    // Whether half of the limit that runs now has passed since the last sample, or since the launch before the first one.
    bool halfPassed(qint64 now) const { return left(now) <= limit() / 2; }

    // records: the samples read by now, in time.
    void seen(qint64 now, quint32 records)
    {
        if (records == m_records) return;
        if (!m_records) m_first = now;
        m_records = records;
        m_since = now;
    }

    // When the first sample and the last one were seen, for the log: the same numbers that the limits were asked with. -1: none yet.
    qint64 firstSeenMs() const { return m_first; }
    qint64 lastSeenMs() const { return m_records ? m_since : -1; }

private:
    int limit() const { return m_records ? m_nextMs : m_firstMs; }
    qint64 left(qint64 now) const { return limit() - (now - m_since); }

    const int m_firstMs;
    const int m_nextMs;
    qint64 m_first = -1;
    qint64 m_since = 0;
    quint32 m_records = 0;
};

class DynamicLookAssistProcess
{
    using Request = DynamicLookAssistRequest;
    using Delivery = DynamicLookAssistDelivery;
    using Sampler = DynamicLookAssistSampler;
    using Source = DynamicLookAssistSource;

public:
    using Options = DynamicLookAssistProcessOptions;
    using Outcome = Sampler::IsolatedOutcome;

    static QString option() { return QStringLiteral("--look-assist-sampler-child"); }

    // The default options, with a child that gives way to playback while playing is true. The caller keeps the flag up to date.
    static Options yieldingTo(std::shared_ptr<const std::atomic<bool>> playing)
    {
        Options options;
        options.playing = std::move(playing);
        return options;
    }

    // How many lines of the launches may wait for stderr, and how many one launch keeps until its end.
    static constexpr size_t maxLogLines = 256;

    // The tests replace this by one that throws: it is called directly before a thread that writes the lines is made.
    static void (*&beforeLogThread())()
    {
        static void (*hook)() = nullptr;
        return hook;
    }

    // How many threads write lines to stderr: none or one (LogWriter). Nothing in the player waits for it; the tests do.
    static std::atomic<int> &logsUnderWay()
    {
        static std::atomic<int> count{0};
        return count;
    }

    // The control arm: MLVAPP_LOOK_ASSIST_SAMPLER=inprocess keeps the sampler in the player. Any other value is the default.
    static const char *modeSwitchName() { return "MLVAPP_LOOK_ASSIST_SAMPLER"; }

    /* The child sampler for the clip the player has open; an empty function when the switch asks for the in-process one.
     * openClip: that clip, with its processing object; read here only. openStamp: its stamp from when it was opened
     * (SourceWriteGuard::openStamp). No file is touched here. */
    static Sampler::IsolatedSampler childSampler(const mlvObject_t *openClip, const QByteArray &openStamp,
                                                 Request::Writer writer, const Options &options = Options())
    {
        if (qgetenv(modeSwitchName()) == "inprocess") return {};
        OpenClip clip;
        clip.stamp = openStamp;
        clip.read = std::make_shared<const ClipCopy>(*openClip);
        clip.pixelMap = QString::asprintf("%x_%ix%i", openClip->IDNT.cameraModel, openClip->RAWI.raw_info.width,
                                          openClip->RAWI.raw_info.height);
        clip.focusPixels = llrpDetectFocusDotFixMode(const_cast<mlvObject_t *>(openClip));   // it only reads the clip's headers
        clip.frameRate = getMlvFramerate(openClip);
        return [clip, writer, options](const Sampler::Job &job, const std::function<bool()> &cancelled,
                                       const Sampler::ProgressCallback &progress) {
            return run(job, clip, writer, options, cancelled, progress);
        };
    }

    /* In the child's main(), before anything opens a setting: its store is the empty folder run() made for it. False (and the
     * process keeps the native store, so it must end) for any other folder. */
    static bool useChildSettings()
    {
        const QString dir = qEnvironmentVariable("MLVAPP_AUTOMATION_SETTINGS_DIR");
        const auto everything = QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot;
        return QDir::isAbsolutePath(dir) && QDir(dir).exists() && QDir(dir).isEmpty(everything)
            && automation_settings::isolate(dir) == dir;
    }

    /* The child's main(): one request from stdin, progress and the reply on the pipe it was given as stderr. False (and no
     * reply) for any start that is not the player's own. */
    static bool serve(QCoreApplication &app, DynamicLookAssistWorker::Parts parts, Request::Writer writer)
    {
        if (QCoreApplication::instance() != &app || app.inherits("QGuiApplication")
            || QThread::currentThread() != app.thread() || app.thread()->loopLevel() || !parts || !writer)
            return false;
        SetErrorMode(GetErrorMode() | SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);   // a crash ends it, with no dialog
        const auto args = app.arguments();
        if (args.size() != 3 || args.at(1) != option() || args.at(2).isEmpty()) return false;
        const HANDLE input = GetStdHandle(STD_INPUT_HANDLE);
        BOOL contained = FALSE;
        if (!IsProcessInJob(GetCurrentProcess(), nullptr, &contained) || !contained
            || GetFileType(input) != FILE_TYPE_PIPE || GetFileType(GetStdHandle(STD_ERROR_HANDLE)) != FILE_TYPE_PIPE)
            return false;
        const Pipe output;
        if (!output.handle) return false;
        // Stage timing and debug-capture relay are intentionally out of scope for the sampler child
        // (tracked separately under LOOK-ASSIST-CHILD-MEASUREMENT-RELAY-1): never touch player debug outputs.
        qunsetenv("MLVAPP_PIPELINE_CAPTURE_DIR");
        qunsetenv("DUALISO_DEBUG_SOURCE_SMOOTH_DIR");
        qunsetenv("MLVAPP_STAGE_TIMING_FILE");
        qunsetenv("MLVAPP_STAGE_TIMING");

        QByteArray packet;
        char chunk[4096];
        for (;;)
        {
            DWORD count = 0;
            if (!ReadFile(input, chunk, sizeof(chunk), &count, nullptr))
            {
                if (GetLastError() != ERROR_BROKEN_PIPE) return false;
                break;
            }
            if (!count || packet.size() + int(count) > Request::maxBytes) return false;
            packet.append(chunk, int(count));
        }
        const auto response = DynamicLookAssistWorker::sample(
            app, packet, args.at(2), parts, writer, [&output](int completed, int total) {
                output.send(DynamicLookAssistFrames::progress(completed, total));
            });
        return !response.isEmpty() && output.send(DynamicLookAssistFrames::reply(response));
    }

private:
    using ClipCopy = Sampler::ClipCopy;
    using Clock = std::chrono::steady_clock;   // the sampler's

    static qint64 msBetween(Clock::time_point from, Clock::time_point to)
    {
        return std::chrono::duration_cast<std::chrono::milliseconds>(to - from).count();
    }

    // The clip as the player has it open.
    struct OpenClip
    {
        QByteArray stamp;
        std::shared_ptr<const ClipCopy> read;
        QString pixelMap;     // the name, without its suffix, by which the decoder looks for a pixel map (pixelproc.c)
        int focusPixels = 0;  // the mode that a receipt with -1 gets for this clip, as in ReceiptApplier::applyToMlv
        double frameRate = 0.0;
    };

    /* The one way of the launches to the player's stderr. A sampler thread hands its lines over and goes on: a stderr that nobody reads
     * must not hold up the end of the sampler, because closing the app waits for that. One thread writes for the whole process, and it is
     * there only while there is something to write. What cannot be kept or written is lost and counted: when maxLogLines wait already, when
     * there is no memory or no thread for it, or when stderr does not take it. The count is told after the lines that were kept, and again
     * with a later launch when stderr does not take the count. A player that ends before leaves the rest out.
     * A write that waits has the descriptor of stderr, so another part of the player that prints would wait as well, also where its own
     * text still fits. So no write waits for long (Patience): it is given up, and the same line is tried again after a rest.
     * The tag of the lines is not the player's, so that no reader of the player's records counts them. */
    class LogWriter
    {
    public:
        // Waits for nothing but the lock, which nobody holds while writing or allocating. lost: lines that the caller could not keep.
        static void tell(const QString &launch, const std::vector<QByteArray> &texts, quint64 lost) noexcept
        {
            if (texts.empty() && !lost) return;
            std::list<QByteArray> lines;   // so that nothing below allocates
            try
            {
                for (const QByteArray &text : texts)
                    lines.push_back("[look-assist-sampler-timing] launch=" + launch.toLatin1() + ' ' + text + '\n');
            }
            catch (...) {}   // the others are lost
            lost += texts.size() - lines.size();
            Shared &all = shared();
            bool start = false;
            {
                const Hold hold(all.lock);
                while (!lines.empty() && all.lines.size() < maxLogLines) all.lines.splice(all.lines.end(), lines, lines.begin());
                all.lost += lost + lines.size();
                start = logsUnderWay().load() == 0;
                if (start) ++logsUnderWay();
            }
            if (!start) return;
            bool started = false;
            try
            {
                if (const auto hook = beforeLogThread()) hook();
                started = startDetached(writeAll);
            }
            catch (...) {}   // no memory for it
            if (started) return;
            const Hold hold(all.lock);   // no thread, no lines
            all.lost += all.lines.size();
            all.lines.clear();
            --logsUnderWay();
        }

    private:
        struct Shared
        {
            SRWLOCK lock = SRWLOCK_INIT;
            std::list<QByteArray> lines;
            quint64 lost = 0;
            bool piece = false;   // stderr ends in a part of a line of these. Only the thread that writes uses it, and there is only one.
        };

        struct Hold
        {
            SRWLOCK &lock;
            explicit Hold(SRWLOCK &l) noexcept : lock(l) { AcquireSRWLockExclusive(&lock); }
            Hold(const Hold &) = delete;
            Hold &operator=(const Hold &) = delete;
            ~Hold() { ReleaseSRWLockExclusive(&lock); }
        };

        // Never destroyed: the thread can still be there while the program ends.
        static Shared &shared() noexcept
        {
            alignas(Shared) static unsigned char room[sizeof(Shared)];
            static Shared &all = *new (room) Shared;
            return all;
        }

        /* Gives up what the thread that made it writes, when that takes longer than writeMs. Only another thread can do that: a timer of the
         * pool that Windows keeps for this process, which has a thread only while there is something for it. Without a timer, nothing is
         * written. */
        class Patience
        {
        public:
            explicit Patience(bool &piece) noexcept : m_piece(piece)
            {
                if (DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &m_writer, 0, FALSE, DUPLICATE_SAME_ACCESS))
                    m_timer = CreateThreadpoolTimer(giveUp, this, nullptr);
            }
            Patience(const Patience &) = delete;
            Patience &operator=(const Patience &) = delete;
            ~Patience()
            {
                if (m_timer) CloseThreadpoolTimer(m_timer);
                if (m_writer) CloseHandle(m_writer);
            }

            // Whether stderr took all of the line. After a piece of an earlier one it gets an end of line first, so that this one is not the
            // rest of that.
            bool write(const char *line, int size) noexcept { return (!m_piece || put("\n", 1)) && put(line, size); }

        private:
            static constexpr DWORD writeMs = 100, restMs = 400;

            // It asks until stderr takes the text or refuses. One call each time, so no other record lands inside it. Not through the C
            // stream: this thread would have its lock too, and would leave there what was given up.
            bool put(const char *text, int size) noexcept
            {
                while (m_timer)
                {
                    m_gaveUp = false;
                    LARGE_INTEGER due;
                    due.QuadPart = -10000LL * writeMs;
                    FILETIME first{due.LowPart, DWORD(due.HighPart)};
                    SetThreadpoolTimer(m_timer, &first, writeMs, 0);   // again and again: the write may not have begun at the first
                    const int file = _fileno(stderr);
                    const int written = file >= 0 ? _write(file, text, unsigned(size)) : -1;
                    SetThreadpoolTimer(m_timer, nullptr, 0, 0);
                    WaitForThreadpoolTimerCallbacks(m_timer, TRUE);   // so that it gives up nothing later
                    if (written >= 0) m_piece = written < size;   // 0: one byte. _write() leaves out the CR that it adds to the end of the line.
                    if (written >= 0 || !m_gaveUp) return written == size;
                    Sleep(restMs);
                }
                return false;
            }

            static VOID CALLBACK giveUp(PTP_CALLBACK_INSTANCE, PVOID self, PTP_TIMER) noexcept
            {
                auto &patience = *static_cast<Patience *>(self);
                if (CancelSynchronousIo(patience.m_writer)) patience.m_gaveUp = true;
            }

            bool &m_piece;
            HANDLE m_writer = nullptr;
            PTP_TIMER m_timer = nullptr;
            std::atomic<bool> m_gaveUp{false};
        };

        static void writeAll() noexcept
        {
            Shared &all = shared();
            Patience patience(all.piece);
            quint64 unwritten = 0;   // lines that the last write has lost
            bool told = true;        // false: stderr did not take the last count, nor any line since
            for (;;)
            {
                std::list<QByteArray> line;
                quint64 lost = 0;
                {
                    const Hold hold(all.lock);
                    all.lost += unwritten;
                    if (!all.lines.empty()) line.splice(line.end(), all.lines, all.lines.begin());
                    else if (all.lost && told) std::swap(lost, all.lost);
                    else
                    {
                        --logsUnderWay();   // under the lock, so that the next line gets a thread of its own
                        return;
                    }
                }
                if (!line.empty())
                {
                    const bool written = patience.write(line.front().constData(), int(line.front().size()));
                    unwritten = written ? 0 : 1;
                    told = told || written;
                    continue;
                }
                char text[80];
                told = patience.write(text, std::snprintf(text, sizeof(text), "[look-assist-sampler-timing] lines_lost count=%llu\n",
                                                          static_cast<unsigned long long>(lost)));
                unwritten = told ? 0 : lost;
            }
        }
    };

    /* The lines of one launch. They are only kept while the child is there, and LogWriter gets them when the launch has ended, on every
     * way out. */
    struct LaunchLog
    {
        const QString launch;
        std::vector<QByteArray> lines;
        quint64 lost = 0;

        explicit LaunchLog(const QString &name) : launch(name) {}
        LaunchLog(const LaunchLog &) = delete;
        LaunchLog &operator=(const LaunchLog &) = delete;
        ~LaunchLog() { LogWriter::tell(launch, lines, lost); }

        // line() makes the text. When there is no memory for it, the line is lost and nothing else.
        template <typename Line>
        void add(Line line) noexcept
        {
            try
            {
                if (lines.size() < maxLogLines)
                {
                    lines.push_back(line());
                    return;
                }
            }
            catch (...) {}
            ++lost;
        }
    };

    friend struct LookAssistTempFolderTestAccess;

    /* Handle-based creation, identity capture, and recursive removal for a child's temporary folder.
     *
     * Creation uses NtCreateFile(FILE_CREATE) so the directory cannot already exist and its identity is read from the exact
     * handle returned by creation (no path lookup gap). Removal opens the path with \\?\ prefix and without FILE_SHARE_DELETE,
     * verifies the handle's identity (requiring both reads to succeed and match), enumerates children from that handle, opens
     * every child relative to its parent handle via NtCreateFile(RootDirectory) without following reparse points, and deletes
     * each entry and the folder by handle via FileDispositionInfoEx (falling back to FileDispositionInfo). */
    struct TempFolder
    {
        struct DirId
        {
            bool ok = false;
            bool hasWideId = false;
            ULONGLONG wideVolume = 0;
            std::array<BYTE, 16> wideFileId{};
            DWORD volume = 0;
            DWORD indexHigh = 0;
            DWORD indexLow = 0;
            QString volumeGuid;   // lowercase \\?\Volume{GUID} when available

            bool matches(const DirId &other) const
            {
                if (!ok || !other.ok) return false;
                if (hasWideId != other.hasWideId) return false;
                if (volumeGuid != other.volumeGuid) return false;
                if (hasWideId)
                    return wideVolume == other.wideVolume && wideFileId == other.wideFileId;
                return volume == other.volume && indexHigh == other.indexHigh && indexLow == other.indexLow;
            }
        };

        struct NtUnicodeString
        {
            USHORT Length;
            USHORT MaximumLength;
            PWSTR Buffer;
        };
        struct NtObjectAttributes
        {
            ULONG Length;
            HANDLE RootDirectory;
            NtUnicodeString *ObjectName;
            ULONG Attributes;
            PVOID SecurityDescriptor;
            PVOID SecurityQualityOfService;
        };
        struct NtIoStatusBlock
        {
            union {
                LONG Status;
                PVOID Pointer;
            };
            ULONG_PTR Information;
        };
        using NtCreateFileFn = LONG(NTAPI *)(PHANDLE, ACCESS_MASK, NtObjectAttributes *, NtIoStatusBlock *,
                                             PLARGE_INTEGER, ULONG, ULONG, ULONG, ULONG, PVOID, ULONG);

        static NtCreateFileFn ntCreateFile()
        {
            static const NtCreateFileFn fn = [] {
                const FARPROC raw = GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtCreateFile");
                NtCreateFileFn resolved = nullptr;
                std::memcpy(&resolved, &raw, sizeof(resolved));
                return resolved;
            }();
            return fn;
        }

        static std::wstring extendedNativePath(const QString &path)
        {
            std::wstring native = QDir::toNativeSeparators(QDir::cleanPath(path)).toStdWString();
            if (native.compare(0, 4, L"\\\\?\\") == 0) return native;
            if (native.compare(0, 2, L"\\\\") == 0) return L"\\\\?\\UNC\\" + native.substr(2);
            return L"\\\\?\\" + native;
        }

        static std::wstring ntPath(const QString &path)
        {
            std::wstring ext = extendedNativePath(path);
            ext.replace(0, 4, L"\\??\\");
            return ext;
        }

        static QString volumeGuidOf(HANDLE handle)
        {
            std::vector<wchar_t> buffer(512);
            DWORD length = GetFinalPathNameByHandleW(handle, buffer.data(), DWORD(buffer.size()),
                                                     FILE_NAME_NORMALIZED | VOLUME_NAME_GUID);
            if (length >= buffer.size())
            {
                buffer.resize(size_t(length) + 1);
                length = GetFinalPathNameByHandleW(handle, buffer.data(), DWORD(buffer.size()),
                                                   FILE_NAME_NORMALIZED | VOLUME_NAME_GUID);
            }
            if (length == 0 || length >= buffer.size()) return {};
            const QString finalPath = QString::fromWCharArray(buffer.data(), int(length));
            static const QString prefix = QStringLiteral("\\\\?\\Volume{");
            if (!finalPath.startsWith(prefix, Qt::CaseInsensitive)) return {};
            const int close = finalPath.indexOf(QLatin1Char('}'), prefix.size());
            if (close < 0 || (close + 1 < finalPath.size() && finalPath.at(close + 1) != QLatin1Char('\\'))) return {};
            return finalPath.left(close + 1).toLower();
        }

        static DirId readDirId(HANDLE handle)
        {
            DirId id;
            if (handle == INVALID_HANDLE_VALUE || !handle) return id;
            BY_HANDLE_FILE_INFORMATION info = {};
            if (!GetFileInformationByHandle(handle, &info)) return id;
            if (!(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT))
                return id;
            struct WideFileIdInfo
            {
                ULONGLONG VolumeSerialNumber;
                BYTE FileId[16];
            };
            constexpr int kFileIdInfoClass = 18; // FileIdInfo (declared only for _WIN32_WINNT >= 0x0602)
            WideFileIdInfo wide = {};
            if (GetFileInformationByHandleEx(handle, static_cast<FILE_INFO_BY_HANDLE_CLASS>(kFileIdInfoClass), &wide, sizeof(wide)))
            {
                id.hasWideId = true;
                id.wideVolume = wide.VolumeSerialNumber;
                std::memcpy(id.wideFileId.data(), wide.FileId, sizeof(wide.FileId));
            }
            id.volumeGuid = volumeGuidOf(handle);
            id.volume = info.dwVolumeSerialNumber;
            id.indexHigh = info.nFileIndexHigh;
            id.indexLow = info.nFileIndexLow;
            id.ok = true;
            return id;
        }

        static bool markDeleteByHandle(HANDLE handle)
        {
            struct DispositionInfoEx
            {
                DWORD Flags;
            };
            constexpr int kFileDispositionInfoExClass = 21; // FileDispositionInfoEx (Win10+)
            constexpr DWORD kDelete = 0x00000001;
            constexpr DWORD kPosixSemantics = 0x00000002;
            DispositionInfoEx ex{kDelete | kPosixSemantics};
            if (SetFileInformationByHandle(handle, static_cast<FILE_INFO_BY_HANDLE_CLASS>(kFileDispositionInfoExClass), &ex, sizeof(ex)))
                return true;
            FILE_DISPOSITION_INFO legacy = {};
            legacy.DeleteFile = TRUE;
            return SetFileInformationByHandle(handle, FileDispositionInfo, &legacy, sizeof(legacy)) != FALSE;
        }

        static bool createUnique(const QString &parentPath, QString &createdPath, DirId &createdId, HANDLE *outHandle = nullptr)
        {
            createdPath.clear();
            createdId = {};
            if (outHandle) *outHandle = INVALID_HANDLE_VALUE;
            const NtCreateFileFn createFn = ntCreateFile();
            if (!createFn) return false;
            constexpr ULONG kObjCaseInsensitive = 0x00000040UL;
            constexpr ULONG kFileCreate = 0x00000002UL;
            constexpr ULONG kFileDirectoryFile = 0x00000001UL;
            constexpr ULONG kFileSynchronousIoNonalert = 0x00000020UL;
            constexpr ULONG kFileOpenReparsePoint = 0x00200000UL;
            constexpr LONG kStatusObjectNameCollision = LONG(0xC0000035L);

            const QString cleanParent = QDir::cleanPath(QDir::fromNativeSeparators(parentPath));
            const QString prefix = cleanParent.endsWith(QLatin1Char('/')) ? cleanParent : cleanParent + QLatin1Char('/');
            for (int attempt = 0; attempt < 64; ++attempt)
            {
                const QString candidate = prefix + QStringLiteral("MLVApp-")
                    + QString::fromLatin1(QUuid::createUuid().toByteArray(QUuid::Id128).left(12));
                std::wstring nt = ntPath(candidate);
                const size_t byteLen = nt.size() * sizeof(wchar_t);
                if (byteLen == 0 || byteLen >= 65534) return false;
                NtUnicodeString name{USHORT(byteLen), USHORT(byteLen), nt.data()};
                NtObjectAttributes oa{sizeof(oa), nullptr, &name, kObjCaseInsensitive, nullptr, nullptr};
                NtIoStatusBlock iosb = {};
                HANDLE handle = INVALID_HANDLE_VALUE;
                // Omit FILE_SHARE_DELETE so no other process can rename or replace the directory while pinned.
                const LONG status = createFn(&handle, FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES | DELETE | SYNCHRONIZE, &oa, &iosb,
                                             nullptr, FILE_ATTRIBUTE_DIRECTORY, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                             kFileCreate, kFileDirectoryFile | kFileOpenReparsePoint | kFileSynchronousIoNonalert,
                                             nullptr, 0);
                if (status == kStatusObjectNameCollision) continue;
                if (status < 0 || handle == INVALID_HANDLE_VALUE || !handle) return false;
                const DirId id = readDirId(handle);
                if (!id.ok)
                {
                    markDeleteByHandle(handle);
                    CloseHandle(handle);
                    return false;
                }
                if (outHandle) *outHandle = handle;
                else CloseHandle(handle);
                createdPath = candidate;
                createdId = id;
                return true;
            }
            return false;
        }

        // Empties and marks for deletion a directory handle already verified to belong to this launch and pinned without FILE_SHARE_DELETE.
        static bool removeByHandle(HANDLE dir)
        {
            const NtCreateFileFn createFn = ntCreateFile();
            if (!createFn) return false;
            constexpr ULONG kObjCaseInsensitive = 0x00000040UL;
            constexpr ULONG kFileOpen = 0x00000001UL;
            constexpr ULONG kFileDirectoryFile = 0x00000001UL;
            constexpr ULONG kFileSynchronousIoNonalert = 0x00000020UL;
            constexpr ULONG kFileOpenReparsePoint = 0x00200000UL;
            constexpr LONG kStatusObjectNameNotFound = LONG(0xC0000034L);
            constexpr LONG kStatusDeletePending = LONG(0xC0000056L);

            struct ChildEntry
            {
                std::wstring name;
                DWORD attrs;
                LONGLONG fileId;
            };
            std::vector<ChildEntry> children;
            std::vector<unsigned long long> buffer(8192); // 64 KiB, 8-byte aligned
            for (;;)
            {
                const DWORD bufBytes = DWORD(buffer.size() * sizeof(unsigned long long));
                if (!GetFileInformationByHandleEx(dir, FileIdBothDirectoryInfo, buffer.data(), bufBytes))
                {
                    const DWORD err = GetLastError();
                    if (err == ERROR_NO_MORE_FILES) break;
                    if (err == ERROR_MORE_DATA && bufBytes < 1024u * 1024u)
                    {
                        buffer.resize(buffer.size() * 2);
                        continue;
                    }
                    return false;
                }
                DWORD offset = 0;
                for (;;)
                {
                    const auto *entry = reinterpret_cast<const FILE_ID_BOTH_DIR_INFO *>(
                        reinterpret_cast<const char *>(buffer.data()) + offset);
                    const size_t chars = entry->FileNameLength / sizeof(wchar_t);
                    if (chars > 0)
                    {
                        std::wstring name(entry->FileName, chars);
                        if (name != L"." && name != L"..")
                            children.push_back({std::move(name), entry->FileAttributes, entry->FileId.QuadPart});
                    }
                    if (entry->NextEntryOffset == 0) break;
                    offset += entry->NextEntryOffset;
                }
            }

            bool allRemoved = true;
            for (const ChildEntry &childEntry : children)
            {
                if (childEntry.name.empty() || childEntry.name == L"." || childEntry.name == L".."
                    || childEntry.name.find_first_of(L"\\/:") != std::wstring::npos)
                {
                    allRemoved = false;
                    continue;
                }
                std::wstring leaf = childEntry.name;
                const size_t byteLen = leaf.size() * sizeof(wchar_t);
                if (byteLen >= 65534)
                {
                    allRemoved = false;
                    continue;
                }
                const bool isRealDir = (childEntry.attrs & FILE_ATTRIBUTE_DIRECTORY) != 0
                    && (childEntry.attrs & FILE_ATTRIBUTE_REPARSE_POINT) == 0;
                const bool isReadOnly = (childEntry.attrs & FILE_ATTRIBUTE_READONLY) != 0;
                const ACCESS_MASK access = FILE_READ_ATTRIBUTES | DELETE | SYNCHRONIZE
                    | (isRealDir ? FILE_LIST_DIRECTORY : 0)
                    | (isReadOnly ? FILE_WRITE_ATTRIBUTES : 0);
                const ULONG options = kFileOpenReparsePoint | kFileSynchronousIoNonalert
                    | (isRealDir ? kFileDirectoryFile : 0);
                NtUnicodeString name{USHORT(byteLen), USHORT(byteLen), leaf.data()};
                NtObjectAttributes oa{sizeof(oa), dir, &name, kObjCaseInsensitive, nullptr, nullptr};
                NtIoStatusBlock iosb = {};
                HANDLE child = INVALID_HANDLE_VALUE;
                const LONG status = createFn(&child, access, &oa, &iosb, nullptr, 0,
                                             FILE_SHARE_READ | FILE_SHARE_WRITE, kFileOpen, options, nullptr, 0);
                if (status == kStatusObjectNameNotFound || status == kStatusDeletePending) continue;
                if (status < 0 || child == INVALID_HANDLE_VALUE || !child)
                {
                    allRemoved = false;
                    continue;
                }
                BY_HANDLE_FILE_INFORMATION childInfo = {};
                bool ok = false;
                if (GetFileInformationByHandle(child, &childInfo))
                {
                    const LONGLONG actualFileId = LONGLONG((ULONGLONG(childInfo.nFileIndexHigh) << 32)
                                                           | ULONGLONG(childInfo.nFileIndexLow));
                    if (childEntry.fileId == 0 || actualFileId != childEntry.fileId)
                    {
                        CloseHandle(child);
                        allRemoved = false;
                        continue;
                    }
                    const bool actualRealDir = (childInfo.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0
                        && (childInfo.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0;
                    if (actualRealDir)
                    {
                        ok = isRealDir && removeByHandle(child);
                    }
                    else
                    {
                        bool clearedReadOnly = false;
                        if ((childInfo.dwFileAttributes & FILE_ATTRIBUTE_READONLY) != 0 && isReadOnly)
                        {
                            // Never mutate a shared attribute on a hard-linked file (or when link count is unknown).
                            FILE_STANDARD_INFO stdInfo = {};
                            if (GetFileInformationByHandleEx(child, FileStandardInfo, &stdInfo, sizeof(stdInfo))
                                && stdInfo.NumberOfLinks == 1)
                            {
                                FILE_BASIC_INFO basic = {};
                                const DWORD attrs = childInfo.dwFileAttributes & ~FILE_ATTRIBUTE_READONLY;
                                basic.FileAttributes = attrs ? attrs : FILE_ATTRIBUTE_NORMAL;
                                clearedReadOnly = SetFileInformationByHandle(child, FileBasicInfo, &basic, sizeof(basic)) != FALSE;
                            }
                        }
                        ok = markDeleteByHandle(child);
                        if (!ok && clearedReadOnly)
                        {
                            FILE_BASIC_INFO restore = {};
                            restore.FileAttributes = childInfo.dwFileAttributes;
                            SetFileInformationByHandle(child, FileBasicInfo, &restore, sizeof(restore));
                        }
                    }
                }
                CloseHandle(child);
                if (!ok) allRemoved = false;
            }
            return allRemoved && markDeleteByHandle(dir);
        }

        // Whether nothing has that name anymore, or the original folder was removed by handle. Another folder is kept.
        static bool removeIfMatches(const QString &path, const DirId &expected)
        {
            if (!expected.ok) return false;
            const std::wstring native = extendedNativePath(path);
            const HANDLE handle = CreateFileW(native.c_str(), FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES | DELETE | SYNCHRONIZE,
                                              FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                                              FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
            if (handle == INVALID_HANDLE_VALUE)
            {
                const DWORD err = GetLastError();
                return err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND;
            }
            const bool match = readDirId(handle).matches(expected);
            const bool removed = match && removeByHandle(handle);
            CloseHandle(handle);
            return removed;
        }
    };

    /* The folders of this sampler thread's children that could not be removed, as when another program held a file in one. Each is
     * tried again when a later child gets its folder, a few times, and once more when the thread ends: the sampler stops then, and
     * Qt deletes this object on that thread. No try waits for anything. */
    struct Leftovers
    {
        struct Folder
        {
            QString path, launch;
            TempFolder::DirId id;   // of the folder that run() created; its name can be another folder's later
            int tries = 3;
            bool remove() const { return TempFolder::removeIfMatches(path, id); }
        };
        std::vector<Folder> folders;

        static Leftovers &ofThisThread()
        {
            static QThreadStorage<Leftovers> all;
            return all.localData();
        }

        void tryAgain()
        {
            for (auto folder = folders.begin(); folder != folders.end();)
            {
                const bool removed = folder->tries > 0 && folder->tries-- && folder->remove();
                folder = removed ? folders.erase(folder) : folder + 1;
            }
        }

        ~Leftovers()
        {
            for (const Folder &folder : folders)
                if (!folder.remove())
                    LaunchLog(folder.launch).add([&folder]() -> QByteArray {
                        return "folder_not_removed path=" + QDir::toNativeSeparators(folder.path).toLocal8Bit();
                    });
        }
    };

    // Removes the folder that run() made for one child while pinned from creation, or leaves that to Leftovers.
    struct FolderRemoval
    {
        const Leftovers::Folder folder;
        HANDLE pinnedHandle = INVALID_HANDLE_VALUE;
        FolderRemoval(Leftovers::Folder f, HANDLE h) : folder(std::move(f)), pinnedHandle(h) {}
        FolderRemoval(const FolderRemoval &) = delete;
        FolderRemoval &operator=(const FolderRemoval &) = delete;
        ~FolderRemoval()
        {
            bool removed = false;
            if (pinnedHandle != INVALID_HANDLE_VALUE)
            {
                removed = TempFolder::readDirId(pinnedHandle).matches(folder.id)
                    && TempFolder::removeByHandle(pinnedHandle);
                CloseHandle(pinnedHandle);
                pinnedHandle = INVALID_HANDLE_VALUE;
            }
            else
            {
                removed = folder.remove();
            }
            if (!removed) Leftovers::ofThisThread().folders.push_back(folder);
        }
    };

    static Outcome fallback(const QString &reason)
    {
        Outcome outcome;
        outcome.fallback = reason;
        return outcome;
    }

    // Checks whether a pixel map may exist in the player's current folder without traversing junctions, symlinks,
    // or network shares (before the child's silence timer starts). Any non-local cwd, reparse point, or non-absence
    // error fails closed so the caller falls back in-process without blocking.
    static bool pixelMapMayExist(const QString &fileName)
    {
        const DWORD needed = GetCurrentDirectoryW(0, nullptr);
        if (!needed) return true;
        std::vector<wchar_t> cwdBuf(needed);
        const DWORD len = GetCurrentDirectoryW(needed, cwdBuf.data());
        if (!len || len >= needed) return true;
        const QString cwd = QDir::fromNativeSeparators(QString::fromWCharArray(cwdBuf.data(), int(len)));
        if (!Source::localFolder(cwd)) return true;
        const QString fullPath = (cwd.endsWith(QLatin1Char('/')) ? cwd : cwd + QLatin1Char('/')) + fileName;
        const DWORD attrs = GetFileAttributesW(TempFolder::extendedNativePath(fullPath).c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES)
        {
            const DWORD err = GetLastError();
            return err != ERROR_FILE_NOT_FOUND && err != ERROR_PATH_NOT_FOUND;
        }
        return true;
    }

    /* The class at which Windows schedules the child: below normal while Play is on, so that playback gets the processor first, and
     * the class it was started with at any other time. Half of a silence limit without a sample gives that one back too, until the
     * next sample, so the child has the other half at its own class. The limits stay as they are: a frame that needs most of one can
     * still come too late because its child gave way, and is then sampled in-process like after any other timeout.
     * A class that something else gives the child in between is left alone until Play or the silence asks for another one.
     * A change that fails is told and changes nothing else. */
    class ChildPriority
    {
    public:
        // Directly after the launch, while QProcess holds the child, so that the pid is no other process's.
        ChildPriority(LaunchLog &log, qint64 pid, const Options &options)
            : m_log(log), m_playing(options.playing), m_set(options.setPriorityClass ? options.setPriorityClass : SetPriorityClass)
        {
            if (!m_playing) return;
            m_process = OpenProcess(PROCESS_SET_INFORMATION | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, DWORD(pid));
            m_own = m_process ? GetPriorityClass(m_process) : 0;
            if (!m_own) addFailure("priority_not_set", GetLastError());
            m_ownName = higherName(m_own);
        }
        ChildPriority(const ChildPriority &) = delete;
        ChildPriority &operator=(const ChildPriority &) = delete;
        ~ChildPriority() { if (m_process) CloseHandle(m_process); }

        // now: ms since the launch, and the time that the line gives: when the change was decided. Asked again and again; it calls
        // Windows only when the class has to change.
        void apply(qint64 now, const DynamicLookAssistSilence &silence)
        {
            if (!m_ownName) return;
            const bool playing = m_playing->load();
            const bool low = playing && !silence.halfPassed(now);
            if (low == m_low || (low && m_refused)) return;
            const DWORD wanted = low ? DWORD(BELOW_NORMAL_PRIORITY_CLASS) : m_own;
            SetLastError(ERROR_SUCCESS);
            // Read back: in a job with a class of its own Windows accepts the call and changes nothing (error=0 below).
            if (m_set(m_process, wanted) && GetPriorityClass(m_process) == wanted)
            {
                m_low = low;
                m_log.add([&]() -> QByteArray {
                    return (low ? QByteArray("priority=below_normal from=") + m_ownName : QByteArray("priority=") + m_ownName)
                        + " at_ms=" + QByteArray::number(now) + (low ? "" : playing ? " reason=silence" : " reason=play_stopped");
                });
                return;
            }
            const DWORD error = GetLastError();
            bool &told = low ? m_refused : m_kept;   // the way down is tried once, the way back at each look
            if (!told) addFailure(low ? "priority_not_set" : "priority_not_restored", error);
            told = true;
        }

        // The look before a wait, and how long that wait may be. clock() gives the ms since the launch. One reading for both: with two, half
        // of the limit could fall between them, and a child that is still below normal would get a whole wait.
        template <typename Clock>
        int beforeWait(Clock clock, const DynamicLookAssistSilence &silence, int most)
        {
            const qint64 now = clock();
            apply(now, silence);
            return silence.waitMs(now, most);
        }

        /* What a wait brought. read() takes the samples that came by now, tells the caller of them and gives their number. The silence up to
         * now comes first, so that a sample does not hide that half of the limit had passed, and the child does not wait for its class while
         * the caller is told. It then has its own class until the next look lets it give way again. */
        template <typename Read>
        void afterWait(qint64 now, DynamicLookAssistSilence &silence, Read read)
        {
            apply(now, silence);
            silence.seen(now, read());
        }

    private:
        void addFailure(const char *what, DWORD error)
        {
            m_log.add([&]() -> QByteArray { return what + (" error=" + QByteArray::number(qulonglong(error))); });
        }

        // The name of a class above below normal; nothing for any other, which is left alone. Their numbers are in no order.
        static const char *higherName(DWORD priorityClass)
        {
            switch (priorityClass)
            {
            case NORMAL_PRIORITY_CLASS: return "normal";
            case ABOVE_NORMAL_PRIORITY_CLASS: return "above_normal";
            case HIGH_PRIORITY_CLASS: return "high";
            case REALTIME_PRIORITY_CLASS: return "realtime";
            default: return nullptr;
            }
        }

        LaunchLog &m_log;
        const std::shared_ptr<const std::atomic<bool>> m_playing;
        BOOL (WINAPI *const m_set)(HANDLE, DWORD);
        HANDLE m_process = nullptr;
        DWORD m_own = 0;                    // the class the child was started with
        const char *m_ownName = nullptr;    // null: the child keeps its class, whatever plays
        bool m_low = false;
        bool m_refused = false;
        bool m_kept = false;
    };

    // On the sampler thread. A cancelled run returns an outcome with neither a curve nor a reason.
    static Outcome run(const Sampler::Job &job, const OpenClip &open, Request::Writer writer, const Options &options,
                       const std::function<bool()> &cancelled, const Sampler::ProgressCallback &progress)
    {
        const auto calledAt = Clock::now();   // read here, so that no time is lost between the sampler and this call
        const QByteArray &openStamp = open.stamp;
        const auto *app = QCoreApplication::instance();
        if (!app || QThread::currentThread() == app->thread()) return fallback(QStringLiteral("wrong_thread"));
        if (cancelled()) return {};
        if (!Source::supportedPath(job.clipPath)) return fallback(QStringLiteral("unsupported_clip"));
        if (openStamp.isEmpty()) return fallback(QStringLiteral("no_open_stamp"));
        if (!job.expectedSourceStamp.isEmpty() && openStamp != job.expectedSourceStamp)
            return fallback(QStringLiteral("clip_changed"));
        // Before the clip's name is looked up, which could block for long when a folder on the way leads to a network share.
        if (!Source::openedOnItsDrive(job.clipPath, openStamp)) return fallback(QStringLiteral("unsupported_clip"));
        const Source::Hold clip(job.clipPath, openStamp);   // until the child is gone
        if (!clip.direct()) return fallback(QStringLiteral("unsupported_clip"));
        if (!clip.isTheOpenClip()) return fallback(QStringLiteral("clip_changed"));
        if (!clip.held()) return fallback(QStringLiteral("clip_in_use"));
        /* The other files the decoder would open by name, which nothing here holds. The dark frame: any name that
         * ReceiptApplier would try. A pixel map: one in the current folder, where the player's decoder looks, and only when it
         * would look there (llrawproc.c, pixelproc.c): with the raw fixes on, for a .fpm unless the focus pixels are off, for a
         * .bpm only when the bad pixels come from a map. The folder can be on a share that hangs. The child has another current
         * folder, an empty one, so none that comes later reaches it. */
        ReceiptSettings receipt = job.receipt;
        if (receipt.darkFrameEnabled() == 1
            || receipt.darkFrameFileName().endsWith(QStringLiteral("mlv"), Qt::CaseInsensitive))
            return fallback(QStringLiteral("external_dark_frame"));
        const int focusPixels = receipt.focusPixels() == -1 ? open.focusPixels : receipt.focusPixels();
        if (receipt.rawFixesEnabled()
            && ((focusPixels != 0 && pixelMapMayExist(open.pixelMap + QStringLiteral(".fpm")))
                || (receipt.badPixels() == 3 && pixelMapMayExist(open.pixelMap + QStringLiteral(".bpm")))))
            return fallback(QStringLiteral("pixel_map_file"));
        const QByteArray openIndex = Sampler::clipIndex(&open.read->clip);
        if (job.openClip && openIndex != Sampler::clipIndex(&job.openClip->clip))
            return fallback(QStringLiteral("clip_changed"));

        const int totalFrames = int(open.read->clip.frames);
        if (totalFrames <= 0) return fallback(QStringLiteral("request_rejected"));
        Request request;
        request.job = job;
        // The sampler bounds the cut to the clip. The child is asked for that cut, and its reply must fit it.
        request.job.cutIn0 = qBound(0, job.cutIn0, totalFrames - 1);
        request.job.cutOut0 = qBound(request.job.cutIn0, job.cutOut0, totalFrames - 1);
        request.generation = job.generation;
        request.nonce = QUuid::createUuid().toByteArray(QUuid::Id128);
        const auto parts = Source::identity(openStamp);
        const auto packet = request.encode(parts, writer);
        if (packet.isEmpty()) return fallback(QStringLiteral("request_rejected"));

        // The child's folder is made in the temporary one. On a share that could block for long, so the name is asked for here:
        // QDir::tempPath() would already look the folder up.
        wchar_t temp[MAX_PATH + 1];
        const DWORD tempLength = GetTempPathW(MAX_PATH + 1, temp);
        if (!tempLength || tempLength > MAX_PATH
            || !Source::localFolder(QDir::fromNativeSeparators(QString::fromWCharArray(temp, int(tempLength)))))
            return fallback(QStringLiteral("temp_not_local"));

        // Declared in this order so the child is gone before its pinned folder is removed.
        if (cancelled()) return {};
        Leftovers::ofThisThread().tryAgain();
        const QString tempPath = QDir::fromNativeSeparators(QString::fromWCharArray(temp, int(tempLength)));
        QString settingsPath;
        TempFolder::DirId settingsId;
        HANDLE settingsHandle = INVALID_HANDLE_VALUE;
        if (cancelled()) return {};
        if (!TempFolder::createUnique(tempPath, settingsPath, settingsId, &settingsHandle))
            return fallback(QStringLiteral("no_settings_dir"));
        const QString launch = QStringLiteral("sampler_%1_").arg(QCoreApplication::applicationPid()) + QString::fromLatin1(request.nonce);
        const FolderRemoval removal({settingsPath, launch, settingsId}, settingsHandle);
        auto env = QProcessEnvironment::systemEnvironment();
        env.insert(QStringLiteral("MLVAPP_AUTOMATION_SETTINGS_DIR"), settingsPath);
        // Optional stage-timing and debug-capture relay are tracked separately under LOOK-ASSIST-CHILD-MEASUREMENT-RELAY-1.
        env.remove(QStringLiteral("MLVAPP_PIPELINE_CAPTURE_DIR"));
        env.remove(QStringLiteral("DUALISO_DEBUG_SOURCE_SMOOTH_DIR"));
        env.remove(QStringLiteral("MLVAPP_STAGE_TIMING_FILE"));
        env.remove(QStringLiteral("MLVAPP_STAGE_TIMING"));
        auto process = std::make_unique<QProcess>();
        QProcess &child = *process;
        JobObject jobObject;
        LaunchLog log(launch);   // before the teardown, so that its lines are handed over when the child has ended
        const Teardown teardown{jobObject, process};
        child.setProcessEnvironment(env);
        child.setWorkingDirectory(settingsPath);
        child.setProgram(options.program.isEmpty() ? QCoreApplication::applicationFilePath() : options.program);
        child.setArguments({option(), job.clipPath});
        child.setStandardOutputFile(QProcess::nullDevice());   // the decoder logs there
        child.setReadChannel(QProcess::StandardError);
        if (cancelled()) return {};
        const auto launchAt = Clock::now();
        const auto sinceLaunch = [launchAt] { return msBetween(launchAt, Clock::now()); };
        bool stopped = false;
        if (!jobObject.start(child, cancelled, stopped)) return stopped ? Outcome() : fallback(QStringLiteral("launch_failed"));
        const qint64 pid = child.processId();
        DynamicLookAssistSilence silence(options.firstSampleMs, options.noProgressMs);
        ChildPriority priority(log, pid, options);
        priority.apply(sinceLaunch(), silence);   // before the request: a child has nothing to sample until it has read that

        if (child.write(packet) != packet.size()) return fallback(QStringLiteral("request_not_sent"));
        child.closeWriteChannel();
        DynamicLookAssistFrames frames;
        for (;;)
        {
            if (cancelled()) return {};
            const int wait = priority.beforeWait(sinceLaunch, silence, 20);
            if (child.state() != QProcess::NotRunning) child.waitForFinished(wait);
            const bool ended = child.state() == QProcess::NotRunning;   // read after this: an ended child has nothing more
            const QByteArray bytes = child.readAllStandardError();
            // The one time of this read, for the limits and for the log, and for all its records: what the caller does with one is
            // not the child's time. These times allocate nothing, as nothing here would catch a failure of that. The lines of the
            // priority do allocate in this loop, and LaunchLog::add() catches that itself: it costs the line.
            const qint64 now = sinceLaunch();
            const QString late = silence.late(now);
            if (!late.isEmpty()) return fallback(late);
            bool good = false;
            const auto feed = [&] {
                good = frames.feed(bytes, progress);
                return frames.records();
            };
            if (ended) silence.seen(now, feed());   // it has no class anymore, but samples that came with its end count for the log
            else priority.afterWait(now, silence, feed);
            if (!good) return fallback(QStringLiteral("bad_reply"));
            if (ended) break;
        }
        if (cancelled()) return {};
        Sampler::ChildTimes times;
        const qint64 beforeLaunch = msBetween(calledAt, launchAt);
        times.launchMs = beforeLaunch + msBetween(launchAt, jobObject.startedAt);
        if (frames.records())
        {
            times.firstSampleMs = beforeLaunch + silence.firstSeenMs();
            times.lastSampleMs = beforeLaunch + silence.lastSeenMs();
        }
        times.samples = frames.records();
        jobObject.readUse(times);   // the child has ended, and its job still counts it
        if (child.exitStatus() != QProcess::NormalExit) return fallback(QStringLiteral("child_crashed"));
        if (child.exitCode() != 0) return fallback(QStringLiteral("child_exit_%1").arg(child.exitCode()));
        if (!frames.complete()) return fallback(QStringLiteral("bad_reply"));
        // Neither the held segments, nor what the child found by name next to them: another segment, another .MAPP.
        if (!clip.unchanged() || Delivery::clipIndexOf(frames.replyBytes()) != openIndex)
            return fallback(QStringLiteral("clip_changed"));

        Outcome outcome;
        Delivery::Measurement measurement;
        Delivery delivery(packet, pid, openIndex);
        if (!delivery.take(frames.replyBytes(), request, parts, writer, outcome.curve, measurement))
            return fallback(QStringLiteral("bad_reply"));
        const int anchorFrame = qBound(0, job.anchorKeyframe.frameIndex, totalFrames - 1);
        const std::vector<int> sampleFrames = lookassist::lookAssistDynamicSampleFrames(
            request.job.cutIn0, request.job.cutOut0, open.frameRate, job.config);
        int64_t nonAnchorCount = 0;
        for (int f : sampleFrames)
            if (f != anchorFrame) ++nonAnchorCount;
        // The sampler reports each frame of the schedule once.
        if (frames.records() != sampleFrames.size()
            || !Sampler::validMeasurementCounts(job, measurement.workersStarted, measurement.workersSampled,
                                                measurement.allSamplesMeasured, int64_t(sampleFrames.size()), nonAnchorCount))
            return fallback(QStringLiteral("bad_reply"));
        if (cancelled()) return {};
        outcome.workersStarted = measurement.workersStarted;
        outcome.workersSampled = measurement.workersSampled;
        outcome.allSamplesMeasured = measurement.allSamplesMeasured;
        outcome.sourceIdentityMatched = !openStamp.isEmpty()
            && (job.expectedSourceStamp.isEmpty() || openStamp == job.expectedSourceStamp);
        outcome.times = times;
        if (job.startedAt != Clock::time_point()) outcome.calledMs = msBetween(job.startedAt, calledAt);
        return outcome;
    }

    /* The child's own copy of its reply pipe. Every other writer of stderr in the child (the decoder prints there on some
     * Dual ISO clips) is sent to NUL, so only send() reaches the player. */
    struct Pipe
    {
        HANDLE handle = nullptr;

        Pipe()
        {
            const HANDLE self = GetCurrentProcess();
            if (!DuplicateHandle(self, GetStdHandle(STD_ERROR_HANDLE), self, &handle, 0, FALSE, DUPLICATE_SAME_ACCESS))
                handle = nullptr;
            if (!handle) return;
            if (!std::freopen("NUL", "w", stderr))
            {
                CloseHandle(handle);
                handle = nullptr;
                return;
            }
            SetStdHandle(STD_ERROR_HANDLE, reinterpret_cast<HANDLE>(_get_osfhandle(_fileno(stderr))));
        }
        Pipe(const Pipe &) = delete;
        Pipe &operator=(const Pipe &) = delete;
        ~Pipe() { if (handle) CloseHandle(handle); }

        bool send(const QByteArray &bytes) const
        {
            DWORD sent = 0;
            return WriteFile(handle, bytes.constData(), DWORD(bytes.size()), &sent, nullptr) && sent == DWORD(bytes.size());
        }
    };

    /* A kill-on-close job. The child joins it as it is created (as in BatchWorkerPool): assigning it afterwards would leave
     * a moment in which a player that dies leaves the child behind. */
    struct JobObject
    {
        HANDLE handle = nullptr;
        Clock::time_point startedAt;   // for the log: when the start of the child had returned. The limits have their own clock.

        JobObject() = default;
        JobObject(const JobObject &) = delete;
        JobObject &operator=(const JobObject &) = delete;
        ~JobObject() { close(); }

        void close()
        {
            if (handle) CloseHandle(handle);
            handle = nullptr;
        }

        // The CPU time and the bytes read of every process that was in this job. What Windows does not tell stays -1.
        void readUse(Sampler::ChildTimes &times) const
        {
            JOBOBJECT_BASIC_AND_IO_ACCOUNTING_INFORMATION use = {};
            if (!handle || !QueryInformationJobObject(handle, JobObjectBasicAndIoAccountingInformation, &use, sizeof(use), nullptr))
                return;
            times.cpuMs = (use.BasicInfo.TotalUserTime.QuadPart + use.BasicInfo.TotalKernelTime.QuadPart) / 10000;   // from 100 ns
            times.readMb = qint64((use.IoInfo.ReadTransferCount + 500000) / 1000000);
        }

        template <typename UpdateFn>
        static bool configureChildAttributes(LPPROC_THREAD_ATTRIBUTE_LIST list, DWORD_PTR handleListAttribute,
                                             HANDLE (&inherited)[3], UpdateFn &&updateFn,
                                             STARTUPINFOEXW &startup, QProcess::CreateProcessArguments *a)
        {
            startup.StartupInfo = *a->startupInfo;
            startup.StartupInfo.cb = sizeof(startup);
            startup.StartupInfo.dwFlags |= STARTF_USESHOWWINDOW;
            startup.StartupInfo.wShowWindow = SW_HIDE;
            // Only the three standard handles: not the player's open clip, nor another process's pipes.
            inherited[0] = startup.StartupInfo.hStdInput;
            inherited[1] = startup.StartupInfo.hStdOutput;
            inherited[2] = startup.StartupInfo.hStdError;
            if (!updateFn(list, 0, handleListAttribute, inherited, sizeof(inherited), nullptr, nullptr))
            {
                // Fail closed so CreateProcessW cannot launch with a job-only attribute list.
                a->inheritHandles = false;
                a->applicationName = nullptr;
                a->arguments = nullptr;
                startup.lpAttributeList = nullptr;
                a->startupInfo = &startup.StartupInfo;
                a->flags |= EXTENDED_STARTUPINFO_PRESENT | CREATE_NO_WINDOW;
                return false;
            }
            startup.lpAttributeList = list;
            a->startupInfo = &startup.StartupInfo;
            a->flags |= EXTENDED_STARTUPINFO_PRESENT | CREATE_NO_WINDOW;
            return true;
        }

        /* Asked directly before the launch: when the caller has cancelled, or its deadline has passed, nothing is started. The launch
         * takes time of its own, so it is asked again directly after it. Then the child is there, and the caller has to end it and
         * may use nothing of it. Both set stopped, also when that late launch failed. startedAt is read between the launch and that
         * question: how long the caller takes to answer is not the launch. */
        bool start(QProcess &child, const std::function<bool()> &cancelled, bool &stopped)
        {
            handle = CreateJobObjectW(nullptr, nullptr);
            if (!handle) return false;
            JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits = {};
            limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
            if (!SetInformationJobObject(handle, JobObjectExtendedLimitInformation, &limits, sizeof(limits))) return false;
            SIZE_T size = 0;
            InitializeProcThreadAttributeList(nullptr, 2, 0, &size);
            if (!size) return false;
            std::vector<char> storage(size);
            auto list = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
            if (!InitializeProcThreadAttributeList(list, 2, 0, &size)) return false;
            // PROC_THREAD_ATTRIBUTE_JOB_LIST and PROC_THREAD_ATTRIBUTE_HANDLE_LIST, also for older MinGW headers.
            constexpr DWORD_PTR jobListAttribute = 0x0002000D;
            constexpr DWORD_PTR handleListAttribute = 0x00020002;
            const bool ready = UpdateProcThreadAttribute(list, 0, jobListAttribute, &handle, sizeof(handle), nullptr, nullptr) != FALSE;
            bool handleListReady = false;
            if (ready)
            {
                STARTUPINFOEXW startup = {};
                HANDLE inherited[3] = {};
                child.setCreateProcessArgumentsModifier([&](QProcess::CreateProcessArguments *a) {
                    handleListReady = configureChildAttributes(list, handleListAttribute, inherited,
                                                               UpdateProcThreadAttribute, startup, a);
                });
                stopped = cancelled();
                if (!stopped)
                {
                    child.start();
                    startedAt = Clock::now();
                    stopped = cancelled();
                }
                child.setCreateProcessArgumentsModifier({});
            }
            DeleteProcThreadAttributeList(list);
            return !stopped && ready && handleListReady && child.state() == QProcess::Running && child.processId() > 0;
        }
    };

    /* Every way out of run() ends the child and waits for it, but not without a limit: a child that Windows cannot end yet is
     * left to it, because ~QProcess() would wait for ever (as in BatchWorkerPool). */
    struct Teardown
    {
        JobObject &job;
        std::unique_ptr<QProcess> &child;
        ~Teardown()
        {
            job.close();
            if (child->state() != QProcess::NotRunning && !child->waitForFinished(5000)
                && child->state() != QProcess::NotRunning)
            {
                (void)child.release();
            }
        }
    };
};
#endif // Q_OS_WIN
#endif // DYNAMIC_LOOK_ASSIST_PROCESS_H
