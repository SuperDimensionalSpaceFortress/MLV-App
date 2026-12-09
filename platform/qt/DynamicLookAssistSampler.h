#ifndef DYNAMIC_LOOK_ASSIST_SAMPLER_H
#define DYNAMIC_LOOK_ASSIST_SAMPLER_H

/* LOOK-ASSIST-DYNAMIC-1: single reusable background worker for Dynamic / Time-Keyframed
 * Look Assist sampling. Opens a private MLV_OPEN_PREVIEW handle and private processing
 * object so live GUI playback/rendering is never blocked or mutated, with monotonic
 * generation cancellation so clip switches, toggles, or closes abort cleanly. */

#include "../../src/batch/LookAssistAnalysis.h"
#include "../../src/batch/ReceiptApplier.h"
#include "../../src/batch/ReceiptGradeMapping.h"
#include "../../src/mlv_include.h"
#include "ReceiptSettings.h"

#include <QFileInfo>
#include <QMetaObject>
#include <QObject>
#include <QPointer>
#include <QString>

#include <atomic>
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
    };

    struct Result
    {
        uint64_t generation = 0;
        const void *receiptIdentity = nullptr;
        bool success = false;
        bool cancelled = false;
        lookassist::LookAssistKeyframeCurve curve;
    };

    using CompletionCallback = std::function<void( const Result & )>;

    DynamicLookAssistSampler()
        : m_shared( std::make_shared<SharedState>() )
    {
    }

    ~DynamicLookAssistSampler()
    {
        cancel();
    }

    DynamicLookAssistSampler( const DynamicLookAssistSampler & ) = delete;
    DynamicLookAssistSampler &operator=( const DynamicLookAssistSampler & ) = delete;

    uint64_t generation() const
    {
        return m_shared->generation.load( std::memory_order_acquire );
    }

    uint64_t cancel()
    {
        return m_shared->generation.fetch_add( 1, std::memory_order_acq_rel ) + 1;
    }

    uint64_t start( Job job, QObject *receiver, CompletionCallback onComplete )
    {
        const uint64_t gen = cancel();
        job.generation = gen;

        Worker::instance().enqueue( PendingTask{
            m_shared,
            std::move( job ),
            QPointer<QObject>( receiver ),
            std::move( onComplete )
        } );
        return gen;
    }

private:
    struct SharedState
    {
        std::atomic<uint64_t> generation{ 0 };
    };

    struct PendingTask
    {
        std::shared_ptr<SharedState> state;
        Job job;
        QPointer<QObject> receiver;
        CompletionCallback onComplete;
    };

    /* Process-wide single reusable worker thread (mirrors look_assist_pump::AnalysisWorker:
     * avoids thread/libgomp team churn and MinGW TLS exit-order destruction hazards). */
    class Worker
    {
    public:
        static Worker &instance()
        {
            static Worker *const s_worker = new Worker();
            return *s_worker;
        }

        void enqueue( PendingTask task )
        {
            {
                std::lock_guard<std::mutex> lock( m_mutex );
                m_pending = std::move( task );
                m_hasPending = true;
            }
            m_cv.notify_one();
        }

    private:
        Worker()
            : m_thread( [this]() { runLoop(); } )
        {
        }

        static mlvObject_t *openPrivatePreviewClip( const QString &clipPath )
        {
            if( clipPath.isEmpty() ) return nullptr;
            int mlvErr = MLV_ERR_NONE;
            char mlvErrMsg[256] = { 0 };
            mlvObject_t *obj = nullptr;
#ifdef Q_OS_UNIX
            QByteArray pathBytes = clipPath.toUtf8();
#else
            QByteArray pathBytes = clipPath.toLatin1();
#endif
            if( QFileInfo( clipPath ).isDir() )
            {
                obj = initMlvObjectWithDngFolder( pathBytes.data(), MLV_OPEN_PREVIEW, &mlvErr, mlvErrMsg );
            }
            else if( clipPath.endsWith( QStringLiteral(".mcraw"), Qt::CaseInsensitive ) )
            {
                obj = initMlvObjectWithMcrawClip( pathBytes.data(), MLV_OPEN_PREVIEW, &mlvErr, mlvErrMsg );
            }
            else
            {
                obj = initMlvObjectWithClip( pathBytes.data(), MLV_OPEN_PREVIEW, &mlvErr, mlvErrMsg );
            }
            if( mlvErr || !obj )
            {
                if( obj ) freeMlvObject( obj );
                return nullptr;
            }
            return obj;
        }

        void executeTask( const PendingTask &task )
        {
            auto isCancelled = [&task]() -> bool
            {
                return !task.state
                    || task.state->generation.load( std::memory_order_acquire ) != task.job.generation;
            };

            Result result;
            result.generation = task.job.generation;
            result.receiptIdentity = task.job.receiptIdentity;

            if( isCancelled() )
            {
                result.cancelled = true;
                return;
            }

            mlvObject_t *privateMlv = openPrivatePreviewClip( task.job.clipPath );
            if( !privateMlv )
            {
                deliver( task, std::move( result ) );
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
            setMlvCpuCores( privateMlv, 1 );

            ReceiptSettings receiptCopy = task.job.receipt;
            ReceiptApplier::applyToMlv( &receiptCopy, privateMlv, privateProc );
            ReceiptApplier::applyLookAssistGradeToProcessing( &receiptCopy, privateProc );
            processingSetExposureStops( privateProc, receipt_grade::exposureStops( task.job.anchorKeyframe.exposure ) );
            processingSetWhiteBalance( privateProc,
                                       task.job.anchorKeyframe.temperature,
                                       receipt_grade::tint( task.job.anchorKeyframe.tint ) );

            if( !isCancelled() )
            {
                lookassist::LookAssistKeyframeCurve curve;
                const bool ok = ReceiptApplier::sampleDynamicLookAssistCurve(
                    privateMlv,
                    privateProc,
                    task.job.cutIn0,
                    task.job.cutOut0,
                    task.job.anchorKeyframe,
                    task.job.wbBounds,
                    task.job.downscaleFactor,
                    1,
                    task.job.config,
                    &curve,
                    isCancelled );
                if( isCancelled() )
                {
                    result.cancelled = true;
                }
                else if( ok && !curve.isEmpty() )
                {
                    result.success = true;
                    result.curve = std::move( curve );
                }
            }
            else
            {
                result.cancelled = true;
            }

            freeMlvObject( privateMlv );
            freeProcessingObject( privateProc );

            if( !result.cancelled && !isCancelled() )
            {
                deliver( task, std::move( result ) );
            }
        }

        static void deliver( const PendingTask &task, Result result )
        {
            if( !task.receiver || !task.onComplete ) return;
            QPointer<QObject> guard = task.receiver;
            CompletionCallback cb = task.onComplete;
            QMetaObject::invokeMethod(
                task.receiver.data(),
                [guard, cb = std::move( cb ), res = std::move( result )]()
                {
                    if( guard ) cb( res );
                },
                Qt::QueuedConnection );
        }

        void runLoop()
        {
            std::unique_lock<std::mutex> lock( m_mutex );
            for( ;; )
            {
                m_cv.wait( lock, [this]() { return m_hasPending; } );
                PendingTask task = std::move( m_pending );
                m_hasPending = false;
                lock.unlock();
                executeTask( task );
                lock.lock();
            }
        }

        std::mutex m_mutex;
        std::condition_variable m_cv;
        PendingTask m_pending;
        bool m_hasPending = false;
        std::thread m_thread;
    };

    std::shared_ptr<SharedState> m_shared;
};

#endif // DYNAMIC_LOOK_ASSIST_SAMPLER_H
