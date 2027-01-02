/*!
 * \file SessionThumbnailLookAssistWorker.h
 * \brief Background worker that pre-applies Look Assist (using the clip's or default Look Assist flavor,
 *        display meter, and white-balance/tungsten solver) to newly imported session clips and refreshes
 *        their session thumbnails with proper aspect-ratio stretch.
 */

#ifndef SESSIONTHUMBNAILLOOKASSISTWORKER_H
#define SESSIONTHUMBNAILLOOKASSISTWORKER_H

#include <QByteArray>
#include <QFileInfo>
#include <QHash>
#include <QImage>
#include <QMetaObject>
#include <QObject>
#include <QPointer>
#include <QString>
#include <QThread>
#include <QVector>

#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif
#include <vector>

#include "ReceiptSettings.h"
#include "../src/batch/LookAssistAnalysis.h"
#include "../src/batch/RawAspectStretchPolicy.h"
#include "../src/batch/RawLevelsValidator.h"
#include "../src/batch/ReceiptApplier.h"
#include "../../src/batch/CdngSequenceExport.h"
#include "../src/mlv/llrawproc/llrawproc.h"
#include "../src/mlv/video_mlv.h"
#include "../src/processing/raw_processing.h"

class SessionThumbnailLookAssistWorker
{
public:
    struct Job
    {
        quintptr clipPtrKey = 0;
        uint64_t sessionGeneration = 0;
        QString clipPath;
        QString defaultFlavor;
        ReceiptSettings initialReceipt;
        bool plainLook = false;   // the icon shows initialReceipt as it is: no grade is made
        int iconFrame = -1;       // the frame of the grade that is owed its icon; -1: the job picks one
        std::shared_ptr<std::atomic<bool>> secondTryUsed;   // of the grade that is owed its icon; without it that job ends at its first failure
        rawlevels::Policy rawPolicy = rawlevels::importPolicy( true );
    };

    struct Result
    {
        quintptr clipPtrKey = 0;
        uint64_t sessionGeneration = 0;
        bool success = false;
        int analysisFrame = 0;
        double hStretch = 1.0;
        double vStretch = 1.0;
        ReceiptSettings gradedReceipt;
        QImage thumbnailImage;
    };

    using CompletionCallback = std::function<void(const Result &)>;
#ifdef MLV_THUMBNAIL_JOB_TEST
    // Console tests drive the real queue and join using a controlled decode.
    std::function<Result(const Job &, const std::function<bool()> &)> runJob;
#endif

    SessionThumbnailLookAssistWorker()
        : m_generation(std::make_shared<std::atomic<uint64_t>>(0))
        , m_stopped(std::make_shared<std::atomic<bool>>(false))
        , m_pausedAtomic(std::make_shared<std::atomic<bool>>(false))
    {
    }

    ~SessionThumbnailLookAssistWorker()
    {
        shutdown();
    }

    SessionThumbnailLookAssistWorker(const SessionThumbnailLookAssistWorker &) = delete;
    SessionThumbnailLookAssistWorker &operator=(const SessionThumbnailLookAssistWorker &) = delete;

    void setCallback(QObject *receiver, CompletionCallback onComplete)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_receiverAlive) m_receiverAlive->store(false, std::memory_order_release);
        m_rawReceiver = receiver;
        m_receiverGuard = receiver;
        m_receiverAlive = std::make_shared<std::atomic<bool>>(receiver != nullptr);
        m_onComplete = std::move(onComplete);
    }

    void enqueue(Job job)
    {
        if (job.clipPtrKey == 0 || job.clipPath.isEmpty()) return;
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_stopped->load(std::memory_order_acquire)) return;
        job.sessionGeneration = m_generation->load(std::memory_order_acquire);
        m_queue.push_back(std::move(job));
        ensureThreadsStartedLocked();
        m_cv.notify_one();
    }

    void setPaused(bool paused)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_paused = paused;
        m_pausedAtomic->store(paused, std::memory_order_release);
        if (!paused) m_cv.notify_all();
    }

    // A delivered result that its clip could not take: Look Assist was off there, or its picture could not be made. At most one per
    // clip, the newest. Only the receiver's thread uses the kept results. cancelAll() and requestStop() free them all.
    void keepForSwitch(const Result &result)
    {
        try { m_kept.insert(result.clipPtrKey, result); }
        catch (...) {}   // no memory to keep it: the icon that is there stays
    }
    void forgetKept(quintptr clipPtrKey) { m_kept.remove(clipPtrKey); }

    // The switch of that clip is on again: its kept result goes to the callback once more if it shows the wanted look, and is freed
    // if not. A callback that still cannot take it keeps it again. No job is started.
    void deliverKept(quintptr clipPtrKey, const std::function<bool(const ReceiptSettings &)> &showsWantedLook)
    {
        if (!m_kept.contains(clipPtrKey)) return;
        const Result result = m_kept.take(clipPtrKey);
        if (m_onComplete && showsWantedLook(result.gradedReceipt)) m_onComplete(result);
    }
