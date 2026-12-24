#ifndef DYNAMIC_LOOK_ASSIST_SAMPLER_H
#define DYNAMIC_LOOK_ASSIST_SAMPLER_H

/* LOOK-ASSIST-DYNAMIC-1: reusable background worker for Dynamic / Time-Keyframed
 * Look Assist sampling. Opens a private MLV_OPEN_FULL handle (with caching disabled
 * beforehand so all clip frames are accessible without spawning cache threads or
 * writing .MAPP files) and a private processingObject_t (freed via processingFreeClone
 * so transfer-function allocations never leak) so live GUI playback and rendering are
 * never blocked or mutated. Uses shared monotonic generation + stopped flags checked
 * both before QMetaObject::invokeMethod and inside the queued lambda, explicit
 * stopAndJoin() shutdown, and QObject::destroyed cancellation so callbacks queued
 * before stop/cancel or receiver teardown become guaranteed no-ops. */

#include "../../src/batch/LookAssistAnalysis.h"
#include "../../src/batch/ReceiptApplier.h"
#include "../../src/batch/ReceiptGradeMapping.h"
#include "../../src/mlv_include.h"
#include "LookAssistLifecyclePolicy.h"
#include "ReceiptSettings.h"
#include "VisualCaptureSourceGuard.h"

#include <QFileInfo>
#include <QMetaObject>
#include <QObject>
#include <QPointer>
#include <QString>
#include <QThread>
#include <chrono>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>

class DynamicLookAssistSampler
{
public:
    struct Job
    {
        uint64_t generation = 0;
        QString clipPath;
        ReceiptSettings receipt;
        const void *receiptIdentity = nullptr;
        int cutIn0 = 0;
        int cutOut0 = 0;
        lookassist::LookAssistKeyframe anchorKeyframe;
        lookassist::LookAssistWhiteBalanceBounds wbBounds;
        lookassist::LookAssistDynamicConfig config;
        int downscaleFactor = 8;
        QByteArray expectedSourceStamp;
        bool requireSourceIdentity = false;
        std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::time_point::max();
    };

    struct Result
    {
        uint64_t generation = 0;
        const void *receiptIdentity = nullptr;
        bool success = false;
        bool cancelled = false;
        bool allSamplesMeasured = false;
        bool sourceIdentityMatched = false;
        lookassist::LookAssistKeyframeCurve curve;
    };

    using CompletionCallback = std::function<void( const Result & )>;
    using ProgressCallback = std::function<void( int completed, int total )>;

    DynamicLookAssistSampler()
        : m_generation( std::make_shared<std::atomic<uint64_t>>( 0 ) )
        , m_inFlightGeneration( std::make_shared<std::atomic<uint64_t>>( 0 ) )
        , m_stopped( std::make_shared<std::atomic<bool>>( false ) )
        , m_deliveryMutex( std::make_shared<std::mutex>() )
    {
    }

    ~DynamicLookAssistSampler()
    {
        stopAndJoin();
    }

    DynamicLookAssistSampler( const DynamicLookAssistSampler & ) = delete;
    DynamicLookAssistSampler &operator=( const DynamicLookAssistSampler & ) = delete;

    uint64_t generation() const
    {
        return m_generation->load( std::memory_order_acquire );
    }

    bool isSamplingInFlight() const
    {
        const uint64_t inFlight = m_inFlightGeneration->load( std::memory_order_acquire );
        return inFlight != 0 && inFlight == m_generation->load( std::memory_order_acquire );
    }

    uint64_t cancel()
    {
        m_inFlightGeneration->store( 0, std::memory_order_release );
        return m_generation->fetch_add( 1, std::memory_order_acq_rel ) + 1;
    }

