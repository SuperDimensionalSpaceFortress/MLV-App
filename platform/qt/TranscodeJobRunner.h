#ifndef TRANSCODEJOBRUNNER_H
#define TRANSCODEJOBRUNNER_H

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QList>
#include <QMetaObject>
#include <QObject>
#include <QPointer>
#include <QProcess>
#include <QString>
#include <QStringList>
#include <QTimer>
#include <atomic>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <cerrno>
#include <sys/stat.h>
#ifdef Q_OS_LINUX
#include <sys/vfs.h>
#endif
#include <unistd.h>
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
        bumpGeneration();
        if (!m_cancelBudgetSpent) {
            cancelAndWait();
        }
        if (m_process && m_process->state() != QProcess::NotRunning) {
            releaseRunningProcessNonBlocking();
            m_hasActiveProcess = false;
            m_slotBusy = false;
        }
        if (m_probeState) {
            {
                std::lock_guard<std::mutex> lock(m_probeState->mutex);
                m_probeState->owner = nullptr;
                m_probeState->shutdown.store(true);
                m_probeState->pending.reset();
            }
            m_probeState->cv.notify_all();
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
        bool volatileInode = false;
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

        bool hasComparableIdWith(const OutputFileId &other) const
        {
            if (!valid || !other.valid) {
                return false;
            }
            if (!volumeGuidRoot.isEmpty() && !other.volumeGuidRoot.isEmpty()
                && volumeGuidRoot.compare(other.volumeGuidRoot, Qt::CaseInsensitive) != 0) {
                return true;
            }
            if (volatileInode || other.volatileInode) {
                return false;
            }
            return (hasWideId && other.hasWideId) || (hasLegacyId && other.hasLegacyId);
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
            if (volatileInode || other.volatileInode) {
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

    enum class FallbackCaseSensitivityState
    {
        Unknown,
        CaseInsensitive,
        CaseSensitive
    };

    // Pure parser for Linux /proc/self/mountinfo content. Walks the actual mount tree
    // from the visible root mount (following same-path overmounts before descending into
    // children, selecting the shortest matching child prefix to ignore covered mounts,
    // and keeping the latest entry on equal (parent_id, mount_point) ties). Reports
    // CaseSensitive when vfat/msdos sets check=s/check=strict, CaseInsensitive for exfat
    // or vfat/msdos with default check=n or check=r, and Unknown on parse errors,
    // ambiguity, cycles, or other filesystems (callers treat Unknown as CaseSensitive).
    static FallbackCaseSensitivityState classifyLinuxMountCaseSensitivity(const QString &resolvedDirPath,
                                                                          const QByteArray &mountInfoContent)
    {
        if (resolvedDirPath.isEmpty() || mountInfoContent.isEmpty()) {
            return FallbackCaseSensitivityState::Unknown;
        }
        const QString normalizedDir = QDir::cleanPath(resolvedDirPath);
        if (!normalizedDir.startsWith(QLatin1Char('/'))) {
            return FallbackCaseSensitivityState::Unknown;
        }
        const auto unescapeOctal = [](const QByteArray &raw) -> QByteArray {
            QByteArray out;
            out.reserve(raw.size());
            for (int i = 0; i < raw.size(); ++i) {
                if (raw.at(i) == '\\' && i + 3 < raw.size()) {
                    const char d0 = raw.at(i + 1);
                    const char d1 = raw.at(i + 2);
                    const char d2 = raw.at(i + 3);
                    if (d0 >= '0' && d0 <= '7' && d1 >= '0' && d1 <= '7' && d2 >= '0' && d2 <= '7') {
                        const unsigned char val = static_cast<unsigned char>(
                            ((d0 - '0') << 6) | ((d1 - '0') << 3) | (d2 - '0'));
                        out.append(static_cast<char>(val));
                        i += 3;
                        continue;
                    }
                }
                out.append(raw.at(i));
            }
            return out;
        };
        const auto pathMatchesMount = [](const QString &dir, const QString &mountPoint) -> bool {
            if (mountPoint == QLatin1String("/")) {
                return dir.startsWith(QLatin1Char('/'));
            }
            return dir == mountPoint || dir.startsWith(mountPoint + QLatin1Char('/'));
        };
        const auto childMatchesUnderParent = [](const QString &dir,
                                                const QString &curMount,
                                                const QString &childMount,
                                                Qt::CaseSensitivity curCs) -> bool {
            if (childMount.size() <= curMount.size()) {
                return false;
            }
            const bool isRoot = (curMount == QLatin1String("/"));
            const int prefixLen = isRoot ? 1 : curMount.size() + 1;
            if (dir.size() < prefixLen || childMount.size() < prefixLen) {
                return false;
            }
            if (!isRoot
                && (dir.at(curMount.size()) != QLatin1Char('/')
                    || childMount.at(curMount.size()) != QLatin1Char('/'))) {
                return false;
            }
            const QString requiredPrefix = isRoot ? QStringLiteral("/") : curMount + QLatin1Char('/');
            if (childMount.left(prefixLen).compare(requiredPrefix, Qt::CaseSensitive) != 0) {
                return false;
            }
            const QString dirTail = dir.mid(prefixLen);
            const QString childTail = childMount.mid(prefixLen);
            if (dirTail.compare(childTail, curCs) == 0) {
                return true;
            }
            return dirTail.size() > childTail.size()
                && dirTail.at(childTail.size()) == QLatin1Char('/')
                && dirTail.left(childTail.size()).compare(childTail, curCs) == 0;
        };

        struct MountInfoEntry
        {
            quint64 mountId = 0;
            quint64 parentId = 0;
            QString mountPoint;
            QByteArray fsType;
            QByteArray superOptions;
            size_t order = 0;
        };
        const auto hasFatTrailingDotOrSpace = [](const QString &tail) -> bool {
            const QStringList segments = tail.split(QLatin1Char('/'), Qt::SkipEmptyParts);
            for (const QString &seg : segments) {
                if (seg.endsWith(QLatin1Char('.')) || seg.endsWith(QLatin1Char(' '))) {
                    return true;
                }
            }
            return false;
        };
        const auto classifyEntry = [](const MountInfoEntry &entry) -> FallbackCaseSensitivityState {
            if (entry.fsType == "exfat") {
                return FallbackCaseSensitivityState::CaseInsensitive;
            }
            if (entry.fsType == "vfat" || entry.fsType == "msdos") {
                // Linux fat_show_options omits default check=n (case-insensitive) and emits
                // check=s (strict/case-sensitive) or check=r (relaxed/case-insensitive) in
                // mountinfo super_options. Honor the last check= option; return Unknown for
                // unrecognized check= values or vfat iocharset=utf8 without an explicit check=.
                FallbackCaseSensitivityState state = FallbackCaseSensitivityState::CaseInsensitive;
                bool hasExplicitCheck = false;
                bool hasIoCharsetUtf8 = false;
                const QList<QByteArray> opts = entry.superOptions.split(',');
                for (const QByteArray &opt : opts) {
                    if (opt.toLower() == "iocharset=utf8") {
                        hasIoCharsetUtf8 = true;
                        continue;
                    }
                    if (!opt.startsWith("check=")) {
                        continue;
                    }
                    hasExplicitCheck = true;
                    const QByteArray mode = opt.mid(6);
                    if (mode == "s" || mode == "strict") {
                        state = FallbackCaseSensitivityState::CaseSensitive;
                    } else if (mode == "n" || mode == "normal" || mode == "r" || mode == "relaxed") {
                        state = FallbackCaseSensitivityState::CaseInsensitive;
                    } else {
                        state = FallbackCaseSensitivityState::Unknown;
                    }
                }
                if (entry.fsType == "vfat" && hasIoCharsetUtf8 && !hasExplicitCheck) {
                    return FallbackCaseSensitivityState::Unknown;
                }
                return state;
            }
            return FallbackCaseSensitivityState::Unknown;
        };

        std::vector<MountInfoEntry> entries;
        std::unordered_map<quint64, size_t> idToIndex;
        const QList<QByteArray> lines = mountInfoContent.split('\n');
        for (const QByteArray &line : lines) {
            const QByteArray trimmed = line.trimmed();
            if (trimmed.isEmpty()) {
                continue;
            }
            QList<QByteArray> tokens;
            int pos = 0;
            while (pos < trimmed.size()) {
                while (pos < trimmed.size() && (trimmed.at(pos) == ' ' || trimmed.at(pos) == '\t')) {
                    ++pos;
                }
                const int start = pos;
                while (pos < trimmed.size() && trimmed.at(pos) != ' ' && trimmed.at(pos) != '\t') {
                    ++pos;
                }
                if (pos > start) {
                    tokens.append(trimmed.mid(start, pos - start));
                }
            }
            int sepIdx = -1;
            for (int i = 0; i < tokens.size(); ++i) {
                if (tokens.at(i) == "-") {
                    sepIdx = i;
                    break;
                }
            }
            if (sepIdx < 6 || tokens.size() < sepIdx + 4) {
                return FallbackCaseSensitivityState::Unknown;
            }
            bool okMount = false;
            bool okParent = false;
            const quint64 mountId = tokens.at(0).toULongLong(&okMount);
            const quint64 parentId = tokens.at(1).toULongLong(&okParent);
            if (!okMount || !okParent || idToIndex.count(mountId) != 0) {
                return FallbackCaseSensitivityState::Unknown;
            }
            const QString mountPoint = QDir::cleanPath(QFile::decodeName(unescapeOctal(tokens.at(4))));
            if (mountPoint.isEmpty() || !mountPoint.startsWith(QLatin1Char('/'))) {
                return FallbackCaseSensitivityState::Unknown;
            }
            MountInfoEntry entry;
            entry.mountId = mountId;
            entry.parentId = parentId;
            entry.mountPoint = mountPoint;
            entry.fsType = tokens.at(sepIdx + 1);
            entry.superOptions = tokens.at(sepIdx + 3);
            entry.order = entries.size();
            idToIndex.emplace(mountId, entries.size());
            entries.push_back(std::move(entry));
        }
        if (entries.empty()) {
            return FallbackCaseSensitivityState::Unknown;
        }

        bool haveRoot = false;
        size_t rootIdx = 0;
        quint64 rootParentId = 0;
        for (size_t i = 0; i < entries.size(); ++i) {
            const MountInfoEntry &e = entries[i];
            if (e.mountPoint != QLatin1String("/")) {
                continue;
            }
            if (e.parentId == e.mountId || idToIndex.count(e.parentId) == 0) {
                if (!haveRoot) {
                    haveRoot = true;
                    rootIdx = i;
                    rootParentId = e.parentId;
                } else if (e.parentId == rootParentId) {
                    if (e.order >= entries[rootIdx].order) {
                        rootIdx = i;
                    }
                } else {
                    return FallbackCaseSensitivityState::Unknown;
                }
            }
        }
        if (!haveRoot) {
            // When the process "/" mount row is omitted (e.g. chroot or mount namespace),
            // start from the matching missing-parent/self-parent ancestor mount (shortest
            // prefix on same parent_id, latest order on exact ties; differing parent_ids
            // fail closed to Unknown).
            for (size_t i = 0; i < entries.size(); ++i) {
                const MountInfoEntry &e = entries[i];
                if (e.parentId != e.mountId && idToIndex.count(e.parentId) != 0) {
                    continue;
                }
                if (!pathMatchesMount(normalizedDir, e.mountPoint)) {
                    continue;
                }
                if (!haveRoot) {
                    haveRoot = true;
                    rootIdx = i;
                    rootParentId = e.parentId;
                } else if (e.parentId == rootParentId) {
                    if (e.mountPoint.size() < entries[rootIdx].mountPoint.size()
                        || (e.mountPoint.size() == entries[rootIdx].mountPoint.size()
                            && e.order >= entries[rootIdx].order)) {
                        rootIdx = i;
                    }
                } else {
                    return FallbackCaseSensitivityState::Unknown;
                }
            }
        }
        if (!haveRoot) {
            return FallbackCaseSensitivityState::Unknown;
        }

        size_t current = rootIdx;
        std::unordered_set<quint64> visited;
        for (;;) {
            const MountInfoEntry &cur = entries[current];
            if (!visited.insert(cur.mountId).second) {
                return FallbackCaseSensitivityState::Unknown;
            }
            // Climb any same-path overmount stacked on top of cur before inspecting children,
            // so children attached to an obscured lower mount are never selected.
            bool haveOvermount = false;
            size_t overmountIdx = 0;
            for (size_t i = 0; i < entries.size(); ++i) {
                const MountInfoEntry &c = entries[i];
                if (c.parentId == cur.mountId
                    && c.mountId != cur.mountId
                    && c.mountPoint == cur.mountPoint) {
                    if (!haveOvermount || c.order >= entries[overmountIdx].order) {
                        haveOvermount = true;
                        overmountIdx = i;
                    }
                }
            }
            if (haveOvermount) {
                current = overmountIdx;
                continue;
            }
            if (cur.mountPoint.size() == normalizedDir.size()) {
                break;
            }
            // Compare relative child mount-point prefixes using the current parent's own
            // case sensitivity so a case alias on an exFAT/non-strict VFAT parent still finds
            // a stricter child mount (e.g. /mnt/exfat/Strict queried as /mnt/exfat/strict/...).
            // Pick the shortest prefix first (so a covering parent beats an earlier child mount),
            // break exact (parent_id, mount_point) ties by latest order, and fail closed to
            // Unknown when distinct-spelling case-folded children collide.
            const Qt::CaseSensitivity curCs =
                (classifyEntry(cur) == FallbackCaseSensitivityState::CaseInsensitive)
                ? Qt::CaseInsensitive
                : Qt::CaseSensitive;
            const int curPrefixLen = (cur.mountPoint == QLatin1String("/")) ? 1 : cur.mountPoint.size() + 1;
            const bool dirHasFatAlias = (curCs == Qt::CaseInsensitive)
                && normalizedDir.size() >= curPrefixLen
                && hasFatTrailingDotOrSpace(normalizedDir.mid(curPrefixLen));
            bool haveChild = false;
            bool ambiguousChild = false;
            size_t childIdx = 0;
            for (size_t i = 0; i < entries.size(); ++i) {
                const MountInfoEntry &c = entries[i];
                if (c.parentId != cur.mountId || c.mountId == cur.mountId) {
                    continue;
                }
                if (curCs == Qt::CaseInsensitive
                    && (dirHasFatAlias
                        || (c.mountPoint.size() >= curPrefixLen
                            && hasFatTrailingDotOrSpace(c.mountPoint.mid(curPrefixLen))))) {
                    // Fail closed when a FAT/exFAT parent with child mounts sees trailing
                    // dots or spaces in a relative segment (alias cannot be ruled out safely).
                    return FallbackCaseSensitivityState::Unknown;
                }
                if (!childMatchesUnderParent(normalizedDir, cur.mountPoint, c.mountPoint, curCs)) {
                    continue;
                }
                if (!haveChild || c.mountPoint.size() < entries[childIdx].mountPoint.size()) {
                    haveChild = true;
                    ambiguousChild = false;
                    childIdx = i;
                } else if (c.mountPoint.size() == entries[childIdx].mountPoint.size()) {
                    if (c.mountPoint != entries[childIdx].mountPoint) {
                        ambiguousChild = true;
                    } else if (c.order >= entries[childIdx].order) {
                        childIdx = i;
                    }
                }
            }
            if (ambiguousChild) {
                return FallbackCaseSensitivityState::Unknown;
            }
            if (!haveChild) {
                break;
            }
            current = childIdx;
        }

        return classifyEntry(entries[current]);
    }

    using OutputFileIdProbe = std::function<OutputFileId(const QString &)>;
    using CaseSensitivityProbe = std::function<Qt::CaseSensitivity(const QString &)>;
    using CaseSensitivityStateProbe = std::function<FallbackCaseSensitivityState(const QString &)>;
    using ProbeThreadSpawnerForTest = std::function<void(std::function<void()>)>;
    void setOutputFileIdProbeForTest(OutputFileIdProbe probe) { m_outputIdProbe = std::move(probe); }
    void setFallbackCaseSensitivityProbeForTest(CaseSensitivityProbe probe) { m_caseSensitivityProbe = std::move(probe); }
    void setFallbackCaseSensitivityStateProbeForTest(CaseSensitivityStateProbe probe) { m_caseSensitivityStateProbe = std::move(probe); }
    void setProbeThreadSpawnerForTest(ProbeThreadSpawnerForTest spawner) { m_probeThreadSpawner = std::move(spawner); }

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
        bumpBatchGeneration();
        m_cancelled = false;
        m_cancelBudgetSpent = false;
        m_hasActiveProcess = false;
        m_activeProcessStarted = false;
        m_probingPreLaunch = false;
        m_probingPostExit = false;
        m_pendingPostExit = PendingPostExit{};
        m_activeOutputId = OutputFileId{};
        m_activeOutputCaseSensitivity = defaultPlatformCaseSensitivity();
        m_activeRecordStates.clear();
        m_activeNoPostExitApplied = NoPostExitApplied::None;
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
        if (m_probingPreLaunch) {
            bumpGeneration();
            retireProbeWorkerIfBusy();
            m_probingPreLaunch = false;
            m_hasActiveProcess = false;
            m_activeProcessStarted = false;
            m_activeOutputId = OutputFileId{};
            m_activeOutputCaseSensitivity = defaultPlatformCaseSensitivity();
            m_activeRecordStates.clear();
            m_activeNoPostExitApplied = NoPostExitApplied::None;
            m_slotBusy = false;
            queueEmitFinished();
            return;
        }
        if (m_probingPostExit) {
            bumpGeneration();
            retireProbeWorkerIfBusy();
            applyPendingPostExitNonBlocking();
            m_slotBusy = false;
            queueEmitFinished();
            return;
        }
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
        if (!m_slotBusy
            && !m_probingPreLaunch
            && !m_probingPostExit
            && (!m_process || m_process->state() == QProcess::NotRunning)) {
            return;
        }
        const int boundedMs = qMax(0, timeoutMs);
        const int halfWait = boundedMs / 2;
        QPointer<TranscodeJobRunner> self(this);
        QPointer<QProcess> proc(m_process);
        const quint64 batchGen = m_batchGeneration;
        const bool wasKillTimerActive = m_killTimer.isActive();
        const bool prevInCancelAndWait = m_inCancelAndWait;
        const quint64 prevCancelAndWaitBatchGen = m_cancelAndWaitBatchGen;
        m_inCancelAndWait = true;
        m_cancelAndWaitBatchGen = batchGen;
        struct CancelWaitGuard
        {
            QPointer<TranscodeJobRunner> runner;
            bool prevActive;
            quint64 prevGen;
            ~CancelWaitGuard()
            {
                if (runner) {
                    runner->m_inCancelAndWait = prevActive;
                    runner->m_cancelAndWaitBatchGen = prevGen;
                }
            }
        } cancelWaitGuard{self, prevInCancelAndWait, prevCancelAndWaitBatchGen};
        if (halfWait > 0) {
            m_killTimer.stop();
        }
        bumpGeneration();
        m_cancelled = true;
        if (m_probingPreLaunch) {
            // Child has not been launched yet; abort the pending pre-launch probe without blocking.
            m_killTimer.stop();
            retireProbeWorkerIfBusy();
            m_probingPreLaunch = false;
            m_hasActiveProcess = false;
            m_activeProcessStarted = false;
            m_activeOutputId = OutputFileId{};
            m_activeOutputCaseSensitivity = defaultPlatformCaseSensitivity();
            m_activeRecordStates.clear();
            m_activeNoPostExitApplied = NoPostExitApplied::None;
            m_slotBusy = false;
            return;
        }
        if (m_probingPostExit) {
            // Child already exited and post-exit probe is in flight; finalize using cached state only.
            m_killTimer.stop();
            retireProbeWorkerIfBusy();
            applyPendingPostExitNonBlocking();
            m_slotBusy = false;
            return;
        }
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
        if (self && m_batchGeneration == batchGen && proc && proc->state() != QProcess::NotRunning) {
            proc->terminate();
            if (halfWait > 0) {
                if (!proc->waitForFinished(halfWait)) {
                    if (self && m_batchGeneration == batchGen && proc && proc->state() != QProcess::NotRunning) {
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
        if (self && m_batchGeneration == batchGen) {
            const bool alreadyNotRunning = (!proc || proc->state() == QProcess::NotRunning);
            if (m_hasActiveProcess
                && m_activeProcessStarted
                && m_activeIndex >= 0 && m_activeIndex < m_tasks.size()
                && proc) {
                const QString completedPath = m_tasks.at(m_activeIndex).outputPath;
                const OutputFileId preLaunchId = m_activeOutputId;
                const Qt::CaseSensitivity preLaunchCs = m_activeOutputCaseSensitivity;
                // Never run synchronous filesystem probes on the GUI thread inside cancelAndWait.
                // Allow upgrading a provisional live-child failure to a confirmed zero exit,
                // while keeping m_activeRecordStates in lockstep with m_succeededRecords.
                const bool exitedZero = hasProcessExitedZero(proc.data());
                const bool shouldApply =
                    (m_activeNoPostExitApplied == NoPostExitApplied::None)
                    || (exitedZero && m_activeNoPostExitApplied == NoPostExitApplied::ProvisionalFailure);
                if (shouldApply) {
                    m_activeNoPostExitApplied = exitedZero
                        ? NoPostExitApplied::ConfirmedZero
                        : NoPostExitApplied::ProvisionalFailure;
                    applyNoPostExitOutcome(exitedZero,
                                           completedPath,
                                           preLaunchId,
                                           preLaunchCs,
                                           m_activeRecordStates);
                }
            }
            if (alreadyNotRunning) {
                m_killTimer.stop();
                m_hasActiveProcess = false;
                m_activeProcessStarted = false;
                m_activeOutputId = OutputFileId{};
                m_activeOutputCaseSensitivity = defaultPlatformCaseSensitivity();
                m_activeRecordStates.clear();
                m_activeNoPostExitApplied = NoPostExitApplied::None;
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
    static Qt::CaseSensitivity defaultPlatformCaseSensitivity()
    {
        // Unknown/unprobed destinations stay conservatively case-sensitive so distinct
        // case twins are never folded without confirming the directory is case-insensitive.
        return Qt::CaseSensitive;
    }

    struct OutputRecord
    {
        QString path;
        QStringList aliasPaths;
        OutputFileId id;
        Qt::CaseSensitivity caseSensitivity = defaultPlatformCaseSensitivity();
    };

    struct ProbedAliasInfo
    {
        QString path;
        OutputFileId id;
        Qt::CaseSensitivity caseSensitivity = defaultPlatformCaseSensitivity();
    };

    struct ProbedRecordState
    {
        bool checked = false;
        OutputFileId currentId;
        Qt::CaseSensitivity currentCaseSensitivity = defaultPlatformCaseSensitivity();
        QList<ProbedAliasInfo> aliases;
    };

    enum class NoPostExitApplied { None, ProvisionalFailure, ConfirmedZero };

    struct PendingPostExit
    {
        bool active = false;
        int index = -1;
        bool ok = false;
        QString outputPath;
        QString error;
        OutputFileId preLaunchId;
        Qt::CaseSensitivity caseSensitivity = defaultPlatformCaseSensitivity();
        QList<ProbedRecordState> preLaunchRecordStates;
        NoPostExitApplied noPostExitApplied = NoPostExitApplied::None;
    };

    struct ProbeRequest
    {
        enum class Kind { PreLaunch, PostExit };
        Kind kind = Kind::PreLaunch;
        quint64 batchGen = 0;
        quint64 gen = 0;
        bool checkPreLaunch = false;
        QString outputPath;
        OutputFileId preLaunchId;
        QList<OutputRecord> recordsSnapshot;
        OutputFileIdProbe idProbe;
        CaseSensitivityProbe caseProbe;
        CaseSensitivityStateProbe caseStateProbe;
    };

    struct ProbeResult
    {
        ProbeRequest::Kind kind = ProbeRequest::Kind::PreLaunch;
        quint64 batchGen = 0;
        quint64 gen = 0;
        OutputFileId outputId;
        Qt::CaseSensitivity caseSensitivity = defaultPlatformCaseSensitivity();
        QList<ProbedRecordState> recordStates;
    };

    struct ProbeWorkerState
    {
        std::mutex mutex;
        std::condition_variable cv;
        TranscodeJobRunner *owner = nullptr;
        bool workerStarted = false;
        bool inFlight = false;
        std::atomic<bool> shutdown{false};
        std::atomic<quint64> activeBatchGen{0};
        std::atomic<quint64> activeGen{0};
        std::optional<ProbeRequest> pending;
    };

    void ensureProbeState()
    {
        if (!m_probeState) {
            m_probeState = std::make_shared<ProbeWorkerState>();
            m_probeState->owner = this;
        }
    }

    void retireProbeWorkerIfBusy()
    {
        if (!m_probeState) {
            return;
        }
        bool shouldRetire = false;
        std::shared_ptr<ProbeWorkerState> oldState = m_probeState;
        {
            std::lock_guard<std::mutex> lock(oldState->mutex);
            if (oldState->inFlight) {
                oldState->owner = nullptr;
                oldState->shutdown.store(true);
                oldState->pending.reset();
                shouldRetire = true;
            }
        }
        if (shouldRetire) {
            oldState->cv.notify_all();
            m_probeState.reset();
        }
    }

    void bumpGeneration()
    {
        ++m_generation;
        if (m_probeState) {
            m_probeState->activeGen.store(m_generation);
        }
    }

    void bumpBatchGeneration()
    {
        ++m_batchGeneration;
        ++m_generation;
        if (m_probeState) {
            m_probeState->activeBatchGen.store(m_batchGeneration);
            m_probeState->activeGen.store(m_generation);
        }
    }

    static bool isProbeSuperseded(const std::shared_ptr<ProbeWorkerState> &state,
                                  const ProbeRequest &req)
    {
        return state->shutdown.load()
            || state->activeBatchGen.load() != req.batchGen
            || state->activeGen.load() != req.gen;
    }

    static OutputFileId resolveOutputFileId(const ProbeRequest &req, const QString &path)
    {
        if (req.idProbe) {
            return req.idProbe(path);
        }
        return probeSystemOutputFileId(path);
    }

    static Qt::CaseSensitivity resolveCaseSensitivity(const ProbeRequest &req, const QString &path)
    {
        if (req.caseStateProbe) {
            return req.caseStateProbe(path) == FallbackCaseSensitivityState::CaseInsensitive
                ? Qt::CaseInsensitive
                : Qt::CaseSensitive;
        }
        if (req.caseProbe) {
            return req.caseProbe(path);
        }
        return probeSystemFallbackCaseSensitivityState(path) == FallbackCaseSensitivityState::CaseInsensitive
            ? Qt::CaseInsensitive
            : Qt::CaseSensitive;
    }

    static ProbeResult executeProbeRequest(const std::shared_ptr<ProbeWorkerState> &state,
                                             const ProbeRequest &req)
    {
        ProbeResult result;
        result.kind = req.kind;
        result.batchGen = req.batchGen;
        result.gen = req.gen;
        if (isProbeSuperseded(state, req)) {
            return result;
        }
        result.outputId = resolveOutputFileId(req, req.outputPath);
        if (isProbeSuperseded(state, req)) {
            return result;
        }
        result.caseSensitivity = resolveCaseSensitivity(req, req.outputPath);
        if (isProbeSuperseded(state, req)) {
            return result;
        }
        result.recordStates.reserve(req.recordsSnapshot.size());
        if (req.kind == ProbeRequest::Kind::PreLaunch) {
            // Snapshot current identities of every recorded primary and alias off the GUI thread
            // so cancelAndWait(0) / no-post-exit handlers never guess by path spelling.
            for (const OutputRecord &existing : req.recordsSnapshot) {
                ProbedRecordState rstate;
                rstate.currentCaseSensitivity = existing.caseSensitivity;
                if (existing.id.valid) {
                    if (isProbeSuperseded(state, req)) {
                        return result;
                    }
                    rstate.checked = true;
                    if (samePathSpelling(existing.path, req.outputPath, Qt::CaseSensitive)) {
                        rstate.currentId = result.outputId;
                        rstate.currentCaseSensitivity = result.caseSensitivity;
                    } else {
                        rstate.currentId = resolveOutputFileId(req, existing.path);
                        if (isProbeSuperseded(state, req)) {
                            return result;
                        }
                        rstate.currentCaseSensitivity = resolveCaseSensitivity(req, existing.path);
                    }
                    if (!existing.aliasPaths.isEmpty()) {
                        rstate.aliases.reserve(existing.aliasPaths.size());
                        for (const QString &aliasPath : existing.aliasPaths) {
                            if (isProbeSuperseded(state, req)) {
                                return result;
                            }
                            ProbedAliasInfo aliasInfo;
                            aliasInfo.path = aliasPath;
                            if (samePathSpelling(aliasPath, req.outputPath, Qt::CaseSensitive)) {
                                aliasInfo.id = result.outputId;
                                aliasInfo.caseSensitivity = result.caseSensitivity;
                            } else {
                                aliasInfo.id = resolveOutputFileId(req, aliasPath);
                                if (isProbeSuperseded(state, req)) {
                                    return result;
                                }
                                aliasInfo.caseSensitivity = resolveCaseSensitivity(req, aliasPath);
                            }
                            rstate.aliases.append(aliasInfo);
                        }
                    }
                }
                result.recordStates.append(rstate);
            }
            return result;
        }
        for (const OutputRecord &existing : req.recordsSnapshot) {
            ProbedRecordState rstate;
            rstate.currentCaseSensitivity = existing.caseSensitivity;
            const bool candidateIsPrimary =
                normalizedOutputPath(req.outputPath).compare(normalizedOutputPath(existing.path), Qt::CaseSensitive) == 0;
            const bool directMatch =
                (req.checkPreLaunch && sameOutputIdentity(existing, req.outputPath, req.preLaunchId, result.caseSensitivity))
                || sameOutputIdentity(existing, req.outputPath, result.outputId, result.caseSensitivity);
            // Always verify the recorded primary path when the candidate path differs from it,
            // even on an ID match, so an externally replaced primary never shadows an intact alias.
            if (existing.id.valid && (!directMatch || !candidateIsPrimary) && !isProbeSuperseded(state, req)) {
                rstate.checked = true;
                rstate.currentId = resolveOutputFileId(req, existing.path);
                if (isProbeSuperseded(state, req)) {
                    return result;
                }
                rstate.currentCaseSensitivity = resolveCaseSensitivity(req, existing.path);
                const bool primaryMovedOrMissing = isPrimaryMovedOrMissing(existing, rstate);
                if (primaryMovedOrMissing && !existing.aliasPaths.isEmpty()) {
                    rstate.aliases.reserve(existing.aliasPaths.size());
                    for (const QString &aliasPath : existing.aliasPaths) {
                        if (isProbeSuperseded(state, req)) {
                            return result;
                        }
                        ProbedAliasInfo aliasInfo;
                        aliasInfo.path = aliasPath;
                        aliasInfo.id = resolveOutputFileId(req, aliasPath);
                        if (isProbeSuperseded(state, req)) {
                            return result;
                        }
                        aliasInfo.caseSensitivity = resolveCaseSensitivity(req, aliasPath);
                        rstate.aliases.append(aliasInfo);
                    }
                }
            }
            result.recordStates.append(rstate);
        }
        return result;
    }

    static void runProbeWorker(const std::shared_ptr<ProbeWorkerState> &state)
    {
        for (;;) {
            ProbeRequest req;
            {
                std::unique_lock<std::mutex> lock(state->mutex);
                state->cv.wait(lock, [&state]() {
                    return state->shutdown.load() || state->pending.has_value();
                });
                if (state->shutdown.load()) {
                    return;
                }
                req = std::move(*state->pending);
                state->pending.reset();
                state->inFlight = true;
            }
            ProbeResult result = executeProbeRequest(state, req);
            std::lock_guard<std::mutex> lock(state->mutex);
            state->inFlight = false;
            if (state->shutdown.load() || !state->owner) {
                return;
            }
            TranscodeJobRunner *owner = state->owner;
            QMetaObject::invokeMethod(
                owner,
                [owner, result = std::move(result)]() mutable {
                    owner->handleProbeResult(std::move(result));
                },
                Qt::QueuedConnection);
        }
    }

    bool dispatchProbe(ProbeRequest::Kind kind,
                       quint64 batchGen,
                       quint64 gen,
                       const QString &outputPath,
                       const OutputFileId &preLaunchId,
                       bool checkPreLaunch,
                       const QList<OutputRecord> &recordsSnapshot)
    {
        ensureProbeState();
        ProbeRequest req;
        req.kind = kind;
        req.batchGen = batchGen;
        req.gen = gen;
        req.checkPreLaunch = checkPreLaunch;
        req.outputPath = outputPath;
        req.preLaunchId = preLaunchId;
        req.recordsSnapshot = recordsSnapshot;
        req.idProbe = m_outputIdProbe;
        req.caseProbe = m_caseSensitivityProbe;
        req.caseStateProbe = m_caseSensitivityStateProbe;

        std::shared_ptr<ProbeWorkerState> state = m_probeState;
        bool needSpawn = false;
        {
            std::lock_guard<std::mutex> lock(state->mutex);
            state->activeBatchGen.store(batchGen);
            state->activeGen.store(gen);
            state->pending = std::move(req);
            if (!state->workerStarted) {
                state->workerStarted = true;
                needSpawn = true;
            }
        }
        if (needSpawn) {
            std::thread worker;
            try {
                if (m_probeThreadSpawner) {
                    m_probeThreadSpawner([state]() { runProbeWorker(state); });
                } else {
                    worker = std::thread([state]() { runProbeWorker(state); });
                    worker.detach();
                }
            } catch (const std::exception &) {
                {
                    std::lock_guard<std::mutex> lock(state->mutex);
                    state->owner = nullptr;
                    state->shutdown.store(true);
                    state->pending.reset();
                    state->workerStarted = false;
                }
                state->cv.notify_all();
                if (worker.joinable()) {
                    worker.join();
                }
                if (m_probeState == state) {
                    m_probeState.reset();
                }
                return false;
            }
        }
        state->cv.notify_one();
        return true;
    }

    void handleProbeResult(ProbeResult &&result)
    {
        if (result.batchGen != m_batchGeneration || result.gen != m_generation) {
            return;
        }
        if (result.kind == ProbeRequest::Kind::PreLaunch) {
            if (!m_probingPreLaunch || !m_hasActiveProcess || m_cancelled || !m_slotBusy || !m_process) {
                return;
            }
            m_probingPreLaunch = false;
            m_activeOutputId = result.outputId;
            m_activeOutputCaseSensitivity = result.caseSensitivity;
            m_activeRecordStates = std::move(result.recordStates);
            m_activeProcessStarted = true;
            const TranscodeTask task = m_tasks.at(m_activeIndex);
            m_process->start(task.command, task.args);
            return;
        }
        if (!m_probingPostExit || !m_pendingPostExit.active || !m_slotBusy) {
            return;
        }
        const PendingPostExit done = m_pendingPostExit;
        m_probingPostExit = false;
        m_pendingPostExit = PendingPostExit{};
        if (done.ok) {
            recordSucceededOutput(done.outputPath,
                                  result.outputId,
                                  result.caseSensitivity,
                                  result.recordStates);
        } else {
            removeSucceededOutput(done.outputPath,
                                  done.preLaunchId,
                                  result.outputId,
                                  result.caseSensitivity,
                                  result.recordStates);
            if (!m_cancelled) {
                m_errors.append(done.error);
            }
        }
        const quint64 batchGen = m_batchGeneration;
        QPointer<TranscodeJobRunner> self(this);
        emit taskCompleted(done.index, done.ok, done.outputPath, done.error);
        if (!self || m_batchGeneration != batchGen) {
            return;
        }
        if (m_cancelled || m_nextIndex >= m_tasks.size()) {
            m_slotBusy = false;
            emitFinished();
            return;
        }
        scheduleNext();
    }

    void applyPendingPostExitNonBlocking()
    {
        if (!m_probingPostExit) {
            return;
        }
        const PendingPostExit done = m_pendingPostExit;
        m_probingPostExit = false;
        m_pendingPostExit = PendingPostExit{};
        m_activeOutputId = OutputFileId{};
        m_activeOutputCaseSensitivity = defaultPlatformCaseSensitivity();
        m_activeRecordStates.clear();
        m_activeNoPostExitApplied = NoPostExitApplied::None;
        const bool shouldApply =
            (done.noPostExitApplied == NoPostExitApplied::None)
            || (done.ok && done.noPostExitApplied == NoPostExitApplied::ProvisionalFailure);
        if (!done.active || !shouldApply) {
            return;
        }
        QList<ProbedRecordState> mutableStates = done.preLaunchRecordStates;
        applyNoPostExitOutcome(done.ok,
                               done.outputPath,
                               done.preLaunchId,
                               done.caseSensitivity,
                               mutableStates);
    }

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

    // FileCaseSensitiveInfo (= 23) and FILE_CS_FLAG_CASE_SENSITIVE_DIR require
    // _WIN32_WINNT >= 0x0A000002; mirror the documented layout for 0x0601 builds.
    struct CaseSensitiveDirInfo
    {
        ULONG Flags;
    };
    static constexpr int kFileCaseSensitiveInfoClass = 23;
    static constexpr ULONG kCaseSensitiveDirFlag = 0x00000001;

    static std::wstring toWindowsNativePath(const QString &path)
    {
        if (path.startsWith(QStringLiteral("\\\\?\\"))) {
            return QDir::toNativeSeparators(path).toStdWString();
        }
        std::wstring native = QDir::toNativeSeparators(QFileInfo(path).absoluteFilePath()).toStdWString();
        if (native.size() >= MAX_PATH && native.compare(0, 4, L"\\\\?\\") != 0) {
            native = native.compare(0, 2, L"\\\\") == 0
                ? L"\\\\?\\UNC\\" + native.substr(2)
                : L"\\\\?\\" + native;
        }
        return native;
    }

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

#ifdef Q_OS_LINUX
    static bool isLinuxVolatileInodeFs(const QString &path)
    {
        static constexpr unsigned long kMsdosSuperMagic = 0x4d44UL;
        static constexpr unsigned long kExfatSuperMagic = 0x2011BAB0UL;
        const auto checkMagic = [](const QByteArray &encoded, bool *isMatch) -> bool {
            struct statfs sfs{};
            if (::statfs(encoded.constData(), &sfs) != 0) {
                return false;
            }
            const unsigned long magic = static_cast<unsigned long>(sfs.f_type);
            *isMatch = (magic == kMsdosSuperMagic || magic == kExfatSuperMagic);
            return true;
        };
        bool match = false;
        if (checkMagic(QFile::encodeName(path), &match)) {
            return match;
        }
        if (errno != ENOENT && errno != ENOTDIR) {
            return false;
        }
        QDir dir(QFileInfo(path).absolutePath());
        for (int depth = 0; depth < 64; ++depth) {
            if (checkMagic(QFile::encodeName(dir.absolutePath()), &match)) {
                return match;
            }
            if ((errno == ENOENT || errno == ENOTDIR) && dir.cdUp()) {
                continue;
            }
            return false;
        }
        return false;
    }

    static QString existingLinuxAncestorPath(const QString &path)
    {
        const QFileInfo info(path);
        if (info.exists()) {
            const QString canonical = info.canonicalFilePath();
            return canonical.isEmpty() ? info.absoluteFilePath() : canonical;
        }
        QDir dir(info.absolutePath());
        for (int depth = 0; depth < 64; ++depth) {
            const QFileInfo dirInfo(dir.absolutePath());
            if (dirInfo.exists()) {
                const QString canonical = dirInfo.canonicalFilePath();
                return canonical.isEmpty() ? dirInfo.absolutePath() : canonical;
            }
            if (!dir.cdUp()) {
                break;
            }
        }
        return QString();
    }
#endif

    static OutputFileId probeSystemOutputFileId(const QString &path)
    {
        OutputFileId id;
        if (path.isEmpty()) {
            id.notFound = true;
            return id;
        }
#ifdef Q_OS_WIN
        const std::wstring native = toWindowsNativePath(path);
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
        const QByteArray encoded = QFile::encodeName(path);
        if (::stat(encoded.constData(), &st) == 0) {
            OutputFileId out = OutputFileId::fromRawIds(true,
                                                        static_cast<quint64>(st.st_dev),
                                                        static_cast<quint64>(st.st_ino),
                                                        false,
                                                        0,
                                                        0,
                                                        0,
                                                        QString(),
                                                        false);
#ifdef Q_OS_LINUX
            // vfat/exFAT synthesize volatile inode numbers across cache eviction; do not
            // treat st_ino changes alone as proof of primary replacement on those mounts.
            out.volatileInode = isLinuxVolatileInodeFs(path);
#endif
            return out;
        }
        if (errno == ENOENT || errno == ENOTDIR) {
            id.notFound = true;
        }
        return id;
#endif
    }

    static FallbackCaseSensitivityState probeSystemFallbackCaseSensitivityState(const QString &path)
    {
        if (path.isEmpty()) {
            return FallbackCaseSensitivityState::Unknown;
        }
#ifdef Q_OS_WIN
        QDir dir(QFileInfo(path).absolutePath());
        for (int depth = 0; depth < 64; ++depth) {
            const std::wstring native = toWindowsNativePath(dir.absolutePath());
            const HANDLE handle = CreateFileW(native.c_str(),
                                              FILE_READ_ATTRIBUTES,
                                              FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                              nullptr,
                                              OPEN_EXISTING,
                                              FILE_FLAG_BACKUP_SEMANTICS,
                                              nullptr);
            if (handle == INVALID_HANDLE_VALUE) {
                const DWORD err = GetLastError();
                if ((err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) && dir.cdUp()) {
                    continue;
                }
                return FallbackCaseSensitivityState::Unknown;
            }
            CaseSensitiveDirInfo csInfo{};
            const BOOL ok = GetFileInformationByHandleEx(
                handle,
                static_cast<FILE_INFO_BY_HANDLE_CLASS>(kFileCaseSensitiveInfoClass),
                &csInfo,
                sizeof(csInfo));
            CloseHandle(handle);
            if (!ok) {
                return FallbackCaseSensitivityState::Unknown;
            }
            return (csInfo.Flags & kCaseSensitiveDirFlag) != 0
                ? FallbackCaseSensitivityState::CaseSensitive
                : FallbackCaseSensitivityState::CaseInsensitive;
        }
        return FallbackCaseSensitivityState::Unknown;
#elif defined(_PC_CASE_SENSITIVE)
        QDir dir(QFileInfo(path).absolutePath());
        for (int depth = 0; depth < 64; ++depth) {
            const QByteArray encoded = QFile::encodeName(dir.absolutePath());
            errno = 0;
            const long res = ::pathconf(encoded.constData(), _PC_CASE_SENSITIVE);
            if (res == 0) {
                return FallbackCaseSensitivityState::CaseInsensitive;
            }
            if (res > 0) {
                return FallbackCaseSensitivityState::CaseSensitive;
            }
            if ((errno == ENOENT || errno == ENOTDIR) && dir.cdUp()) {
                continue;
            }
            return FallbackCaseSensitivityState::Unknown;
        }
        return FallbackCaseSensitivityState::Unknown;
#elif defined(Q_OS_LINUX)
        // Linux vfat/msdos supports case-sensitive check=s; never infer CaseInsensitive
        // from statfs magic alone. Consult /proc/self/mountinfo mount topology when statfs
        // confirms vfat/exFAT, and return Unknown (conservatively CaseSensitive) if unverified.
        if (!isLinuxVolatileInodeFs(path)) {
            return FallbackCaseSensitivityState::CaseSensitive;
        }
        const QString resolved = existingLinuxAncestorPath(path);
        if (resolved.isEmpty()) {
            return FallbackCaseSensitivityState::Unknown;
        }
        QFile mountInfo(QStringLiteral("/proc/self/mountinfo"));
        if (!mountInfo.open(QIODevice::ReadOnly)) {
            return FallbackCaseSensitivityState::Unknown;
        }
        QByteArray content;
        char buf[4096];
        qint64 n = 0;
        while ((n = mountInfo.read(buf, sizeof(buf))) > 0) {
            content.append(buf, static_cast<int>(n));
        }
        if (n < 0) {
            return FallbackCaseSensitivityState::Unknown;
        }
        return classifyLinuxMountCaseSensitivity(resolved, content);
#else
        return FallbackCaseSensitivityState::CaseSensitive;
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

    static Qt::CaseSensitivity effectiveCaseSensitivity(Qt::CaseSensitivity a, Qt::CaseSensitivity b)
    {
        return (a == Qt::CaseSensitive || b == Qt::CaseSensitive)
            ? Qt::CaseSensitive
            : Qt::CaseInsensitive;
    }

    static bool samePathSpelling(const QString &p1, const QString &p2, Qt::CaseSensitivity cs)
    {
        return normalizedOutputPath(p1).compare(normalizedOutputPath(p2), cs) == 0;
    }

    static bool sameOutputIdentityWith(const QString &existingPath,
                                       const OutputFileId &existingId,
                                       Qt::CaseSensitivity existingCs,
                                       const QString &candidatePath,
                                       const OutputFileId &candidateId,
                                       Qt::CaseSensitivity candidateCs)
    {
        if (existingId.valid && candidateId.valid && existingId.hasComparableIdWith(candidateId)) {
            return existingId.sameFileAs(candidateId);
        }
        // When the recorded file exists with a valid ID and the candidate path is absent,
        // the candidate cannot be an alias (case twin, symlink, or 8.3 short name) of that
        // existing file; only an exact spelling match should drop it (e.g. external delete).
        if (existingId.valid && candidateId.notFound) {
            return samePathSpelling(existingPath, candidatePath, Qt::CaseSensitive);
        }
        return samePathSpelling(existingPath,
                                candidatePath,
                                effectiveCaseSensitivity(existingCs, candidateCs));
    }

    static bool sameOutputIdentity(const OutputRecord &existing,
                                   const QString &candidatePath,
                                   const OutputFileId &candidateId,
                                   Qt::CaseSensitivity candidateCs)
    {
        if (existing.id.valid && candidateId.valid) {
            if (existing.id.hasComparableIdWith(candidateId)) {
                return existing.id.sameFileAs(candidateId);
            }
            // When two valid IDs are incomparable (e.g. wide-only vs legacy-only, or
            // volatile inodes), restrict the spelling fallback to the recorded primary
            // path so replacing a recorded alias never merges into or overwrites the primary.
            return samePathSpelling(existing.path,
                                    candidatePath,
                                    effectiveCaseSensitivity(existing.caseSensitivity, candidateCs));
        }
        if (sameOutputIdentityWith(existing.path, existing.id, existing.caseSensitivity, candidatePath, candidateId, candidateCs)) {
            return true;
        }
        for (const QString &aliasPath : existing.aliasPaths) {
            if (sameOutputIdentityWith(aliasPath, existing.id, existing.caseSensitivity, candidatePath, candidateId, candidateCs)) {
                return true;
            }
        }
        return false;
    }

    static void appendAliasIfDistinct(OutputRecord &existing, const QString &candidatePath)
    {
        const QString normCandidate = normalizedOutputPath(candidatePath);
        if (normalizedOutputPath(existing.path).compare(normCandidate, Qt::CaseSensitive) == 0) {
            return;
        }
        for (const QString &aliasPath : existing.aliasPaths) {
            if (normalizedOutputPath(aliasPath).compare(normCandidate, Qt::CaseSensitive) == 0) {
                return;
            }
        }
        existing.aliasPaths.append(candidatePath);
    }

    static bool promoteIntactAlias(OutputRecord &existing, const ProbedRecordState &rstate)
    {
        if (!existing.id.valid || rstate.aliases.isEmpty()) {
            return false;
        }
        QList<ProbedAliasInfo> intact;
        for (const ProbedAliasInfo &aliasInfo : rstate.aliases) {
            if (aliasInfo.id.valid && aliasInfo.id.sameFileAs(existing.id)) {
                intact.append(aliasInfo);
            }
        }
        if (intact.isEmpty()) {
            return false;
        }
        existing.path = intact.at(0).path;
        existing.caseSensitivity = intact.at(0).caseSensitivity;
        existing.aliasPaths.clear();
        for (int i = 1; i < intact.size(); ++i) {
            existing.aliasPaths.append(intact.at(i).path);
        }
        return true;
    }

    static bool isPrimaryMovedOrMissing(const OutputRecord &existing, const ProbedRecordState &rstate)
    {
        if (!rstate.checked) {
            return false;
        }
        if (rstate.currentId.notFound) {
            return true;
        }
        // Only treat differing IDs as moved/replaced when both representations are comparable
        // and non-volatile (e.g. do not treat wide-only vs legacy-only Windows IDs or Linux
        // vfat/exFAT synthetic inode churn as moved).
        return rstate.currentId.valid
            && existing.id.hasComparableIdWith(rstate.currentId)
            && !rstate.currentId.sameFileAs(existing.id);
    }

    static void removeMatchingAliases(OutputRecord &existing,
                                      const QString &candidatePath,
                                      Qt::CaseSensitivity cs)
    {
        for (int i = existing.aliasPaths.size() - 1; i >= 0; --i) {
            if (samePathSpelling(existing.aliasPaths.at(i), candidatePath, cs)) {
                existing.aliasPaths.removeAt(i);
            }
        }
    }

    static void removeMatchingAliasesAndState(OutputRecord &existing,
                                              ProbedRecordState *rstate,
                                              const QString &candidatePath,
                                              Qt::CaseSensitivity cs)
    {
        removeMatchingAliases(existing, candidatePath, cs);
        if (!rstate) {
            return;
        }
        for (int j = rstate->aliases.size() - 1; j >= 0; --j) {
            if (samePathSpelling(rstate->aliases.at(j).path, candidatePath, cs)) {
                rstate->aliases.removeAt(j);
            }
        }
    }

    static bool promoteVerifiedPreLaunchAlias(OutputRecord &existing,
                                                const ProbedRecordState &rstate,
                                                const OutputFileId &excludedId,
                                                ProbedRecordState *updatedState = nullptr)
    {
        if (!existing.id.valid || !rstate.checked || rstate.aliases.isEmpty()) {
            return false;
        }
        QList<ProbedAliasInfo> intact;
        for (const ProbedAliasInfo &aliasInfo : rstate.aliases) {
            if (aliasInfo.id.valid
                && aliasInfo.id.sameFileAs(existing.id)
                && !(excludedId.valid && aliasInfo.id.sameFileAs(excludedId))) {
                intact.append(aliasInfo);
            }
        }
        if (intact.isEmpty()) {
            return false;
        }
        existing.path = intact.at(0).path;
        existing.caseSensitivity = intact.at(0).caseSensitivity;
        existing.aliasPaths.clear();
        if (updatedState) {
            updatedState->checked = true;
            updatedState->currentId = intact.at(0).id;
            updatedState->currentCaseSensitivity = intact.at(0).caseSensitivity;
            updatedState->aliases.clear();
        }
        for (int i = 1; i < intact.size(); ++i) {
            existing.aliasPaths.append(intact.at(i).path);
            if (updatedState) {
                updatedState->aliases.append(intact.at(i));
            }
        }
        return true;
    }

    // Shared non-blocking handler for cancelAndWait(0), cancel during an in-flight post-exit
    // probe, and synchronous QProcess::finished inside cancelAndWait(>0). Never calls the
    // filesystem; relies strictly on the off-thread pre-launch identity snapshot and updates
    // preLaunchRecordStates in lockstep with m_succeededRecords.
    void applyNoPostExitOutcome(bool ok,
                                const QString &path,
                                const OutputFileId &preLaunchId,
                                Qt::CaseSensitivity preLaunchCs,
                                QList<ProbedRecordState> &preLaunchRecordStates)
    {
        if (ok) {
            bool matched = false;
            for (int i = 0; i < m_succeededRecords.size(); ++i) {
                OutputRecord &existing = m_succeededRecords[i];
                ProbedRecordState *rstate =
                    (i < preLaunchRecordStates.size()) ? &preLaunchRecordStates[i] : nullptr;
                const bool primaryMovedOrMissing =
                    existing.id.valid && rstate && isPrimaryMovedOrMissing(existing, *rstate);
                if (primaryMovedOrMissing) {
                    const Qt::CaseSensitivity cs = effectiveCaseSensitivity(existing.caseSensitivity, preLaunchCs);
                    const bool candidateMatchesOriginalId =
                        preLaunchId.valid && existing.id.sameFileAs(preLaunchId);
                    const OutputFileId excludedId =
                        (preLaunchId.valid && !candidateMatchesOriginalId)
                            ? preLaunchId
                            : OutputFileId{};
                    ProbedRecordState updatedState;
                    if (promoteVerifiedPreLaunchAlias(existing, *rstate, excludedId, &updatedState)) {
                        *rstate = updatedState;
                        if (!matched
                            && candidateMatchesOriginalId
                            && samePathSpelling(existing.path, path, effectiveCaseSensitivity(existing.caseSensitivity, preLaunchCs))) {
                            matched = true;
                        }
                        continue;
                    }
                    if (!matched && candidateMatchesOriginalId) {
                        // Primary was replaced or deleted externally while this candidate still
                        // resolved to existing.id pre-launch; re-anchor to the intact candidate.
                        existing.path = path;
                        existing.id = OutputFileId{};
                        existing.caseSensitivity = preLaunchCs;
                        existing.aliasPaths.clear();
                        *rstate = ProbedRecordState{};
                        matched = true;
                        continue;
                    }
                    const bool primaryPointsToCandidate =
                        rstate->currentId.valid && preLaunchId.valid && rstate->currentId.sameFileAs(preLaunchId);
                    const bool primaryDeletedMatchesMissing =
                        rstate->currentId.notFound && preLaunchId.notFound
                        && samePathSpelling(existing.path,
                                            path,
                                            effectiveCaseSensitivity(existing.caseSensitivity,
                                                                     effectiveCaseSensitivity(rstate->currentCaseSensitivity, preLaunchCs)));
                    if (!matched && (samePathSpelling(existing.path, path, cs) || primaryPointsToCandidate || primaryDeletedMatchesMissing)) {
                        existing.id = OutputFileId{};
                        existing.caseSensitivity = preLaunchCs;
                        existing.aliasPaths.clear();
                        *rstate = ProbedRecordState{};
                        matched = true;
                        continue;
                    }
                    // Primary was proven replaced or deleted pre-launch with no verified intact
                    // alias; drop the stale record so unrelated fresh successes do not import it.
                    m_succeededRecords.removeAt(i);
                    preLaunchRecordStates.removeAt(i);
                    --i;
                    continue;
                }
                if (existing.id.valid && preLaunchId.valid && !existing.id.sameFileAs(preLaunchId)) {
                    const Qt::CaseSensitivity cs = effectiveCaseSensitivity(existing.caseSensitivity, preLaunchCs);
                    if (!matched && samePathSpelling(existing.path, path, cs)) {
                        ProbedRecordState updatedState;
                        if (rstate && promoteVerifiedPreLaunchAlias(existing, *rstate, preLaunchId, &updatedState)) {
                            *rstate = updatedState;
                            continue;
                        }
                        existing.id = OutputFileId{};
                        existing.caseSensitivity = preLaunchCs;
                        existing.aliasPaths.clear();
                        if (rstate) {
                            *rstate = ProbedRecordState{};
                        }
                        matched = true;
                        continue;
                    }
                    removeMatchingAliasesAndState(existing, rstate, path, cs);
                    continue;
                }
                if (existing.id.valid && preLaunchId.notFound) {
                    const Qt::CaseSensitivity cs = (rstate && rstate->checked)
                        ? effectiveCaseSensitivity(existing.caseSensitivity,
                                                   effectiveCaseSensitivity(rstate->currentCaseSensitivity, preLaunchCs))
                        : effectiveCaseSensitivity(existing.caseSensitivity, preLaunchCs);
                    const bool primaryMatches = samePathSpelling(existing.path, path, Qt::CaseSensitive);
                    if (!matched && primaryMatches) {
                        ProbedRecordState updatedState;
                        if (rstate && promoteVerifiedPreLaunchAlias(existing, *rstate, OutputFileId{}, &updatedState)) {
                            *rstate = updatedState;
                            continue;
                        }
                        existing.id = OutputFileId{};
                        existing.caseSensitivity = preLaunchCs;
                        existing.aliasPaths.clear();
                        if (rstate) {
                            *rstate = ProbedRecordState{};
                        }
                        matched = true;
                        continue;
                    }
                    // Primary is intact while candidate alias did not exist pre-launch; drop the
                    // stale alias and keep iterating so the new file at path is appended as distinct.
                    removeMatchingAliasesAndState(existing, rstate, path, cs);
                    continue;
                }
                if (sameOutputIdentity(existing, path, OutputFileId{}, preLaunchCs)) {
                    if (!matched) {
                        appendAliasIfDistinct(existing, path);
                        matched = true;
                    }
                    continue;
                }
            }
            if (!matched) {
                m_succeededRecords.append(OutputRecord{path, {}, OutputFileId{}, preLaunchCs});
                preLaunchRecordStates.append(ProbedRecordState{});
            }
            return;
        }

        for (int i = m_succeededRecords.size() - 1; i >= 0; --i) {
            OutputRecord &existing = m_succeededRecords[i];
            ProbedRecordState *rstate =
                (i < preLaunchRecordStates.size()) ? &preLaunchRecordStates[i] : nullptr;
            if (existing.id.valid && preLaunchId.valid) {
                if (existing.id.sameFileAs(preLaunchId)) {
                    m_succeededRecords.removeAt(i);
                    if (rstate) {
                        preLaunchRecordStates.removeAt(i);
                    }
                    continue;
                }
                const Qt::CaseSensitivity cs = effectiveCaseSensitivity(existing.caseSensitivity, preLaunchCs);
                const bool primaryMovedOrMissing = rstate && isPrimaryMovedOrMissing(existing, *rstate);
                const bool primaryPointsToCandidate =
                    primaryMovedOrMissing && rstate->currentId.valid && rstate->currentId.sameFileAs(preLaunchId);
                if (samePathSpelling(existing.path, path, cs) || primaryPointsToCandidate || primaryMovedOrMissing) {
                    // Only promote an alias whose pre-launch probe verified it still resolves
                    // to existing.id and NOT to the replacement preLaunchId being truncated.
                    ProbedRecordState updatedState;
                    if (!rstate || !promoteVerifiedPreLaunchAlias(existing, *rstate, preLaunchId, &updatedState)) {
                        m_succeededRecords.removeAt(i);
                        if (rstate) {
                            preLaunchRecordStates.removeAt(i);
                        }
                    } else {
                        *rstate = updatedState;
                    }
                } else {
                    removeMatchingAliasesAndState(existing, rstate, path, cs);
                }
                continue;
            }
            if (existing.id.valid && preLaunchId.notFound) {
                const Qt::CaseSensitivity cs = (rstate && rstate->checked)
                    ? effectiveCaseSensitivity(existing.caseSensitivity,
                                               effectiveCaseSensitivity(rstate->currentCaseSensitivity, preLaunchCs))
                    : effectiveCaseSensitivity(existing.caseSensitivity, preLaunchCs);
                const bool primaryMovedOrMissing = rstate && isPrimaryMovedOrMissing(existing, *rstate);
                const bool primaryMatches = samePathSpelling(existing.path, path, Qt::CaseSensitive);
                if (primaryMatches || primaryMovedOrMissing) {
                    ProbedRecordState updatedState;
                    if (!rstate || !promoteVerifiedPreLaunchAlias(existing, *rstate, OutputFileId{}, &updatedState)) {
                        m_succeededRecords.removeAt(i);
                        if (rstate) {
                            preLaunchRecordStates.removeAt(i);
                        }
                    } else {
                        *rstate = updatedState;
                    }
                } else {
                    removeMatchingAliasesAndState(existing, rstate, path, cs);
                }
                continue;
            }
            if (sameOutputIdentity(existing, path, preLaunchId, preLaunchCs)) {
                m_succeededRecords.removeAt(i);
                if (rstate) {
                    preLaunchRecordStates.removeAt(i);
                }
                continue;
            }
            if (existing.id.valid && rstate && isPrimaryMovedOrMissing(existing, *rstate)) {
                // Candidate had an invalid non-notFound pre-launch ID, yet the pre-launch
                // snapshot still proved this recorded primary moved or disappeared.
                ProbedRecordState updatedState;
                if (!promoteVerifiedPreLaunchAlias(existing, *rstate, OutputFileId{}, &updatedState)) {
                    m_succeededRecords.removeAt(i);
                    preLaunchRecordStates.removeAt(i);
                } else {
                    *rstate = updatedState;
                }
            }
        }
    }

    void recordSucceededOutput(const QString &path,
                               const OutputFileId &postExitId,
                               Qt::CaseSensitivity candidateCs,
                               QList<ProbedRecordState> recordStates)
    {
        bool matched = false;
        for (int i = 0; i < m_succeededRecords.size(); ++i) {
            OutputRecord &existing = m_succeededRecords[i];
            const bool primaryMovedOrMissing =
                existing.id.valid && i < recordStates.size()
                && isPrimaryMovedOrMissing(existing, recordStates.at(i));
            if (sameOutputIdentity(existing, path, postExitId, candidateCs)) {
                if (primaryMovedOrMissing) {
                    const ProbedRecordState &rstate = recordStates.at(i);
                    const bool candidateMatchesOriginalId =
                        postExitId.valid && postExitId.sameFileAs(existing.id);
                    if (promoteIntactAlias(existing, rstate)) {
                        if (!matched && candidateMatchesOriginalId) {
                            appendAliasIfDistinct(existing, path);
                            matched = true;
                        }
                        continue;
                    }
                    if (!matched && candidateMatchesOriginalId) {
                        // Primary path was replaced or removed externally while this alias
                        // still resolves to the original file ID; re-anchor to the intact alias.
                        existing.path = path;
                        existing.caseSensitivity = candidateCs;
                        existing.aliasPaths.clear();
                        matched = true;
                        continue;
                    }
                    if (!matched
                        && sameOutputIdentityWith(existing.path,
                                                  rstate.currentId,
                                                  rstate.currentCaseSensitivity,
                                                  path,
                                                  postExitId,
                                                  candidateCs)) {
                        existing.id = postExitId;
                        existing.caseSensitivity = candidateCs;
                        existing.aliasPaths.clear();
                        appendAliasIfDistinct(existing, path);
                        matched = true;
                        continue;
                    }
                    m_succeededRecords.removeAt(i);
                    recordStates.removeAt(i);
                    --i;
                    continue;
                }
                if (!matched) {
                    if (postExitId.valid) {
                        existing.id = postExitId;
                        existing.caseSensitivity = candidateCs;
                    }
                    appendAliasIfDistinct(existing, path);
                    matched = true;
                }
                continue;
            }
            if (primaryMovedOrMissing) {
                const ProbedRecordState &rstate = recordStates.at(i);
                if (promoteIntactAlias(existing, rstate)) {
                    continue;
                }
                if (!matched
                    && sameOutputIdentityWith(existing.path,
                                              rstate.currentId,
                                              rstate.currentCaseSensitivity,
                                              path,
                                              postExitId,
                                              candidateCs)) {
                    existing.id = postExitId;
                    existing.caseSensitivity = candidateCs;
                    existing.aliasPaths.clear();
                    appendAliasIfDistinct(existing, path);
                    matched = true;
                    continue;
                }
                // Primary was proven replaced or deleted with no intact alias and does not
                // match the new successful output; drop it instead of importing the stale path.
                m_succeededRecords.removeAt(i);
                recordStates.removeAt(i);
                --i;
                continue;
            }
        }
        if (!matched) {
            m_succeededRecords.append(OutputRecord{path, {}, postExitId, candidateCs});
        }
    }

    void removeSucceededOutput(const QString &path,
                               const OutputFileId &preLaunchId,
                               const OutputFileId &postExitId,
                               Qt::CaseSensitivity candidateCs,
                               const QList<ProbedRecordState> &recordStates)
    {
        for (int i = m_succeededRecords.size() - 1; i >= 0; --i) {
            OutputRecord &existing = m_succeededRecords[i];
            bool matched = sameOutputIdentity(existing, path, preLaunchId, candidateCs)
                || sameOutputIdentity(existing, path, postExitId, candidateCs);
            if (existing.id.valid && i < recordStates.size()) {
                const ProbedRecordState &rstate = recordStates.at(i);
                if (isPrimaryMovedOrMissing(existing, rstate)) {
                    const bool candidateMatchesOriginalId =
                        (preLaunchId.valid && preLaunchId.sameFileAs(existing.id))
                        || (postExitId.valid && postExitId.sameFileAs(existing.id));
                    if (!candidateMatchesOriginalId && promoteIntactAlias(existing, rstate)) {
                        continue;
                    }
                    // Primary was proven replaced or deleted with no intact alias; drop it
                    // even when the failing output path is fresh/unrelated.
                    matched = true;
                } else {
                    const bool primaryVerifiedIntact =
                        rstate.checked && rstate.currentId.valid && rstate.currentId.sameFileAs(existing.id);
                    const bool preLaunchDidNotMatchExisting =
                        preLaunchId.notFound
                        || (preLaunchId.valid && !preLaunchId.sameFileAs(existing.id));
                    const bool postExitDidNotMatchExisting =
                        !(postExitId.valid && postExitId.sameFileAs(existing.id));
                    const Qt::CaseSensitivity cs = effectiveCaseSensitivity(existing.caseSensitivity, candidateCs);
                    if (primaryVerifiedIntact
                        && preLaunchDidNotMatchExisting
                        && postExitDidNotMatchExisting
                        && !samePathSpelling(existing.path, path, cs)) {
                        // Primary path was verified intact while the failing distinct path was absent or
                        // replaced before launch and did not resolve to the original file after exit;
                        // remove only the stale alias entry.
                        removeMatchingAliases(existing, path, cs);
                        continue;
                    }
                }
            }
            if (matched) {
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

    void queueEmitFinished()
    {
        const quint64 batchGen = m_batchGeneration;
        const QStringList succeeded = succeededOutputs();
        const QStringList errors = m_errors;
        const bool cancelled = m_cancelled;
        QTimer::singleShot(0, Qt::PreciseTimer, this, [this, batchGen, succeeded, errors, cancelled]() {
            if (batchGen != m_batchGeneration) {
                return;
            }
            emit finished(succeeded, errors, cancelled);
        });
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
                    bumpGeneration();
                    m_hasActiveProcess = false;
                    m_activeProcessStarted = false;
                    const OutputFileId preLaunchId = m_activeOutputId;
                    const Qt::CaseSensitivity preLaunchCs = m_activeOutputCaseSensitivity;
                    QList<ProbedRecordState> preLaunchRecordStates = std::move(m_activeRecordStates);
                    const NoPostExitApplied noPostExitApplied = m_activeNoPostExitApplied;
                    m_activeOutputId = OutputFileId{};
                    m_activeOutputCaseSensitivity = defaultPlatformCaseSensitivity();
                    m_activeRecordStates.clear();
                    m_activeNoPostExitApplied = NoPostExitApplied::None;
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

                    if (m_inCancelAndWait && m_cancelAndWaitBatchGen == m_batchGeneration) {
                        // Synchronous completion delivered during cancelAndWait: finalize using
                        // cached pre-launch identity (never probing the filesystem synchronously)
                        // so direct finished listeners observe completion before cancelAndWait returns.
                        const bool shouldApply =
                            (noPostExitApplied == NoPostExitApplied::None)
                            || (ok && noPostExitApplied == NoPostExitApplied::ProvisionalFailure);
                        if (shouldApply) {
                            applyNoPostExitOutcome(ok, task.outputPath, preLaunchId, preLaunchCs, preLaunchRecordStates);
                        }
                        if (!ok && !m_cancelled) {
                            m_errors.append(err);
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
                        return;
                    }

                    m_probingPostExit = true;
                    m_pendingPostExit = PendingPostExit{true, idx, ok, task.outputPath, err, preLaunchId, preLaunchCs, preLaunchRecordStates, noPostExitApplied};
                    if (!dispatchProbe(ProbeRequest::Kind::PostExit,
                                       m_batchGeneration,
                                       m_generation,
                                       task.outputPath,
                                       preLaunchId,
                                       !ok,
                                       m_succeededRecords)) {
                        m_probingPostExit = false;
                        m_pendingPostExit = PendingPostExit{};
                        const bool shouldApply =
                            (noPostExitApplied == NoPostExitApplied::None)
                            || (ok && noPostExitApplied == NoPostExitApplied::ProvisionalFailure);
                        if (shouldApply) {
                            applyNoPostExitOutcome(ok, task.outputPath, preLaunchId, preLaunchCs, preLaunchRecordStates);
                        }
                        if (!ok && !m_cancelled) {
                            m_errors.append(err);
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
                    }
                });

        connect(proc,
                &QProcess::errorOccurred,
                this,
                [this, procGuard](QProcess::ProcessError error) {
                    if (!m_hasActiveProcess || error != QProcess::FailedToStart || !procGuard || m_process != procGuard) {
                        return;
                    }
                    m_killTimer.stop();
                    bumpGeneration();
                    m_hasActiveProcess = false;
                    m_activeProcessStarted = false;
                    m_probingPreLaunch = false;
                    m_probingPostExit = false;
                    m_pendingPostExit = PendingPostExit{};
                    m_activeOutputId = OutputFileId{};
                    m_activeOutputCaseSensitivity = defaultPlatformCaseSensitivity();
                    m_activeRecordStates.clear();
                    m_activeNoPostExitApplied = NoPostExitApplied::None;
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
        bumpGeneration();
        ensureProcess();
        const int activeIdx = m_nextIndex++;
        m_activeIndex = activeIdx;
        const int total = m_tasks.size();
        const TranscodeTask task = m_tasks.at(activeIdx);
        const QString outputPath = task.outputPath;
        m_hasActiveProcess = true;
        m_activeProcessStarted = false;
        m_probingPreLaunch = false;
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
            m_activeOutputCaseSensitivity = defaultPlatformCaseSensitivity();
            m_activeRecordStates.clear();
            if (m_slotBusy) {
                m_slotBusy = false;
                emitFinished();
            }
            return;
        }
        // Snapshot the destination and recorded primary/alias identities off the GUI thread
        // before the writer launches so cancelAndWait(0) and no-post-exit handlers never freeze
        // the event loop or guess alias survival by spelling.
        m_activeOutputId = OutputFileId{};
        m_activeOutputCaseSensitivity = defaultPlatformCaseSensitivity();
        m_activeRecordStates.clear();
        m_activeNoPostExitApplied = NoPostExitApplied::None;
        m_probingPreLaunch = true;
        if (!dispatchProbe(ProbeRequest::Kind::PreLaunch,
                           batchGen,
                           launchGen,
                           outputPath,
                           OutputFileId{},
                           false,
                           m_succeededRecords)) {
            m_probingPreLaunch = false;
            m_hasActiveProcess = false;
            m_activeProcessStarted = false;
            m_activeOutputId = OutputFileId{};
            m_activeOutputCaseSensitivity = defaultPlatformCaseSensitivity();
            m_activeRecordStates.clear();
            m_activeNoPostExitApplied = NoPostExitApplied::None;
            const QString err = m_cancelled
                ? QStringLiteral("Cancelled")
                : QStringLiteral("Failed to start probe worker (%1)").arg(outputPath);
            if (!m_cancelled) {
                m_errors.append(err);
            }
            emit taskCompleted(activeIdx, false, outputPath, err);
            if (!self || m_batchGeneration != batchGen) {
                return;
            }
            if (m_cancelled || m_nextIndex >= m_tasks.size()) {
                m_slotBusy = false;
                emitFinished();
                return;
            }
            scheduleNext();
        }
    }

    QProcess *m_process = nullptr;
    QTimer m_killTimer;
    quint64 m_batchGeneration = 0;
    quint64 m_generation = 0;
    quint64 m_killGeneration = 0;
    quint64 m_cancelAndWaitBatchGen = 0;
    QList<TranscodeTask> m_tasks;
    QList<OutputRecord> m_succeededRecords;
    QStringList m_errors;
    OutputFileId m_activeOutputId;
    Qt::CaseSensitivity m_activeOutputCaseSensitivity = defaultPlatformCaseSensitivity();
    QList<ProbedRecordState> m_activeRecordStates;
    PendingPostExit m_pendingPostExit;
    OutputFileIdProbe m_outputIdProbe;
    CaseSensitivityProbe m_caseSensitivityProbe;
    CaseSensitivityStateProbe m_caseSensitivityStateProbe;
    ProbeThreadSpawnerForTest m_probeThreadSpawner;
    std::shared_ptr<ProbeWorkerState> m_probeState;
    int m_nextIndex = 0;
    int m_activeIndex = -1;
    bool m_slotBusy = false;
    bool m_hasActiveProcess = false;
    bool m_activeProcessStarted = false;
    bool m_probingPreLaunch = false;
    bool m_probingPostExit = false;
    bool m_inCancelAndWait = false;
    NoPostExitApplied m_activeNoPostExitApplied = NoPostExitApplied::None;
    bool m_cancelled = false;
    bool m_cancelBudgetSpent = false;
};

#endif // TRANSCODEJOBRUNNER_H