#ifdef MLV_THUMBNAIL_JOB_TEST
    int keptCount() const { return int(m_kept.size()); }
#endif

    // sameLook: the jobs are only started again for the look they had, so a kept result is as good as before and stays.
    void cancelAll(bool sameLook = false)
    {
        if (!sameLook) m_kept.clear();
        std::lock_guard<std::mutex> lock(m_mutex);
        m_generation->fetch_add(1, std::memory_order_acq_rel);
        m_queue.clear();
        m_cv.notify_all();
    }

    void requestStop()
    {
        m_kept.clear();
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_stopped->load(std::memory_order_acquire))
        {
            m_stopped->store(true, std::memory_order_release);
            m_generation->fetch_add(1, std::memory_order_acq_rel);
            m_queue.clear();
            if (m_receiverAlive) m_receiverAlive->store(false, std::memory_order_release);
            m_cv.notify_all();
        }
#ifdef _WIN32
        // A decode already in progress cannot see the stop flag. Give our own
        // workers normal scheduling while draining it, even on a saturated CPU.
        for (auto &worker : m_workers)
            if (worker.handle) SetThreadPriority(worker.handle, THREAD_PRIORITY_NORMAL);
#endif
    }

    void shutdown()
    {
        requestStop();
        for (auto &worker : m_workers)
        {
            if (worker.thread.joinable()) worker.thread.join();
#ifdef _WIN32
            if (worker.handle) CloseHandle(worker.handle);
#endif
        }
        m_workers.clear();
    }

    static void resolveThumbnailStretchFactors(mlvObject_t *mlv,
                                               ReceiptSettings &receipt,
                                               double *outHStretch,
                                               double *outVStretch)
    {
        double h = 1.0;
        double v = 1.0;
        const float ratioVFromMlv = mlv ? getMlvAspectRatio(mlv) : 0.0f;
        const double mlvAspectRatio = (ratioVFromMlv == 0.0f) ? 1.0 : static_cast<double>(ratioVFromMlv);
        const bool neutralReceiptStretch =
            std::isfinite(receipt.stretchFactorX()) && std::isfinite(receipt.stretchFactorY())
            && std::fabs(receipt.stretchFactorX() - 1.0) <= 0.0005
            && std::fabs(receipt.stretchFactorY() - 1.0) <= 0.0005;
        const bool applyMlvAspect = (receipt.stretchFactorY() == -1.0)
            || (neutralReceiptStretch && std::fabs(mlvAspectRatio - 1.0) > 0.001);
        if (applyMlvAspect)
        {
            const RawAspectStretchSelection sel = rawAspectStretchSelectionForRatio(mlvAspectRatio);
            h = sel.valid ? sel.horizontalFactor : 1.0;
            v = sel.valid ? sel.verticalFactor : STRETCH_V_033;
        }
        else
        {
            if (std::isfinite(receipt.stretchFactorX()) && receipt.stretchFactorX() > 0.0)
                h = receipt.stretchFactorX();
            if (std::isfinite(receipt.stretchFactorY()) && receipt.stretchFactorY() > 0.0)
                v = receipt.stretchFactorY();
        }
        if (outHStretch) *outHStretch = h;
        if (outVStretch) *outVStretch = v;
    }

    static mlvObject_t *openPrivateClip(const QString &clipPath, int cpuCores)
    {
        mlvObject_t *obj = initMlvObject();
        if (!obj) return nullptr;
        disableMlvCaching(obj);
        setMlvCpuCores(obj, qMax(1, cpuCores));

        int mlvErr = MLV_ERR_NONE;
        char mlvErrMsg[256] = { 0 };
#ifdef Q_OS_UNIX
        QByteArray pathBytes = clipPath.toUtf8();
#else
        QByteArray pathBytes = clipPath.toLatin1();
#endif
        if (QFileInfo(clipPath).isDir())
        {
            mlvErr = openDngFolderClip(obj, pathBytes.data(), MLV_OPEN_FULL, mlvErrMsg);
        }
        else if (clipPath.endsWith(QStringLiteral(".mcraw"), Qt::CaseInsensitive))
        {
            mlvErr = openMcrawClip(obj, pathBytes.data(), MLV_OPEN_FULL, mlvErrMsg);
        }
        else
        {
            mlvErr = openMlvClip(obj, pathBytes.data(), MLV_OPEN_FULL, mlvErrMsg);
        }
        if (mlvErr || getMlvFrames(obj) <= 0)
        {
            freeMlvObject(obj);
            return nullptr;
        }
        return obj;
    }

    // Whether `render` read a frame. The renderer also reports success over the black picture of a frame that it could not read. The
    // raw stage counts its runs, and it runs on this thread behind every frame that was read and behind no other one.
    template <class Render> static bool readsAFrame(const Render &render)
    {
        const uint64_t before = llrpGetRunGenerationForCurrentThread();
        render();
        return llrpGetRunGenerationForCurrentThread() != before;
    }