    /* Stops the worker thread cleanly, cancels any in-flight sampling and any
     * already-queued event-loop callbacks, blocks further deliveries, and joins
     * the worker thread. Idempotent. */
    void stopAndJoin()
    {
        m_stopped->store( true, std::memory_order_release );
        cancel();
        {
            std::lock_guard<std::mutex> deliveryLock( *m_deliveryMutex );
            m_acceptingDeliveries = false;
            if( m_receiverDestroyedConn )
            {
                QObject::disconnect( m_receiverDestroyedConn );
                m_receiverDestroyedConn = QMetaObject::Connection();
            }
        }
        {
            std::lock_guard<std::mutex> lock( m_mutex );
            m_stop = true;
            m_hasPending = false;
            m_pending = PendingTask{};
        }
        m_cv.notify_all();
        if( m_thread.joinable() )
        {
            m_thread.join();
        }
    }

    /* Waits until no task is pending or executing (or until timeoutMs elapses). */
    bool waitForIdle( int timeoutMs )
    {
        std::unique_lock<std::mutex> lock( m_mutex );
        return m_idleCv.wait_for(
            lock,
            std::chrono::milliseconds( std::max( 0, timeoutMs ) ),
            [this]() { return !m_hasPending && !m_busy; } );
    }

    uint64_t start( Job job, QObject *receiver, CompletionCallback onComplete, ProgressCallback onProgress = nullptr )
    {
        std::shared_ptr<std::atomic<bool>> receiverAlive =
            std::make_shared<std::atomic<bool>>( receiver != nullptr );

        uint64_t gen = 0;
        {
            std::lock_guard<std::mutex> deliveryLock( *m_deliveryMutex );
            gen = cancel();
            job.generation = gen;
            if( !m_acceptingDeliveries || m_stopped->load( std::memory_order_acquire ) )
            {
                return gen;
            }
            if( m_receiverDestroyedConn )
            {
                QObject::disconnect( m_receiverDestroyedConn );
                m_receiverDestroyedConn = QMetaObject::Connection();
            }
            if( receiver )
            {
                auto genPtr = m_generation;
                auto inFlightGenPtr = m_inFlightGeneration;
                auto deliveryMutexPtr = m_deliveryMutex;
                const uint64_t expectedGen = gen;
                m_receiverDestroyedConn = QObject::connect(
                    receiver,
                    &QObject::destroyed,
                    receiver,
                    [deliveryMutexPtr, genPtr, inFlightGenPtr, receiverAlive, expectedGen]()
                    {
                        std::lock_guard<std::mutex> lock( *deliveryMutexPtr );
                        receiverAlive->store( false, std::memory_order_release );
                        uint64_t curInFlight = expectedGen;
                        inFlightGenPtr->compare_exchange_strong(
                            curInFlight, 0, std::memory_order_acq_rel );
                        uint64_t cur = expectedGen;
                        genPtr->compare_exchange_strong(
                            cur, expectedGen + 1, std::memory_order_acq_rel );
                    },
                    Qt::DirectConnection );
            }
        }

        {
            std::lock_guard<std::mutex> lock( m_mutex );
            if( m_stop )
            {
                return gen;
            }
            if( !m_thread.joinable() )
            {
                m_thread = std::thread( [this]() { runLoop(); } );
            }
            m_pending = PendingTask{
                std::move( job ),
                receiver,
                QPointer<QObject>( receiver ),
                std::move( receiverAlive ),
                std::move( onComplete ),
                std::move( onProgress )
            };
            m_hasPending = true;
            m_inFlightGeneration->store( gen, std::memory_order_release );
        }
        m_cv.notify_one();
        return gen;
    }

