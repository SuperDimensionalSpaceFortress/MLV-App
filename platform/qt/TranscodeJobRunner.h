#ifndef TRANSCODEJOBRUNNER_H
#define TRANSCODEJOBRUNNER_H

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QList>
#include <QObject>
#include <QPointer>
#include <QProcess>
#include <QString>
#include <QStringList>
#include <QTimer>
#include <functional>
#include <utility>

#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <vector>
#else
#include <cerrno>
#include <sys/stat.h>
#endif

struct TranscodeTask
{
    QString command;
    QStringList args;
    QString outputPath;
};

class TranscodeJobRunner : public QObject
{
    Q_OBJECT
public:
    explicit TranscodeJobRunner(QObject *parent = nullptr)
        : QObject(parent)
    {
        m_killTimer.setSingleShot(true);
        m_killTimer.setTimerType(Qt::PreciseTimer);
        connect(&m_killTimer, &QTimer::timeout, this, [this]() {
            if (m_killGeneration == m_generation
                && m_cancelled
                && m_hasActiveProcess
                && m_process
                && m_process->state() != QProcess::NotRunning) {
                m_process->kill();
            }
        });
    }

    ~TranscodeJobRunner() override
    {
        m_killTimer.stop();
        ++m_generation;
        if (!m_cancelBudgetSpent) {
            cancelAndWait();
        }
        if (m_process && m_process->state() != QProcess::NotRunning) {
            releaseRunningProcessNonBlocking();
            m_hasActiveProcess = false;
            m_slotBusy = false;
        }
    }

    bool isRunning() const { return m_slotBusy; }
    bool isCancelled() const { return m_cancelled; }
    Qt::TimerType killTimerType() const { return m_killTimer.timerType(); }
    bool isKillTimerActive() const { return m_killTimer.isActive(); }
    int killTimerRemainingMs() const { return m_killTimer.remainingTime(); }
    QStringList succeededOutputs() const
    {
        QStringList out;
        out.reserve(m_succeededRecords.size());
        for (const OutputRecord &record : m_succeededRecords) {
            out.append(record.path);
        }
        return out;
    }
    QStringList errors() const { return m_errors; }

    struct OutputFileId
    {
        bool valid = false;
        bool notFound = false;
        bool hasWideId = false;
        bool hasLegacyId = false;
        quint64 legacyVolume = 0;
        quint64 legacyIndex = 0;
        quint64 wideVolume = 0;
        quint64 wideIdLow = 0;
        quint64 wideIdHigh = 0;
        QString volumeGuidRoot; // Windows only: \\?\Volume{GUID} when available

        static bool isUsableLegacyIndex(quint64 index)
        {
            return index != 0 && index != ~quint64(0);
        }

        static bool isUsableWideId(quint64 low, quint64 high)
        {
            const bool allZero = (low == 0 && high == 0);
            const bool allOnes = (low == ~quint64(0) && high == ~quint64(0));
            return !allZero && !allOnes;
        }

        static OutputFileId fromRawIds(bool haveBasic,
                                       quint64 legacyVol,
                                       quint64 legacyIdx,
                                       bool haveWide,
                                       quint64 wideVol,
                                       quint64 wideLow,
                                       quint64 wideHigh,
                                       const QString &volGuid = QString(),
                                       bool missing = false)
        {
            OutputFileId id;
            id.notFound = missing;
            id.volumeGuidRoot = volGuid;
            if (haveBasic && isUsableLegacyIndex(legacyIdx)) {
                id.hasLegacyId = true;
                id.legacyVolume = legacyVol;
                id.legacyIndex = legacyIdx;
            }
            if (haveWide && isUsableWideId(wideLow, wideHigh)) {
                id.hasWideId = true;
                id.wideVolume = wideVol;
                id.wideIdLow = wideLow;
                id.wideIdHigh = wideHigh;
            }
            id.valid = id.hasWideId || id.hasLegacyId;
            return id;
        }

        bool sameFileAs(const OutputFileId &other) const
        {
            if (!valid || !other.valid) {
                return false;
            }
            if (!volumeGuidRoot.isEmpty() && !other.volumeGuidRoot.isEmpty()
                && volumeGuidRoot.compare(other.volumeGuidRoot, Qt::CaseInsensitive) != 0) {
                return false;
            }
            if (hasWideId && other.hasWideId) {
                return wideVolume == other.wideVolume
                    && wideIdLow == other.wideIdLow
                    && wideIdHigh == other.wideIdHigh;
            }
            if (hasLegacyId && other.hasLegacyId) {
                return legacyVolume == other.legacyVolume
                    && legacyIndex == other.legacyIndex;
            }
            return false;
        }
    };

