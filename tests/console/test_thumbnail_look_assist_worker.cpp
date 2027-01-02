#include "../common/minitest.h"
#include "../common/repo_paths.h"
#include <QCoreApplication>
#include <QEventLoop>
#include <QFile>
#include <QRegularExpression>
#include <QSemaphore>
#include <QTimer>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <memory>
#include <new>

// The memory of this program. One row at a time may watch it: on its own thread, one request is refused, once. Nothing else changes.
namespace
{
std::atomic<bool> memoryIsWatched{false};
thread_local bool watchedThread = false;
thread_local int requestsBeforeTheRefusal = 0;
thread_local std::size_t refusedSize = 0;
thread_local bool refusalCameOut = false;

void *requestMemory(std::size_t size)
{
    if (memoryIsWatched.load(std::memory_order_relaxed) && watchedThread && requestsBeforeTheRefusal-- == 0)
    {
        watchedThread = false;
        refusedSize = size ? size : 1;
        throw std::bad_alloc();
    }
    if (void *memory = std::malloc(size ? size : 1)) return memory;
    throw std::bad_alloc();
}

// Runs the step and refuses its memory request with that number (0: the first one). The size of the refused request, or 0 when the step
// asked for fewer and so has run to its end. refusalCameOut then says whether the step threw. Only requests of this program are seen: what
// a Qt library asks for inside itself is always served.
template <class Step> std::size_t refuseRequest(int number, const Step &step)
{
    struct Watch { ~Watch() { memoryIsWatched = false; watchedThread = false; } } watch;
    refusalCameOut = false;
    refusedSize = 0;
    requestsBeforeTheRefusal = number;
    watchedThread = true;
    memoryIsWatched = true;
    try { step(); }
    catch (const std::bad_alloc &) { refusalCameOut = true; }
    return refusedSize;
}
}
void *operator new(std::size_t size) { return requestMemory(size); }
void *operator new[](std::size_t size) { return requestMemory(size); }
void operator delete(void *memory) noexcept { std::free(memory); }
void operator delete[](void *memory) noexcept { std::free(memory); }
void operator delete(void *memory, std::size_t) noexcept { std::free(memory); }
void operator delete[](void *memory, std::size_t) noexcept { std::free(memory); }

// The queue of the worker takes its memory from here. A thread that has set the flag is refused once.
namespace
{
thread_local bool refuseQueueMemory = false;
std::atomic<int> queueMemoryRefusals{0};
}
template <class T> struct ThumbnailJobTestAllocator
{
    using value_type = T;
    ThumbnailJobTestAllocator() = default;
    template <class U> ThumbnailJobTestAllocator(const ThumbnailJobTestAllocator<U> &) {}
    T *allocate(std::size_t count)
    {
        if (refuseQueueMemory)
        {
            refuseQueueMemory = false;
            ++queueMemoryRefusals;
            throw std::bad_alloc();
        }
        return std::allocator<T>().allocate(count);
    }
    void deallocate(T *memory, std::size_t count) { std::allocator<T>().deallocate(memory, count); }
    template <class U> bool operator==(const ThumbnailJobTestAllocator<U> &) const { return true; }
    template <class U> bool operator!=(const ThumbnailJobTestAllocator<U> &) const { return false; }
};

#define MLV_THUMBNAIL_JOB_TEST
#include "../../platform/qt/SessionThumbnailLookAssistWorker.h"
#include "../../platform/qt/ExportReceiptClone.h"
#include "../../platform/qt/LookAssistLifecyclePolicy.h"

namespace
{
using Pool = SessionThumbnailLookAssistWorker;
Pool::Job job(int key)
{
    Pool::Job task;
    task.clipPtrKey = key;
    task.clipPath = QStringLiteral("synthetic.mlv");
    return task;
}
}

TEST(ThumbnailLookAssist, StopRestoresPriorityAndCancelsBothWorkersBeforeJoin)
{
    QObject receiver;
    QSemaphore entered, release;
    std::atomic<int> extraProbes{0}, drained{0}, wrongPriority{0};
    int deliveries = 0;
    Pool pool;
    pool.setCallback(&receiver, [&](const Pool::Result &) { ++deliveries; });
    pool.runJob = [&](const Pool::Job &, const std::function<bool()> &cancel)
    {
        entered.release();
        release.tryAcquire(1, 10000);
        if (!cancel()) ++extraProbes;
#ifdef _WIN32
        if (GetThreadPriority(GetCurrentThread()) != THREAD_PRIORITY_NORMAL) ++wrongPriority;
#endif
        ++drained;
        Pool::Result result;
        result.success = true;
        return result;
    };
    for (int i = 1; i <= 3; ++i) pool.enqueue(job(i));
    const bool busy = entered.tryAcquire(2, 5000);
    pool.requestStop();
    release.release(3);
    pool.shutdown();
    pool.enqueue(job(4));
    pool.shutdown();
    QCoreApplication::processEvents();
    ASSERT_TRUE(busy);
    ASSERT_EQ(2, drained.load());
    ASSERT_EQ(0, extraProbes.load());
    ASSERT_EQ(0, wrongPriority.load());
    ASSERT_EQ(0, deliveries);
}

TEST(ThumbnailLookAssist, ShutdownSignalsAnActiveWorkerBeforeJoining)
{
    QSemaphore entered;
    std::atomic<int> cancelled{0}, started{0};
    Pool pool;
    pool.runJob = [&](const Pool::Job &, const std::function<bool()> &stop)
    {
        ++started;
        entered.release();
        // Deliberately hold both workers inside their jobs until shutdown itself
        // requests cancellation. Bound a broken join-before-stop implementation.
        const auto limit = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (!stop() && std::chrono::steady_clock::now() < limit)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        if (stop()) ++cancelled;
        return Pool::Result{};
    };
    for (int i = 1; i <= 3; ++i) pool.enqueue(job(i));
    const bool active = entered.tryAcquire(2, 5000);
    pool.shutdown();
    ASSERT_TRUE(active);
    ASSERT_EQ(2, started.load());
    ASSERT_EQ(2, cancelled.load());
}

TEST(ThumbnailLookAssist, BriefPauseRequeuesOnceAndShutdownDiscardsWaitingWork)
{
    QSemaphore entered, probe, observed, finish, retried;
    std::atomic<int> attempts{0};
    Pool pool;
    pool.runJob = [&](const Pool::Job &, const std::function<bool()> &cancel)
    {
        Pool::Result result;
        if (++attempts == 1)
        {
            entered.release();
            probe.tryAcquire(1, 10000);
            if (cancel()) observed.release();
            finish.tryAcquire(1, 10000);
        }
        else
        {
            result.success = true;
            retried.release();
        }
        return result;
    };
    pool.enqueue(job(1));
    const bool started = entered.tryAcquire(1, 5000);
    pool.setPaused(true);
    probe.release();
    const bool sawPause = observed.tryAcquire(1, 5000);
    pool.setPaused(false);
    finish.release();
    const bool resumed = retried.tryAcquire(1, 5000);
    pool.setPaused(true);
    pool.enqueue(job(2));
    pool.shutdown();
    ASSERT_TRUE(started && sawPause && resumed);
    ASSERT_EQ(2, attempts.load());
}

// A finished job may paint the clip's icon only while the look it was made from is still the one that is wanted.
namespace
{
using look_assist_lifecycle::keepThumbnailResult;

enum { PlainPreview = 0 };

struct IconClip
{
    ReceiptSettings receipt;
    int icon = PlainPreview;   // else the job whose result was painted last
};

// The part of the window that a result meets: the clips by key, and the decision before anything is written.
struct IconSession
{
    std::vector<std::unique_ptr<IconClip>> clips;
    look_assist_lifecycle::GradedThumbnailClips graded;
    Pool *keeper = nullptr;   // where a result waits for the switch; the rows without one only ask what is painted
    QString defaultFlavor = QStringLiteral("classic");
    bool pixmapFails = false;   // the memory for the picture of an icon is not there
    int delivered = 0, found = 0, painted = 0;
    std::function<void()> onDelivered;

    IconSession()
    {
        clips.push_back(std::make_unique<IconClip>());
        clips.push_back(std::make_unique<IconClip>());
    }
    void deliver(const Pool::Result &result)
    {
        ++delivered;
        for (auto &clip : clips)
        {
            if (!result.success || result.thumbnailImage.isNull()) break;
            if (reinterpret_cast<quintptr>(clip.get()) != result.clipPtrKey) continue;
            ++found;
            const bool iconOwed = graded.owed(result.clipPtrKey);
            if (look_assist_lifecycle::landedIconIsPaid(result.gradedReceipt, iconOwed))
            {
                graded.dropped(result.clipPtrKey);
                continue;
            }
            const bool sameLook = look_assist_lifecycle::sameThumbnailLook(result.gradedReceipt, clip->receipt, defaultFlavor);
            const bool standsIn = iconOwed && !clip->receipt.lookAssistGradePasted() && sameLook;
            if (!keepThumbnailResult(result.gradedReceipt, clip->receipt, standsIn, sameLook))
            {
                graded.dropped(result.clipPtrKey);
                if (keeper && look_assist_lifecycle::thumbnailWaitsForSwitch(result.gradedReceipt, clip->receipt, iconOwed))
                    keeper->keepForSwitch(result);
                continue;
            }
            if (pixmapFails)
            {
                if (keeper) keeper->keepForSwitch(result);
                continue;
            }
            ++painted;
            clip->icon = result.analysisFrame;
            graded.painted(result.clipPtrKey);
            if (keeper) keeper->forgetKept(result.clipPtrKey);
        }
        if (onDelivered) onDelivered();
    }
    // What the window does after a paste, a reset and a click on the check box.
    void showKept()
    {
        for (auto &clip : clips)
        {
            if (!clip->receipt.lookAssistEnabled()) continue;
            keeper->deliverKept(reinterpret_cast<quintptr>(clip.get()), [&](const ReceiptSettings &made)
                { return look_assist_lifecycle::sameThumbnailLook(made, clip->receipt, defaultFlavor); });
        }
    }
    // What the smoke asks about a clip.
    bool counts(IconClip &clip) const
    {
        const quintptr key = reinterpret_cast<quintptr>(&clip);
        return (clip.receipt.lookAssistGradeLanded() && !graded.owed(key)) || graded.counts(key);
    }
    // A grade lands on the open clip. One fallback path of the window lands without painting the icon.
    void land(IconClip &clip, bool paintsTheIcon)
    {
        clip.receipt.setLookAssistGradeLanded(true);
        if (paintsTheIcon) graded.painted(reinterpret_cast<quintptr>(&clip));
    }
    // Runs the event loop until that many results have arrived. The timer only ends a run that would never end.
    bool waitForDelivered(int count)
    {
        QEventLoop loop;
        onDelivered = [&]() { if (delivered >= count) loop.quit(); };
        QTimer::singleShot(10000, &loop, &QEventLoop::quit);
        if (delivered < count) loop.exec();
        onDelivered = nullptr;
        return delivered >= count;
    }
};

// The job as the window makes it: the clip's address, a copy of its receipt, and the default flavor of that moment.
Pool::Job iconJob(const IconClip &clip, int number, const char *defaultFlavor = "classic")
{
    Pool::Job task;
    task.clipPtrKey = reinterpret_cast<quintptr>(&clip);
    task.clipPath = QString::number(number);
    task.initialReceipt = clip.receipt;
    task.defaultFlavor = QString::fromLatin1(defaultFlavor);
    return task;
}

// The real job hands back the serial of that copy, and the default flavor where the clip has none (both pinned below).
// This one does the same without a decode.
Pool::Result iconResult(const Pool::Job &task)
{
    Pool::Result result;
    result.clipPtrKey = task.clipPtrKey;
    result.gradedReceipt = task.initialReceipt;
    if (result.gradedReceipt.lookAssistFlavor().trimmed().isEmpty() && !task.defaultFlavor.trimmed().isEmpty())
        result.gradedReceipt.setLookAssistFlavor(task.defaultFlavor.trimmed());
    result.analysisFrame = task.clipPath.toInt();
    result.thumbnailImage = QImage(1, 1, QImage::Format_RGB888);
    result.success = true;
    return result;
}

// A session with its icon worker. No thread runs until a job is queued, so a row may also hand a result over by itself.
struct KeptSession
{
    QObject receiver;
    IconSession session;
    Pool pool;
    int queued = 0;