    /* Opens a private full-frame-indexed clip handle with caching disabled beforehand
     * so all frames (0 .. totalFrames-1) of MLV, MCRAW, and DNG folders are readable
     * without spawning background cache threads or writing .MAPP files. */
    static mlvObject_t *openPrivateClipForSampling( const QString &clipPath )
    {
        if( clipPath.isEmpty() ) return nullptr;
        mlvObject_t *obj = initMlvObject();
        if( !obj ) return nullptr;
        disableMlvCaching( obj );
        setMlvCpuCores( obj, 1 );

        int mlvErr = MLV_ERR_NONE;
        char mlvErrMsg[256] = { 0 };
#ifdef Q_OS_UNIX
        QByteArray pathBytes = clipPath.toUtf8();
#else
        QByteArray pathBytes = clipPath.toLatin1();
#endif
        if( QFileInfo( clipPath ).isDir() )
        {
            mlvErr = openDngFolderClip( obj, pathBytes.data(), MLV_OPEN_FULL, mlvErrMsg );
        }
        else if( clipPath.endsWith( QStringLiteral(".mcraw"), Qt::CaseInsensitive ) )
        {
            mlvErr = openMcrawClip( obj, pathBytes.data(), MLV_OPEN_FULL, mlvErrMsg );
        }
        else
        {
            mlvErr = openMlvClip( obj, pathBytes.data(), MLV_OPEN_FULL, mlvErrMsg );
        }
        if( mlvErr || getMlvFrames( obj ) <= 0 )
        {
            freeMlvObject( obj );
            return nullptr;
        }
        return obj;
    }

private:
    struct PendingTask
    {
        Job job;
        QObject *rawReceiver = nullptr;
        QPointer<QObject> receiverGuard;
        std::shared_ptr<std::atomic<bool>> receiverAlive;
        CompletionCallback onComplete;
        ProgressCallback onProgress;
    };

