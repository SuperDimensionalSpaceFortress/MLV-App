#ifndef TRANSCODEJOBRUNNER_H
#define TRANSCODEJOBRUNNER_H

#include <QList>
#include <QObject>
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
    }

    ~TranscodeJobRunner() override
    {
        cancelAndWait();
    }

    bool isRunning() const { return m_slotBusy; }
    bool isCancelled() const { return m_cancelled; }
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
        m_cancelled = false;
        m_hasActiveProcess = false;

        if (m_tasks.isEmpty()) {
            emit finished(m_succeededOutputs, m_errors, false);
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
            QProcess *proc = m_process;
            QTimer::singleShot(1500, this, [this, proc]() {
                if (m_process == proc && proc->state() != QProcess::NotRunning) {
                    proc->kill();
                }
            });
        }
    }

    void cancelAndWait(int timeoutMs = 2000)
    {
        if (!m_slotBusy && (!m_process || m_process->state() == QProcess::NotRunning)) {
            return;
        }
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
                    emit taskCompleted(idx, ok, task.outputPath, err);

                    if (m_cancelled || m_nextIndex >= m_tasks.size()) {
                        m_slotBusy = false;
                        emit finished(m_succeededOutputs, m_errors, m_cancelled);
                        return;
                    }
                    launchNext();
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
                    m_hasActiveProcess = false;
                    const int idx = m_activeIndex;
                    const TranscodeTask task = m_tasks.at(idx);
                    const QString err = m_cancelled
                        ? QStringLiteral("Cancelled")
                        : QStringLiteral("Failed to start %1 (%2)").arg(task.command, task.outputPath);
                    if (!m_cancelled) {
                        m_errors.append(err);
                    }
                    emit taskCompleted(idx, false, task.outputPath, err);

                    if (m_cancelled || m_nextIndex >= m_tasks.size()) {
                        m_slotBusy = false;
                        emit finished(m_succeededOutputs, m_errors, m_cancelled);
                        return;
                    }
                    launchNext();
                });
    }

    void launchNext()
    {
        if (m_cancelled || m_nextIndex >= m_tasks.size()) {
            m_slotBusy = false;
            emit finished(m_succeededOutputs, m_errors, m_cancelled);
            return;
        }
        ensureProcess();
        m_activeIndex = m_nextIndex++;
        const TranscodeTask &task = m_tasks.at(m_activeIndex);
        m_hasActiveProcess = true;
        emit taskStarted(m_activeIndex, m_tasks.size(), task.outputPath);
        m_process->start(task.command, task.args);
    }

    QProcess *m_process = nullptr;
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
