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
 * is reported as a reason and the caller samples in-process, once. Cancellation is not a failure. */

#include "DynamicLookAssistDelivery.h"

#ifdef Q_OS_WIN
#include "AutomationSettings.h"
#include "DynamicLookAssistSource.h"

#include <QDir>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QProcess>
#include <QProcessEnvironment>
#include <QRegularExpression>
#include <QTemporaryDir>
#include <QThreadStorage>
#include <QUuid>

#include <cstdio>
#include <functional>
#include <memory>
#include <vector>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <io.h>
#include "../../src/debug/StageTiming.h"

// The limits are on silence, not on the whole job: a long clip may take as long as it needs while samples keep arriving.
struct DynamicLookAssistProcessOptions
{
    int firstSampleMs = 120000;   // from launch to the first sampled frame (opening and indexing the clip)
    int noProgressMs = 60000;     // from one sampled frame to the next, and from the last one to the exit
    QString program;              // empty: this executable (tests name a missing one)
};

/* Those limits, as the player applies them at each look: a sample or an exit counts from when it was seen, and one that is
 * first seen at or after its limit came too late. */
class DynamicLookAssistSilence
{
public:
    DynamicLookAssistSilence(int firstSampleMs, int noProgressMs) : m_firstMs(firstSampleMs), m_nextMs(noProgressMs) {}

    // now, here and below: ms since the launch. How long the next wait may be: at most this long, and not past the limit.
    int waitMs(qint64 now, int most) const { return int(qBound(qint64(0), left(now), qint64(most))); }

    // The reason to give up, or nothing. Asked before anything that was read by now is used, so that nothing late counts.
    QString late(qint64 now) const
    {
        if (left(now) > 0) return {};
        return m_records ? QStringLiteral("no_progress_timeout") : QStringLiteral("first_sample_timeout");
    }

    // records: the samples read by now, in time.
    void seen(qint64 now, quint32 records)
    {
        if (records == m_records) return;
        m_records = records;
        m_since = now;
    }

private:
    qint64 left(qint64 now) const { return (m_records ? m_nextMs : m_firstMs) - (now - m_since); }

    const int m_firstMs;
    const int m_nextMs;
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
        // Made here, within the player's limits on silence, as it can be on a share. A folder that cannot be made is not used, nor
        // is a name that is there already: it is not this launch's, and could lead to the player's own files.
        QString made;
        for (const char *folder : outputFolders())
        {
            const QString path = qEnvironmentVariable(folder);
            if (path.isEmpty() || path == made) continue;
            if (QDir().mkdir(path)) made = path;
            else qunsetenv(folder);
        }
        // With timing off the writer never opens that file, so it is not looked up either: it can be on a share that hangs.
        if (mlv_stage_timing_enabled() && QFileInfo::exists(qEnvironmentVariable("MLVAPP_STAGE_TIMING_FILE")))
            qunsetenv("MLVAPP_STAGE_TIMING_FILE");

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
    // What Sampler::clipIndex() reads of an open clip. The copy is quick, also for a clip with millions of frames; the digest of it
    // is not, so the sampler thread computes that.
    struct ClipCopy
    {
        mlvObject_t clip;
        std::vector<frame_index_t> frames;
        std::vector<uint16_t> table;

        explicit ClipCopy(const mlvObject_t &open) : clip(open)
        {
            if (open.video_index) frames.assign(open.video_index, open.video_index + open.frames);
            if (open.linearise_lut) table.assign(open.linearise_lut, open.linearise_lut + MLV_LINEARISE_LUT_ENTRIES);
            clip.video_index = open.video_index ? frames.data() : nullptr;
            clip.linearise_lut = open.linearise_lut ? table.data() : nullptr;
        }
        ClipCopy(const ClipCopy &) = delete;
        ClipCopy &operator=(const ClipCopy &) = delete;
    };

    // The clip as the player has it open.
    struct OpenClip
    {
        QByteArray stamp;
        std::shared_ptr<const ClipCopy> read;
        QString pixelMap;     // the name, without its suffix, by which the decoder looks for a pixel map (pixelproc.c)
        int focusPixels = 0;  // the mode that a receipt with -1 gets for this clip, as in ReceiptApplier::applyToMlv
    };

