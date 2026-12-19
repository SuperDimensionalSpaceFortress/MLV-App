/*!
 * \file SingleFrameExportRunner.h
 * \brief Asynchronous worker runner for SingleFrameExportDialog so frame decode,
 *        AVIR resize, image encode, and DNG save do not block the Qt GUI thread.
 */

#ifndef SINGLEFRAMEEXPORTRUNNER_H
#define SINGLEFRAMEEXPORTRUNNER_H

#include <QObject>
#include <QString>
#include <QThread>
#include <functional>
#include <memory>
#include <utility>

struct SingleFrameExportResult
{
    bool ok = false;
    bool isWarning = false;
    QString title;
    QString message;
};

Q_DECLARE_METATYPE(SingleFrameExportResult)

class SingleFrameExportRunner : public QObject
{
    Q_OBJECT

public:
    explicit SingleFrameExportRunner(QObject *parent = nullptr)
        : QObject(parent)
    {
        qRegisterMetaType<SingleFrameExportResult>("SingleFrameExportResult");
    }

    ~SingleFrameExportRunner() override
    {
        wait();
    }

    bool isRunning() const { return m_running; }

    bool start(std::function<SingleFrameExportResult()> work)
    {
        if (m_running || !work) {
            return false;
        }
        m_running = true;
        auto sharedResult = std::make_shared<SingleFrameExportResult>();
        QThread *thread = QThread::create([work = std::move(work), sharedResult]() mutable {
            *sharedResult = work();
        });
        m_thread = thread;
        connect(thread, &QThread::finished, this, [this, thread, sharedResult]() {
            if (m_thread == thread) {
                m_thread = nullptr;
            }
            thread->deleteLater();
            m_running = false;
            emit finished(*sharedResult);
        });
        thread->start();
        return true;
    }

    void wait()
    {
        if (m_thread) {
            m_thread->wait();
        }
    }

signals:
    void finished(const SingleFrameExportResult &result);

private:
    bool m_running = false;
    QThread *m_thread = nullptr;
};

#endif // SINGLEFRAMEEXPORTRUNNER_H