    KeptSession()
    {
        session.keeper = &pool;
        pool.setCallback(&receiver, [this](const Pool::Result &result) { session.deliver(result); });
    }
    IconClip &clip() { return *session.clips.back(); }
    void queue()
    {
        Pool::Job task = iconJob(clip(), ++queued);
        task.plainLook = clip().receipt.lookAssistGradeLanded();
        if (task.plainLook) task.secondTryUsed = session.graded.secondTryUsed(task.clipPtrKey);
        pool.enqueue(std::move(task));
    }
    // A grade lands on the open clip, and the render of its icon reports failure.
    void landWithFailedRender()
    {
        clip().receipt.setLookAssistGradeLanded(true);
        session.graded.notRendered(reinterpret_cast<quintptr>(&clip()), 0);
        queue();
    }
    // Look Assist goes off, and the result of the job that was made before arrives.
    void deliverWhileOff(const Pool::Job &task)
    {
        clip().receipt.setLookAssistEnabled(false);
        session.deliver(iconResult(task));
    }
    void switchOn()
    {
        clip().receipt.setLookAssistEnabled(true);
        session.showKept();
    }
};

// Look Assist off and on again after a grade has landed, as the check box does it.
void landThenToggleOffAndOn(ReceiptSettings &receipt)
{
    receipt.setLookAssistGradeLanded(true);
    receipt.setLookAssistEnabled(false);
    receipt.setLookAssistGradeLanded(false);
    receipt.setLookAssistEnabled(true);
}

// What a paste writes of the fields that the decision reads. The window's own call is pinned below.
void pasteLook(ReceiptSettings &target, ReceiptSettings &source, const export_receipt::LookAssistPasteMask &mask)
{
    if (mask.rawCorrectEnable)
    {
        target.setLookAssistEnabled(source.lookAssistEnabled());
        target.setLookAssistFlavor(look_assist_lifecycle::flavorForReceiptCopy(
            source.lookAssistFlavor(), source.lookAssistBaselineValid(), source.lookAssistGradeLanded()));
        target.setLookAssistDynamic(source.lookAssistDynamic());
    }
    target.setLookAssistGradeLanded(export_receipt::lookAssistGradeLandedAfterPaste(
        target.lookAssistGradeLanded(), source.lookAssistGradeLanded(), false, true, mask), false);
    if (mask.touchesAnyLookAssistField()) target.setLookAssistGradePasted();
}

// The code of a source file from one text up to another: no line comments, every run of white space one blank.
QString codeBetween(const char *path, const QString &from, const QString &to)
{
    QFile file(repo_file_path(QString::fromLatin1(path)));
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) return QString();
    const QString source = QString::fromUtf8(file.readAll());
    const int begin = source.indexOf(from);
    const int end = begin < 0 ? -1 : source.indexOf(to, begin);
    if (end < 0) return QString();
    return source.mid(begin, end - begin).remove(QRegularExpression(QStringLiteral("//[^\n]*"))).simplified();
}
}

TEST(ThumbnailStaleResult, GradeThatLandedAndWasClearedRetiresTheOlderJob)
{
    ReceiptSettings toggled;
    const ReceiptSettings madeBeforeToggle = toggled;
    ASSERT_TRUE(keepThumbnailResult(madeBeforeToggle, toggled));
    landThenToggleOffAndOn(toggled);
    ASSERT_TRUE(toggled.lookAssistEnabled() && !toggled.lookAssistGradeLanded());
    ASSERT_FALSE(keepThumbnailResult(madeBeforeToggle, toggled));

    // A second job is retired by the second landing just the same.
    const ReceiptSettings madeAfterToggle = toggled;
    ASSERT_TRUE(keepThumbnailResult(madeAfterToggle, toggled));
    landThenToggleOffAndOn(toggled);
    ASSERT_FALSE(keepThumbnailResult(madeAfterToggle, toggled));
}

TEST(ThumbnailStaleResult, ResetAfterALandedGradeRetiresTheOlderJob)
{
    ReceiptSettings receipt;
    const ReceiptSettings madeBefore = receipt;
    receipt.setLookAssistGradeLanded(true);
    receipt.setLookAssistGradeLanded(false);
    ASSERT_FALSE(keepThumbnailResult(madeBefore, receipt));

    // The next job starts from the receipt as it is now. Clearing a flag that is not set retires nothing.
    const ReceiptSettings madeAfter = receipt;
    receipt.setLookAssistGradeLanded(false);
    ASSERT_TRUE(keepThumbnailResult(madeAfter, receipt));
}

TEST(ThumbnailStaleResult, LookAssistOffBeforeAnyGradeDropsTheResult)
{
    ReceiptSettings receipt;
    const ReceiptSettings made = receipt;
    receipt.setLookAssistEnabled(false);
    ASSERT_FALSE(receipt.lookAssistGradeLanded());
    ASSERT_FALSE(keepThumbnailResult(made, receipt));
}

// No grade ever landed on this clip and Look Assist stays on: whatever a paste copies, the result is painted when no grade is
// there and dropped when one is, which is the only question that was asked before the serial was added.
TEST(ThumbnailStaleResult, PasteLeavesTheDecisionAsItWas)
{
    using export_receipt::LookAssistPasteMask;
    const LookAssistPasteMask none;
    const LookAssistPasteMask full{true, true, true, true, true, true, true, true, true, true, true, true};
    LookAssistPasteMask exposureOnly, switchOnly;
    exposureOnly.exposure = true;
    switchOnly.rawCorrectEnable = true;
    ASSERT_TRUE(full.isFullLookAssistPaste() && !none.touchesAnyLookAssistField());
    int dropped = 0;
    for (const LookAssistPasteMask &mask : {full, exposureOnly, switchOnly, none})
        for (const bool sourceGraded : {false, true})
            for (const bool active : {false, true})
            {
                ReceiptSettings source, target;
                source.setLookAssistGradeLanded(sourceGraded);
                const ReceiptSettings made = target;
                pasteLook(target, source, mask);
                // The active clip's receipt goes onto the sliders after the paste, and that clears the flag.
                if (active) target.setLookAssistGradeLanded(false);
                ASSERT_TRUE(target.lookAssistEnabled());
                ASSERT_EQ(!target.lookAssistGradeLanded(), keepThumbnailResult(made, target));
                if (target.lookAssistGradeLanded()) ++dropped;
                // The same happens to an inactive clip when it is opened later.
                target.setLookAssistGradeLanded(false);
                ASSERT_TRUE(keepThumbnailResult(made, target));
            }
    ASSERT_EQ(1, dropped);   // the full mask, from a graded clip, onto an inactive one
}

TEST(ThumbnailStaleResult, PasteThatClearsALandedGradeDoesNotBringTheOlderJobBack)
{
    ReceiptSettings source, target;
    export_receipt::LookAssistPasteMask exposureOnly;
    exposureOnly.exposure = true;
    const ReceiptSettings madeBefore = target;
    target.setLookAssistGradeLanded(true);
    pasteLook(target, source, exposureOnly);
    ASSERT_TRUE(target.lookAssistEnabled() && !target.lookAssistGradeLanded());
    ASSERT_FALSE(keepThumbnailResult(madeBefore, target));
}

TEST(ThumbnailStaleResult, WhatAClipSwitchRewritesKeepsTheResult)
{
    ReceiptSettings receipt;
    const ReceiptSettings made = receipt;
    receipt.setLoaded();
    receipt.setTemperature(5400);
    receipt.setExposure(31);
    receipt.setFocusPixels(1);
    receipt.setStretchFactorX(1.0);
    receipt.setStretchFactorY(1.67);
    receipt.setRawBlack(20480);
    receipt.setRawWhite(15000);
    ASSERT_TRUE(keepThumbnailResult(made, receipt));
}

TEST(ThumbnailStaleResult, LandedGradeDropsTheResult)
{
    ReceiptSettings receipt;
    receipt.setLookAssistGradeLanded(true);
    const ReceiptSettings madeNow = receipt;
    ASSERT_FALSE(keepThumbnailResult(madeNow, receipt));
}

// With Look Assist off again, a dropped result counts its clip for the smoke when a graded icon is there, and only then.
TEST(ThumbnailStaleResult, DroppedResultCountsTheClipOnlyWhenAGradedIconIsThere)
{
    const auto switchOff = [](IconClip &clip)
    {
        clip.receipt.setLookAssistEnabled(false);
        clip.receipt.setLookAssistGradeLanded(false);
    };
    for (const bool landingPaints : {true, false})
    {
        IconSession session;
        IconClip &clip = *session.clips.front();
        const Pool::Job job = iconJob(clip, 1);
        session.land(clip, landingPaints);
        ASSERT_TRUE(session.counts(clip));
        switchOff(clip);
        session.deliver(iconResult(job));
        ASSERT_EQ(0, session.painted);
        ASSERT_EQ(landingPaints, session.counts(clip));
    }

    // The default look changes and no grade is landed: here the clip counts again when its new job ends, also when the result is
    // dropped. A landed grade counts at once, and an active grade that is painted sets the mark again before the job ends.
    IconSession changed;
    IconClip &second = *changed.clips.front();
    changed.deliver(iconResult(iconJob(second, 1)));
    ASSERT_TRUE(changed.counts(second));
    changed.graded.countAgain();
    ASSERT_FALSE(changed.counts(second));
    const Pool::Job newJob = iconJob(second, 2);
    switchOff(second);
    changed.deliver(iconResult(newJob));
    ASSERT_EQ(1, second.icon);
    ASSERT_TRUE(changed.counts(second));
    // The two ways back that need no job: the landed flag, and the icon of a new active grade after its flag is gone.
    changed.graded.countAgain();
    changed.land(second, false);
    ASSERT_TRUE(changed.counts(second));
    second.receipt.setLookAssistGradeLanded(false);
    ASSERT_FALSE(changed.counts(second));
    changed.land(second, true);
    second.receipt.setLookAssistGradeLanded(false);
    ASSERT_TRUE(changed.counts(second));

    // The result is dropped first and a grade paints the icon later: that counts by itself.
    IconSession later;
    IconClip &third = *later.clips.front();
    const Pool::Job early = iconJob(third, 1);
    switchOff(third);
    later.deliver(iconResult(early));
    ASSERT_FALSE(later.counts(third));
    third.receipt.setLookAssistEnabled(true);
    later.land(third, true);
    switchOff(third);
    ASSERT_TRUE(later.counts(third));
}