private:
    static constexpr int kWorkerThreads = 2;
    struct Worker
    {
        std::thread thread;
#ifdef _WIN32
        HANDLE handle = nullptr;
#endif
    };

    static int selectRepresentativeAnalysisFrame(mlvObject_t *mlv,
                                                 const std::function<bool()> &isCancelled)
    {
        const int totalFrames = static_cast<int>(getMlvFrames(mlv));
        if (totalFrames <= 5) return 0;

        const int rawW = mlv->RAWI.xRes;
        const int rawH = mlv->RAWI.yRes;
        if (rawW <= 0 || rawH <= 0) return 0;

        int ds = 8;
        if (rawW > 4000 || rawH > 2500) ds = 12;
        else if (rawW > 2800 || rawH > 1900) ds = 10;
        else if (rawW > 1800 || rawH > 1200) ds = 8;
        else ds = 6;

        const int width = rawW / ds;
        const int height = rawH / ds;
        if (width <= 0 || height <= 0) return 0;

        std::vector<unsigned char> thumb(static_cast<size_t>(width) * static_cast<size_t>(height) * 3u, 0);
        get_fast_subsampled_raw_thumbnail(mlv, 0, ds, thumb.data());
        const lookassist::LookAssistStats stats = lookassist::analyzeLookAssistThumbnail(thumb.data(), width, height);
        if (!lookassist::lookAssistShouldScanRepresentativeFrame(stats))
        {
            return 0;
        }

        const double samplePcts[9] = { 0.08, 0.18, 0.30, 0.42, 0.54, 0.66, 0.78, 0.88, 0.95 };
        QVector<lookassist::LookAssistFrameCandidate> candidates;
        candidates.reserve(9);
        for (int i = 0; i < 9; ++i)
        {
            if (isCancelled && isCancelled()) return 0;
            int candFrame = qBound(0, static_cast<int>(qRound(samplePcts[i] * (totalFrames - 1))), totalFrames - 1);
            const int64_t src = mlvResolveDisplayFrame(mlv, static_cast<uint64_t>(candFrame));
            if (src >= 0) candFrame = static_cast<int>(src);
            if (candFrame == 0) continue;
            get_fast_subsampled_raw_thumbnail(mlv, candFrame, ds, thumb.data());
            const lookassist::LookAssistStats candStats = lookassist::analyzeLookAssistThumbnail(thumb.data(), width, height);
            if (candStats.median > 0.0)
            {
                candidates.append({ candFrame,
                                    candStats.median,
                                    candStats.p95,
                                    candStats.clipHigh,
                                    candStats.dynamicRange,
                                    lookassist::lookAssistIsFlatFloorRawThumbnail(candStats) });
            }
        }
        return lookassist::lookAssistSelectRepresentativeFrame(0, stats, candidates);
    }

    void ensureThreadsStartedLocked()
    {
        if (!m_workers.empty()) return;
        m_workers.resize(kWorkerThreads);
        for (auto &worker : m_workers)
            worker.thread = std::thread([this, &worker]() { workerLoop(worker); });
    }

    void workerLoop(Worker &worker)
    {
#ifdef _WIN32
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_stopped->load(std::memory_order_acquire)) return;
            // MinGW std::thread::native_handle() need not be a Windows HANDLE.
            // Only lower priority when we can restore it before joining.
            if (DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(),
                                &worker.handle, THREAD_SET_INFORMATION, FALSE, 0))
                SetThreadPriority(worker.handle, THREAD_PRIORITY_BELOW_NORMAL);
        }