    void executeTask( const PendingTask &task )
    {
        auto isCancelled = [this, &task]() -> bool
        {
            return m_stopped->load( std::memory_order_acquire )
                || std::chrono::steady_clock::now() >= task.job.deadline
                || m_generation->load( std::memory_order_acquire ) != task.job.generation
                || ( task.rawReceiver && task.receiverAlive
                     && !task.receiverAlive->load( std::memory_order_acquire ) );
        };

        Result result;
        result.generation = task.job.generation;
        result.receiptIdentity = task.job.receiptIdentity;
        // Expiry is a terminal delivery for the current visit. Ordinary
        // generation cancellation, teardown and receiver loss remain silent.
        const auto reportExpiry = [&]() {
            if( std::chrono::steady_clock::now() < task.job.deadline ) return;
            result.success = false;
            result.cancelled = true;
            deliver( task, std::move( result ) );
        };

        if( isCancelled() )
        {
            reportExpiry();
            return;
        }

        const auto matchesExpectedSource = [&]( const mlvObject_t *obj ) -> bool
        {
            if( !obj || task.job.expectedSourceStamp.isEmpty() ) return false;
            const QByteArray actual = visual_capture_source_difference::SourceWriteGuard::openStamp(
                obj->file, obj->filenum );
            return look_assist_lifecycle::sampleMatchesExpectedSource( task.job.expectedSourceStamp, actual );
        };
        const bool checkSourceIdentity = task.job.requireSourceIdentity || !task.job.expectedSourceStamp.isEmpty();

        mlvObject_t *privateMlv = openPrivateClipForSampling( task.job.clipPath );
        if( !privateMlv )
        {
            deliver( task, std::move( result ) );
            return;
        }
        if( checkSourceIdentity && !matchesExpectedSource( privateMlv ) )
        {
            freeMlvObject( privateMlv );
            deliver( task, std::move( result ) );
            return;
        }

        if( isCancelled() )
        {
            freeMlvObject( privateMlv );
            reportExpiry();
            return;
        }
        processingObject_t *privateProc = initProcessingObject();
        if( !privateProc )
        {
            freeMlvObject( privateMlv );
            deliver( task, std::move( result ) );
            return;
        }

        setMlvProcessing( privateMlv, privateProc );
        disableMlvCaching( privateMlv );
        const int samplerCores = qBound( 1, QThread::idealThreadCount() / 2, 8 );
        setMlvCpuCores( privateMlv, samplerCores );

        ReceiptSettings receiptCopy = task.job.receipt;
        ReceiptApplier::applyToMlv( &receiptCopy, privateMlv, privateProc );
        ReceiptApplier::applyLookAssistGradeToProcessing( &receiptCopy, privateProc );
        processingSetExposureStops( privateProc, receipt_grade::exposureStops( task.job.anchorKeyframe.exposure ) );
        processingSetWhiteBalance( privateProc,
                                   task.job.anchorKeyframe.temperature,
                                   receipt_grade::tint( task.job.anchorKeyframe.tint ) );

        if( !isCancelled() )
        {
            auto forwardProgress = [&]( int completed, int total )
            {
                if( !task.onProgress || !task.rawReceiver || !task.receiverAlive ) return;
                if( m_stopped->load( std::memory_order_acquire ) || isCancelled() ) return;
                QPointer<QObject> guard = task.receiverGuard;
                auto genPtr = m_generation;
                auto stoppedPtr = m_stopped;
                auto alivePtr = task.receiverAlive;
                const uint64_t expectedGen = task.job.generation;
                ProgressCallback progCb = task.onProgress;
                QMetaObject::invokeMethod(
                    task.rawReceiver,
                    [guard, genPtr, stoppedPtr, alivePtr, expectedGen, progCb, completed, total]()
                    {
                        if( guard.isNull() || !alivePtr->load( std::memory_order_acquire ) ) return;
                        if( stoppedPtr->load( std::memory_order_acquire ) ) return;
                        if( genPtr->load( std::memory_order_acquire ) != expectedGen ) return;
                        progCb( completed, total );
                    },
                    Qt::QueuedConnection );
            };
            lookassist::LookAssistKeyframeCurve curve;
            const int parallelWorkerCount = qBound( 1, QThread::idealThreadCount() / 4, 4 );
            std::vector<mlvObject_t *> extraMlvObjects;
            bool sourceMatched = !checkSourceIdentity || matchesExpectedSource( privateMlv );
            for( int w = 1; w < parallelWorkerCount && sourceMatched && !isCancelled(); ++w )
            {
                if( mlvObject_t *extra = openPrivateClipForSampling( task.job.clipPath ) )
                {
                    if( checkSourceIdentity && !matchesExpectedSource( extra ) )
                    {
                        freeMlvObject( extra );
                        sourceMatched = false;
                        break;
                    }
                    setMlvCpuCores( extra, qMax( 1, samplerCores / parallelWorkerCount ) );
                    extraMlvObjects.push_back( extra );
                }
            }
            const bool ok = sourceMatched && !isCancelled() && ReceiptApplier::sampleDynamicLookAssistCurve(
                privateMlv,
                privateProc,
                task.job.cutIn0,
                task.job.cutOut0,
                task.job.anchorKeyframe,
                task.job.wbBounds,
                task.job.downscaleFactor,
                samplerCores,
                task.job.config,
                &curve,
                isCancelled,
                forwardProgress,
                extraMlvObjects,
                &result.allSamplesMeasured );
            if( ok && checkSourceIdentity )
            {
                sourceMatched = matchesExpectedSource( privateMlv );
                for( const mlvObject_t *extra : extraMlvObjects )
                {
                    if( !sourceMatched ) break;
                    sourceMatched = matchesExpectedSource( extra );
                }
            }
            for( mlvObject_t *extra : extraMlvObjects )
            {
                freeMlvObject( extra );
            }
            if( isCancelled() )
            {
                result.cancelled = true;
            }
            else if( !sourceMatched )
            {
                result.allSamplesMeasured = false;
                result.sourceIdentityMatched = false;
            }
            else if( ok && !curve.isEmpty() )
            {
                result.success = true;
                result.sourceIdentityMatched = checkSourceIdentity;
                result.curve = std::move( curve );
            }
        }
        else
        {
            result.cancelled = true;
        }

        freeMlvObject( privateMlv );
        /* Use processingFreeClone to ensure transfer-function strings and compiled
         * expressions are released cleanly along with the processor buffers. */
        processingFreeClone( privateProc );

        if( !result.cancelled && !isCancelled() )
        {
            deliver( task, std::move( result ) );
        }
        else reportExpiry();
    }