    // The folders in which the decoder saves pictures of its work, when these are set.
    static std::vector<const char *> outputFolders()
    {
        return {"MLVAPP_PIPELINE_CAPTURE_DIR", "DUALISO_DEBUG_SOURCE_SMOOTH_DIR"};
    }

    /* The decoder's debug outputs of one launch, never the player's own: the player's decoder may write the same names at that
     * moment, and only the writers of one process wait for each other. Each launch has a folder below the player's folder, and a
     * file next to the player's stage times, both called sampler_<the player's pid>_<the nonce of the request>. They are named in
     * full, because the child has another current folder. Nothing is looked up here: serve() makes the folder. */
    static void nameOutputs(QProcessEnvironment &env, const QString &launch)
    {
        const auto rename = [&](const char *output, QLatin1Char separator) {
            const QString name = QString::fromLatin1(output), path = env.value(name);
            if (!path.isEmpty()) env.insert(name, QDir(path).absolutePath() + separator + launch);
        };
        for (const char *folder : outputFolders()) rename(folder, QLatin1Char('/'));
        rename("MLVAPP_STAGE_TIMING_FILE", QLatin1Char('.'));
    }

    // One line of a launch on the player's stderr. Its tag is not the player's, so that no reader of the player's records counts it.
    static void tell(const QString &launch, const QByteArray &text)
    {
        const QByteArray line = "[look-assist-sampler-timing] launch=" + launch.toLatin1() + ' ' + text + '\n';
        std::fwrite(line.constData(), 1, size_t(line.size()), stderr);   // one call, so no other record lands inside it
        std::fflush(stderr);
    }

    /* The stage times of a child whose player names no file for them: they go to stderr then, which is NUL in the child. So the
     * child writes them to a file in its folder, and once it has ended this copies them to the player's stderr, on the sampler
     * thread. When some of them, or all, cannot be copied, one last line says why. With timing off there is no such object. */
    struct StageTimes
    {
        const QString folder, launch;
        bool childStarted = false;   // run() knows
        bool childEnded = true;      // Teardown knows

        // env: the child's. Timing is on by the writer's own test, and no file is named.
        static bool wanted(const QProcessEnvironment &env)
        {
            return mlv_stage_timing_value_enables(env.value(QStringLiteral("MLVAPP_STAGE_TIMING")).toLocal8Bit().constData())
                && env.value(QStringLiteral("MLVAPP_STAGE_TIMING_FILE")).isEmpty();
        }

        ~StageTimes()
        {
            if (!childStarted) return;
            const char *reason = childEnded ? copy() : "child_still_running";
            if (reason) tell(launch, QByteArray("not_collected reason=") + reason);
        }

    private:
        // Copies the whole records, a line at a time. Why some are missing, or null.
        const char *copy() const
        {
            const QRegularExpression whole(QStringLiteral("^\\[mlv-stage-timing\\] (frame=\\d+ stage=[\\w.]+ ms=-?\\d+\\.\\d{3})\\r?\\n$"));
            QFile file(folder + QLatin1Char('/') + launch);
            if (!file.open(QIODevice::ReadOnly)) return file.exists() ? "file_not_readable" : "file_missing";
            char line[MLV_STAGE_TIMING_GROUP_RECORD_BYTES];   // longer than any record
            bool any = false, damaged = false, lineStarts = true;
            for (qint64 length; (length = file.readLine(line, sizeof(line))) > 0; any = true)
            {
                const auto record = whole.match(QString::fromLatin1(line, int(length)));
                if (lineStarts && record.hasMatch()) tell(launch, record.captured(1).toLatin1());
                else damaged = true;
                lineStarts = line[length - 1] == '\n';
            }
            if (file.error() != QFileDevice::NoError) return "read_error";
            return !any ? "file_empty" : damaged ? "record_cut_off" : nullptr;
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
            std::array<DWORD, 3> id = idOf(path);   // of the folder that run() made; its name can be another folder's later
            int tries = 3;
            static std::array<DWORD, 3> idOf(const QString &path)
            {
                BY_HANDLE_FILE_INFORMATION info = {};
                const HANDLE folder = CreateFileW(reinterpret_cast<LPCWSTR>(path.utf16()), 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                                  nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
                if (folder != INVALID_HANDLE_VALUE) GetFileInformationByHandle(folder, &info), CloseHandle(folder);
                return {info.dwVolumeSerialNumber, info.nFileIndexHigh, info.nFileIndexLow};
            }
            // Whether nothing has that name any more. Another folder is kept.
            bool remove() const { return idOf(path) == id ? QDir(path).removeRecursively() : !QFileInfo::exists(path); }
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
                    tell(folder.launch, "folder_not_removed path=" + QDir::toNativeSeparators(folder.path).toLocal8Bit());
        }
    };

