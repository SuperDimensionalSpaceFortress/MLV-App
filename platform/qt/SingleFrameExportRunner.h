/*!
 * \file SingleFrameExportRunner.h
 * \brief Asynchronous worker runner for SingleFrameExportDialog so frame decode,
 *        AVIR resize, image encode, and DNG save do not block the Qt GUI thread.
 */

#ifndef SINGLEFRAMEEXPORTRUNNER_H
#define SINGLEFRAMEEXPORTRUNNER_H

#include <QCoreApplication>
#include <QObject>
#include <QString>
#include <QTimer>
#include <atomic>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <new>
#include <thread>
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
        : QObject(parent),
          m_pollTimer(this)
    {
        qRegisterMetaType<SingleFrameExportResult>("SingleFrameExportResult");
        m_pollTimer.setInterval(10);
        connect(&m_pollTimer, &QTimer::timeout, this, &SingleFrameExportRunner::pollCompletion);
    }

    ~SingleFrameExportRunner() override
    {
        m_pollTimer.stop();
        wait();
    }

    bool isRunning() const { return m_running; }

    bool start(std::function<SingleFrameExportResult()> work)
    {
        if (m_running || !work) {
            return false;
        }
        try {
            SharedWorker &worker = sharedWorker();
            auto job = std::make_shared<JobState>();
            m_activeJob = job;
            m_running = true;
            // Poll completion on the GUI thread via a pre-existing QTimer so the worker
            // never has to heap-allocate a Qt QCallableObject on completion (avoiding
            // stranded busy controls when memory is tight).
            m_pollTimer.start();
            if (!worker.enqueue([work = std::move(work), job]() mutable {
                    try {
                        SingleFrameExportResult res = work();
                        std::lock_guard<std::mutex> lock(job->mutex);
                        job->result = std::move(res);
                    } catch (const std::bad_alloc &) {
                        job->failureKind.store(JobState::FailureKind::BadAlloc, std::memory_order_relaxed);
                    } catch (const std::exception &e) {
                        job->failureKind.store(JobState::FailureKind::StdException, std::memory_order_relaxed);
                        const char *msg = e.what();
                        if (msg) {
                            std::lock_guard<std::mutex> lock(job->mutex);
                            std::strncpy(job->errorText, msg, sizeof(job->errorText) - 1);
                            job->errorText[sizeof(job->errorText) - 1] = '\0';
                        }
                    } catch (...) {
                        job->failureKind.store(JobState::FailureKind::Unknown, std::memory_order_relaxed);
                    }
                    {
                        std::lock_guard<std::mutex> lock(job->mutex);
                        job->done.store(true, std::memory_order_release);
                    }
                    job->cv.notify_all();
                })) {
                m_pollTimer.stop();
                m_activeJob.reset();
                m_running = false;
                return false;
            }
            return true;
        } catch (...) {
            m_pollTimer.stop();
            m_activeJob.reset();
            m_running = false;
            return false;
        }
    }

    void wait()
    {
        auto job = m_activeJob;
        if (!job) {
            return;
        }
        std::unique_lock<std::mutex> lock(job->mutex);
        job->cv.wait(lock, [&]() { return job->done.load(std::memory_order_acquire); });
    }

signals:
    void finished(const SingleFrameExportResult &result);

private:
    struct JobState
    {
        enum class FailureKind : int
        {
            None = 0,
            BadAlloc = 1,
            StdException = 2,
            Unknown = 3,
        };

        std::mutex mutex;
        std::condition_variable cv;
        std::atomic<bool> done{false};
        std::atomic<FailureKind> failureKind{FailureKind::None};
        char errorText[256] = {};
        SingleFrameExportResult result;
    };

    void pollCompletion()
    {
        if (!m_activeJob || !m_activeJob->done.load(std::memory_order_acquire)) {
            return;
        }
        m_pollTimer.stop();
        auto job = std::move(m_activeJob);
        m_running = false;
        SingleFrameExportResult out;
        try {
            std::lock_guard<std::mutex> lock(job->mutex);
            out = std::move(job->result);
            const auto kind = job->failureKind.load(std::memory_order_relaxed);
            if (kind == JobState::FailureKind::BadAlloc) {
                out.ok = false;
                out.isWarning = false;
                out.title = QCoreApplication::translate("SingleFrameExportRunner", "MLV App - Export error");
                out.message = QCoreApplication::translate("SingleFrameExportRunner", "Export failed: out of memory.");
            } else if (kind == JobState::FailureKind::StdException) {
                out.ok = false;
                out.isWarning = false;
                out.title = QCoreApplication::translate("SingleFrameExportRunner", "MLV App - Export error");
                out.message = QCoreApplication::translate("SingleFrameExportRunner", "Export failed: %1")
                                  .arg(QString::fromLocal8Bit(job->errorText));
            } else if (kind == JobState::FailureKind::Unknown) {
                out.ok = false;
                out.isWarning = false;
                out.title = QCoreApplication::translate("SingleFrameExportRunner", "MLV App - Export error");
                out.message = QCoreApplication::translate("SingleFrameExportRunner", "Export failed due to an unexpected error.");
            }
        } catch (...) {
            out.ok = false;
            out.isWarning = false;
        }
        emit finished(out);
    }

    // Single persistent worker std::thread shared across all SingleFrameExportRunner
    // instances so per-thread decoder TLS scratch buffers (e.g. direct8 buffers in
    // src/mlv/video_mlv.c) are reused across exports rather than stranded per dialog.
    // Using std::thread avoids Qt's Windows CREATE_SUSPENDED + unchecked ResumeThread path:
    // either the OS spawns a runnable thread or construction throws cleanly.
    struct SharedWorker
    {
        std::mutex mutex;
        std::condition_variable cv;
        std::deque<std::function<void()>> queue;
        std::thread thread;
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
            try {
                if (!thread.joinable()) {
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
                    queue.push_back(std::move(task));
                    try {
                        thread = std::thread([this]() { runLoop(); });
                    } catch (...) {
                        queue.pop_back();
                        return false;
                    }
                } else {
                    queue.push_back(std::move(task));
                }
            } catch (...) {
                return false;
            }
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
            std::thread toJoin;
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
                if (thread.joinable()) {
                    toJoin = std::move(thread);
                }
                cv.notify_all();
            }
            if (unregisterPostRoutine) {
                qRemovePostRoutine(&SharedWorker::onPostRoutine);
            }
            if (connToDisconnect) {
                QObject::disconnect(connToDisconnect);
            }
            if (toJoin.joinable()) {
                toJoin.join();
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

    QTimer m_pollTimer;
    bool m_running = false;
    std::shared_ptr<JobState> m_activeJob;
};

#endif // SINGLEFRAMEEXPORTRUNNER_H