// A landed grade whose icon could not be rendered leaves an older icon on the clip: no mark, also not the one from that icon.
TEST(ThumbnailStaleResult, FailedRenderLeavesTheClipUnmarked)
{
    look_assist_lifecycle::GradedThumbnailClips graded;
    ASSERT_EQ(-1, graded.owedFrame(1));
    graded.notRendered(1, 0);
    ASSERT_FALSE(graded.counts(1));
    ASSERT_EQ(0, graded.owedFrame(1));   // the first frame is a frame
    graded.painted(1);
    ASSERT_EQ(-1, graded.owedFrame(1));
    graded.painted(2);
    graded.notRendered(1, 3);
    graded.notRendered(1, 7);
    ASSERT_EQ(7, graded.owedFrame(1));   // of the newest landing
    ASSERT_FALSE(graded.counts(1));
    ASSERT_TRUE(graded.counts(2));
    graded.dropped(1);   // no graded icon is there for this result to count
    ASSERT_FALSE(graded.counts(1));
    graded.painted(1);
    ASSERT_TRUE(graded.counts(1));
}

TEST(ThumbnailStaleResult, HeldJobWritesNoIconAfterALandedAndClearedGrade)
{
    QObject receiver;
    QSemaphore entered, release;
    IconSession session;
    IconClip &clip = *session.clips.front();
    Pool pool;
    pool.setCallback(&receiver, [&](const Pool::Result &result) { session.deliver(result); });
    pool.runJob = [&](const Pool::Job &task, const std::function<bool()> &)
    {
        entered.release();
        release.tryAcquire(1, 10000);
        return iconResult(task);
    };
    pool.enqueue(iconJob(clip, 1));
    const bool started = entered.tryAcquire(1, 5000);
    landThenToggleOffAndOn(clip.receipt);
    release.release();
    const bool arrived = session.waitForDelivered(1);
    pool.shutdown();
    ASSERT_TRUE(started && arrived);
    ASSERT_EQ(1, session.found);
    ASSERT_EQ(0, session.painted);
    ASSERT_EQ(0, clip.icon);
}

TEST(ThumbnailStaleResult, ResultOfARemovedClipIsDeliveredAndTouchesNothing)
{
    QObject receiver;
    QSemaphore entered, release;
    IconSession session;
    Pool pool;
    pool.setCallback(&receiver, [&](const Pool::Result &result) { session.deliver(result); });
    pool.runJob = [&](const Pool::Job &task, const std::function<bool()> &)
    {
        entered.release();
        release.tryAcquire(1, 10000);
        return iconResult(task);
    };
    pool.enqueue(iconJob(*session.clips.front(), 1));
    const bool started = entered.tryAcquire(1, 5000);
    session.clips.erase(session.clips.begin());   // frees it: only its address is left, in the job
    release.release();
    const bool arrived = session.waitForDelivered(1);
    pool.shutdown();
    ASSERT_TRUE(started && arrived);
    ASSERT_EQ(0, session.found);   // the only branch that reads or writes a clip was not taken
    ASSERT_EQ(0, session.painted);
    ASSERT_EQ(0, session.clips.front()->icon);
}

// An inactive clip has a plain preview and a pending Classic job. Look Assist Off is pasted onto it, the job delivers its good
// result, and the original settings are pasted back. The one graded picture must come back, without a second job.
TEST(ThumbnailStaleResult, ResultThatCameWhileLookAssistWasOffComesBackWithTheSwitch)
{
    QSemaphore entered, release;
    std::atomic<int> jobs{0};
    KeptSession kept;
    kept.pool.runJob = [&](const Pool::Job &task, const std::function<bool()> &)
    {
        ++jobs;
        entered.release();
        release.tryAcquire(1, 10000);
        return iconResult(task);
    };
    IconClip &clip = kept.clip();
    clip.receipt.setLookAssistFlavor(QStringLiteral("classic"));
    export_receipt::LookAssistPasteMask rawCorrection;
    rawCorrection.rawCorrectEnable = true;
    ReceiptSettings original = clip.receipt, off;
    off.setLookAssistEnabled(false);

    kept.pool.enqueue(iconJob(clip, 1));
    const bool started = entered.tryAcquire(1, 5000);
    pasteLook(clip.receipt, off, rawCorrection);
    kept.session.showKept();
    release.release();
    const bool arrived = kept.session.waitForDelivered(1);
    ASSERT_TRUE(started && arrived);
    ASSERT_EQ(0, clip.icon);   // off: the plain preview stays
    ASSERT_FALSE(kept.session.counts(clip));

    pasteLook(clip.receipt, original, rawCorrection);
    kept.session.showKept();
    ASSERT_EQ(1, clip.icon);
    ASSERT_EQ(1, kept.session.painted);
    ASSERT_TRUE(kept.session.counts(clip));
    ASSERT_EQ(0, kept.pool.keptCount());
    kept.pool.shutdown();
    ASSERT_EQ(1, jobs.load());
}

// The look that is wanted when the switch comes back is another one: the result is thrown away, and it stays away.
TEST(ThumbnailStaleResult, KeptResultOfAnotherLookIsThrownAway)
{
    const auto flavor = [](const char *name) { return [name](ReceiptSettings &receipt) { receipt.setLookAssistFlavor(QString::fromLatin1(name)); }; };
    const std::vector<std::function<void(ReceiptSettings &)>> changes = {
        flavor("film"), flavor("cinematic"),
        [](ReceiptSettings &receipt) { receipt.setLookAssistDynamic(!receipt.lookAssistDynamic()); }};
    for (const auto &change : changes)
    {
        KeptSession kept;
        const ReceiptSettings original = kept.clip().receipt;
        kept.deliverWhileOff(iconJob(kept.clip(), 1));
        ASSERT_EQ(1, kept.pool.keptCount());
        change(kept.clip().receipt);
        ASSERT_FALSE(look_assist_lifecycle::sameThumbnailLook(original, kept.clip().receipt, kept.session.defaultFlavor));
        kept.switchOn();
        ASSERT_EQ(0, kept.clip().icon);
        ASSERT_EQ(0, kept.pool.keptCount());
        kept.clip().receipt = original;
        kept.switchOn();
        ASSERT_EQ(0, kept.session.painted);
    }

    // The same look under another spelling, and as the default flavor of a clip that names none.
    for (const char *same : {"classic", " Classic", ""})
    {
        KeptSession kept;
        kept.deliverWhileOff(iconJob(kept.clip(), 1));
        flavor(same)(kept.clip().receipt);
        kept.switchOn();
        ASSERT_EQ(1, kept.clip().icon);
    }
    // The default is Film, and the clip names no flavor: it wants the Film picture of its job, and not a Classic one.
    for (const char *made : {"film", "classic"})
    {
        KeptSession kept;
        kept.session.defaultFlavor = QStringLiteral("film");
        kept.deliverWhileOff(iconJob(kept.clip(), 1, made));
        kept.switchOn();
        ASSERT_EQ(made == std::string("film") ? 1 : 0, kept.clip().icon);
    }
}

TEST(ThumbnailStaleResult, KeptResultIsThrownAwayAfterAGrade)
{
    // A grade landed and was cleared while the result was waiting, or its flag is there when the switch comes back on.
    for (const bool cleared : {true, false})
    {
        KeptSession kept;
        kept.deliverWhileOff(iconJob(kept.clip(), 1));
        ASSERT_EQ(1, kept.pool.keptCount());
        kept.clip().receipt.setLookAssistGradeLanded(true, cleared);
        if (cleared) kept.clip().receipt.setLookAssistGradeLanded(false);
        kept.switchOn();
        ASSERT_EQ(0, kept.clip().icon);
        ASSERT_EQ(0, kept.pool.keptCount());
    }
    // It landed before the result came: such a result is not put aside at all.
    for (const bool cleared : {true, false})
    {
        KeptSession kept;
        const Pool::Job early = iconJob(kept.clip(), 1);
        kept.clip().receipt.setLookAssistGradeLanded(true, cleared);
        if (cleared) kept.clip().receipt.setLookAssistGradeLanded(false);
        kept.deliverWhileOff(early);
        ASSERT_EQ(0, kept.pool.keptCount());
    }
    // With the switch on there is nothing to wait for.
    ReceiptSettings receipt;
    const ReceiptSettings made = receipt;
    ASSERT_FALSE(look_assist_lifecycle::thumbnailWaitsForSwitch(made, receipt));
    receipt.setLookAssistEnabled(false);
    ASSERT_TRUE(look_assist_lifecycle::thumbnailWaitsForSwitch(made, receipt));
}

// A deleted session and a new default look both start a new generation. A closing window stops the worker.
TEST(ThumbnailStaleResult, KeptResultEndsWithItsGeneration)
{
    for (const bool stop : {false, true})
    {
        KeptSession kept;
        kept.deliverWhileOff(iconJob(kept.clip(), 1));
        ASSERT_EQ(1, kept.pool.keptCount());
        if (stop) kept.pool.requestStop(); else kept.pool.cancelAll();
        ASSERT_EQ(0, kept.pool.keptCount());
        kept.switchOn();
        ASSERT_EQ(0, kept.clip().icon);
    }
    // The look that is the default already is chosen as the default again: nothing is out of date.
    KeptSession same;
    same.deliverWhileOff(iconJob(same.clip(), 1));
    same.pool.cancelAll(true);
    ASSERT_EQ(1, same.pool.keptCount());
    same.switchOn();
    ASSERT_EQ(1, same.clip().icon);
}

TEST(ThumbnailStaleResult, KeptResultOfARemovedClipIsFreedAndTouchesNothing)
{
    KeptSession kept;
    const quintptr removed = reinterpret_cast<quintptr>(&kept.clip());
    kept.deliverWhileOff(iconJob(kept.clip(), 1));
    kept.pool.forgetKept(removed);
    kept.session.clips.pop_back();   // frees it
    ASSERT_EQ(0, kept.pool.keptCount());
    kept.switchOn();
    ASSERT_EQ(0, kept.session.painted);
    ASSERT_EQ(0, kept.clip().icon);
}

TEST(ThumbnailStaleResult, KeptResultIsPaintedAtMostOnce)
{
    KeptSession kept;
    kept.deliverWhileOff(iconJob(kept.clip(), 1));
    kept.session.deliver(iconResult(iconJob(kept.clip(), 2)));
    ASSERT_EQ(1, kept.pool.keptCount());   // one per clip, the newest
    kept.session.showKept();               // still off: it goes on waiting
    ASSERT_EQ(1, kept.pool.keptCount());
    kept.switchOn();
    ASSERT_EQ(2, kept.clip().icon);
    kept.clip().receipt.setLookAssistEnabled(false);
    kept.session.showKept();
    kept.switchOn();
    ASSERT_EQ(1, kept.session.painted);
    ASSERT_EQ(0, kept.session.clips.front()->icon);
}

TEST(ThumbnailStaleResult, FailedOrEmptyResultIsNeverKept)
{
    KeptSession kept;
    Pool::Result failed = iconResult(iconJob(kept.clip(), 1)), empty = failed;
    failed.success = false;
    empty.thumbnailImage = QImage();
    kept.clip().receipt.setLookAssistEnabled(false);
    kept.session.deliver(failed);
    kept.session.deliver(empty);
    ASSERT_EQ(0, kept.pool.keptCount());
    kept.switchOn();
    ASSERT_EQ(0, kept.clip().icon);
}