    using OutputFileIdProbe = std::function<OutputFileId(const QString &)>;
    void setOutputFileIdProbeForTest(OutputFileIdProbe probe) { m_outputIdProbe = std::move(probe); }

    bool start(const QList<TranscodeTask> &tasks)
    {
        if (m_slotBusy) {
            return false;
        }
        m_tasks = tasks;
        m_nextIndex = 0;
        m_succeededRecords.clear();
        m_errors.clear();
        m_killTimer.stop();
        ++m_batchGeneration;
        ++m_generation;
        m_cancelled = false;
        m_cancelBudgetSpent = false;
        m_hasActiveProcess = false;
        m_activeProcessStarted = false;
        m_activeOutputId = OutputFileId{};
        // Detach any prior QProcess so synchronous FailedToStart/finished replacement
        // leaves Qt's unwinding callbacks isolated on the retired instance.
        detachProcess();

        if (m_tasks.isEmpty()) {
            emitFinished();
            return true;
        }

        m_slotBusy = true;
        launchNext();
        return true;
    }

    void cancel()
    {
        if (!m_slotBusy) {
            return;
        }
        m_cancelled = true;
        if (m_process && m_process->state() != QProcess::NotRunning) {
            m_process->terminate();
            if (!m_killTimer.isActive() || m_killGeneration != m_generation) {
                m_killGeneration = m_generation;
                m_killTimer.start(1500);
            }
        }
    }

    void cancelAndWait(int timeoutMs = 2000)
    {
        if (!m_slotBusy && (!m_process || m_process->state() == QProcess::NotRunning)) {
            return;
        }
        const int boundedMs = qMax(0, timeoutMs);
        const int halfWait = boundedMs / 2;
        QPointer<QProcess> proc(m_process);
        const quint64 batchGen = m_batchGeneration;
        const bool wasKillTimerActive = m_killTimer.isActive();
        if (halfWait > 0) {
            m_killTimer.stop();
        }
        ++m_generation;
        m_cancelled = true;
        if (proc && proc->state() != QProcess::NotRunning) {
#ifndef Q_OS_WIN
            // On Unix (Linux CLONE_PIDFD and macOS forkfd SIGCHLD), collect an already-exited
            // child through Qt before signalling it; the Windows pipe-cleanup block risk does
            // not apply here.
            if (halfWait == 0) {
                proc->waitForFinished(0);
            }
#endif
        }
        if (m_batchGeneration == batchGen && proc && proc->state() != QProcess::NotRunning) {
            proc->terminate();
            if (halfWait > 0) {
                if (!proc->waitForFinished(halfWait)) {
                    if (m_batchGeneration == batchGen && proc && proc->state() != QProcess::NotRunning) {
                        proc->kill();
                        proc->waitForFinished(halfWait);
                    }
                }
            } else {
                // Non-blocking cancel: arm the async kill timer (without restarting an already-running
                // kill deadline on repeated calls) so an unresponsive child is still killed without
                // calling waitForFinished(0) on Windows (which can block in Qt's Windows pipe cleanup).
                m_killGeneration = m_generation;
                if (!wasKillTimerActive) {
                    m_killTimer.start(1500);
                }
            }
        }
        if (m_batchGeneration == batchGen) {
            const bool alreadyNotRunning = (!proc || proc->state() == QProcess::NotRunning);
            if (m_hasActiveProcess
                && m_activeProcessStarted
                && m_activeIndex >= 0 && m_activeIndex < m_tasks.size()
                && proc) {
                const QString completedPath = m_tasks.at(m_activeIndex).outputPath;
                const OutputFileId preLaunchId = m_activeOutputId;
                const OutputFileId postExitId = probeOutputFileId(completedPath);
                if (hasProcessExitedZero(proc.data())) {
                    recordSucceededOutput(completedPath, postExitId);
                } else {
                    removeSucceededOutput(completedPath, preLaunchId, postExitId);
                }
            }
            if (alreadyNotRunning) {
                m_killTimer.stop();
                m_hasActiveProcess = false;
                m_activeProcessStarted = false;
                m_activeOutputId = OutputFileId{};
                m_slotBusy = false;
            } else {
                m_cancelBudgetSpent = true;
            }
        }
    }

signals:
    void taskStarted(int index, int total, const QString &outputPath);
    void taskCompleted(int index, bool ok, const QString &outputPath, const QString &error);
    void finished(const QStringList &succeededOutputs, const QStringList &errors, bool cancelled);

private:
    struct OutputRecord
    {
        QString path;
        OutputFileId id;
    };

#ifdef Q_OS_WIN
    // FILE_ID_INFO and FileIdInfo (= 18) are declared only for _WIN32_WINNT >= 0x0602,
    // while the app builds for 0x0601; mirror the documented layout and fall back to
    // BY_HANDLE_FILE_INFORMATION when unsupported.
    struct WideFileIdInfo
    {
        ULONGLONG VolumeSerialNumber;
        BYTE FileId[16];
    };
    static constexpr int kFileIdInfoClass = 18;

