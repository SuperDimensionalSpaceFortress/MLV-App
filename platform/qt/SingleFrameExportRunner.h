/*!
 * \file SingleFrameExportRunner.h
 * \brief Asynchronous worker runner for SingleFrameExportDialog so frame decode,
 *        AVIR resize, image encode, and DNG save do not block the Qt GUI thread.
 */

#ifndef SINGLEFRAMEEXPORTRUNNER_H
#define SINGLEFRAMEEXPORTRUNNER_H

#include <QCoreApplication>
#include <QMetaObject>
#include <QObject>
#include <QString>
#include <QThread>
#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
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
        SharedWorker &worker = sharedWorker();
        auto job = std::make_shared<JobState>();
        m_activeJob = job;
        m_running = true;
        if (!worker.enqueue([this, work = std::move(work), job]() mutable {
                SingleFrameExportResult res = work();
                {
                    std::lock_guard<std::mutex> lock(job->mutex);
                    job->result = std::move(res);
                }
                // Post completion BEFORE setting job->done: ~SingleFrameExportRunner()
                // blocks in wait() until job->done is true, so `this` stays alive for
                // invokeMethod; if destroyed right after wait() returns, ~QObject()
                // drops any unconsumed queued event cleanly.
                QMetaObject::invokeMethod(
                    this,
                    [this, job]() {
                        if (m_activeJob == job) {
                            m_activeJob.reset();
                            m_running = false;
                        }
                        SingleFrameExportResult out;
                        {
                            std::lock_guard<std::mutex> lock(job->mutex);
                            out = job->result;
                        }
                        emit finished(out);
                    },
                    Qt::QueuedConnection);
                {
                    std::lock_guard<std::mutex> lock(job->mutex);
                    job->done = true;
                }
                job->cv.notify_all();
            })) {
            m_activeJob.reset();
            m_running = false;
            return false;
        }
        return true;
    }

    void wait()
    {
        auto job = m_activeJob;
        if (!job) {
            return;
        }
        std::unique_lock<std::mutex> lock(job->mutex);
        job->cv.wait(lock, [&]() { return job->done; });
    }

signals:
    void finished(const SingleFrameExportResult &result);

private:
    struct JobState
    {
        std::mutex mutex;
        std::condition_variable cv;
        bool done = false;
        SingleFrameExportResult result;
    };

    // Single persistent worker QThread shared across all SingleFrameExportRunner
    // instances so per-thread decoder TLS scratch buffers (e.g. direct8 buffers in
    // src/mlv/video_mlv.c) are reused across exports rather than stranded per dialog.
    struct SharedWorker
    {
        std::mutex mutex;
        std::condition_variable cv;
        std::deque<std::function<void()>> queue;
        QThread *thread = nullptr;
        QMetaObject::Connection quitConn;
        bool stopping = false;
        bool destroyed = false;
        bool postRoutineRegistered = false;

        ~SharedWorker()
        {
            stop(true, false);
        }

        static void onPostRoutine()
        {
            sharedWorker().stop(false, true);
        }

        bool enqueue(std::function<void()> task)
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (destroyed || stopping) {
                return false;
            }
            if (!thread) {
                QThread *created = QThread::create([this]() { runLoop(); });
                created->start();
                if (!created->isRunning()) {
                    delete created;
                    return false;
                }
                thread = created;
                if (QCoreApplication *app = QCoreApplication::instance()) {
                    if (!postRoutineRegistered) {
                        qAddPostRoutine(&SharedWorker::onPostRoutine);
                        postRoutineRegistered = true;
                    }
                    if (!quitConn) {
                        quitConn = QObject::connect(app, &QCoreApplication::aboutToQuit, [this]() {
                            stop(false, false);
                        });
                    }
                }
            }
            queue.push_back(std::move(task));
            cv.notify_one();
            return true;
        }

        void runLoop()
        {
            for (;;) {
                std::function<void()> task;
                {
                    std::unique_lock<std::mutex> lock(mutex);
                    cv.wait(lock, [this]() { return stopping || !queue.empty(); });
                    if (queue.empty()) {
                        if (stopping) {
                            return;
                        }
                        continue;
                    }
                    task = std::move(queue.front());
                    queue.pop_front();
                }
                if (task) {
                    task();
                }
            }
        }

        void stop(bool permanent, bool fromPostRoutine)
        {
            QThread *toJoin = nullptr;
            QMetaObject::Connection connToDisconnect;
            bool unregisterPostRoutine = false;
            {
                std::lock_guard<std::mutex> lock(mutex);
                if (permanent) {
                    destroyed = true;
                    if (postRoutineRegistered) {
                        unregisterPostRoutine = true;
                        postRoutineRegistered = false;
                    }
                } else if (fromPostRoutine) {
                    postRoutineRegistered = false;
                }
                // On aboutToQuit (permanent=false, fromPostRoutine=false), keep
                // onPostRoutine registered so ~QCoreApplication() clears stopping=false
                // before any subsequent QCoreApplication runs in the same process.
                stopping = true;
                connToDisconnect = quitConn;
                quitConn = QMetaObject::Connection();
                toJoin = thread;
                thread = nullptr;
                cv.notify_all();
            }
            if (unregisterPostRoutine) {
                qRemovePostRoutine(&SharedWorker::onPostRoutine);
            }
            if (connToDisconnect) {
                QObject::disconnect(connToDisconnect);
            }
            if (toJoin) {
                toJoin->wait();
                delete toJoin;
            }
            std::lock_guard<std::mutex> lock(mutex);
            if (!permanent && fromPostRoutine) {
                // Allow a subsequent QCoreApplication in the same process to start fresh;
                // once onPostRoutine has run, Qt has already removed it from the post-routine list.
                stopping = false;
            }
        }
    };

    static SharedWorker &sharedWorker()
    {
        static SharedWorker worker;
        return worker;
    }

    bool m_running = false;
    std::shared_ptr<JobState> m_activeJob;
};

#endif // SINGLEFRAMEEXPORTRUNNER_H