    void deliver( const PendingTask &task, Result result )
    {
        if( !task.onComplete ) return;
        std::unique_lock<std::mutex> deliveryLock( *m_deliveryMutex );
        if( !m_acceptingDeliveries || m_stopped->load( std::memory_order_acquire ) ) return;
        if( m_generation->load( std::memory_order_acquire ) != task.job.generation ) return;

        if( !task.rawReceiver )
        {
            /* Release *m_deliveryMutex before invoking a direct null-receiver
             * callback so callbacks that call start()/cancel() cannot deadlock. */
            uint64_t curInFlight = task.job.generation;
            m_inFlightGeneration->compare_exchange_strong(
                curInFlight, 0, std::memory_order_acq_rel );
            CompletionCallback cb = task.onComplete;
            deliveryLock.unlock();
            cb( result );
            return;
        }
        if( task.receiverAlive && !task.receiverAlive->load( std::memory_order_acquire ) )
        {
            uint64_t curInFlight = task.job.generation;
            m_inFlightGeneration->compare_exchange_strong(
                curInFlight, 0, std::memory_order_acq_rel );
            return;
        }

        /* Hold *m_deliveryMutex across both checking receiverAlive and posting via
         * Qt::QueuedConnection (which only posts an event and never invokes
         * synchronously, so no deadlock is possible). QObject::destroyed runs with
         * Qt::DirectConnection and acquires *m_deliveryMutex before ~QObject finishes,
         * preventing receiver teardown from racing invokeMethod submission. Capture
         * ONLY value/shared_ptr handles (never `this`) so even a callback already
         * queued before stopAndJoin() / cancel() / sampler destruction is a no-op. */
        QPointer<QObject> guard = task.receiverGuard;
        auto genPtr = m_generation;
        auto inFlightGenPtr = m_inFlightGeneration;
        auto stoppedPtr = m_stopped;
        auto alivePtr = task.receiverAlive;
        const uint64_t expectedGen = task.job.generation;
        CompletionCallback cb = task.onComplete;
        QMetaObject::invokeMethod(
            task.rawReceiver,
            [guard, genPtr, inFlightGenPtr, stoppedPtr, alivePtr, expectedGen, cb = std::move( cb ), res = std::move( result )]()
            {
                uint64_t curInFlight = expectedGen;
                inFlightGenPtr->compare_exchange_strong(
                    curInFlight, 0, std::memory_order_acq_rel );
                if( !guard ) return;
                if( alivePtr && !alivePtr->load( std::memory_order_acquire ) ) return;
                if( stoppedPtr->load( std::memory_order_acquire ) ) return;
                if( genPtr->load( std::memory_order_acquire ) != expectedGen ) return;
                cb( res );
            },
            Qt::QueuedConnection );
    }

    void runLoop()
    {
        std::unique_lock<std::mutex> lock( m_mutex );
        for( ;; )
        {
            m_cv.wait( lock, [this]() { return m_stop || m_hasPending; } );
            if( m_stop )
            {
                m_busy = false;
                m_idleCv.notify_all();
                return;
            }
            PendingTask task = std::move( m_pending );
            m_pending = PendingTask{};
            m_hasPending = false;
            m_busy = true;
            lock.unlock();
            executeTask( task );
            lock.lock();
            m_busy = false;
            if( !m_hasPending )
            {
                m_idleCv.notify_all();
            }
        }
    }

    std::shared_ptr<std::atomic<uint64_t>> m_generation;
    std::shared_ptr<std::atomic<uint64_t>> m_inFlightGeneration;
    std::shared_ptr<std::atomic<bool>> m_stopped;
    std::shared_ptr<std::mutex> m_deliveryMutex;
    bool m_acceptingDeliveries = true;
    QMetaObject::Connection m_receiverDestroyedConn;
    std::mutex m_mutex;
    std::condition_variable m_cv;
    std::condition_variable m_idleCv;
    PendingTask m_pending;
    bool m_hasPending = false;
    bool m_busy = false;
    bool m_stop = false;
    std::thread m_thread;
};

#endif // DYNAMIC_LOOK_ASSIST_SAMPLER_H