// A Classic job is running for the open clip. Classic lands there and the render of its icon fails. Another clip is opened, and Look
// Assist Off and then the original settings are pasted back, all before a job delivers. The failed render must write nothing, and
// the clip must get the graded picture that it asks for.
TEST(ThumbnailStaleResult, FailedLandingRenderWritesNoIconAndTheClipGetsAGoodOne)
{
    QSemaphore entered, release;
    KeptSession kept;
    kept.pool.runJob = [&](const Pool::Job &task, const std::function<bool()> &)
    {
        entered.release();
        release.tryAcquire(1, 10000);
        return iconResult(task);
    };
    IconClip &clip = kept.clip();
    clip.receipt.setLookAssistFlavor(QStringLiteral("classic"));
    export_receipt::LookAssistPasteMask rawCorrection;
    rawCorrection.rawCorrectEnable = true;
    ReceiptSettings original = clip.receipt, off;
    off.setLookAssistEnabled(false);

    kept.queue();
    const bool started = entered.tryAcquire(1, 5000);
    kept.landWithFailedRender();
    const int iconAfterTheFailure = clip.icon;
    pasteLook(clip.receipt, off, rawCorrection);
    kept.session.showKept();
    pasteLook(clip.receipt, original, rawCorrection);
    kept.session.showKept();
    release.release(2);
    const bool arrived = kept.session.waitForDelivered(kept.queued);
    kept.pool.shutdown();
    ASSERT_TRUE(started && arrived);
    ASSERT_EQ(int(PlainPreview), iconAfterTheFailure);
    ASSERT_EQ(2, clip.icon);   // of the job that was queued behind the failure; the older one is out of date
    ASSERT_TRUE(kept.session.counts(clip));
}

// The grade is still landed when the job that was queued behind the failed render delivers.
TEST(ThumbnailStaleResult, IconOwedToALandedGradeComesFromTheNewJobOnly)
{
    struct Owed : KeptSession
    {
        Pool::Job older, newer;
        Owed()
        {
            clip().receipt.setLookAssistFlavor(QStringLiteral("classic"));
            older = iconJob(clip(), 1);
            clip().receipt.setLookAssistGradeLanded(true);
            session.graded.notRendered(reinterpret_cast<quintptr>(&clip()), 0);
            newer = iconJob(clip(), 2);
        }
        void clearTheFlag() { clip().receipt.setLookAssistGradeLanded(false); session.showKept(); }
    };

    Owed owed;
    owed.session.graded.countAgain();   // another default look does not pay the debt
    owed.session.deliver(iconResult(owed.older));
    ASSERT_EQ(int(PlainPreview), owed.clip().icon);
    owed.session.deliver(iconResult(owed.newer));
    ASSERT_EQ(2, owed.clip().icon);
    ASSERT_EQ(0, owed.pool.keptCount());
    owed.session.deliver(iconResult(iconJob(owed.clip(), 3)));   // paid: from here on the landed grade wins again
    ASSERT_EQ(2, owed.clip().icon);

    // The next grade lands and paints: the result for the grade before it is out of date.
    Owed next;
    next.session.land(next.clip(), true);
    next.session.deliver(iconResult(next.newer));
    ASSERT_EQ(0, next.session.painted);
    ASSERT_EQ(0, next.pool.keptCount());

    // The clip has another flavor by now, with its flag copied onto it.
    Owed other;
    other.clip().receipt.setLookAssistFlavor(QStringLiteral("film"));
    other.session.deliver(iconResult(other.newer));
    other.clearTheFlag();
    ASSERT_EQ(int(PlainPreview), other.clip().icon);
    ASSERT_EQ(0, other.pool.keptCount());

    // A clip that takes the address of a removed one owes nothing.
    Owed removed;
    removed.session.graded.forget(reinterpret_cast<quintptr>(&removed.clip()));
    removed.session.deliver(iconResult(removed.newer));
    ASSERT_EQ(0, removed.session.painted);
    ASSERT_EQ(0, removed.pool.keptCount());
}

// Look Assist Off is pasted onto an inactive clip and its Classic job delivers. The original settings are pasted back, and just then
// the picture of the icon cannot be made. The preview that is there stays, and the next look shows the kept result.
TEST(ThumbnailStaleResult, FailedPixmapKeepsThePreviewAndTheKeptResult)
{
    KeptSession kept;
    IconClip &clip = kept.clip();
    clip.receipt.setLookAssistFlavor(QStringLiteral("classic"));
    export_receipt::LookAssistPasteMask rawCorrection;
    rawCorrection.rawCorrectEnable = true;
    ReceiptSettings original = clip.receipt, off;
    off.setLookAssistEnabled(false);

    const Pool::Job job = iconJob(clip, 1);
    pasteLook(clip.receipt, off, rawCorrection);
    kept.session.showKept();
    kept.session.deliver(iconResult(job));
    ASSERT_EQ(1, kept.pool.keptCount());
    kept.session.pixmapFails = true;
    pasteLook(clip.receipt, original, rawCorrection);
    kept.session.showKept();
    ASSERT_EQ(int(PlainPreview), clip.icon);
    ASSERT_FALSE(kept.session.counts(clip));
    ASSERT_EQ(1, kept.pool.keptCount());

    kept.session.pixmapFails = false;
    kept.session.showKept();
    ASSERT_EQ(1, clip.icon);
    ASSERT_TRUE(kept.session.counts(clip));
    ASSERT_EQ(0, kept.pool.keptCount());

    // The same for a result that comes straight from its job, over an icon that is graded already: icon and mark stay.
    kept.session.pixmapFails = true;
    kept.session.deliver(iconResult(iconJob(clip, 2)));
    ASSERT_EQ(1, clip.icon);
    ASSERT_TRUE(kept.session.counts(clip));
    ASSERT_EQ(1, kept.pool.keptCount());
    kept.session.pixmapFails = false;
    kept.session.showKept();
    ASSERT_EQ(2, clip.icon);
}

// The picture of a first result cannot be made, and it is kept. A second result with the same serial paints. The next time that the
// clip is asked about, the first one must not come back over it.
TEST(ThumbnailStaleResult, PaintedResultRetiresTheOneThatWasKeptBefore)
{
    KeptSession kept;
    kept.session.pixmapFails = true;
    kept.session.deliver(iconResult(iconJob(kept.clip(), 1)));
    ASSERT_EQ(1, kept.pool.keptCount());
    kept.session.pixmapFails = false;
    kept.session.deliver(iconResult(iconJob(kept.clip(), 2)));
    ASSERT_EQ(2, kept.clip().icon);
    kept.session.showKept();
    ASSERT_EQ(2, kept.clip().icon);
    ASSERT_EQ(0, kept.pool.keptCount());
}

// The render of a landed grade's icon failed: the smoke waits for the job behind it. A landing whose icon was never tried counts as before.
TEST(ThumbnailStaleResult, LandedGradeCountsOnlyWhenNoIconIsOwed)
{
    KeptSession kept;
    kept.session.land(kept.clip(), false);
    ASSERT_TRUE(kept.session.counts(kept.clip()));
    kept.clip().receipt.setLookAssistGradeLanded(true);
    kept.session.graded.notRendered(reinterpret_cast<quintptr>(&kept.clip()), 0);
    ASSERT_FALSE(kept.session.counts(kept.clip()));
    kept.session.deliver(iconResult(iconJob(kept.clip(), 1)));
    ASSERT_EQ(1, kept.clip().icon);
    ASSERT_TRUE(kept.session.counts(kept.clip()));
}

// The clip is owed the icon of its own grade, and a graded receipt of another clip is pasted onto it whole. The look has the same
// name, but the grade is another one: the job of the first grade must not stand in for it.
TEST(ThumbnailStaleResult, PastedGradeGetsNoIconOfTheGradeBeforeIt)
{
    KeptSession kept;
    IconClip &clip = kept.clip();
    clip.receipt.setLookAssistFlavor(QStringLiteral("classic"));
    ReceiptSettings original = clip.receipt, graded = clip.receipt, off;
    graded.setLookAssistBaselineValid(true);
    graded.setLookAssistGradeLanded(true);
    off.setLookAssistEnabled(false);
    export_receipt::LookAssistPasteMask rawCorrection;
    rawCorrection.rawCorrectEnable = true;
    const export_receipt::LookAssistPasteMask whole{ true, true, true, true, true, true, true, true, true, true, true, true };

    clip.receipt.setLookAssistGradeLanded(true);
    kept.session.graded.notRendered(reinterpret_cast<quintptr>(&clip), 0);
    const Pool::Job job = iconJob(clip, 1);
    pasteLook(clip.receipt, graded, whole);
    ASSERT_TRUE(clip.receipt.lookAssistGradeLanded());
    kept.session.deliver(iconResult(job));
    kept.session.showKept();
    ASSERT_EQ(int(PlainPreview), clip.icon);
    ASSERT_EQ(1, kept.pool.keptCount());

    // The pasted flag goes, and the clip asks for the look of the job again.
    pasteLook(clip.receipt, off, rawCorrection);
    pasteLook(clip.receipt, original, rawCorrection);
    kept.session.showKept();
    ASSERT_EQ(1, clip.icon);

    // A grade that lands here after a paste is the clip's own again.
    pasteLook(clip.receipt, graded, whole);
    clip.receipt.setLookAssistGradeLanded(true);
    kept.session.graded.notRendered(reinterpret_cast<quintptr>(&clip), 0);
    kept.session.deliver(iconResult(iconJob(clip, 2)));
    ASSERT_EQ(2, clip.icon);
}

// Two jobs were made for one owed icon: the picture of the first could not be made at once and was kept, and the same default look was
// chosen again. The kept one paints and pays. Then a paste of the exposure alone clears the landed flag and leaves the serial. The second
// result is for the same grade: it neither paints over the icon nor waits for a switch.
TEST(ThumbnailStaleResult, IconOfAGradeIsPaintedOnceEvenAfterAPasteClearedItsFlag)
{
    for (const bool offWhenItArrives : {false, true})
    {
        KeptSession kept;
        IconClip &clip = kept.clip();
        clip.receipt.setLookAssistGradeLanded(true);
        kept.session.graded.notRendered(reinterpret_cast<quintptr>(&clip), 7);
        const Pool::Job first = iconJob(clip, 1), second = iconJob(clip, 2);
        kept.session.pixmapFails = true;
        kept.session.deliver(iconResult(first));
        kept.pool.cancelAll(true);
        kept.session.pixmapFails = false;
        kept.session.showKept();
        ASSERT_EQ(1, clip.icon);

        ReceiptSettings source;
        source.setExposure(25);
        export_receipt::LookAssistPasteMask exposureOnly;
        exposureOnly.exposure = true;
        pasteLook(clip.receipt, source, exposureOnly);
        ASSERT_FALSE(clip.receipt.lookAssistGradeLanded());
        clip.receipt.setLookAssistEnabled(!offWhenItArrives);
        kept.session.deliver(iconResult(second));
        ASSERT_EQ(0, kept.pool.keptCount());
        kept.switchOn();
        ASSERT_EQ(1, clip.icon);
        ASSERT_EQ(1, kept.session.painted);
        ASSERT_TRUE(kept.session.counts(clip));

        // A job that starts from the cleared receipt is no job of that grade: it paints, as before.
        kept.session.deliver(iconResult(iconJob(clip, 3)));
        ASSERT_EQ(3, clip.icon);
    }
}

