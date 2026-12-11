/*!
 * \file SessionThumbnailLookAssistWorker.h
 * \brief Background worker that pre-applies Look Assist (using the clip's Look Assist flavor)
 *        to newly imported session clips and refreshes their session thumbnails.
 */

#ifndef SESSIONTHUMBNAILLOOKASSISTWORKER_H
#define SESSIONTHUMBNAILLOOKASSISTWORKER_H

#include <QByteArray>
#include <QFileInfo>
#include <QImage>
#include <QMetaObject>
#include <QObject>
#include <QPointer>
#include <QString>
#include <QThread>
#include <QVector>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "ReceiptSettings.h"
#include "../src/batch/LookAssistAnalysis.h"
#include "../src/batch/ReceiptApplier.h"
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
        ReceiptSettings initialReceipt;
    };

    struct Result
    {
        quintptr clipPtrKey = 0;
        uint64_t sessionGeneration = 0;
        bool success = false;
        int analysisFrame = 0;
        ReceiptSettings gradedReceipt;
        QImage thumbnailImage;
    };

    using CompletionCallback = std::function<void(const Result &)>;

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
        ensureThreadStartedLocked();
        m_cv.notify_one();
    }

    void setPaused(bool paused)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_paused = paused;
        m_pausedAtomic->store(paused, std::memory_order_release);
        if (!paused) m_cv.notify_one();
    }

    void cancelAll()
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_generation->fetch_add(1, std::memory_order_acq_rel);
        m_queue.clear();
        m_cv.notify_all();
    }

    void shutdown()
    {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_stopped->store(true, std::memory_order_release);
            m_generation->fetch_add(1, std::memory_order_acq_rel);
            m_queue.clear();
            if (m_receiverAlive) m_receiverAlive->store(false, std::memory_order_release);
            m_cv.notify_all();
        }
        if (m_worker.joinable())
        {
            m_worker.join();
        }
    }

