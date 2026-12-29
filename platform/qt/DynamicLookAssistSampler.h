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
 * before stop/cancel or receiver teardown become guaranteed no-ops.
 *
 * PLAYBACK-CUDA-BLUR-UPLOAD-STALL-CODE-1: start() can be given an isolated sampler (a child process, see
 * DynamicLookAssistProcess.h) that is asked first, on this worker thread. When it gives a reason instead of a curve, the
 * sampling above runs here, once. */

#include "../../src/batch/LookAssistAnalysis.h"
#include "../../src/batch/ReceiptApplier.h"
#include "../../src/batch/ReceiptGradeMapping.h"
#include "../../src/mlv_include.h"
#include "LookAssistLifecyclePolicy.h"
#include "ReceiptSettings.h"
#include "VisualCaptureSourceGuard.h"

#include <QCryptographicHash>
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
#include <vector>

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
        QByteArray expectedDarkFrame;
        bool requireDarkFrame = false;
        bool requireSourceIdentity = false;
        std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::time_point::max();
        // Private clips metered in parallel. Part of the job, so that a child process uses the player's count.
        int workerCount = qBound( 1, QThread::idealThreadCount() / 4, 4 );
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
        int openedSamplerClips = 0;                         // private clips this process opened; 0 when a child sampled
        QByteArray clipIndex;                               // clipIndex() of all those private clips; empty when they differ or lack a part of the grade
        bool sampledInChild = false;
        QString fallback = QStringLiteral( "none" );        // why the isolated sampler gave no curve
        qint64 elapsedMs = 0;                               // from the start of the task to the end of its sampling (not to the callback)

        // The fields of the look_assist.dynamic.sampler record. The digest is of the sampler's curve, before manual trims.
        QString recordFields() const
        {
            return QStringLiteral( "mode=%1 fallback=%2 elapsed_ms=%3 curve_sha256=%4" )
                .arg( sampledInChild ? QStringLiteral( "child" ) : QStringLiteral( "inprocess" ), fallback )
                .arg( elapsedMs )
                .arg( curve.isEmpty() ? QStringLiteral( "none" )
                    : QString::fromLatin1( QCryptographicHash::hash(
                          curve.serialize().toUtf8(), QCryptographicHash::Sha256 ).toHex() ) );
        }
    };

    using CompletionCallback = std::function<void( const Result & )>;
    using ProgressCallback = std::function<void( int completed, int total )>;

    // What an isolated sampler returns: a curve, or the reason there is none. Neither: it was cancelled.
    struct IsolatedOutcome
    {
        lookassist::LookAssistKeyframeCurve curve;
        QString fallback;
        bool allSamplesMeasured = false;
    };
    /* Called on the worker thread, which it may block. It must return soon after the cancellation query turns true, and may
     * keep neither callback. */
    using IsolatedSampler = std::function<IsolatedOutcome(
        const Job &, const std::function<bool()> &cancelled, const ProgressCallback & )>;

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

    /* Counts the starts and the ends of the worker's tasks: odd while it works on one, a cancelled one included, and even
     * before a queued task starts and while a finished result waits in the event queue. */
    uint64_t activity() const
    {
        return m_activity.load();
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
        if( m_thread )
        {
            m_thread->wait();
            m_thread.reset();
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

    uint64_t start( Job job, QObject *receiver, CompletionCallback onComplete, ProgressCallback onProgress = nullptr,
                    IsolatedSampler isolated = nullptr )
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
            if( !m_thread )
            {
                // A Qt thread: the isolated sampler drives a QProcess on it.
                m_thread.reset( QThread::create( [this]() { runLoop(); } ) );
                m_thread->start();
            }
            m_pending = PendingTask{
                std::move( job ),
                receiver,
                QPointer<QObject>( receiver ),
                std::move( receiverAlive ),
                std::move( onComplete ),
                std::move( onProgress ),
                std::move( isolated ),
                std::chrono::steady_clock::time_point()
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

    /* What an open clip was read as: which frame is at which place in which segment, and the headers its picture depends on. Two
     * opens with the same value decode the same frames, wherever each took its index from (the blocks or the .MAPP) and however
     * many segments it found. The levels are those of the open: a receipt changes the ones in RAWI. For a clip that has its
     * processing object. */
    static QByteArray clipIndex( const mlvObject_t *clip )
    {
        QCryptographicHash hash( QCryptographicHash::Sha256 );
        const auto add = [&hash]( const auto &value )
        {
            hash.addData( QByteArray::fromRawData( reinterpret_cast<const char *>( &value ), int( sizeof( value ) ) ) );
        };
        mlv_rawi_hdr_t rawi = clip->RAWI;
        rawi.raw_info.black_level = clip->original_black_level;
        rawi.raw_info.white_level = clip->original_white_level;
        add( rawi );
        add( clip->MLVI );
        add( clip->RAWC );
        add( clip->IDNT );
        add( clip->EXPO );
        add( clip->WBAL );
        add( clip->DISO );
        add( clip->DARK );
        add( clip->dark_frame_offset );
        add( clip->linearise_lut != nullptr );
        if( clip->linearise_lut )   // always allocated whole
            hash.addData( QByteArray::fromRawData( reinterpret_cast<const char *>( clip->linearise_lut ),
                                                   int( MLV_LINEARISE_LUT_ENTRIES * sizeof( *clip->linearise_lut ) ) ) );
        add( clip->filenum );
        add( clip->frames );
        for( uint32_t f = 0; clip->video_index && f < clip->frames; ++f )
        {
            const frame_index_t &frame = clip->video_index[f];   // field by field: the struct has padding
            add( frame.chunk_num );
            add( frame.frame_number );
            add( frame.frame_size );
            add( frame.frame_offset );
            add( frame.frame_time );
            add( frame.block_offset );
        }
        return hash.result().toHex();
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
        IsolatedSampler isolated;
        std::chrono::steady_clock::time_point startedAt;
    };

    /* A private clip ready to be metered. The receipt sets raw corrections on the clip itself and levels on its processing
     * object, so every worker's clip gets both; without them it would meter another picture than the first clip does.
     * graded: whether the whole grade is on it. A malformed curve is laid on none, and memory can run out for one of them. */
    static mlvObject_t *openGradedClip( const Job &job, int cores, bool *graded,
                                        const std::function<bool()> &cancelled )
    {
        if( cancelled() ) return nullptr;
        const ReceiptApplier::AnalysisIoScope io( cancelled );
        mlvObject_t *clip = openPrivateClipForSampling( job.clipPath );
        processingObject_t *proc = clip ? initProcessingObject() : nullptr;
        if( !proc )
        {
            if( clip ) freeMlvObject( clip );
            return nullptr;
        }
        setMlvProcessing( clip, proc );
        disableMlvCaching( clip );
        setMlvCpuCores( clip, cores );

        ReceiptSettings receiptCopy = job.receipt;
        ReceiptApplier::applyToMlv( &receiptCopy, clip, proc, nullptr, cancelled );
        if( cancelled() )
        {
            closeGradedClip( clip );
            return nullptr;
        }
        *graded = ReceiptApplier::applyLookAssistGradeToProcessing( &receiptCopy, proc );
        processingSetExposureStops( proc, receipt_grade::exposureStops( job.anchorKeyframe.exposure ) );
        processingSetWhiteBalance( proc, job.anchorKeyframe.temperature, receipt_grade::tint( job.anchorKeyframe.tint ) );
        return clip;
    }

    static void closeGradedClip( mlvObject_t *clip )
    {
        processingObject_t *privateProc = clip->processing;
        freeMlvObject( clip );
        /* Use processingFreeClone to ensure transfer-function strings and compiled
         * expressions are released cleanly along with the processor buffers. */
        processingFreeClone( privateProc );
    }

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

        if( task.job.requireDarkFrame && task.job.expectedDarkFrame.isEmpty() )
        {
            deliver( task, std::move( result ) );
            return;
        }
        if( task.isolated && !task.job.requireDarkFrame )
        {
            IsolatedOutcome outcome = task.isolated( task.job, isCancelled, forwardProgress );
            if( isCancelled() )
            {
                reportExpiry();
                return;
            }
            if( !outcome.curve.isEmpty() )
            {
                result.success = true;
                result.sampledInChild = true;
                result.sourceIdentityMatched = !task.job.expectedSourceStamp.isEmpty();
                result.allSamplesMeasured = outcome.allSamplesMeasured;
                result.curve = std::move( outcome.curve );
                deliver( task, std::move( result ) );
                return;
            }
            result.fallback = outcome.fallback.isEmpty() ? QStringLiteral( "no_curve" ) : outcome.fallback;
        }

        const auto matchesExpectedSource = [&]( const mlvObject_t *obj ) -> bool
        {
            if( !obj || task.job.expectedSourceStamp.isEmpty() ) return false;
            const QByteArray actual = visual_capture_source_difference::SourceWriteGuard::openStamp(
                obj->file, obj->filenum );
            return look_assist_lifecycle::sampleMatchesExpectedSource( task.job.expectedSourceStamp, actual );
        };
        const bool checkSourceIdentity = task.job.requireSourceIdentity || !task.job.expectedSourceStamp.isEmpty();

        const int samplerCores = qBound( 1, QThread::idealThreadCount() / 2, 8 );
        bool graded = false;
        mlvObject_t *privateMlv = openGradedClip( task.job, samplerCores, &graded, isCancelled );
        if( !privateMlv )
        {
            deliver( task, std::move( result ) );
            return;
        }
        if( checkSourceIdentity && !matchesExpectedSource( privateMlv ) )
        {
            closeGradedClip( privateMlv );
            deliver( task, std::move( result ) );
            return;
        }
        if( !isCancelled() )
        {
            lookassist::LookAssistKeyframeCurve curve;
            // External dark frames load lazily. An idle worker has no pixels
            // to verify, so keep the calibrated cut on one checked decoder.
            const int parallelWorkerCount = task.job.requireDarkFrame ? 1 : qBound( 1, task.job.workerCount, 4 );
            std::vector<mlvObject_t *> extraMlvObjects;
            bool sourceMatched = !checkSourceIdentity || matchesExpectedSource( privateMlv );
            for( int w = 1; w < parallelWorkerCount && sourceMatched && !isCancelled(); ++w )
            {
                bool sameGrade = false;
                mlvObject_t *extra = openGradedClip( task.job, qMax( 1, samplerCores / parallelWorkerCount ), &sameGrade, isCancelled );
                if( extra && sameGrade == graded )
                {
                    if( checkSourceIdentity && !matchesExpectedSource( extra ) )
                    {
                        closeGradedClip( extra );
                        sourceMatched = false;
                        break;
                    }
                    extraMlvObjects.push_back( extra );
                }
                else if( extra )
                {
                    closeGradedClip( extra );   // it would meter another picture than the first clip
                }
            }
            result.openedSamplerClips = 1 + static_cast<int>( extraMlvObjects.size() );
            if( graded ) result.clipIndex = clipIndex( privateMlv );
            for( const mlvObject_t *extra : extraMlvObjects )
                if( clipIndex( extra ) != result.clipIndex ) result.clipIndex.clear();
            const bool ok = sourceMatched && !isCancelled() && ReceiptApplier::sampleDynamicLookAssistCurve(
                privateMlv,
                privateMlv->processing,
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
            // Only a successful decode can prove which calibration was used.
            if( ok && task.job.requireDarkFrame )
                sourceMatched = extraMlvObjects.empty()
                    && task.job.expectedDarkFrame == ReceiptApplier::loadedDarkFrameDigest( privateMlv );
            if( ok && sourceMatched && checkSourceIdentity )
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
                closeGradedClip( extra );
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

        closeGradedClip( privateMlv );

        if( !result.cancelled && !isCancelled() )
        {
            deliver( task, std::move( result ) );
        }
        else reportExpiry();
    }

    void deliver( const PendingTask &task, Result result )
    {
        if( !task.onComplete ) return;
        result.elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - task.startedAt ).count();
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
            task.startedAt = std::chrono::steady_clock::now();
            ++m_activity;
            executeTask( task );
            ++m_activity;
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
    std::atomic<uint64_t> m_activity{ 0 };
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
    std::unique_ptr<QThread> m_thread;
};

#endif // DYNAMIC_LOOK_ASSIST_SAMPLER_H