#else
        (void)worker;
#endif
        while (true)
        try
        {
            std::unique_lock<std::mutex> lock(m_mutex);
            m_cv.wait(lock, [this]()
            {
                if (m_stopped->load(std::memory_order_acquire)) return true;
                return !m_paused && !m_queue.empty();
            });
            // Nothing in front of this line needs memory, so a thread without any still sees the stop.
            if (m_stopped->load(std::memory_order_acquire)) break;
            Job job = std::move(m_queue.front());
            m_queue.pop_front();
            QObject *rawReceiver = m_rawReceiver;
            QPointer<QObject> receiverGuard = m_receiverGuard;
            std::shared_ptr<std::atomic<bool>> receiverAlive = m_receiverAlive;
            CompletionCallback onComplete = m_onComplete;
            lock.unlock();

            const uint64_t expectedGen = job.sessionGeneration;
            auto isHardCancelled = [this, expectedGen, &receiverAlive]() -> bool
            {
                return m_stopped->load(std::memory_order_acquire)
                    || m_generation->load(std::memory_order_acquire) != expectedGen
                    || (receiverAlive && !receiverAlive->load(std::memory_order_acquire));
            };
            bool pausedDuringJob = false;
            auto isCancelledOrPaused = [this, &isHardCancelled, &pausedDuringJob]() -> bool
            {
                pausedDuringJob |= m_pausedAtomic->load(std::memory_order_acquire);
                return isHardCancelled() || pausedDuringJob;
            };
            if (isHardCancelled()) continue;
            Result result;
            bool failed = false;
            try
            {
                if (!isCancelledOrPaused()) result = runJob(job, isCancelledOrPaused);
            }
            catch (...)
            {
                // Out of memory, for example. An exception that leaves the thread ends the app; so this job just has no result.
                failed = true;
            }
            if (isHardCancelled()) continue;
            if (!result.success)
            {
                lock.lock();
                if (isHardCancelled()) continue;
                // A job that ended without seeing a pause has failed too. The failure uses the second try up before the pause of now is
                // looked at, so a pause gives no further one, also not to an owed job without any. A pause that stopped the job uses up nothing.
                failed = failed || !pausedDuringJob;
                if (failed && (job.secondTryUsed ? job.secondTryUsed->exchange(true) : job.plainLook)) continue;
                if (isCancelledOrPaused()) m_queue.push_front(std::move(job));
                else if (job.secondTryUsed) m_queue.push_back(std::move(job));
                else continue;
                m_cv.notify_one();
                continue;
            }

            if (onComplete && rawReceiver && receiverAlive)
            {
                auto genPtr = m_generation;
                auto stoppedPtr = m_stopped;
                QMetaObject::invokeMethod(
                    rawReceiver,
                    [receiverGuard, genPtr, stoppedPtr, receiverAlive, expectedGen, onComplete, result]()
                    {
                        if (receiverGuard.isNull() || !receiverAlive->load(std::memory_order_acquire)) return;
                        if (stoppedPtr->load(std::memory_order_acquire)) return;
                        if (genPtr->load(std::memory_order_acquire) != expectedGen) return;
                        onComplete(result);
                    },
                    Qt::QueuedConnection);
            }
        }
        catch (...)
        {
            // No memory for the callback, the result, the queue or the delivery. The job is gone, an owed icon stays owed, the thread goes on.
        }
    }