// Classic lands and the render of its icon fails. Look Assist goes off, another look is chosen, and it goes on again, all before the
// job for that icon delivers. No grade is landed now and the serial is the same, but the clip asks for another look: the icon stays, and
// the debt stays too, so that the next landing pays it, also a fallback that renders only an owed icon.
TEST(ThumbnailStaleResult, OwedIconOfAnotherLookIsNotPaintedAfterTheSwitch)
{
    for (const bool otherFlavor : {false, true})
        for (const bool otherDynamic : {false, true})
            for (const bool offWhenItArrives : {false, true})
            {
                KeptSession kept;
                IconClip &clip = kept.clip();
                const quintptr key = reinterpret_cast<quintptr>(&clip);
                clip.receipt.setLookAssistFlavor(QStringLiteral("classic"));
                clip.receipt.setLookAssistGradeLanded(true);
                kept.session.graded.notRendered(key, 0);
                const Pool::Job owed = iconJob(clip, 1);

                clip.receipt.setLookAssistEnabled(false);
                clip.receipt.setLookAssistGradeLanded(false);
                if (otherFlavor) clip.receipt.setLookAssistFlavor(QStringLiteral("film"));
                if (otherDynamic) clip.receipt.setLookAssistDynamic(!clip.receipt.lookAssistDynamic());
                if (offWhenItArrives) kept.session.deliver(iconResult(owed));
                kept.switchOn();
                if (!offWhenItArrives) kept.session.deliver(iconResult(owed));

                const bool wanted = !otherFlavor && !otherDynamic;
                ASSERT_EQ(wanted ? 1 : int(PlainPreview), clip.icon);
                ASSERT_EQ(!wanted, kept.session.graded.owed(key));
                ASSERT_EQ(0, kept.pool.keptCount());

                // A job that starts from the cleared receipt shows the look of now: it paints and pays.
                kept.session.deliver(iconResult(iconJob(clip, 2)));
                ASSERT_EQ(2, clip.icon);
                ASSERT_FALSE(kept.session.graded.owed(key));
            }

    // The job of a clip without a landed grade is not asked for its look: another flavor chosen meanwhile leaves it as it was before.
    KeptSession ordinary;
    const Pool::Job made = iconJob(ordinary.clip(), 3);
    ordinary.clip().receipt.setLookAssistFlavor(QStringLiteral("film"));
    ordinary.session.deliver(iconResult(made));
    ASSERT_EQ(3, ordinary.clip().icon);
}

// The render of a landed grade's icon fails, and `jobs` jobs are queued for it (a chosen default look queues one more). The first
// `failures` runs end without a picture, every second one with an exception. Each round of the gate holds both threads at once, so every
// job from before it has ended and whatever that job queued stands behind it.
namespace
{
struct OwedTries { int runs = 0; int painted = 0; bool held = true; };
OwedTries runOwedJobs(int jobs, int failures, int landings = 1)
{
    std::atomic<int> runs{0};
    QSemaphore atGate, open;
    KeptSession kept;
    kept.pool.runJob = [&](const Pool::Job &task, const std::function<bool()> &)
    {
        if (task.clipPtrKey == 1)
        {
            atGate.release();
            open.tryAcquire(1, 10000);
            return Pool::Result{};
        }
        const int run = ++runs;
        if (run > failures) return iconResult(task);
        if (run % 2 == 0) throw std::bad_alloc();
        return Pool::Result{};
    };
    OwedTries seen;
    for (int landing = 0; landing < landings; ++landing)
    {
        kept.landWithFailedRender();
        for (int i = 1; i < jobs; ++i) kept.queue();
        for (int round = 0; round < 4; ++round)
        {
            for (int i = 0; i < 2; ++i) kept.pool.enqueue(job(1));
            if (round) open.release(2);
            seen.held = seen.held && atGate.tryAcquire(2, 10000);
        }
        open.release(2);
    }
    QCoreApplication::processEvents();
    kept.pool.shutdown();
    seen.runs = runs.load();
    seen.painted = kept.session.painted;
    return seen;
}
}

// The private open of the job is refused once, by a file that another program holds, and the reason is gone right after it.
TEST(ThumbnailStaleResult, FailedJobForAnOwedIconIsQueuedOnceMore)
{
    const OwedTries tries = runOwedJobs(1, 1);
    ASSERT_TRUE(tries.held);
    ASSERT_EQ(2, tries.runs);
    ASSERT_EQ(1, tries.painted);
}

// The bound, on both sides of it: one second try for each grade, whatever the number of its jobs and failures, and one for the next grade.
TEST(ThumbnailStaleResult, OwedIconGetsOneSecondTryForEachGrade)
{
    for (const int jobs : {1, 2, 4})
        for (int failures = 0; failures <= 2 * jobs + 1; ++failures)
        {
            const OwedTries tries = runOwedJobs(jobs, failures);
            const int allowed = jobs + (failures > 0 ? 1 : 0);
            ASSERT_TRUE(tries.held);
            ASSERT_EQ(allowed, tries.runs);
            ASSERT_EQ(allowed > failures ? 1 : 0, tries.painted);
        }
    for (const int landings : {1, 2, 4})
    {
        const OwedTries tries = runOwedJobs(1, 1000, landings);
        ASSERT_TRUE(tries.held);
        ASSERT_EQ(2 * landings, tries.runs);
        ASSERT_EQ(0, tries.painted);
    }
}

namespace
{
// How one run of a job ends. The pause comes not at all, after the job has looked for it for the last time (so the thread sees it and the
// job did not), or while the job still looks.
enum class Ending { Fails, FailsThenPause, StoppedByPause, ThrowsAfterPause };

// The callback of the worker. The thread holds one copy while it serves a job, and that copy goes after the job was judged and queued
// again or not. So its end is the moment at which a test may end the pause: a fixed point, not a sleep.
struct EndOfPass
{
    IconSession *session;
    QSemaphore *ended;
    bool copied = false;
    EndOfPass(IconSession *to, QSemaphore *signal) : session(to), ended(signal) {}
    EndOfPass(const EndOfPass &other) : session(other.session), ended(other.ended), copied(true) {}
    ~EndOfPass() { if (copied) ended->release(); }
    void operator()(const Pool::Result &result) const { session->deliver(result); }
};

// These must outlive the worker's threads, so they are a base in front of it.
struct EndingSignals
{
    QSemaphore ended, atGate, open;
    std::atomic<int> runs{0};
    std::vector<Ending> endings;
    bool refuseTheQueue = false;
};

// One clip whose job ends as the list says, run after run, and gives its picture when the list is used up.
struct EndingSession : EndingSignals, KeptSession
{
    explicit EndingSession(std::vector<Ending> list, bool refuse = false)
    {
        endings = std::move(list);
        refuseTheQueue = refuse;
        pool.setCallback(&receiver, EndOfPass(&session, &ended));
        ended.tryAcquire(ended.available());
        pool.runJob = [this](const Pool::Job &task, const std::function<bool()> &cancel)
        {
            if (task.clipPtrKey == 1)
            {
                atGate.release();
                open.tryAcquire(1, 10000);
                return Pool::Result{};
            }
            const int run = runs++;
            if (run >= int(endings.size())) return iconResult(task);
            refuseQueueMemory = refuseTheQueue;
            if (endings[run] == Ending::Fails) return Pool::Result{};
            pool.setPaused(true);
            if (endings[run] == Ending::FailsThenPause) return Pool::Result{};
            cancel();
            if (endings[run] == Ending::ThrowsAfterPause) throw std::bad_alloc();
            return Pool::Result{};
        };
    }
    // Waits until the thread is done with each of the first `count` runs, and ends the pause of each.
    bool finishRuns(int count)
    {
        for (int run = 0; run < count; ++run)
        {
            if (!ended.tryAcquire(1, 10000)) return false;
            if (endings[run] != Ending::Fails) pool.setPaused(false);
        }
        return true;
    }
    // Both threads at once: so both are there, and every job from before has ended together with whatever it queued.
    bool holdBothThreads()
    {
        for (int i = 0; i < 2; ++i) pool.enqueue(job(1));
        const bool held = atGate.tryAcquire(2, 10000);
        open.release(2);
        QCoreApplication::processEvents();
        return held;
    }
};

// The runs that a list of endings allows. A job that is owed to a landed grade has one second try, and a real failure uses it up whatever
// the pause does. A pause that stopped the job is no failure. A job of an ungraded clip comes back behind a pause only, as before.
// secondTryUsed: the second try is gone before the first run, and that is also so for an owed job that never got one.
int allowedRuns(const std::vector<Ending> &endings, bool owed, bool secondTryUsed = false)
{
    for (int run = 0; run < int(endings.size()); ++run)
    {
        if (!owed && endings[run] == Ending::Fails) return run + 1;
        if (!owed || endings[run] == Ending::StoppedByPause) continue;
        if (secondTryUsed) return run + 1;
        secondTryUsed = true;
    }
    return int(endings.size()) + 1;
}
}

// Every order of one to four endings. The one that was wrong: two failed tries, and Play is pressed right after the second one.
TEST(ThumbnailStaleResult, PauseGivesAnOwedIconNoFurtherTry)
{
    ASSERT_EQ(2, allowedRuns({Ending::Fails, Ending::FailsThenPause}, true));
    ASSERT_EQ(3, allowedRuns({Ending::Fails, Ending::StoppedByPause}, true));
    int cases = 0;
    for (const bool owed : {true, false})
        for (int length = 1; length <= 4; ++length)
            for (int number = 0; number < 1 << (2 * length); ++number)
            {
                std::vector<Ending> endings;
                for (int i = 0; i < length; ++i) endings.push_back(static_cast<Ending>((number >> (2 * i)) & 3));
                const int allowed = allowedRuns(endings, owed);
                EndingSession tries(endings);
                if (owed) tries.landWithFailedRender(); else tries.queue();
                ASSERT_TRUE(tries.finishRuns(qMin(allowed, length)));
                ASSERT_TRUE(tries.holdBothThreads());
                ASSERT_EQ(allowed, tries.runs.load());
                ASSERT_EQ(allowed > length ? 1 : 0, tries.session.painted);
                ++cases;
            }
    ASSERT_EQ(680, cases);
}

// The landing found no memory for the second try, so its job has none. A pause right behind a real failure must not stand in for it: the
// first failure ends the job, and the icon stays owed. A pause that stopped the job still uses up nothing.
TEST(ThumbnailStaleResult, OwedJobWithoutASecondTryEndsAtItsFirstFailure)
{
    ASSERT_EQ(1, allowedRuns({Ending::FailsThenPause}, true, true));
    ASSERT_EQ(2, allowedRuns({Ending::StoppedByPause, Ending::Fails}, true, true));
    int cases = 0;
    for (int length = 1; length <= 4; ++length)
        for (int number = 0; number < 1 << (2 * length); ++number)
        {
            std::vector<Ending> endings;
            for (int i = 0; i < length; ++i) endings.push_back(static_cast<Ending>((number >> (2 * i)) & 3));
            const int allowed = allowedRuns(endings, true, true);
            EndingSession tries(endings);
            const quintptr key = reinterpret_cast<quintptr>(&tries.clip());
            ASSERT_TRUE(refuseRequest(0, [&]() { tries.landWithFailedRender(); }) != 0 && !refusalCameOut);
            ASSERT_TRUE(tries.session.graded.secondTryUsed(key) == nullptr);
            ASSERT_TRUE(tries.finishRuns(qMin(allowed, length)));
            ASSERT_TRUE(tries.holdBothThreads());
            ASSERT_EQ(allowed, tries.runs.load());
            ASSERT_EQ(allowed > length ? 1 : 0, tries.session.painted);
            ASSERT_EQ(allowed <= length, tries.session.graded.owed(key));
            ++cases;
        }
    ASSERT_EQ(340, cases);
}