    static QString volumeGuidRootOf(const QString &path)
    {
        static const QString prefix = QStringLiteral("\\\\?\\Volume{");
        if (!path.startsWith(prefix, Qt::CaseInsensitive)) {
            return QString();
        }
        const int close = path.indexOf(QLatin1Char('}'), prefix.size());
        if (close < 0 || (close + 1 < path.size() && path.at(close + 1) != QLatin1Char('\\'))) {
            return QString();
        }
        return path.left(close + 1);
    }

    static bool finalGuidVolumeRoot(HANDLE handle, QString *out)
    {
        std::vector<wchar_t> buffer(512);
        const DWORD flags = FILE_NAME_NORMALIZED | VOLUME_NAME_GUID;
        DWORD length = GetFinalPathNameByHandleW(handle, buffer.data(), static_cast<DWORD>(buffer.size()), flags);
        if (length >= buffer.size()) {
            buffer.resize(static_cast<size_t>(length) + 1);
            length = GetFinalPathNameByHandleW(handle, buffer.data(), static_cast<DWORD>(buffer.size()), flags);
        }
        if (length == 0 || length >= buffer.size()) {
            return false;
        }
        *out = volumeGuidRootOf(QString::fromWCharArray(buffer.data(), static_cast<int>(length)));
        return !out->isEmpty();
    }
#endif

    OutputFileId probeOutputFileId(const QString &path) const
    {
        if (m_outputIdProbe) {
            return m_outputIdProbe(path);
        }
        return probeSystemOutputFileId(path);
    }

