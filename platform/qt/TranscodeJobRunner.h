#ifndef TRANSCODEJOBRUNNER_H
#define TRANSCODEJOBRUNNER_H

#include <QElapsedTimer>
#include <QList>
#include <QObject>
#include <QPointer>
#include <QProcess>
#include <QString>
#include <QStringList>
#include <QTimer>

#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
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
                && (m_cancelled || m_cancelRequested)
                && m_hasActiveProcess
                && m_process
                && m_process->state() != QProcess::NotRunning) {
                m_process->kill();
            }
        });
    }

    ~TranscodeJobRunner() override
    {
        m_destroying = true;
        disconnect(this, &TranscodeJobRunner::taskStarted, nullptr, nullptr);
        disconnect(this, &TranscodeJobRunner::taskCompleted, nullptr, nullptr);
        disconnect(this, &TranscodeJobRunner::finished, nullptr, nullptr);
        if (m_process) {
            m_process->disconnect(this);
        }
        int dtorWaitMs = 2000;
        if (m_killTimer.isActive() && m_killGeneration == m_generation && m_killDeadline.isValid()) {
            const qint64 remainingMs = qMax<qint64>(0, m_killBudgetMs - m_killDeadline.elapsed());
            dtorWaitMs = qMin(dtorWaitMs, static_cast<int>(remainingMs));
        }
        if (!m_cancelBudgetSpent) {
            cancelAndWait(dtorWaitMs);
        }
        stopKillTimer();
        ++m_generation;
        if (m_process && m_process->state() != QProcess::NotRunning) {
            releaseRunningProcessNonBlocking();
            m_hasActiveProcess = false;
            m_slotBusy = false;
        } else if (m_process) {
            // Detach rather than synchronously destroying m_process in case a direct
            // completion listener deleted this runner while waitForFinished() is on the stack.
            detachProcess();
        }
    }

    bool isRunning() const { return m_slotBusy; }
    bool isCancelled() const { return m_cancelled; }
    Qt::TimerType killTimerType() const { return m_killTimer.timerType(); }
    bool isKillTimerActive() const { return m_killTimer.isActive(); }
    int killTimerRemainingMs() const { return m_killTimer.remainingTime(); }
    QStringList succeededOutputs() const { return m_succeededOutputs; }
    QStringList errors() const { return m_errors; }

    bool start(const QList<TranscodeTask> &tasks)
    {
        if (m_destroying || m_slotBusy) {
            return false;
        }
        m_tasks = tasks;
        m_nextIndex = 0;
        m_succeededOutputs.clear();
        m_errors.clear();
        stopKillTimer();
        ++m_batchGeneration;
        ++m_generation;
        m_cancelled = false;
        m_cancelRequested = false;
        m_activeTaskCancelled = false;
        m_cancelBudgetSpent = false;
        m_hasActiveProcess = false;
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
        QPointer<TranscodeJobRunner> self(this);
        QPointer<QProcess> proc(m_process);
        const quint64 batchGen = m_batchGeneration;
        // Stop queued launches and mark emitted finished(..., cancelled=true) without setting
        // m_cancelled until after the pre-cancel exit observation completes.
        m_cancelRequested = true;
        if (proc && proc->state() != QProcess::NotRunning) {
#ifndef Q_OS_WIN
            // On Unix (Linux CLONE_PIDFD and macOS forkfd SIGCHLD), collect an already-exited
            // child through Qt before marking the task cancelled or signalling it; the Windows
            // pipe-cleanup block risk does not apply here.
            proc->waitForFinished(0);
#endif
        }
        if (!self || m_batchGeneration != batchGen) {
            return;
        }
        if (proc && proc->state() != QProcess::NotRunning) {
            bool probedExitedZero = false;
            const bool alreadyExited = hasProcessAlreadyExited(proc.data(), &probedExitedZero);
            m_cancelled = true;
            if (m_hasActiveProcess
                && m_activeProcessStarted
                && m_activeIndex >= 0 && m_activeIndex < m_tasks.size()
                && !alreadyExited) {
                m_activeTaskCancelled = true;
                m_succeededOutputs.removeAll(m_tasks.at(m_activeIndex).outputPath);
            }
            proc->terminate();
            const bool timerActiveForCurrent =
                m_killTimer.isActive() && m_killGeneration == m_generation && m_killDeadline.isValid();
            if (!timerActiveForCurrent) {
                armKillTimer(1500);
            }
        } else {
            m_cancelled = true;
        }
    }

    void cancelAndWait(int timeoutMs = 2000)
    {
        if (!m_slotBusy && (!m_process || m_process->state() == QProcess::NotRunning)) {
            return;
        }
        int effectiveWaitMs = qMax(0, timeoutMs);
        const bool wasKillTimerActive =
            m_killTimer.isActive() && m_killGeneration == m_generation && m_killDeadline.isValid();
        const QElapsedTimer savedKillDeadline = m_killDeadline;
        const qint64 savedKillBudgetMs = m_killBudgetMs;
        if (wasKillTimerActive) {
            // Never let a mixed cancel() -> cancelAndWait(timeoutMs) sequence postpone
            // force-kill past the already-running kill timer deadline.
            const qint64 remainingMs = qMax<qint64>(0, savedKillBudgetMs - savedKillDeadline.elapsed());
            effectiveWaitMs = qMin(effectiveWaitMs, static_cast<int>(remainingMs));
        }
        QPointer<TranscodeJobRunner> self(this);
        QPointer<QProcess> proc(m_process);
        const quint64 batchGen = m_batchGeneration;
        ++m_generation;
        m_cancelRequested = true;
        if (proc && proc->state() != QProcess::NotRunning) {
#ifndef Q_OS_WIN
            // On Unix (Linux CLONE_PIDFD and macOS forkfd SIGCHLD), collect an already-exited
            // child through Qt before marking the task cancelled or signalling it; the Windows
            // pipe-cleanup block risk does not apply here.
            proc->waitForFinished(0);
#endif
        }
        if (!self || m_batchGeneration != batchGen) {
            return;
        }
        bool probedExitedZero = false;
        const bool hasActiveStarted =
            m_hasActiveProcess
            && m_activeProcessStarted
            && m_activeIndex >= 0 && m_activeIndex < m_tasks.size();
        const bool alreadyExitedBeforeCancel =
            !m_activeTaskCancelled
            && hasActiveStarted
            && proc
            && hasProcessAlreadyExited(proc.data(), &probedExitedZero);
        const bool exitedZeroBeforeCancel = alreadyExitedBeforeCancel && probedExitedZero;
        m_cancelled = true;
        if (m_batchGeneration == batchGen && proc && proc->state() != QProcess::NotRunning) {
            if (!alreadyExitedBeforeCancel && hasActiveStarted) {
                m_activeTaskCancelled = true;
                m_succeededOutputs.removeAll(m_tasks.at(m_activeIndex).outputPath);
            }
            proc->terminate();
            // Recompute the remaining budget immediately before waiting so any delay in
            // probing or terminate() cannot spend past an armed kill deadline.
            int waitBudget = effectiveWaitMs;
            if (wasKillTimerActive) {
                const qint64 rem = qMax<qint64>(0, savedKillBudgetMs - savedKillDeadline.elapsed());
                waitBudget = qMin(waitBudget, static_cast<int>(rem));
            }
            const int halfWait = waitBudget / 2;
            if (halfWait > 0) {
                stopKillTimer();
                const bool finishedInTerminateWait = proc->waitForFinished(halfWait);
                if (!self || m_batchGeneration != batchGen) {
                    return;
                }
                if (!finishedInTerminateWait && proc && proc->state() != QProcess::NotRunning) {
                    proc->kill();
                    int killWait = halfWait;
                    if (wasKillTimerActive) {
                        const qint64 remAfterTerm = qMax<qint64>(0, savedKillBudgetMs - savedKillDeadline.elapsed());
                        killWait = qMin(killWait, static_cast<int>(remAfterTerm));
                    }
                    if (killWait > 0) {
                        proc->waitForFinished(killWait);
                        if (!self || m_batchGeneration != batchGen) {
                            return;
                        }
                    }
                }
            } else {
                // Non-blocking cancel: if an armed kill deadline has already expired, stop the
                // timer and kill immediately instead of retagging it for a later event-loop turn.
                if (wasKillTimerActive) {
                    if (savedKillDeadline.elapsed() >= savedKillBudgetMs) {
                        stopKillTimer();
                        if (self && m_batchGeneration == batchGen && proc && proc->state() != QProcess::NotRunning) {
                            proc->kill();
                        }
                    } else {
                        m_killGeneration = m_generation;
                    }
                } else {
                    armKillTimer(1500);
                }
            }
        }
        if (m_batchGeneration == batchGen) {
            const bool alreadyNotRunning = (!proc || proc->state() == QProcess::NotRunning);
            if (exitedZeroBeforeCancel) {
                const QString completedPath = m_tasks.at(m_activeIndex).outputPath;
                if (!m_succeededOutputs.contains(completedPath)) {
                    m_succeededOutputs.append(completedPath);
                }
            }
            if (alreadyNotRunning) {
                stopKillTimer();
                m_hasActiveProcess = false;
                m_activeProcessStarted = false;
                m_activeTaskCancelled = false;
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
    void armKillTimer(int delayMs)
    {
        m_killGeneration = m_generation;
        m_killBudgetMs = delayMs;
        m_killDeadline.start();
        m_killTimer.start(delayMs);
    }

    void stopKillTimer()
    {
        m_killTimer.stop();
        m_killDeadline.invalidate();
        m_killBudgetMs = 0;
    }

    static bool hasProcessAlreadyExited(const QProcess *proc, bool *exitedZero)
    {
        if (exitedZero) {
            *exitedZero = false;
        }
        if (!proc) {
            return false;
        }
        if (proc->state() == QProcess::NotRunning) {
            if (exitedZero) {
                *exitedZero = (proc->exitStatus() == QProcess::NormalExit && proc->exitCode() == 0);
            }
            return true;
        }
#ifdef Q_OS_WIN
        // Non-blocking OS exit probe: on zero-wait cancel Qt's cached state() stays Running
        // until the event loop delivers process death; WaitForSingleObject(..., 0) distinguishes
        // any finished exit (including non-zero or 259/STILL_ACTIVE) from a still-live process
        // without calling waitForFinished() or Qt's pipe cleanup.
        const qint64 pid = proc->processId();
        if (pid > 0) {
            HANDLE hProc = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(pid));
            if (hProc) {
                const DWORD waitRc = WaitForSingleObject(hProc, 0);
                if (waitRc == WAIT_OBJECT_0) {
                    DWORD code = STILL_ACTIVE;
                    const BOOL ok = GetExitCodeProcess(hProc, &code);
                    CloseHandle(hProc);
                    if (ok) {
                        if (exitedZero) {
                            *exitedZero = (code == 0);
                        }
                        return true;
                    }
                    return false;
                }
                CloseHandle(hProc);
            }
        }
#endif
        return false;
    }

    void emitFinished()
    {
        if (m_destroying) {
            return;
        }
        // Copy by value so a direct finished listener calling start() cannot clear
        // m_succeededOutputs/m_errors/m_cancelled before later listeners run.
        const QStringList succeeded = m_succeededOutputs;
        const QStringList errors = m_errors;
        const bool cancelled = m_cancelled || m_cancelRequested;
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
        oldProc->setParent(nullptr);
        oldProc->deleteLater();
    }

    void ensureProcess()
    {
        if (m_process) {
            return;
        }
        QProcess *proc = new QProcess(this);
        m_process = proc;
        // Nothing consumes converter stdout/stderr; redirect both to nullDevice() so a
        // chatty child cannot stall on a full pipe buffer or keep Unix waitForFinished()
        // retrying ready pipe descriptors before terminate()/kill timer arming.
        proc->setStandardOutputFile(QProcess::nullDevice());
        proc->setStandardErrorFile(QProcess::nullDevice());
        QPointer<QProcess> procGuard(proc);

        connect(proc,
                QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished),
                this,
                [this, procGuard](int exitCode, QProcess::ExitStatus exitStatus) {
                    if (m_destroying || !m_hasActiveProcess || !procGuard || m_process != procGuard) {
                        return;
                    }
                    // Only free/advance once the child process has fully exited.
                    if (procGuard->state() != QProcess::NotRunning) {
                        return;
                    }
                    stopKillTimer();
                    ++m_generation;
                    m_hasActiveProcess = false;
                    m_activeProcessStarted = false;
                    const int idx = m_activeIndex;
                    const TranscodeTask task = m_tasks.at(idx);

                    const bool wasTaskCancelled = m_activeTaskCancelled;
                    m_activeTaskCancelled = false;
                    const bool ok = (!wasTaskCancelled
                                     && exitStatus == QProcess::NormalExit
                                     && exitCode == 0);
                    QString err;
                    if (!ok) {
                        if (wasTaskCancelled) {
                            err = QStringLiteral("Cancelled");
                        } else if (exitStatus != QProcess::NormalExit) {
                            err = QStringLiteral("Process crashed (%1)").arg(task.outputPath);
                        } else if (exitCode != 0) {
                            err = QStringLiteral("Exit code %1 (%2)").arg(exitCode).arg(task.outputPath);
                        }
                    }

                    if (ok) {
                        if (!m_succeededOutputs.contains(task.outputPath)) {
                            m_succeededOutputs.append(task.outputPath);
                        }
                    } else if (!wasTaskCancelled) {
                        m_errors.append(err);
                    }
                    const quint64 batchGen = m_batchGeneration;
                    QPointer<TranscodeJobRunner> self(this);
                    if (m_destroying) {
                        return;
                    }
                    emit taskCompleted(idx, ok, task.outputPath, err);
                    if (!self || m_batchGeneration != batchGen) {
                        return;
                    }

                    if (m_cancelled || m_cancelRequested || m_nextIndex >= m_tasks.size()) {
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
                    if (m_destroying || !m_hasActiveProcess || error != QProcess::FailedToStart || !procGuard || m_process != procGuard) {
                        return;
                    }
                    stopKillTimer();
                    ++m_generation;
                    m_hasActiveProcess = false;
                    m_activeProcessStarted = false;
                    m_activeTaskCancelled = false;
                    const int idx = m_activeIndex;
                    const TranscodeTask task = m_tasks.at(idx);
                    const QString err = (m_cancelled || m_cancelRequested)
                        ? QStringLiteral("Cancelled")
                        : QStringLiteral("Failed to start %1 (%2)").arg(task.command, task.outputPath);
                    if (!m_cancelled && !m_cancelRequested) {
                        m_errors.append(err);
                    }
                    const quint64 batchGen = m_batchGeneration;
                    QPointer<TranscodeJobRunner> self(this);
                    if (m_destroying) {
                        return;
                    }
                    emit taskCompleted(idx, false, task.outputPath, err);
                    if (!self || m_batchGeneration != batchGen) {
                        return;
                    }

                    if (m_cancelled || m_cancelRequested || m_nextIndex >= m_tasks.size()) {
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
        if (m_destroying) {
            return;
        }
        if (m_cancelled || m_cancelRequested || m_nextIndex >= m_tasks.size()) {
            m_slotBusy = false;
            emitFinished();
            return;
        }
        stopKillTimer();
        ++m_generation;
        ensureProcess();
        const int activeIdx = m_nextIndex++;
        m_activeIndex = activeIdx;
        const int total = m_tasks.size();
        const TranscodeTask task = m_tasks.at(activeIdx);
        const QString outputPath = task.outputPath;
        m_hasActiveProcess = true;
        m_activeProcessStarted = false;
        m_activeTaskCancelled = false;
        const quint64 batchGen = m_batchGeneration;
        const quint64 launchGen = m_generation;
        QPointer<TranscodeJobRunner> self(this);
        emit taskStarted(activeIdx, total, outputPath);
        if (!self || m_batchGeneration != batchGen) {
            return;
        }
        if (m_cancelled || m_cancelRequested || !m_slotBusy || m_generation != launchGen) {
            m_hasActiveProcess = false;
            m_activeProcessStarted = false;
            if (m_slotBusy) {
                m_slotBusy = false;
                emitFinished();
            }
            return;
        }
        m_activeProcessStarted = true;
        m_process->start(task.command, task.args);
    }

    QProcess *m_process = nullptr;
    QTimer m_killTimer;
    QElapsedTimer m_killDeadline;
    qint64 m_killBudgetMs = 0;
    quint64 m_batchGeneration = 0;
    quint64 m_generation = 0;
    quint64 m_killGeneration = 0;
    QList<TranscodeTask> m_tasks;
    QStringList m_succeededOutputs;
    QStringList m_errors;
    int m_nextIndex = 0;
    int m_activeIndex = -1;
    bool m_slotBusy = false;
    bool m_hasActiveProcess = false;
    bool m_activeProcessStarted = false;
    bool m_cancelled = false;
    bool m_cancelRequested = false;
    bool m_activeTaskCancelled = false;
    bool m_cancelBudgetSpent = false;
    bool m_destroying = false;
};

#endif // TRANSCODEJOBRUNNER_H