// The queue gets no memory for the job that comes back. The icon stays owed, both threads go on, and the next job for the clip pays it.
// The source is asked first, because without the catch around the whole pass the jobs below would end this process.
TEST(ThumbnailStaleResult, JobThatCannotBeQueuedAgainEndsNoThread)
{
    const QString loop = codeBetween("platform/qt/SessionThumbnailLookAssistWorker.h",
        QStringLiteral("void workerLoop(Worker &worker)"), QStringLiteral("static Result runJob("));
    ASSERT_EQ(1, loop.count(QStringLiteral("while (true) try { std::unique_lock<std::mutex> lock(m_mutex); ")));
    ASSERT_TRUE(loop.endsWith(QStringLiteral("Qt::QueuedConnection); } } catch (...) { } } #ifndef MLV_THUMBNAIL_JOB_TEST")));
    // Nothing that needs memory stands before the question whether to stop: without any memory the threads still end.
    ASSERT_TRUE(loop.contains(QStringLiteral(
        "if (m_stopped->load(std::memory_order_acquire)) break; Job job = std::move(m_queue.front()); m_queue.pop_front(); ")));

    static_assert(sizeof(Pool::Job) >= 512, "the queue asks for memory with every job");
    for (const Ending ending : {Ending::Fails, Ending::FailsThenPause, Ending::StoppedByPause, Ending::ThrowsAfterPause})
    {
        const int refusals = queueMemoryRefusals.load();
        EndingSession tries({ending}, true);
        const quintptr key = reinterpret_cast<quintptr>(&tries.clip());
        tries.landWithFailedRender();
        ASSERT_TRUE(tries.finishRuns(1));
        ASSERT_TRUE(tries.holdBothThreads());
        ASSERT_EQ(refusals + 1, queueMemoryRefusals.load());
        ASSERT_EQ(1, tries.runs.load());
        ASSERT_TRUE(tries.session.graded.owed(key));
        ASSERT_EQ(int(PlainPreview), tries.clip().icon);
        tries.queue();
        ASSERT_TRUE(tries.holdBothThreads());
        ASSERT_EQ(2, tries.clip().icon);
        ASSERT_FALSE(tries.session.graded.owed(key));
    }
}

// A grade lands, its icon cannot be made, and there is no memory for the debt or for the job. The first part reads source text: the branch
// of the landing is caught as a whole, the debt is there before a mark goes, and keeping a result stands in a catch. The second part
// refuses the real queue: the icon stays owed, and the next job pays it. No memory for the second try or the debt itself: the next rows.
TEST(ThumbnailStaleResult, LandingWithoutMemoryForItsJobKeepsTheIconOwed)
{
    ASSERT_TRUE(codeBetween("platform/qt/MainWindow.cpp",
        QStringLiteral("const int thumbFrame = m_lastLookAssistAnalysisFrame"),
        QStringLiteral("void MainWindow::enqueueSessionThumbnailLookAssist(")).endsWith(QStringLiteral(
        "else try { m_preGradedThumbnailClips.notRendered( reinterpret_cast<quintptr>( activeClip ), thumbFrame ); "
        "targetReceipt->setLookAssistFlavor( m_lookAssistFlavorOutcome.receiptValue( targetReceipt, targetReceipt->lookAssistFlavor() ) ); "
        "enqueueSessionThumbnailLookAssist( activeClip ); } catch( ... ) { } }")));
    ASSERT_TRUE(codeBetween("platform/qt/LookAssistLifecyclePolicy.h",
        QStringLiteral("void notRendered("), QStringLiteral("void dropped(")).endsWith(QStringLiteral(
        "{ Debt debt = { frame, nullptr }; try { debt.secondTryUsed = std::make_shared<std::atomic<bool>>( false ); } "
        "catch( const std::bad_alloc & ) {} m_owed[clip] = debt; m_graded.remove( clip ); m_counted.remove( clip ); }")));
    ASSERT_TRUE(codeBetween("platform/qt/SessionThumbnailLookAssistWorker.h",
        QStringLiteral("void keepForSwitch("), QStringLiteral("void forgetKept(")).endsWith(QStringLiteral(
        "{ try { m_kept.insert(result.clipPtrKey, result); } catch (...) {} }")));

    KeptSession kept;
    const quintptr key = reinterpret_cast<quintptr>(&kept.clip());
    kept.pool.runJob = [](const Pool::Job &task, const std::function<bool()> &) { return iconResult(task); };
    bool refused = false;
    refuseQueueMemory = true;
    try { kept.landWithFailedRender(); }
    catch (const std::bad_alloc &) { refused = true; }
    refuseQueueMemory = false;
    ASSERT_TRUE(refused);
    ASSERT_TRUE(kept.session.graded.owed(key));
    ASSERT_FALSE(kept.session.counts(kept.clip()));
    kept.queue();
    ASSERT_TRUE(kept.session.waitForDelivered(1));
    ASSERT_EQ(1, kept.session.delivered);
    ASSERT_EQ(2, kept.clip().icon);
    ASSERT_FALSE(kept.session.graded.owed(key));
}

// Only the retry token finds no memory. The debt of this landing is noted all the same, with its own frame: without it the icon of the
// older look would count as done, and an older debt of the clip would stand for this one and show its old frame. The job has no second try.
TEST(ThumbnailStaleResult, LandingWithoutMemoryForTheSecondTryStillOwesItsIcon)
{
    look_assist_lifecycle::GradedThumbnailClips graded;
    graded.notRendered(1, 3);
    ASSERT_TRUE(graded.secondTryUsed(1) != nullptr);
    // The entry of this clip is there already, so the token is all that the next debt asks memory for.
    const std::size_t tokenSize = refuseRequest(0, [&]() { graded.notRendered(1, 7); });
    ASSERT_TRUE(tokenSize != 0 && !refusalCameOut);
    ASSERT_EQ(7, graded.owedFrame(1));
    ASSERT_TRUE(graded.secondTryUsed(1) == nullptr);   // and not the one of the older debt
    ASSERT_EQ(std::size_t(0), refuseRequest(1, [&]() { graded.notRendered(1, 8); }));
    ASSERT_TRUE(graded.secondTryUsed(1) != nullptr);
    // A clip without a debt asks for its token first, and for its entry after that.
    graded.painted(2);
    ASSERT_EQ(tokenSize, refuseRequest(0, [&]() { graded.notRendered(2, 7); }));
    ASSERT_FALSE(refusalCameOut || graded.counts(2));
    ASSERT_EQ(7, graded.owedFrame(2));

    // The session: the icon from before does not count, and the job of this landing runs and pays.
    KeptSession kept;
    IconClip &clip = kept.clip();
    kept.pool.runJob = [](const Pool::Job &task, const std::function<bool()> &) { return iconResult(task); };
    kept.session.deliver(iconResult(iconJob(clip, 9)));
    ASSERT_EQ(tokenSize, refuseRequest(0, [&]() { kept.landWithFailedRender(); }));
    ASSERT_FALSE(refusalCameOut || kept.session.counts(clip));
    ASSERT_TRUE(kept.session.waitForDelivered(2));
    ASSERT_EQ(1, clip.icon);
    ASSERT_TRUE(kept.session.counts(clip));
}

// The memory for the debt itself is refused, apart from the retry token and the queue of the rows above: every request of noting it, one
// after the other, while the table of debts grows several times. The clip is then as it was before the landing: the mark of its icon, its
// place in the count, and no debt that is only half there. The debts of the other clips stay too.
TEST(ThumbnailStaleResult, LandingWithoutMemoryForTheDebtLeavesTheMarks)
{
    using Clips = look_assist_lifecycle::GradedThumbnailClips;
    Clips clips;
    int insertions = 0, insertionsOfTheFirst = 0;
    const int count = 300;
    for (int clip = 1; clip <= count; ++clip)
    {
        const quintptr key = quintptr(clip) * 64;
        clips.painted(key);
        for (int request = 1;; ++request)   // request 0 is the retry token: the row above
        {
            const std::size_t refused = refuseRequest(request, [&]() { clips.notRendered(key, clip); });
            if (refused == 0) break;
            ++insertions;
            ASSERT_TRUE(refusalCameOut);
            ASSERT_TRUE(clips.counts(key));
            ASSERT_FALSE(clips.owed(key));
            Clips later = clips;   // another default look, and then a dropped result: only the mark of the icon counts the clip again
            later.countAgain();
            later.dropped(key);
            ASSERT_TRUE(later.counts(key));
            for (int other = 1; other < clip; ++other) ASSERT_EQ(other, clips.owedFrame(quintptr(other) * 64));
        }
        if (clip == 1) insertionsOfTheFirst = insertions;
        ASSERT_FALSE(clips.counts(key));
        ASSERT_EQ(clip, clips.owedFrame(key));
        ASSERT_TRUE(clips.secondTryUsed(key) != nullptr);
    }
    ASSERT_TRUE(insertionsOfTheFirst > 0);
    ASSERT_TRUE(insertions > insertionsOfTheFirst);   // the table has grown on the way

    // What the session shows: the icon from before stays and its clip counts by the landed flag, no job is queued, and the next landing pays.
    KeptSession kept;
    IconClip &clip = kept.clip();
    const quintptr key = reinterpret_cast<quintptr>(&clip);
    kept.pool.runJob = [](const Pool::Job &task, const std::function<bool()> &) { return iconResult(task); };
    kept.session.deliver(iconResult(iconJob(clip, 9)));
    ASSERT_TRUE(refuseRequest(1, [&]() { kept.landWithFailedRender(); }) != 0 && refusalCameOut);
    ASSERT_EQ(0, kept.queued);
    ASSERT_EQ(9, clip.icon);
    ASSERT_TRUE(kept.session.counts(clip) && !kept.session.graded.owed(key));
    kept.landWithFailedRender();
    ASSERT_TRUE(kept.session.graded.owed(key));
    ASSERT_TRUE(kept.session.waitForDelivered(2));
    ASSERT_EQ(1, clip.icon);
    ASSERT_TRUE(kept.session.counts(clip) && !kept.session.graded.owed(key));
}

// The window hands its callback to the worker once, and a landing without memory is caught. So the callback counts as handed over only
// behind that call: else the app would go on, and no icon job would ever reach the window again. The first part reads source text. The
// second part refuses the worker each memory request of that call, and the same call later does all of it. The guard of the receiver gets
// its memory inside the Qt library, so that one request is not refused here.
TEST(ThumbnailStaleResult, CallbackThatFoundNoMemoryIsHandedOverLater)
{
    const QString wire = codeBetween("platform/qt/MainWindow.cpp",
        QStringLiteral("if( !m_sessionThumbnailLookAssistCallbackWired )"), QStringLiteral("SessionThumbnailLookAssistWorker::Job job;"));
    ASSERT_TRUE(wire.startsWith(QStringLiteral(
        "if( !m_sessionThumbnailLookAssistCallbackWired ) { m_sessionThumbnailLookAssistWorker.setCallback( this, ")));
    ASSERT_TRUE(wire.endsWith(QStringLiteral("viewport()->update(); } ); m_sessionThumbnailLookAssistCallbackWired = true; }")));
    ASSERT_EQ(1, wire.count(QStringLiteral("m_sessionThumbnailLookAssistCallbackWired = true;")));

    QObject receiver;
    IconSession session;
    const Pool::CompletionCallback callback = [&session](const Pool::Result &result) { session.deliver(result); };
    Pool pool;
    pool.runJob = [](const Pool::Job &task, const std::function<bool()> &) { return iconResult(task); };
    int refusals = 0;
    for (; refuseRequest(refusals, [&]() { pool.setCallback(&receiver, callback); }) != 0; ++refusals) ASSERT_TRUE(refusalCameOut);
    ASSERT_TRUE(refusals > 0);
    pool.enqueue(iconJob(*session.clips.front(), 1));
    ASSERT_TRUE(session.waitForDelivered(1));
    ASSERT_EQ(1, session.clips.front()->icon);
}

