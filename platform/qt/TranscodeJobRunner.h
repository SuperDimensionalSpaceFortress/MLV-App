#ifndef TRANSCODEJOBRUNNER_H
#define TRANSCODEJOBRUNNER_H

#include <QList>
#include <QObject>
#include <QPointer>
#include <QProcess>
#include <QString>
#include <QStringList>
#include <QTimer>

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
        cancelAndWait();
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
        if (m_slotBusy) {
            return false;
        }
        m_tasks = tasks;
        m_nextIndex = 0;
        m_succeededOutputs.clear();
        m_errors.clear();
        m_killTimer.stop();
        ++m_batchGeneration;
        ++m_generation;
        m_cancelled = false;
        m_hasActiveProcess = false;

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
        m_killTimer.stop();
        ++m_generation;
        m_cancelled = true;
        if (m_process && m_process->state() != QProcess::NotRunning) {
            m_process->terminate();
            if (!m_process->waitForFinished(timeoutMs / 2)) {
                m_process->kill();
                m_process->waitForFinished(timeoutMs / 2);
            }
        }
        if (m_process && m_process->state() == QProcess::NotRunning) {
            m_hasActiveProcess = false;
            m_slotBusy = false;
        }
    }

signals:
    void taskStarted(int index, int total, const QString &outputPath);
    void taskCompleted(int index, bool ok, const QString &outputPath, const QString &error);
    void finished(const QStringList &succeededOutputs, const QStringList &errors, bool cancelled);

private:
    void emitFinished()
    {
        // Copy by value so a direct finished listener calling start() cannot clear
        // m_succeededOutputs/m_errors/m_cancelled before later listeners run.
        const QStringList succeeded = m_succeededOutputs;
        const QStringList errors = m_errors;
        const bool cancelled = m_cancelled;
        emit finished(succeeded, errors, cancelled);
    }

    void ensureProcess()
    {
        if (m_process) {
            return;
        }
        m_process = new QProcess(this);
        m_process->setProcessChannelMode(QProcess::MergedChannels);

        connect(m_process,
                QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished),
                this,
                [this](int exitCode, QProcess::ExitStatus exitStatus) {
                    if (!m_hasActiveProcess || !m_process) {
                        return;
                    }
                    // Only free/advance once the child process has fully exited.
                    if (m_process->state() != QProcess::NotRunning) {
                        return;
                    }
                    m_killTimer.stop();
                    ++m_generation;
                    m_hasActiveProcess = false;
                    const int idx = m_activeIndex;
                    const TranscodeTask task = m_tasks.at(idx);

                    const bool ok = (!m_cancelled
                                     && exitStatus == QProcess::NormalExit
                                     && exitCode == 0);
                    QString err;
                    if (m_cancelled) {
                        err = QStringLiteral("Cancelled");
                    } else if (exitStatus != QProcess::NormalExit) {
                        err = QStringLiteral("Process crashed (%1)").arg(task.outputPath);
                    } else if (exitCode != 0) {
                        err = QStringLiteral("Exit code %1 (%2)").arg(exitCode).arg(task.outputPath);
                    }

                    if (ok) {
                        m_succeededOutputs.append(task.outputPath);
                    } else if (!m_cancelled) {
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
                });

        connect(m_process,
                &QProcess::errorOccurred,
                this,
                [this](QProcess::ProcessError error) {
                    if (!m_hasActiveProcess || error != QProcess::FailedToStart || !m_process) {
                        return;
                    }
                    if (m_process->state() != QProcess::NotRunning) {
                        return;
                    }
                    m_killTimer.stop();
                    ++m_generation;
                    m_hasActiveProcess = false;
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
        m_activeIndex = m_nextIndex++;
        const TranscodeTask &task = m_tasks.at(m_activeIndex);
        m_hasActiveProcess = true;
        const quint64 batchGen = m_batchGeneration;
        const quint64 launchGen = m_generation;
        QPointer<TranscodeJobRunner> self(this);
        emit taskStarted(m_activeIndex, m_tasks.size(), task.outputPath);
        if (!self || m_batchGeneration != batchGen) {
            return;
        }
        if (m_cancelled || !m_slotBusy || m_generation != launchGen) {
            m_hasActiveProcess = false;
            if (m_slotBusy) {
                m_slotBusy = false;
                emitFinished();
            }
            return;
        }
        m_process->start(task.command, task.args);
    }

    QProcess *m_process = nullptr;
    QTimer m_killTimer;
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
    bool m_cancelled = false;
};

#endif // TRANSCODEJOBRUNNER_H