#ifndef MLV_THUMBNAIL_JOB_TEST
    static Result runJob(const Job &job, const std::function<bool()> &isCancelled)
    {
        Result result;
        result.clipPtrKey = job.clipPtrKey;
        result.sessionGeneration = job.sessionGeneration;
        result.gradedReceipt = job.initialReceipt;
        if (result.gradedReceipt.lookAssistFlavor().trimmed().isEmpty()
            && !job.defaultFlavor.trimmed().isEmpty())
        {
            result.gradedReceipt.setLookAssistFlavor(job.defaultFlavor.trimmed());
        }

        const int cores = 2;
        const ReceiptApplier::AnalysisIoScope io(isCancelled);
        mlvObject_t *mlv = openPrivateClip(job.clipPath, cores);
        if (!mlv) return result;
        std::unique_ptr<processingObject_t, void (*)(processingObject_t *)> processing(nullptr, freeProcessingObject);
        std::unique_ptr<mlvObject_t, void (*)(mlvObject_t *)> clip(mlv, freeMlvObject);
        if (isCancelled()) return result;

        resolveThumbnailStretchFactors(mlv, result.gradedReceipt, &result.hStretch, &result.vStretch);

        processingObject_t *proc = initProcessingObject();
        if (!proc) return result;
        processing.reset(proc);

        setMlvProcessing(mlv, proc);
        rawlevels::resolveReceiptRawLevels(&result.gradedReceipt, mlv, job.rawPolicy);
        if (isCancelled()) return result;
        ReceiptApplier::applyToMlv(&result.gradedReceipt, mlv, proc, nullptr,
                                   ReceiptApplier::DualIsoSelection::ImportedReceipt, isCancelled);
        if (isCancelled()) return result;

        // Isolate thumbnail grading from expensive CPU AMaZE Dual-ISO (1.1 s/frame) and pixel-map scans while keeping
        // true 20-bit HQ Dual-ISO reconstruction via Mean23 (diso_averaging = 1, ~8 ms/frame) so dark night clips
        // never fail diso_get_preview's median heuristic.
        if (mlv->llrawproc)
        {
            mlv->llrawproc->focus_pixels = 0;
            mlv->llrawproc->bad_pixels = 0;
            mlv->llrawproc->chroma_smooth = 0;
            mlv->llrawproc->vertical_stripes = 0;
            mlv->llrawproc->pattern_noise = 0;
            if (mlv->llrawproc->dual_iso == 1)
            {
                mlv->llrawproc->diso_averaging = 1;
            }
        }

        // Keep the lightweight icon renderer, but use the same source as export.
        const uint32_t cutIn = result.gradedReceipt.cutIn();
        const int analysisFrame = job.iconFrame >= 0 ? job.iconFrame
            : ReceiptApplier::useManualDualIsoAnchor(mlv)
            ? int(CdngSequenceExport::lookAssistAnalysisFrameIndex(cutIn, cutIn))
            : selectRepresentativeAnalysisFrame(mlv, isCancelled);
        if (analysisFrame < 0 || uint64_t(analysisFrame) >= getMlvFrames(mlv)) return result;
        result.analysisFrame = analysisFrame;

        if (job.plainLook)
        {
            if (!ReceiptApplier::applyLookAssistGradeToProcessing(&result.gradedReceipt, proc)) return result;
            processingSetWhiteBalance(proc, result.gradedReceipt.temperature(), result.gradedReceipt.tint() / 10.0);
            if (!isCancelled() && !readsAFrame([&]() { renderIcon(mlv, proc, cores, result); })) result.success = false;
            return result;
        }

        if (!isCancelled())
        {
            const int rawW = mlv->RAWI.xRes;
            const int rawH = mlv->RAWI.yRes;
            int analysisDs = 8;
            if (rawW > 4000 || rawH > 2500) analysisDs = 12;
            else if (rawW > 2800 || rawH > 1900) analysisDs = 10;
            else if (rawW > 1800 || rawH > 1200) analysisDs = 8;
            else analysisDs = 6;

            const int analysisW = rawW / analysisDs;
            const int analysisH = rawH / analysisDs;
            if (analysisW > 0 && analysisH > 0)
            {
                std::vector<unsigned char> rawThumb(
                    static_cast<size_t>(analysisW) * static_cast<size_t>(analysisH) * 3u, 0);
                get_area_average_downscale_raw_thumnail(mlv, analysisFrame, analysisDs, rawThumb.data());
                lookassist::LookAssistStats stats =
                    lookassist::analyzeLookAssistThumbnail(rawThumb.data(), analysisW, analysisH);

                if (stats.median > 0.0 && !isCancelled())
                {
                    lookassist::lookAssistSetSceneEv100(
                        &stats,
                        mlv->EXPO.isoValue,
                        static_cast<double>(mlv->EXPO.shutterValue),
                        mlv->LENS.aperture,
                        ReceiptApplier::lookAssistRecoveryIso(mlv));
                    int asShotTemp = 6000;
                    int asShotTint = 0;
                    const bool hasAsShot =
                        ReceiptApplier::asShotWhiteBalanceControls(mlv, &asShotTemp, &asShotTint);
                    lookassist::lookAssistSetAsShotWhiteBalance(&stats, hasAsShot, asShotTemp, asShotTint);

                    ReceiptApplier::RecoveryMeterExr meterExr(
                        proc, ReceiptApplier::manualDaytime(mlv, stats), result.gradedReceipt.exrMode());
                    const int colorDs = lookassist::lookAssistIsFlatFloorRawThumbnail(stats)
                        ? qMax(3, analysisDs / 3)
                        : analysisDs;
                    const int colorW = rawW / colorDs;
                    const int colorH = rawH / colorDs;
                    QByteArray processedThumbnail;
                    auto renderProcessed = [&](double exposureStops, lookassist::LookAssistStats *out) -> bool
                    {
                        if (colorW <= 0 || colorH <= 0 || isCancelled()) return false;
                        processedThumbnail.resize(colorW * colorH * 3);
                        unsigned char *processedOut = reinterpret_cast<unsigned char *>(processedThumbnail.data());
                        if (!ReceiptApplier::processedThumbnailAtExposure(mlv, analysisFrame, colorDs, 1, exposureStops, processedOut, isCancelled))
                            return false;
                        *out = lookassist::analyzeLookAssistThumbnail(
                            reinterpret_cast<const unsigned char *>(processedThumbnail.constData()),
                            colorW, colorH);
                        return true;
                    };

                    const lookassist::LookAssistScene scene =
                        lookassist::resolveLookAssistScene(&stats, lookassist::LookAssistRenderFn(renderProcessed));
                    const lookassist::LookAssistFlavor flavor =
                        lookassist::lookAssistSelectFlavor(QString(), result.gradedReceipt.lookAssistFlavor(), QString()).flavor;

                    lookassist::LookAssistStats processedColorStats;
                    bool useProcessedColorStats = false;
                    double colorLiftStops = 0.0;
                    if (!isCancelled()
                        && lookassist::lookAssistShouldAnalyzeProcessedColor(scene, stats)
                        && colorW > 0 && colorH > 0)
                    {
                        processedThumbnail.resize(colorW * colorH * 3);
                        unsigned char *processedOut = reinterpret_cast<unsigned char *>(processedThumbnail.data());
                        bool renderedAtPreset = false;
                        if (scene != lookassist::LookAssistScene::Night)
                        {
                            const double presetStops =
                                lookassist::presetForLookAssistScene(scene, stats, nullptr, nullptr, flavor).exposure / 100.0;
                            renderedAtPreset = ReceiptApplier::processedThumbnailAtExposure(
                                mlv, analysisFrame, colorDs, 1, presetStops, processedOut, isCancelled);
                        }
                        bool processedRendered = renderedAtPreset;
                        if (!renderedAtPreset && !isCancelled())
                        {
                            processedRendered = get_area_average_downscale_thumnail(
                                mlv, analysisFrame, colorDs, 1, processedOut) != 0;
                        }
                        processedColorStats = lookassist::analyzeLookAssistThumbnail(
                            reinterpret_cast<const unsigned char *>(processedThumbnail.constData()),
                            colorW, colorH);
                        const int minColorSamples = qMax(32, (colorW * colorH) / 100);
                        if (!renderedAtPreset && processedRendered && !isCancelled())
                        {
                            const double liftStops =
                                lookassist::lookAssistFlatFloorColorAnalysisLiftStops(stats, processedColorStats, minColorSamples);
                            if (liftStops > 0.0)
                            {
                                QByteArray liftedThumb;
                                liftedThumb.resize(colorW * colorH * 3);
                                const double liftedStops = mlv->processing->exposure_stops + liftStops;
                                if (ReceiptApplier::processedThumbnailAtExposure(
                                        mlv, analysisFrame, colorDs, 1, liftedStops,
                                        reinterpret_cast<unsigned char *>(liftedThumb.data()), isCancelled))
                                {
                                    const lookassist::LookAssistStats liftedStats = lookassist::analyzeLookAssistThumbnail(
                                        reinterpret_cast<const unsigned char *>(liftedThumb.constData()),
                                        colorW, colorH);
                                    if (lookassist::lookAssistShouldAdoptLiftedColorAnalysis(processedColorStats, liftedStats, minColorSamples))
                                    {
                                        processedThumbnail.swap(liftedThumb);
                                        processedColorStats = liftedStats;
                                        colorLiftStops = liftStops;
                                    }
                                }
                            }
                        }
                        useProcessedColorStats = processedRendered
                            && processedColorStats.median > 0.0
                            && processedColorStats.balanceSamples >= minColorSamples;
                        lookassist::lookAssistSetProcessedChromaStats(&stats, processedRendered, processedColorStats, minColorSamples);
                    }

                    lookassist::LookAssistStats displayStats;
                    const bool displayStatsValid = !isCancelled()
                        && ReceiptApplier::lookAssistDisplayMeter(mlv, analysisFrame, analysisDs, 1, &displayStats, nullptr, {}, isCancelled);
                    if (isCancelled()) return result;

                    lookassist::LookAssistPreset preset = lookassist::presetForLookAssistScene(
                        scene,
                        stats,
                        useProcessedColorStats ? &processedColorStats : nullptr,
                        displayStatsValid ? &displayStats : nullptr,
                        flavor, result.gradedReceipt.lookAssistDynamic());

                    const int baseTemp = (result.gradedReceipt.temperature() == -1)
                        ? 6000
                        : qBound(2000, result.gradedReceipt.temperature(), 10000);
                    const int baseTint = qBound(-100, result.gradedReceipt.tint(), 100);
                    processingSetWhiteBalance(proc, baseTemp, baseTint / 10.0);

                    int finalTemp = baseTemp + preset.temperatureDelta;
                    int finalTint = baseTint + preset.tintDelta;
                    if (!isCancelled() && colorW > 0 && colorH > 0)
                    {
                        const unsigned char *autoWbThumb = useProcessedColorStats
                            ? reinterpret_cast<const unsigned char *>(processedThumbnail.constData())
                            : rawThumb.data();
                        const int autoWbW = useProcessedColorStats ? colorW : analysisW;
                        const int autoWbH = useProcessedColorStats ? colorH : analysisH;
                        const int autoWbDs = useProcessedColorStats ? colorDs : analysisDs;
                        const double autoWbCeiling = useProcessedColorStats
                            ? 255.0
                            : ReceiptApplier::lookAssistRawThumbnailWhiteCeiling(mlv);
                        const lookassist::LookAssistAutoWhiteBalancePatch autoWbPatch =
                            lookassist::findLookAssistAutoWhiteBalancePatch(
                                autoWbThumb, autoWbW, autoWbH, autoWbDs, rawW, rawH, autoWbCeiling);

                        lookassist::LookAssistWhiteBalanceRequest wbRequest;
                        wbRequest.stats = &stats;
                        wbRequest.colorStats = useProcessedColorStats ? &processedColorStats : nullptr;
                        if (displayStatsValid)
                        {
                            wbRequest.analysisExposure =
                                lookassist::presetForLookAssistScene(scene, stats, nullptr, nullptr, flavor).exposure;
                        }
                        wbRequest.scene = scene;
                        wbRequest.patch = autoWbPatch;
                        wbRequest.solvedOnProcessedPicture = useProcessedColorStats;
                        wbRequest.colorAnalysisExposureLiftStops = colorLiftStops;
                        wbRequest.baseTemperature = baseTemp;
                        wbRequest.baseTint = baseTint;
                        wbRequest.rawWidth = rawW;
                        wbRequest.rawHeight = rawH;
                        wbRequest.renderBalance = ReceiptApplier::lookAssistBalanceRenderer(
                            mlv, analysisFrame, colorDs, colorW, colorH, 1, false, false, isCancelled);
                        wbRequest.renderTungstenBalance = ReceiptApplier::lookAssistMeasureOnlyDisplayRenderer(
                            mlv, analysisFrame, colorDs, colorW, colorH, 1, isCancelled);
                        auto interruptible = [&isCancelled](lookassist::LookAssistRenderBalanceFn render)
                        {
                            return [&isCancelled, render](double exposure, int temp, int tint,
                                                          lookassist::LookAssistRenderedPicture *picture)
                            {
                                return !isCancelled() && render && render(exposure, temp, tint, picture);
                            };
                        };
                        wbRequest.renderBalance = interruptible(wbRequest.renderBalance);
                        wbRequest.renderTungstenBalance = interruptible(wbRequest.renderTungstenBalance);
                        wbRequest.rotated180 = (proc->transformation == TR_ROT180);

                        const lookassist::LookAssistWhiteBalanceResolution wb =
                            lookassist::resolveLookAssistWhiteBalance(
                                wbRequest,
                                [&](int rawX, int rawY, int *solvedTemp, int *solvedTint)
                                {
                                    if (isCancelled()) return;
                                    const int solved = findMlvWhiteBalanceAtAnalysisLevels(
                                        mlv, static_cast<uint64_t>(analysisFrame), rawX, rawY, solvedTemp, solvedTint, 0);
                                    if (!solved && solvedTemp)
                                    {
                                        *solvedTemp = lookassist::kLookAssistWhiteBalanceRejectedTemp;
                                    }
                                },
                                &preset);
                        finalTemp = wb.temperature;
                        finalTint = wb.tint;
                    }
                    else
                    {
                        const lookassist::LookAssistWhiteBalanceBounds bounds =
                            lookassist::lookAssistWhiteBalanceBounds(stats, scene);
                        lookassist::lookAssistClampWhiteBalance(bounds, &finalTemp, &finalTint);
                    }

                    if (isCancelled()) return result;
                    meterExr.restore();
                    result.gradedReceipt.setExposure(preset.exposure);
                    result.gradedReceipt.setContrast(preset.contrast);
                    result.gradedReceipt.setPivot(preset.pivot);
                    result.gradedReceipt.setTemperature(finalTemp);
                    result.gradedReceipt.setTint(finalTint);
                    result.gradedReceipt.setVibrance(preset.vibrance);
                    result.gradedReceipt.setShadows(preset.shadows);
                    result.gradedReceipt.setHighlights(preset.highlights);
                    if (lookassist::lookAssistGradeDecision(flavor, result.gradedReceipt.gradationCurve())
                        == lookassist::lookAssistGradeIdForFlavor(flavor))
                    {
                        result.gradedReceipt.setGradationCurve(
                            lookassist::lookAssistGradationCurveForFlavor(flavor, scene));
                    }

                    if (!ReceiptApplier::applyLookAssistGradeToProcessing(&result.gradedReceipt, proc))
                        return result;
                    processingSetWhiteBalance(proc, finalTemp, finalTint / 10.0);

                    if (!isCancelled()) renderIcon(mlv, proc, cores, result);
                }
            }
        }

        return result;
    }

    // The picture of result.analysisFrame with the processing as it is now.
    static void renderIcon(mlvObject_t *mlv, processingObject_t *proc, int cores, Result &result)
    {
        const int rawW = mlv->RAWI.xRes;
        const int rawH = mlv->RAWI.yRes;
        int ds = 1;
        if (rawW > 2000 && rawH > 1500) ds = 9;
        else if (rawW < 2000 && rawH < 1500) ds = 5;
        else ds = 7;
        if (mlv->llrawproc && mlv->llrawproc->dual_iso > 0)
        {
            ds = (ds > 5) ? 8 : 4;
        }
        const int width = rawW / ds;
        const int height = rawH / ds;
        if (width <= 0 || height <= 0) return;

        std::vector<unsigned char> rgb(
            static_cast<size_t>(width) * static_cast<size_t>(height) * 3u, 0);
        proc->vignette_strength = 0;
        proc->gradient_enable = 0;
        int renderedOk = 0;
        processingObject_t *thumbClone = processingCloneForAnalysis(proc);
        if (thumbClone)
        {
            mlv_processed_thumbnail_settings_t thumbSettings;
            std::memset(&thumbSettings, 0, sizeof(thumbSettings));
            thumbSettings.flags = MLV_PROCESSED_THUMBNAIL_DISPLAY_LEVELS;
            renderedOk = get_area_average_downscale_thumnail_with_processing(
                mlv, result.analysisFrame, ds, cores, thumbClone, &thumbSettings, rgb.data());
            processingFreeClone(thumbClone);
        }
        else
        {
            renderedOk = get_area_average_downscale_thumnail(
                mlv, result.analysisFrame, ds, cores, rgb.data());
        }
        if (renderedOk != 0)
        {
            QImage img(rgb.data(), width, height, width * 3, QImage::Format_RGB888);
            result.thumbnailImage = img.copy();
            result.success = !result.thumbnailImage.isNull();
        }
    }

#endif
    std::shared_ptr<std::atomic<uint64_t>> m_generation;
    std::shared_ptr<std::atomic<bool>> m_stopped;
    std::shared_ptr<std::atomic<bool>> m_pausedAtomic;
    std::mutex m_mutex;
    std::condition_variable m_cv;
#ifdef MLV_THUMBNAIL_JOB_TEST
    std::deque<Job, ThumbnailJobTestAllocator<Job>> m_queue;   // the console test can refuse it memory
#else
    std::deque<Job> m_queue;
#endif
    QHash<quintptr, Result> m_kept;
    bool m_paused = false;
    QObject *m_rawReceiver = nullptr;
    QPointer<QObject> m_receiverGuard;
    std::shared_ptr<std::atomic<bool>> m_receiverAlive;
    CompletionCallback m_onComplete;
    std::vector<Worker> m_workers;
};

#endif // SESSIONTHUMBNAILLOOKASSISTWORKER_H