// The console suite does not link the raw stage. Its count for this thread is kept here, and the renderers of the row below move it.
static thread_local uint64_t rawStageRuns = 0;
uint64_t llrpGetRunGenerationForCurrentThread(void) { return rawStageRuns; }

// Renderers that a test puts in, and no clip: one that reports success without a frame, one that reads a frame, one that reads several,
// and one whose frame was read by another thread. That the real count moves once for each run is held by the pipeline tests.
TEST(ThumbnailStaleResult, RendererThatReadsNoFrameIsSeen)
{
    int calls = 0;
    ASSERT_FALSE(Pool::readsAFrame([&]() { ++calls; }));
    ASSERT_TRUE(Pool::readsAFrame([&]() { ++calls; ++rawStageRuns; }));
    ASSERT_TRUE(Pool::readsAFrame([&]() { ++calls; rawStageRuns += 3; }));
    ASSERT_FALSE(Pool::readsAFrame([&]() { ++calls; std::thread([]() { ++rawStageRuns; }).join(); }));
    ASSERT_EQ(4, calls);
}

// A source row, no live run: the renderer reports success also over the black picture of a frame that it could not read. The raw stage
// counts its runs, and it runs on this thread behind every frame that was read and behind no other one. So a job for an owed icon has
// no success when that count did not move. The jobs of ungraded clips are as before.
TEST(ThumbnailStaleResult, UnreadFramePaysNoOwedIcon)
{
    const QString job = codeBetween("platform/qt/SessionThumbnailLookAssistWorker.h",
        QStringLiteral("static Result runJob("), QStringLiteral("#endif"));
    ASSERT_TRUE(job.contains(QStringLiteral(
        "if (!isCancelled() && !readsAFrame([&]() { renderIcon(mlv, proc, cores, result); })) result.success = false; return result; }")));
    ASSERT_EQ(1, job.count(QStringLiteral("readsAFrame(")));
    const QString read = codeBetween("src/mlv/video_mlv.c",
        QStringLiteral("int getMlvRawFrameProcessedUint16(mlvObject_t * video,"), QStringLiteral("/* Unpacks the bits of a frame"));
    const int unread = read.indexOf(QStringLiteral(
        "if(getMlvRawFrameUint16(video, frameIndex, outputFrame)) { memset(outputFrame, 0, output_frame_size); "
        "mlv_stage_timing_note(\"raw_uint16\", frameIndex, unpack_start); return 1; }"));
    ASSERT_TRUE(unread >= 0);
    ASSERT_TRUE(unread < read.indexOf(QStringLiteral("applyLLRawProcObject(video, outputFrame, output_frame_size);")));
}

// This row reads source text, as the rows below: the icon that is owed to a landed grade is asked for without a new grade, whatever kind
// of landing it was, and the job leaves with the receipt as it is before it measures anything.
TEST(ThumbnailStaleResult, OwedIconShowsTheLandedReceiptWithoutANewGrade)
{
    const QString enqueue = codeBetween("platform/qt/MainWindow.cpp",
        QStringLiteral("void MainWindow::enqueueSessionThumbnailLookAssist( ClipInformation *clip )"),
        QStringLiteral("void MainWindow::showKeptSessionThumbnails( void )"));
    ASSERT_TRUE(enqueue.contains(QStringLiteral("job.initialReceipt = *clipReceipt; job.plainLook = standsInForLanded; ")));
    ASSERT_EQ(1, enqueue.count(QStringLiteral("job.initialReceipt")));
    const QString job = codeBetween("platform/qt/SessionThumbnailLookAssistWorker.h",
        QStringLiteral("static Result runJob("), QStringLiteral("#endif"));
    const int plain = job.indexOf(QStringLiteral(
        "result.analysisFrame = analysisFrame; if (job.plainLook) { "
        "if (!ReceiptApplier::applyLookAssistGradeToProcessing(&result.gradedReceipt, proc)) return result; "
        "processingSetWhiteBalance(proc, result.gradedReceipt.temperature(), result.gradedReceipt.tint() / 10.0); "
        "if (!isCancelled() && !readsAFrame([&]() { renderIcon(mlv, proc, cores, result); })) result.success = false; return result; }"));
    ASSERT_TRUE(plain >= 0);
    ASSERT_TRUE(plain < job.indexOf(QStringLiteral("get_area_average_downscale_raw_thumnail(")));
    ASSERT_EQ(2, job.count(QStringLiteral("renderIcon(mlv, proc, cores, result);")));
}

// A source row: a clip that is owed an icon and then gets a graded receipt pasted onto it starts no job, as before this change. The
// job would start from the pasted sliders and stretch.
TEST(ThumbnailStaleResult, PastedGradeStartsNoJobForAnOwedIcon)
{
    ASSERT_TRUE(codeBetween("platform/qt/MainWindow.cpp",
        QStringLiteral("void MainWindow::enqueueSessionThumbnailLookAssist( ClipInformation *clip )"),
        QStringLiteral("m_sessionThumbnailLookAssistCallbackWired")).contains(QStringLiteral(
        "( standsInForLanded && ( clipReceipt->lookAssistGradePasted() "
        "|| !m_preGradedThumbnailClips.owed( reinterpret_cast<quintptr>( clip ) ) ) ) ) { return; }")));
}

// A source row: the frame of the landed grade goes with the debt into the job, and the job looks for a frame only without one.
TEST(ThumbnailStaleResult, OwedIconShowsTheFrameOfTheLandedGrade)
{
    const char *window = "platform/qt/MainWindow.cpp";
    ASSERT_TRUE(codeBetween(window, QStringLiteral("const int thumbFrame = m_lastLookAssistAnalysisFrame"),
        QStringLiteral("void MainWindow::enqueueSessionThumbnailLookAssist(")).contains(QStringLiteral(
        "m_preGradedThumbnailClips.notRendered( reinterpret_cast<quintptr>( activeClip ), thumbFrame );")));
    ASSERT_TRUE(codeBetween(window, QStringLiteral("SessionThumbnailLookAssistWorker::Job job;"),
        QStringLiteral("void MainWindow::showKeptSessionThumbnails( void )")).contains(QStringLiteral(
        "if( standsInForLanded ) job.iconFrame = m_preGradedThumbnailClips.owedFrame( job.clipPtrKey );")));
    ASSERT_TRUE(codeBetween("platform/qt/SessionThumbnailLookAssistWorker.h",
        QStringLiteral("static Result runJob("), QStringLiteral("#endif")).contains(QStringLiteral(
        "const int analysisFrame = job.iconFrame >= 0 ? job.iconFrame : ReceiptApplier::useManualDualIsoAnchor(mlv) ? ")));
}

// A source row: a safety fallback that recovers no floor leaves the icon alone, as before, unless the clip is still owed one. The
// landing has put the job of the older grade out of date, so nothing else would pay it.
TEST(ThumbnailStaleResult, FallbackLandingPaysAnIconThatIsStillOwed)
{
    const char *window = "platform/qt/MainWindow.cpp";
    ASSERT_TRUE(codeBetween(window, QStringLiteral("void MainWindow::refreshActiveClipLookAssistThumbnail("),
        QStringLiteral("const int thumbFrame = m_lastLookAssistAnalysisFrame")).contains(QStringLiteral(
        "if( onlyWhenOwed && !m_preGradedThumbnailClips.owed( reinterpret_cast<quintptr>( activeClip ) ) ) return;")));
    ASSERT_TRUE(codeBetween(window, QStringLiteral("void MainWindow::applyLookAssistToReceipt("),
        QStringLiteral("QStringLiteral(\"revert\")")).contains(QStringLiteral(
        "refreshActiveClipLookAssistThumbnail( receipt, !recoveredFloor );")));
}

// An exception that leaves the thread ends the app, so the job is caught where the thread calls it: it has no result, and both threads
// go on. The source is asked first, because without the catch the jobs below would end this process.
TEST(ThumbnailStaleResult, JobThatThrowsIsCaughtInTheThread)
{
    ASSERT_TRUE(codeBetween("platform/qt/SessionThumbnailLookAssistWorker.h",
        QStringLiteral("void workerLoop(Worker &worker)"), QStringLiteral("static void renderIcon(")).contains(QStringLiteral(
        "try { if (!isCancelledOrPaused()) result = runJob(job, isCancelledOrPaused); } catch (...) { failed = true; }")));

    KeptSession kept;
    QSemaphore thrown;
    bool allThrown = false;
    kept.pool.runJob = [&](const Pool::Job &task, const std::function<bool()> &)
    {
        if (task.clipPath.toInt() > 4)
        {
            allThrown = thrown.tryAcquire(4, 5000);
            return iconResult(task);
        }
        thrown.release();
        throw std::bad_alloc();
    };
    for (int i = 0; i < 5; ++i) kept.queue();   // more that throw than there are threads, then a good one
    const bool arrived = kept.session.waitForDelivered(1);
    kept.pool.shutdown();
    ASSERT_TRUE(arrived && allThrown);
    ASSERT_EQ(1, kept.session.delivered);
    ASSERT_EQ(5, kept.clip().icon);
}

// The window cannot be built headless, so the other rows read source text. Each one catches a change of the text it quotes,
// and nothing else: text that is there can still be skipped at run time (a `return` between two quotes is not seen).
// This row: the quoted decision, that it comes before the one icon write, that a picture which could not be made leaves right before
// that write, and that the mark stands right behind it.
TEST(ThumbnailStaleResult, WindowDecidesBeforeItMarksOrPaintsTheClip)
{
    const QString code = codeBetween("platform/qt/MainWindow.cpp",
        QStringLiteral("void MainWindow::enqueueSessionThumbnailLookAssist( ClipInformation *clip )"),
        QStringLiteral("void MainWindow::setPreviewMode( void )"));
    const int decide = code.indexOf(QStringLiteral(
        "if( !targetClip || !targetClip->getReceipt() || targetRow < 0 ) return; "
        "ReceiptSettings *targetReceipt = targetClip->getReceipt(); "
        "const bool iconOwed = m_preGradedThumbnailClips.owed( result.clipPtrKey ); "
        "if( look_assist_lifecycle::landedIconIsPaid( result.gradedReceipt, iconOwed ) ) "
        "{ m_preGradedThumbnailClips.dropped( result.clipPtrKey ); return; } "
        "const bool sameLook = look_assist_lifecycle::sameThumbnailLook( result.gradedReceipt, *targetReceipt, m_defaultLookAssistFlavor ); "
        "const bool standsIn = iconOwed && !targetReceipt->lookAssistGradePasted() && sameLook; "
        "if( !look_assist_lifecycle::keepThumbnailResult( result.gradedReceipt, *targetReceipt, standsIn, sameLook ) ) "
        "{ m_preGradedThumbnailClips.dropped( result.clipPtrKey ); "
        "if( look_assist_lifecycle::thumbnailWaitsForSwitch( result.gradedReceipt, *targetReceipt, iconOwed ) ) "
        "m_sessionThumbnailLookAssistWorker.keepForSwitch( result ); return; } "
        "const double hStretch = "));
    const int paint = code.indexOf(QStringLiteral(
        "if( pic.isNull() ) { m_sessionThumbnailLookAssistWorker.keepForSwitch( result ); return; } "
        "pic.setDevicePixelRatio( devicePixelRatio() ); "
        "m_pModel->setData( m_pModel->index( targetRow, 0, QModelIndex() ), QIcon( pic ), Qt::DecorationRole ); "
        "m_preGradedThumbnailClips.painted( result.clipPtrKey ); m_sessionThumbnailLookAssistWorker.forgetKept( result.clipPtrKey ); "));
    ASSERT_TRUE(paint >= 0);
    ASSERT_TRUE(decide >= 0);
    ASSERT_TRUE(decide < paint);
    ASSERT_EQ(7, code.count(QStringLiteral("m_preGradedThumbnailClips")));
    // The same three answers as short texts, which the static check of the policy calls can match in the unfolded source.
    for (const QString &answer : {QStringLiteral("result.gradedReceipt, iconOwed ) )"), QStringLiteral("*targetReceipt, standsIn, sameLook ) )"),
                                  QStringLiteral("*targetReceipt, iconOwed ) )")})
        ASSERT_EQ(1, code.count(answer));
    ASSERT_EQ(1, code.count(QStringLiteral("setData(")));
    // Who gets a job: a clip whose own landed grade is owed its icon gets one. The rows above quote the rest of it and what it starts from.
    ASSERT_TRUE(code.contains(QStringLiteral(
        "const bool standsInForLanded = clipReceipt->lookAssistGradeLanded(); if( !clipReceipt->lookAssistEnabled() "
        "|| ( standsInForLanded && ( ")));
    // The second try of a job is the one that its debt has to give, and a job of an ungraded clip has none.
    ASSERT_TRUE(code.contains(QStringLiteral(
        "if( standsInForLanded ) job.secondTryUsed = m_preGradedThumbnailClips.secondTryUsed( job.clipPtrKey );")));
}