    static OutputFileId probeSystemOutputFileId(const QString &path)
    {
        OutputFileId id;
        if (path.isEmpty()) {
            id.notFound = true;
            return id;
        }
#ifdef Q_OS_WIN
        std::wstring native;
        if (path.startsWith(QStringLiteral("\\\\?\\"))) {
            native = QDir::toNativeSeparators(path).toStdWString();
        } else {
            native = QDir::toNativeSeparators(QFileInfo(path).absoluteFilePath()).toStdWString();
            if (native.size() >= MAX_PATH && native.compare(0, 4, L"\\\\?\\") != 0) {
                native = native.compare(0, 2, L"\\\\") == 0
                    ? L"\\\\?\\UNC\\" + native.substr(2)
                    : L"\\\\?\\" + native;
            }
        }
        // Without FILE_FLAG_OPEN_REPARSE_POINT, symlinks/junctions follow to the target file,
        // and the OS resolves 8.3 short-name aliases and case twins to the underlying file ID.
        const HANDLE handle = CreateFileW(native.c_str(),
                                          FILE_READ_ATTRIBUTES,
                                          FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                          nullptr,
                                          OPEN_EXISTING,
                                          FILE_FLAG_BACKUP_SEMANTICS,
                                          nullptr);
        if (handle == INVALID_HANDLE_VALUE) {
            const DWORD err = GetLastError();
            if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) {
                id.notFound = true;
            }
            return id;
        }
        BY_HANDLE_FILE_INFORMATION info{};
        const BOOL haveBasic = GetFileInformationByHandle(handle, &info);
        WideFileIdInfo wide{};
        const BOOL haveWide = GetFileInformationByHandleEx(
            handle,
            static_cast<FILE_INFO_BY_HANDLE_CLASS>(kFileIdInfoClass),
            &wide,
            sizeof(wide));
        if (haveBasic || haveWide) {
            quint64 legacyVol = 0;
            quint64 legacyIdx = 0;
            quint64 wideVol = 0;
            quint64 wideLow = 0;
            quint64 wideHigh = 0;
            if (haveBasic) {
                legacyVol = info.dwVolumeSerialNumber;
                legacyIdx = (static_cast<quint64>(info.nFileIndexHigh) << 32) | info.nFileIndexLow;
            }
            if (haveWide) {
                wideVol = wide.VolumeSerialNumber;
                for (int i = 0; i < 8; ++i) {
                    wideLow |= static_cast<quint64>(wide.FileId[i]) << (8 * i);
                    wideHigh |= static_cast<quint64>(wide.FileId[8 + i]) << (8 * i);
                }
            }
            QString volGuid;
            finalGuidVolumeRoot(handle, &volGuid);
            id = OutputFileId::fromRawIds(haveBasic != FALSE,
                                          legacyVol,
                                          legacyIdx,
                                          haveWide != FALSE,
                                          wideVol,
                                          wideLow,
                                          wideHigh,
                                          volGuid,
                                          false);
        }
        CloseHandle(handle);
        return id;
#else
        struct stat st{};
        if (::stat(QFile::encodeName(path).constData(), &st) == 0) {
            return OutputFileId::fromRawIds(true,
                                            static_cast<quint64>(st.st_dev),
                                            static_cast<quint64>(st.st_ino),
                                            false,
                                            0,
                                            0,
                                            0,
                                            QString(),
                                            false);
        }
        if (errno == ENOENT || errno == ENOTDIR) {
            id.notFound = true;
        }
        return id;
#endif
    }

    static QString normalizedOutputPath(const QString &path)
    {
#ifdef Q_OS_WIN
        return QDir::cleanPath(QDir::fromNativeSeparators(path));
#else
        return QDir::cleanPath(path);
#endif
    }

    static Qt::CaseSensitivity fallbackCaseSensitivity()
    {
#if defined(Q_OS_WIN) || defined(Q_OS_MACOS)
        return Qt::CaseInsensitive;
#else
        return Qt::CaseSensitive;
#endif
    }

    static bool sameOutputIdentity(const QString &existingPath,
                                   const OutputFileId &existingId,
                                   const QString &candidatePath,
                                   const OutputFileId &candidateId)
    {
        if (existingId.valid && candidateId.valid) {
            return existingId.sameFileAs(candidateId);
        }
        const QString a = normalizedOutputPath(existingPath);
        const QString b = normalizedOutputPath(candidatePath);
        // When the recorded file exists with a valid ID and the candidate path is absent,
        // the candidate cannot be an alias (case twin, symlink, or 8.3 short name) of that
        // existing file; only an exact spelling match should drop it (e.g. external delete).
        if (existingId.valid && candidateId.notFound) {
            return a.compare(b, Qt::CaseSensitive) == 0;
        }
        return a.compare(b, fallbackCaseSensitivity()) == 0;
    }

    bool matchesOutputRecord(const OutputRecord &existing,
                             const QString &candidatePath,
                             const OutputFileId &preLaunchId,
                             const OutputFileId &postExitId,
                             bool checkPreLaunch) const
    {
        if ((checkPreLaunch && sameOutputIdentity(existing.path, existing.id, candidatePath, preLaunchId))
            || sameOutputIdentity(existing.path, existing.id, candidatePath, postExitId)) {
            return true;
        }
        // If the recorded path was externally deleted or replaced (e.g. deleted and recreated
        // via a case-insensitive alias before the later writer ran), check its current identity.
        if (existing.id.valid) {
            const OutputFileId currentExistingId = probeOutputFileId(existing.path);
            if ((currentExistingId.valid && !currentExistingId.sameFileAs(existing.id))
                || currentExistingId.notFound) {
                if ((checkPreLaunch && sameOutputIdentity(existing.path, currentExistingId, candidatePath, preLaunchId))
                    || sameOutputIdentity(existing.path, currentExistingId, candidatePath, postExitId)) {
                    return true;
                }
            }
        }
        return false;
    }

    void recordSucceededOutput(const QString &path,
                               const OutputFileId &postExitId)
    {
        for (OutputRecord &existing : m_succeededRecords) {
            if (matchesOutputRecord(existing, path, OutputFileId{}, postExitId, false)) {
                if (postExitId.valid) {
                    existing.id = postExitId;
                }
                return;
            }
        }
        m_succeededRecords.append(OutputRecord{path, postExitId});
    }

    void removeSucceededOutput(const QString &path,
                               const OutputFileId &preLaunchId,
                               const OutputFileId &postExitId)
    {
        for (int i = m_succeededRecords.size() - 1; i >= 0; --i) {
            if (matchesOutputRecord(m_succeededRecords.at(i), path, preLaunchId, postExitId, true)) {
                m_succeededRecords.removeAt(i);
            }
        }
    }

    static bool hasProcessExitedZero(const QProcess *proc)
    {
        if (!proc) {
            return false;
        }
        if (proc->state() == QProcess::NotRunning) {
            return proc->exitStatus() == QProcess::NormalExit && proc->exitCode() == 0;
        }
#ifdef Q_OS_WIN
        // Non-blocking OS exit probe: on zero-wait cancel Qt's cached state() stays Running
        // until the event loop delivers process death; query the exit code directly without
        // invoking waitForFinished() or Qt's pipe cleanup.
        const qint64 pid = proc->processId();
        if (pid > 0) {
            HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(pid));
            if (hProc) {
                DWORD code = STILL_ACTIVE;
                const BOOL ok = GetExitCodeProcess(hProc, &code);
                CloseHandle(hProc);
                return ok && code == 0;
            }
        }