private:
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

    void ensureThreadStartedLocked()
    {
        if (m_worker.joinable()) return;
        m_worker = std::thread([this]() { workerLoop(); });
    }

    void workerLoop()
    {
        while (true)
        {
            Job job;
            QObject *rawReceiver = nullptr;
            QPointer<QObject> receiverGuard;
            std::shared_ptr<std::atomic<bool>> receiverAlive;
            CompletionCallback onComplete;

            {
                std::unique_lock<std::mutex> lock(m_mutex);
                m_cv.wait(lock, [this]()
                {
                    if (m_stopped->load(std::memory_order_acquire)) return true;
                    return !m_paused && !m_queue.empty();
                });
                if (m_stopped->load(std::memory_order_acquire)) break;
                job = std::move(m_queue.front());
                m_queue.pop_front();
                rawReceiver = m_rawReceiver;
                receiverGuard = m_receiverGuard;
                receiverAlive = m_receiverAlive;
                onComplete = m_onComplete;
            }

            const uint64_t expectedGen = job.sessionGeneration;
            auto isHardCancelled = [this, expectedGen, &receiverAlive]() -> bool
            {
                return m_stopped->load(std::memory_order_acquire)
                    || m_generation->load(std::memory_order_acquire) != expectedGen
                    || (receiverAlive && !receiverAlive->load(std::memory_order_acquire));
            };
            auto isCancelledOrPaused = [this, &isHardCancelled]() -> bool
            {
                return isHardCancelled() || m_pausedAtomic->load(std::memory_order_acquire);
            };
            if (isHardCancelled()) continue;
            if (m_pausedAtomic->load(std::memory_order_acquire))
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                if (!isHardCancelled()) m_queue.push_front(std::move(job));
                continue;
            }

            Result result = runJob(job, isCancelledOrPaused);
            if (isHardCancelled()) continue;
            if (m_pausedAtomic->load(std::memory_order_acquire) && !result.success)
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                if (!isHardCancelled()) m_queue.push_front(std::move(job));
                continue;
            }
            if (!result.success) continue;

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
    }

    static Result runJob(const Job &job, const std::function<bool()> &isCancelled)
    {
        Result result;
        result.clipPtrKey = job.clipPtrKey;
        result.sessionGeneration = job.sessionGeneration;
        result.gradedReceipt = job.initialReceipt;

        const int cores = 2;
        mlvObject_t *mlv = openPrivateClip(job.clipPath, cores);
        if (!mlv) return result;

        processingObject_t *proc = initProcessingObject();
        if (!proc)
        {
            freeMlvObject(mlv);
            return result;
        }

        setMlvProcessing(mlv, proc);
        ReceiptApplier::applyToMlv(&result.gradedReceipt, mlv, proc);

        // Isolate thumbnail grading from process-wide full20 Dual-ISO LUTs / CUDA recon and expensive pixel-map scans.
        if (mlv->llrawproc)
        {
            mlv->llrawproc->focus_pixels = 0;
            mlv->llrawproc->bad_pixels = 0;
            mlv->llrawproc->chroma_smooth = 0;
            mlv->llrawproc->vertical_stripes = 0;
            mlv->llrawproc->pattern_noise = 0;
            if (mlv->llrawproc->dual_iso == 1)
            {
                mlv->llrawproc->dual_iso = 2;
            }
        }

        const int analysisFrame = selectRepresentativeAnalysisFrame(mlv, isCancelled);
        result.analysisFrame = analysisFrame;

        if (!isCancelled())
        {
            const int rawW = mlv->RAWI.xRes;
            const int rawH = mlv->RAWI.yRes;
            int analysisDs = 8;
            if (rawW > 4000 || rawH > 2500) analysisDs = 12;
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

                    const lookassist::LookAssistScene scene = lookassist::classifyLookAssistScene(stats);
                    const lookassist::LookAssistFlavor flavor =
                        lookassist::lookAssistSelectFlavor(QString(), result.gradedReceipt.lookAssistFlavor(), QString()).flavor;
                    const lookassist::LookAssistPreset preset =
                        lookassist::presetForLookAssistScene(scene, stats, nullptr, nullptr, flavor);

                    const int baseTemp = (result.gradedReceipt.temperature() == -1)
                        ? (hasAsShot ? asShotTemp : 6000)
                        : qBound(2000, result.gradedReceipt.temperature(), 10000);
                    const int baseTint = (result.gradedReceipt.temperature() == -1 && hasAsShot)
                        ? asShotTint
                        : qBound(-100, result.gradedReceipt.tint(), 100);
                    int finalTemp = baseTemp + preset.temperatureDelta;
                    int finalTint = baseTint + preset.tintDelta;
                    const lookassist::LookAssistWhiteBalanceBounds bounds =
                        lookassist::lookAssistWhiteBalanceBounds(stats, scene);
                    lookassist::lookAssistClampWhiteBalance(bounds, &finalTemp, &finalTint);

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

                    ReceiptApplier::applyLookAssistGradeToProcessing(&result.gradedReceipt, proc);
                    processingSetWhiteBalance(proc, finalTemp, finalTint / 10.0);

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
                    if (width > 0 && height > 0 && !isCancelled())
                    {
                        std::vector<unsigned char> rgb(
                            static_cast<size_t>(width) * static_cast<size_t>(height) * 3u, 0);
                        proc->vignette_strength = 0;
                        proc->gradient_enable = 0;
                        if (get_area_average_downscale_thumnail(mlv, analysisFrame, ds, cores, rgb.data()) != 0)
                        {
                            QImage img(rgb.data(), width, height, width * 3, QImage::Format_RGB888);
                            result.thumbnailImage = img.copy();
                            result.success = !result.thumbnailImage.isNull();
                        }
                    }
                }
            }
        }

        freeMlvObject(mlv);
        processingFreeClone(proc);
        return result;
    }

    std::shared_ptr<std::atomic<uint64_t>> m_generation;
    std::shared_ptr<std::atomic<bool>> m_stopped;
    std::shared_ptr<std::atomic<bool>> m_pausedAtomic;
    std::mutex m_mutex;
    std::condition_variable m_cv;
    std::deque<Job> m_queue;
    bool m_paused = false;
    QObject *m_rawReceiver = nullptr;
    QPointer<QObject> m_receiverGuard;
    std::shared_ptr<std::atomic<bool>> m_receiverAlive;
    CompletionCallback m_onComplete;
    std::thread m_worker;
};

#endif // SESSIONTHUMBNAILLOOKASSISTWORKER_H