    // Removes the folder that run() made for one child, or leaves that to Leftovers.
    struct FolderRemoval
    {
        const Leftovers::Folder folder;
        ~FolderRemoval() { if (!folder.remove()) Leftovers::ofThisThread().folders.push_back(folder); }
    };

    static Outcome fallback(const QString &reason)
    {
        Outcome outcome;
        outcome.fallback = reason;
        return outcome;
    }

    // On the sampler thread. A cancelled run returns an outcome with neither a curve nor a reason.
    static Outcome run(const Sampler::Job &job, const OpenClip &open, Request::Writer writer, const Options &options,
                       const std::function<bool()> &cancelled, const Sampler::ProgressCallback &progress)
    {
        const QByteArray &openStamp = open.stamp;
        const auto *app = QCoreApplication::instance();
        if (!app || QThread::currentThread() == app->thread()) return fallback(QStringLiteral("wrong_thread"));
        if (cancelled()) return {};
        if (!Source::supportedPath(job.clipPath)) return fallback(QStringLiteral("unsupported_clip"));
        if (openStamp.isEmpty()) return fallback(QStringLiteral("no_open_stamp"));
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
        if (receipt.darkFrameFileName().endsWith(QStringLiteral("mlv"), Qt::CaseInsensitive))
            return fallback(QStringLiteral("external_dark_frame"));
        const int focusPixels = receipt.focusPixels() == -1 ? open.focusPixels : receipt.focusPixels();
        if (receipt.rawFixesEnabled()
            && ((focusPixels != 0 && QFileInfo::exists(open.pixelMap + QStringLiteral(".fpm")))
                || (receipt.badPixels() == 3 && QFileInfo::exists(open.pixelMap + QStringLiteral(".bpm")))))
            return fallback(QStringLiteral("pixel_map_file"));
        const QByteArray openIndex = Sampler::clipIndex(&open.read->clip);

        Request request;
        request.job = job;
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

        // Declared in this order so the child is gone before its stage times are read, and those before its folder is removed.
        Leftovers::ofThisThread().tryAgain();
        QTemporaryDir settings;
        if (!settings.isValid()) return fallback(QStringLiteral("no_settings_dir"));
        settings.setAutoRemove(false);   // it does not tell when it fails
        const QString launch = QStringLiteral("sampler_%1_").arg(QCoreApplication::applicationPid()) + QString::fromLatin1(request.nonce);
        const FolderRemoval removal{{settings.path(), launch}};
        auto env = QProcessEnvironment::systemEnvironment();
        env.insert(QStringLiteral("MLVAPP_AUTOMATION_SETTINGS_DIR"), settings.path());
        nameOutputs(env, launch);
        std::unique_ptr<StageTimes> times;
        if (StageTimes::wanted(env))
        {
            times.reset(new StageTimes{settings.path(), launch});
            env.insert(QStringLiteral("MLVAPP_STAGE_TIMING_FILE"), launch);   // in the child's current folder
        }
        auto process = std::make_unique<QProcess>();
        QProcess &child = *process;
        JobObject jobObject;
        const Teardown teardown{jobObject, process, times.get()};
        child.setProcessEnvironment(env);
        child.setWorkingDirectory(settings.path());
        child.setProgram(options.program.isEmpty() ? QCoreApplication::applicationFilePath() : options.program);
        child.setArguments({option(), job.clipPath});
        child.setStandardOutputFile(QProcess::nullDevice());   // the decoder logs there
        child.setReadChannel(QProcess::StandardError);
        if (cancelled()) return {};
        QElapsedTimer clock;
        clock.start();
        if (!jobObject.start(child)) return fallback(QStringLiteral("launch_failed"));
        if (times) times->childStarted = true;
        const qint64 pid = child.processId();

        if (child.write(packet) != packet.size()) return fallback(QStringLiteral("request_not_sent"));
        child.closeWriteChannel();
        DynamicLookAssistFrames frames;
        DynamicLookAssistSilence silence(options.firstSampleMs, options.noProgressMs);
        for (;;)
        {
            if (cancelled()) return {};
            if (child.state() != QProcess::NotRunning) child.waitForFinished(silence.waitMs(clock.elapsed(), 20));
            const bool ended = child.state() == QProcess::NotRunning;   // read after this: an ended child has nothing more
            const QByteArray bytes = child.readAllStandardError();
            const qint64 now = clock.elapsed();
            const QString late = silence.late(now);
            if (!late.isEmpty()) return fallback(late);
            if (!frames.feed(bytes, progress)) return fallback(QStringLiteral("bad_reply"));
            silence.seen(now, frames.records());
            if (ended) break;
        }
        if (cancelled()) return {};
        if (child.exitStatus() != QProcess::NormalExit) return fallback(QStringLiteral("child_crashed"));
        if (child.exitCode() != 0) return fallback(QStringLiteral("child_exit_%1").arg(child.exitCode()));
        if (!frames.complete()) return fallback(QStringLiteral("bad_reply"));
        // Neither the held segments, nor what the child found by name next to them: another segment, another .MAPP.
        if (!clip.unchanged() || Delivery::clipIndexOf(frames.replyBytes()) != openIndex)
            return fallback(QStringLiteral("clip_changed"));

        Outcome outcome;
        Delivery delivery(packet, pid, openIndex);
        if (!delivery.take(frames.replyBytes(), request, parts, writer, outcome.curve))
            return fallback(QStringLiteral("bad_reply"));
        if (cancelled()) return {};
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

        JobObject() = default;
        JobObject(const JobObject &) = delete;
        JobObject &operator=(const JobObject &) = delete;
        ~JobObject() { close(); }

        void close()
        {
            if (handle) CloseHandle(handle);
            handle = nullptr;
        }

        bool start(QProcess &child)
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
            const bool ready = UpdateProcThreadAttribute(list, 0, jobListAttribute, &handle, sizeof(handle), nullptr, nullptr);
            if (ready)
            {
                STARTUPINFOEXW startup = {};
                HANDLE inherited[3] = {};
                child.setCreateProcessArgumentsModifier([&](QProcess::CreateProcessArguments *a) {
                    startup.StartupInfo = *a->startupInfo;
                    startup.StartupInfo.cb = sizeof(startup);
                    startup.StartupInfo.dwFlags |= STARTF_USESHOWWINDOW;
                    startup.StartupInfo.wShowWindow = SW_HIDE;
                    // Only the three standard handles: not the player's open clip, nor another process's pipes.
                    inherited[0] = startup.StartupInfo.hStdInput;
                    inherited[1] = startup.StartupInfo.hStdOutput;
                    inherited[2] = startup.StartupInfo.hStdError;
                    UpdateProcThreadAttribute(list, 0, handleListAttribute, inherited, sizeof(inherited), nullptr, nullptr);
                    startup.lpAttributeList = list;
                    a->startupInfo = &startup.StartupInfo;
                    a->flags |= EXTENDED_STARTUPINFO_PRESENT | CREATE_NO_WINDOW;
                });
                child.start();
                child.setCreateProcessArgumentsModifier({});
            }
            DeleteProcThreadAttributeList(list);
            return ready && child.state() == QProcess::Running && child.processId() > 0;
        }
    };

    /* Every way out of run() ends the child and waits for it, but not without a limit: a child that Windows cannot end yet is
     * left to it, because ~QProcess() would wait for ever (as in BatchWorkerPool). */
    struct Teardown
    {
        JobObject &job;
        std::unique_ptr<QProcess> &child;
        StageTimes *times;   // or null
        ~Teardown()
        {
            job.close();
            if (child->state() != QProcess::NotRunning && !child->waitForFinished(5000)
                && child->state() != QProcess::NotRunning)
            {
                if (times) times->childEnded = false;
                (void)child.release();
            }
        }
    };
};
#endif // Q_OS_WIN
#endif // DYNAMIC_LOOK_ASSIST_PROCESS_H