#endif
        return false;
    }

    void emitFinished()
    {
        // Copy by value so a direct finished listener calling start() cannot clear
        // m_succeededRecords/m_errors/m_cancelled before later listeners run.
        const QStringList succeeded = succeededOutputs();
        const QStringList errors = m_errors;
        const bool cancelled = m_cancelled;
        emit finished(succeeded, errors, cancelled);
    }

    void releaseRunningProcessNonBlocking()
    {
        if (!m_process) {
            return;
        }
        QProcess *proc = m_process;
        m_process = nullptr;
        proc->disconnect(this);
        if (proc->state() != QProcess::NotRunning) {
            proc->setParent(nullptr);
            QObject::connect(proc,
                             QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished),
                             proc,
                             &QObject::deleteLater);
            QObject::connect(proc,
                             &QProcess::errorOccurred,
                             proc,
                             [proc](QProcess::ProcessError) {
                                 if (proc->state() == QProcess::NotRunning) {
                                     proc->deleteLater();
                                 }
                             });
            proc->kill();
        } else {
            proc->deleteLater();
        }
    }

    void detachProcess()
    {
        if (!m_process) {
            return;
        }
        QProcess *oldProc = m_process;
        m_process = nullptr;
        oldProc->disconnect(this);
        oldProc->deleteLater();
    }

    void ensureProcess()
    {
        if (m_process) {
            return;
        }
        QProcess *proc = new QProcess(this);
        m_process = proc;
        proc->setProcessChannelMode(QProcess::MergedChannels);
        QPointer<QProcess> procGuard(proc);

        connect(proc,
                QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished),
                this,
                [this, procGuard](int exitCode, QProcess::ExitStatus exitStatus) {
                    if (!m_hasActiveProcess || !procGuard || m_process != procGuard) {
                        return;
                    }
                    // Only free/advance once the child process has fully exited.
                    if (procGuard->state() != QProcess::NotRunning) {
                        return;
                    }
                    m_killTimer.stop();
                    ++m_generation;
                    m_hasActiveProcess = false;
                    m_activeProcessStarted = false;
                    const OutputFileId preLaunchId = m_activeOutputId;
                    m_activeOutputId = OutputFileId{};
                    const int idx = m_activeIndex;
                    const TranscodeTask task = m_tasks.at(idx);

                    const bool ok = (exitStatus == QProcess::NormalExit
                                     && exitCode == 0);
                    QString err;
                    if (!ok) {
                        if (m_cancelled) {
                            err = QStringLiteral("Cancelled");
                        } else if (exitStatus != QProcess::NormalExit) {
                            err = QStringLiteral("Process crashed (%1)").arg(task.outputPath);
                        } else if (exitCode != 0) {
                            err = QStringLiteral("Exit code %1 (%2)").arg(exitCode).arg(task.outputPath);
                        }
                    }

                    const OutputFileId postExitId = probeOutputFileId(task.outputPath);
                    if (ok) {
                        recordSucceededOutput(task.outputPath, postExitId);
                    } else {
                        removeSucceededOutput(task.outputPath, preLaunchId, postExitId);
                        if (!m_cancelled) {
                            m_errors.append(err);
                        }
                    }
                    const quint64 batchGen = m_batchGeneration;
                    QPointer<TranscodeJobRunner> self(this);
                    emit taskCompleted(idx, ok, task.outputPath, err);
                    if (!self || m_batchGeneration != batchGen) {
                        return;
                    }

                    if (m_cancelled || m_nextIndex >= m_tasks.size()) {
                        m_slotBusy = false;
                        emitFinished();
                        return;
                    }
                    scheduleNext();
                });

        connect(proc,
                &QProcess::errorOccurred,
                this,
                [this, procGuard](QProcess::ProcessError error) {
                    if (!m_hasActiveProcess || error != QProcess::FailedToStart || !procGuard || m_process != procGuard) {
                        return;
                    }
                    m_killTimer.stop();
                    ++m_generation;
                    m_hasActiveProcess = false;
                    m_activeProcessStarted = false;
                    m_activeOutputId = OutputFileId{};
                    const int idx = m_activeIndex;
                    const TranscodeTask task = m_tasks.at(idx);
                    const QString err = m_cancelled
                        ? QStringLiteral("Cancelled")
                        : QStringLiteral("Failed to start %1 (%2)").arg(task.command, task.outputPath);
                    if (!m_cancelled) {
                        m_errors.append(err);
                    }
                    const quint64 batchGen = m_batchGeneration;
                    QPointer<TranscodeJobRunner> self(this);
                    emit taskCompleted(idx, false, task.outputPath, err);
                    if (!self || m_batchGeneration != batchGen) {
                        return;
                    }

                    if (m_cancelled || m_nextIndex >= m_tasks.size()) {
                        m_slotBusy = false;
                        emitFinished();
                        return;
                    }
                    scheduleNext();
                });
    }

    void scheduleNext()
    {
        const quint64 batchGen = m_batchGeneration;
        const quint64 gen = m_generation;
        QTimer::singleShot(0, Qt::PreciseTimer, this, [this, batchGen, gen]() {
            if (batchGen != m_batchGeneration || gen != m_generation || !m_slotBusy) {
                return;
            }
            launchNext();
        });
    }

    void launchNext()
    {
        if (m_cancelled || m_nextIndex >= m_tasks.size()) {
            m_slotBusy = false;
            emitFinished();
            return;
        }
        m_killTimer.stop();
        ++m_generation;
        ensureProcess();
        const int activeIdx = m_nextIndex++;
        m_activeIndex = activeIdx;
        const int total = m_tasks.size();
        const TranscodeTask task = m_tasks.at(activeIdx);
        const QString outputPath = task.outputPath;
        m_hasActiveProcess = true;
        m_activeProcessStarted = false;
        const quint64 batchGen = m_batchGeneration;
        const quint64 launchGen = m_generation;
        QPointer<TranscodeJobRunner> self(this);
        emit taskStarted(activeIdx, total, outputPath);
        if (!self || m_batchGeneration != batchGen) {
            return;
        }
        if (m_cancelled || !m_slotBusy || m_generation != launchGen) {
            m_hasActiveProcess = false;
            m_activeProcessStarted = false;
            m_activeOutputId = OutputFileId{};
            if (m_slotBusy) {
                m_slotBusy = false;
                emitFinished();
            }
            return;
        }
        // Snapshot the destination file identity before the writer launches so aliases
        // (case twins, symlinks, hard links, 8.3 short names) remain linked even if the
        // writer unlinks, replaces, or deletes the destination before failing or cancelling.
        m_activeOutputId = probeOutputFileId(outputPath);
        m_activeProcessStarted = true;
        m_process->start(task.command, task.args);
    }

    QProcess *m_process = nullptr;
    QTimer m_killTimer;
    quint64 m_batchGeneration = 0;
    quint64 m_generation = 0;
    quint64 m_killGeneration = 0;
    QList<TranscodeTask> m_tasks;
    QList<OutputRecord> m_succeededRecords;
    QStringList m_errors;
    OutputFileId m_activeOutputId;
    OutputFileIdProbe m_outputIdProbe;
    int m_nextIndex = 0;
    int m_activeIndex = -1;
    bool m_slotBusy = false;
    bool m_hasActiveProcess = false;
    bool m_activeProcessStarted = false;
    bool m_cancelled = false;
    bool m_cancelBudgetSpent = false;
};

#endif // TRANSCODEJOBRUNNER_H