// This row: that a failed or empty result leaves the callback first, the whole function that asks again, the three places that call
// it behind a switch, and that a removed clip gives its kept result up.
TEST(ThumbnailStaleResult, WindowAsksAgainBehindEachSwitch)
{
    const char *window = "platform/qt/MainWindow.cpp";
    ASSERT_TRUE(codeBetween(window, QStringLiteral("[this]( const SessionThumbnailLookAssistWorker::Result &result )"),
        QStringLiteral("int targetRow = -1;")).endsWith(QStringLiteral(
        "&result ) { if( !result.success || result.thumbnailImage.isNull() ) return;")));
    ASSERT_TRUE(codeBetween(window, QStringLiteral("void MainWindow::showKeptSessionThumbnails( void )"),
        QStringLiteral("//Sets the preview mode")) == QStringLiteral(
        "void MainWindow::showKeptSessionThumbnails( void ) { for( int i = 0; i < SESSION_CLIP_COUNT; ++i ) { "
        "ReceiptSettings *receipt = GET_RECEIPT( i ); if( !receipt || !receipt->lookAssistEnabled() ) continue; "
        "m_sessionThumbnailLookAssistWorker.deliverKept( reinterpret_cast<quintptr>( GET_CLIP( i ) ), "
        "[this, receipt]( const ReceiptSettings &made ) { "
        "return look_assist_lifecycle::sameThumbnailLook( made, *receipt, m_defaultLookAssistFlavor ); } ); } }"));
    const QString paste = codeBetween(window, QStringLiteral("void MainWindow::on_actionPasteReceipt_triggered()"),
        QStringLiteral("//New Session"));
    ASSERT_EQ(2, paste.count(QStringLiteral("pasteReceiptFromClipboardTo(")));
    ASSERT_TRUE(paste.endsWith(QStringLiteral("} showKeptSessionThumbnails(); }")));
    ASSERT_TRUE(codeBetween(window, QStringLiteral("void MainWindow::on_actionResetReceipt_triggered()"),
        QStringLiteral("//Copy receipt to clipboard")).endsWith(QStringLiteral("delete receipt; showKeptSessionThumbnails(); }")));
    ASSERT_TRUE(codeBetween(window, QStringLiteral("void MainWindow::on_checkBoxLookAssistEnable_clicked( bool checked )"),
        QStringLiteral("look_assist.toggle.defer_until_frame_ready")).contains(
        QStringLiteral("setReceipt( ACTIVE_RECEIPT ); showKeptSessionThumbnails(); ")));
    ASSERT_TRUE(codeBetween(window, QStringLiteral("void MainWindow::deleteFileFromSession( void )"),
        QStringLiteral("//if there is at least one...")).contains(QStringLiteral(
        "m_preGradedThumbnailClips.forget( reinterpret_cast<quintptr>( clip ) ); "
        "m_sessionThumbnailLookAssistWorker.forgetKept( reinterpret_cast<quintptr>( clip ) ); m_pModel->removeRow( row, QModelIndex() );")));
    ASSERT_TRUE(codeBetween(window, QStringLiteral("void MainWindow::deleteSession()"),
        QStringLiteral("m_pModel->clear();")).contains(QStringLiteral("m_sessionThumbnailLookAssistWorker.cancelAll();")));
}

// This row: the icon write of a landed grade with its mark behind it, the smoke's question, and what a new default look does.
TEST(ThumbnailStaleResult, LandedGradeMarksTheIconAndTheSmokeAsksTheMarks)
{
    const char *window = "platform/qt/MainWindow.cpp";
    ASSERT_TRUE(codeBetween(window,
        QStringLiteral("const int thumbFrame = m_lastLookAssistAnalysisFrame"),
        QStringLiteral("void MainWindow::enqueueSessionThumbnailLookAssist(")).contains(QStringLiteral(
        "if( previewPicture( SESSION_ACTIVE_CLIP_ROW, thumbFrame, true ) ) "
        "m_preGradedThumbnailClips.painted( reinterpret_cast<quintptr>( activeClip ) ); else ")));
    ASSERT_TRUE(codeBetween(window, QStringLiteral("auto countSessionProgress = "), QStringLiteral("auto emitClipReportFromSnap")).contains(
        QStringLiteral("const quintptr key = reinterpret_cast<quintptr>( ci ); "
        "if( ( l && !m_preGradedThumbnailClips.owed( key ) ) || m_preGradedThumbnailClips.counts( key ) ) ++graded;")));
    ASSERT_TRUE(codeBetween(window, QStringLiteral("void MainWindow::setDefaultLookAssistFlavor("), QStringLiteral("look_assist.default_flavor.set")).contains(
        QStringLiteral("cancelAll( m_defaultLookAssistFlavor == previousDefault ); m_preGradedThumbnailClips.countAgain(); for( ")));
    ASSERT_TRUE(codeBetween(window, QStringLiteral("void MainWindow::setDefaultLookAssistFlavor("), QStringLiteral("auto setStore")).contains(
        QStringLiteral("{ const QString previousDefault = m_defaultLookAssistFlavor; m_defaultLookAssistFlavor = ")));
}

// This row: that each of the three render calls behind an icon hands its result on, that the one icon write stands behind that result
// and a picture that is there, and that the last statement reports it.
TEST(ThumbnailStaleResult, PreviewPictureReportsWhetherTheFrameWasRendered)
{
    const QString code = codeBetween("platform/qt/MainWindow.cpp",
        QStringLiteral("MainWindow::previewPicture( int row, int frameIndex, bool keepRawFix )"),
        QStringLiteral("void MainWindow::refreshActiveClipLookAssistThumbnail("));
    ASSERT_EQ(3, code.count(QStringLiteral("get_area_average_downscale_thumnail")));
    ASSERT_EQ(3, code.count(QStringLiteral(" rendered = get_area_average_downscale_thumnail")));
    ASSERT_EQ(5, code.count(QStringLiteral("rendered")));
    ASSERT_TRUE(code.contains(QStringLiteral("int rendered = 0; if( keepRawFix ) {")));
    ASSERT_EQ(1, code.count(QStringLiteral("setData(")));
    ASSERT_TRUE(code.contains(QStringLiteral(
        "const bool made = rendered != 0 && !pic.isNull(); if( made ) { pic.setDevicePixelRatio( devicePixelRatio() ); "
        "m_pModel->setData( m_pModel->index( row, 0, QModelIndex() ), QIcon( pic ), Qt::DecorationRole ); ")));
    ASSERT_TRUE(code.endsWith(QStringLiteral("} setPreviewMode(); return made; }")));
}

// This row: the whole paste function, and that the copy it calls names neither the icon worker nor its queue function.
TEST(ThumbnailStaleResult, PasteStartsNoIconJob)
{
    const QString paste = codeBetween("platform/qt/MainWindow.cpp",
        QStringLiteral("void MainWindow::pasteReceiptFromClipboardTo(int row)"),
        QStringLiteral("void MainWindow::setSliders(ReceiptSettings *receipt, bool paste)"));
    ASSERT_TRUE(paste == QStringLiteral(
        "void MainWindow::pasteReceiptFromClipboardTo(int row) { "
        "if( row == SESSION_ACTIVE_CLIP_ROW ) { setReceipt( GET_RECEIPT(row) ); } "
        "replaceReceipt( GET_RECEIPT(row), m_pReceiptClipboard, true ); "
        "if( row == SESSION_ACTIVE_CLIP_ROW && !m_slidersDetachedFromReceipt ) { setSliders( GET_RECEIPT(row), true ); } }"));
    const QString copy = codeBetween("platform/qt/MainWindow.cpp",
        QStringLiteral("void MainWindow::replaceReceipt("), QStringLiteral("int MainWindow::showFileInEditor("));
    ASSERT_FALSE(copy.isEmpty());
    ASSERT_FALSE(copy.contains(QStringLiteral("enqueueSessionThumbnailLookAssist")));
    ASSERT_FALSE(copy.contains(QStringLiteral("m_sessionThumbnailLookAssistWorker")));
}

// This row: the one call in the copy that writes the flag, with its last argument, as pasteLook() above makes it.
TEST(ThumbnailStaleResult, PasteCopiesTheFlagAndIsNoLanding)
{
    const QString copy = codeBetween("platform/qt/MainWindow.cpp",
        QStringLiteral("void MainWindow::replaceReceipt("), QStringLiteral("int MainWindow::showFileInEditor("));
    ASSERT_EQ(1, copy.count(QStringLiteral("setLookAssistGradeLanded(")));
    ASSERT_TRUE(copy.contains(QStringLiteral(
        "receiptTarget->setLookAssistGradeLanded( export_receipt::lookAssistGradeLandedAfterPaste( "
        "receiptTarget->lookAssistGradeLanded(), receiptSource->lookAssistGradeLanded(), "
        "receiptTarget == receiptSource, paste, lookAssistPasteMask ), false ); "
        "if( paste && lookAssistPasteMask.touchesAnyLookAssistField() && receiptTarget != receiptSource ) "
        "{ m_lookAssistSafetyFallbackReceipts.remove( receiptTarget ); receiptTarget->setLookAssistGradePasted(); ")));
}

// This row: the first statements of the job, that `result.gradedReceipt = ` is there once, and that the flag's setter is not named.
// The job may fill in other fields of that copy, so the row speaks for the serial only.
TEST(ThumbnailStaleResult, JobHandsBackTheSerialItWasGiven)
{
    const QString code = codeBetween("platform/qt/SessionThumbnailLookAssistWorker.h",
        QStringLiteral("static Result runJob("), QStringLiteral("#endif"));
    ASSERT_EQ(1, code.count(QStringLiteral("result.gradedReceipt = ")));
    ASSERT_TRUE(code.contains(QStringLiteral(
        "{ Result result; result.clipPtrKey = job.clipPtrKey; result.sessionGeneration = job.sessionGeneration; "
        "result.gradedReceipt = job.initialReceipt; "
        "if (result.gradedReceipt.lookAssistFlavor().trimmed().isEmpty() && !job.defaultFlavor.trimmed().isEmpty()) "
        "{ result.gradedReceipt.setLookAssistFlavor(job.defaultFlavor.trimmed()); }")));
    ASSERT_FALSE(code.contains(QStringLiteral("setLookAssistGradeLanded")));
}
