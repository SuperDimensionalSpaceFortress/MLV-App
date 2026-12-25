/*!
 * \file test_processed8_render_overlap.cpp
 * \brief PROCESSED8-RENDER-OVERLAP-BYTES-RACE-1.
 *        The main thread and the processed8 read-ahead worker render reduced Dual ISO pictures of one clip at the same
 *        time. A render must not write the receipt's raw-fix flags (focus_pixels, bad_pixels, vertical_stripes,
 *        pattern_noise) of the shared llrawproc object: the other render reads them to choose its path, and an edit made
 *        meanwhile is lost when they are written back.
 *
 *        The stage-group hook (video_mlv.h) runs on the rendering thread between the reduced reconstruction and the
 *        debayer. It fires only when MLVAPP_STAGE_TIMING was set at process start, so all rows run in one re-exec of this
 *        binary (the pattern of test_dual_iso_applied_stage_log.cpp). The child prints one line per row and scale; each
 *        test below reads its own row. No order here depends on time: every wait is for a condition, and its limit only
 *        ends a hang.
 */

#include "../common/minitest.h"

#include "mlv_pipeline_fixture.h"

#include "../../src/debug/StageTiming.h"
#include "../../src/mlv/llrawproc/llrawproc.h"

#include <QCoreApplication>
#include <QProcess>
#include <QProcessEnvironment>
#include <QString>
#include <QStringList>
#include <QTemporaryDir>

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace
{

const char * const kOverlapChildVar = "MLVAPP_TEST_PROCESSED8_RENDER_OVERLAP_CHILD";
const auto kHangLimit = std::chrono::seconds(30);

using ReceiptFlags = std::array<int, 4>;   // focus_pixels, bad_pixels, vertical_stripes, pattern_noise

ReceiptFlags readFlags(const mlvObject_t * video)
{
    const llrawprocObject_t * shared = video->llrawproc;
    return { shared->focus_pixels, shared->bad_pixels, shared->vertical_stripes, shared->pattern_noise };
}

void writeFlags(mlvObject_t * video, const ReceiptFlags & flags)
{
    llrawprocObject_t * shared = video->llrawproc;
    shared->focus_pixels = flags[0];
    shared->bad_pixels = flags[1];
    shared->vertical_stripes = flags[2];
    shared->pattern_noise = flags[3];
}

std::string describe(const ReceiptFlags & flags)
{
    return std::to_string(flags[0]) + "," + std::to_string(flags[1]) + "," + std::to_string(flags[2]) + ","
         + std::to_string(flags[3]);
}

struct Picture
{
    std::vector<uint16_t> pixels;
    int ok = 0;
    int path = -1;   // thread-local in the product, so it is read on the thread that rendered
};

Picture renderPicture(const MlvPipelineFixture & fixture, uint64_t frame, int scale)
{
    Picture picture;
    picture.pixels.resize(static_cast<std::size_t>(fixture.width() / scale)
                          * static_cast<std::size_t>(fixture.height() / scale) * 3u);
    picture.ok = mlvRenderScaledRgb16ForTesting(fixture.video(), frame, picture.pixels.data(), scale, 1);
    picture.path = mlv_phase4bv2_last_path_taken();
    return picture;
}

std::string describeDifference(const Picture & got, const Picture & reference)
{
    std::size_t differ = 0;
    int largest = 0;
    for (std::size_t i = 0; i < got.pixels.size(); ++i)
    {
        const int step = std::abs(static_cast<int>(got.pixels[i]) - static_cast<int>(reference.pixels[i]));
        differ += step != 0;
        largest = std::max(largest, step);
    }
    return "path=" + std::to_string(got.path) + " differ=" + std::to_string(differ) + "/"
         + std::to_string(got.pixels.size()) + " largest_step=" + std::to_string(largest);
}

void report(int row, int scale, bool green, const std::string & detail)
{
    std::printf("[OVERLAP] row=%d scale=%d %s %s\n", row, scale, green ? "GREEN" : "RED", detail.c_str());
    std::fflush(stdout);
}

// Calls `action` once, on the first group that thread `owner` writes.
struct WindowHook
{
    std::thread::id owner;
    void (*action)(void *) = nullptr;
    void * context = nullptr;
    int fired = 0;

    static void run(void * opaque)
    {
        WindowHook * hook = static_cast<WindowHook *>(opaque);
        if (std::this_thread::get_id() != hook->owner || hook->fired) return;
        hook->fired = 1;
        hook->action(hook->context);
    }
};

struct ScopedWindowHook
{
    explicit ScopedWindowHook(WindowHook * hook) { mlvSetLlrawprocStageGroupWriteHookForTest(&WindowHook::run, hook); }
    ~ScopedWindowHook() { mlvSetLlrawprocStageGroupWriteHookForTest(nullptr, nullptr); }
};

// Only reads inside the render, so the picture it returns serves as the reference of frame 0.
Picture rowFlagsStayPut(MlvPipelineFixture & fixture, int scale, const ReceiptFlags & receipt)
{
    struct Seen { const mlvObject_t * video; ReceiptFlags flags; } seen = { fixture.video(), { -1, -1, -1, -1 } };
    WindowHook hook;
    hook.owner = std::this_thread::get_id();
    hook.context = &seen;
    hook.action = [](void * context) {
        Seen * target = static_cast<Seen *>(context);
        target->flags = readFlags(target->video);
    };
    Picture picture;
    {
        ScopedWindowHook scoped(&hook);
        picture = renderPicture(fixture, 0, scale);
    }
    report(1, scale, hook.fired && seen.flags == receipt,
           "flags_inside=" + describe(seen.flags) + " receipt=" + describe(receipt));
    return picture;
}

// Thread A stays inside its render, after its reconstruction, until thread B has chosen its path and stands right before
// its decode. A then finishes while B still stands there, and B goes on after that.
struct Overlap
{
    std::mutex m;
    std::condition_variable cv;
    bool a_in_window = false;
    bool a_done = false;
    bool b_done = false;
    bool b_was_held = false;

    static void holdUntilBHasChosen(void * opaque)
    {
        Overlap * overlap = static_cast<Overlap *>(opaque);
        mlvSetRawUint16ForegroundHoldBeforeDecodeForTesting(1);   // A has decoded already, so only B stops there
        std::unique_lock<std::mutex> lock(overlap->m);
        overlap->a_in_window = true;
        overlap->cv.notify_all();
        const auto limit = std::chrono::steady_clock::now() + kHangLimit;
        // the hold has no condition variable a test can wait on, so its count is read again and again
        while (!overlap->b_done && std::chrono::steady_clock::now() < limit)
        {
            if (mlvRawUint16ForegroundHeldCountForTesting() == 1)
            {
                overlap->b_was_held = true;
                return;
            }
            overlap->cv.wait_for(lock, std::chrono::milliseconds(1));
        }
    }
};

void rowOverlap(MlvPipelineFixture & fixture, int scale, const Picture & reference0, const Picture & reference1)
{
    Overlap overlap;
    WindowHook hook;
    hook.context = &overlap;
    hook.action = &Overlap::holdUntilBHasChosen;
    Picture a;
    Picture b;
    {
        ScopedWindowHook scoped(&hook);
        std::thread thread_a([&] {
            hook.owner = std::this_thread::get_id();
            a = renderPicture(fixture, 0, scale);
            std::lock_guard<std::mutex> lock(overlap.m);
            overlap.a_done = true;
            overlap.cv.notify_all();
        });
        std::thread thread_b([&] {
            {
                std::unique_lock<std::mutex> lock(overlap.m);
                overlap.cv.wait(lock, [&] { return overlap.a_in_window || overlap.a_done; });
            }
            b = renderPicture(fixture, 1, scale);
            std::lock_guard<std::mutex> lock(overlap.m);
            overlap.b_done = true;
            overlap.cv.notify_all();
        });
        {
            std::unique_lock<std::mutex> lock(overlap.m);
            overlap.cv.wait_for(lock, 2 * kHangLimit, [&] { return overlap.a_done; });
        }
        mlvSetRawUint16ForegroundHoldBeforeDecodeForTesting(0);
        thread_a.join();
        thread_b.join();
    }
    const bool same = a.ok && b.ok && a.path == reference0.path && b.path == reference1.path
                   && a.pixels == reference0.pixels && b.pixels == reference1.pixels;
    report(2, scale, overlap.b_was_held && same,
           "held=" + std::to_string(overlap.b_was_held ? 1 : 0) + " A: " + describeDifference(a, reference0) + " B: "
               + describeDifference(b, reference1) + " reference_path=" + std::to_string(reference1.path));
}

void rowEditIsKept(MlvPipelineFixture & fixture, int scale)
{
    WindowHook hook;
    hook.owner = std::this_thread::get_id();
    hook.context = fixture.video();
    hook.action = [](void * context) { llrpSetVerticalStripeMode(static_cast<mlvObject_t *>(context), 1); };
    {
        ScopedWindowHook scoped(&hook);
        renderPicture(fixture, 0, scale);
    }
    const int after = llrpGetVerticalStripeMode(fixture.video());
    report(3, scale, hook.fired && after == 1, "vertical_stripes_after=" + std::to_string(after) + " edit=1");
}

struct ChildResult
{
    bool finished = false;
    int exit_code = -1;
    QString output;
};

const ChildResult & runRowsOnce()
{
    static const ChildResult result = [] {
        ChildResult run;
        QTemporaryDir dir;
        if (!dir.isValid()) return run;
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.insert(QString::fromLatin1(kOverlapChildVar), QStringLiteral("1"));
        env.insert(QStringLiteral("MLVAPP_STAGE_TIMING"), QStringLiteral("1"));
        env.insert(QStringLiteral("MLVAPP_STAGE_TIMING_FILE"), dir.filePath(QStringLiteral("stage-timing.log")));
        env.insert(QStringLiteral("MLVAPP_DISABLE_RAW_UINT16_PREFETCH"), QStringLiteral("1"));   // a ring hit skips the hold
        env.insert(QStringLiteral("MLVAPP_EXPERIMENTAL_PROCESSED8_PREFETCH"), QStringLiteral("0"));
        // test_main.cpp sets this to 1 too late for its own process, so only a child would run on one OpenMP thread
        env.remove(QStringLiteral("OMP_NUM_THREADS"));
        QProcess child;
        child.setProcessEnvironment(env);
        child.setProcessChannelMode(QProcess::MergedChannels);
        child.start(QCoreApplication::applicationFilePath(),
                    { QStringLiteral("--gtest_filter=Processed8RenderOverlap.ChildRunsTheRowsUnderTheReExec") });
        if (!child.waitForStarted(30000)) return run;
        run.finished = child.waitForFinished(300000);
        if (!run.finished) child.kill();
        run.output = QString::fromLocal8Bit(child.readAll());
        run.exit_code = child.exitCode();
        return run;
    }();
    return result;
}

void assertRowIsGreenAtBothScales(int row)
{
    if (!qEnvironmentVariableIsEmpty(kOverlapChildVar)) return;   // the child never starts another child
    const ChildResult & run = runRowsOnce();
    QStringList lines;
    int green = 0;
    for (const QString & line : run.output.split(QLatin1Char('\n')))
    {
        if (!line.startsWith(QStringLiteral("[OVERLAP] row=%1 ").arg(row))) continue;
        lines << line.trimmed();
        green += line.contains(QStringLiteral(" GREEN ")) ? 1 : 0;
    }
    for (const QString & line : lines) std::cout << line.toStdString() << "\n";
    if (!run.finished || run.exit_code != 0) std::cerr << run.output.toStdString() << "\n";
    ASSERT_TRUE(run.finished);
    ASSERT_EQ(0, run.exit_code);
    ASSERT_EQ(2, static_cast<int>(lines.size()));
    ASSERT_EQ(2, green);
}

} // namespace

// Runs only under the re-exec (without the variable it is a no-op pass). A RED row is printed, not asserted, so one run
// shows all of them.
TEST(Processed8RenderOverlap, ChildRunsTheRowsUnderTheReExec)
{
    if (qEnvironmentVariableIsEmpty(kOverlapChildVar)) return;
    ASSERT_TRUE(mlv_stage_timing_enabled());

    MlvPipelineFixture fixture;
    QString error_message;
    ASSERT_TRUE(fixture.openTinyDualIso(&error_message));
    ASSERT_TRUE(fixture.loadReceipt(QStringLiteral("tests/fixtures/receipts/tiny_dual_iso_hq.marxml"), &error_message));
    ASSERT_TRUE(fixture.applyReceipt(&error_message));
    const ReceiptFlags receipt = readFlags(fixture.video());
    ASSERT_EQ(1, receipt[0]);   // focus_pixels: the full-resolution repairs are on
    ASSERT_EQ(0, receipt[2]);   // vertical_stripes: row 3 turns it on

    for (const int scale : { 4, 2 })
    {
        // The first pass settles the Dual ISO match; the second one is the reference.
        renderPicture(fixture, 0, scale);
        renderPicture(fixture, 1, scale);
        const Picture reference0 = rowFlagsStayPut(fixture, scale, receipt);
        writeFlags(fixture.video(), receipt);
        const Picture reference1 = renderPicture(fixture, 1, scale);
        ASSERT_EQ(1, reference0.ok);
        ASSERT_EQ(1, reference1.ok);
        const int reduced_path = (scale == 4) ? 3 : 4;
        ASSERT_EQ(reduced_path, reference0.path);
        ASSERT_EQ(reduced_path, reference1.path);

        rowOverlap(fixture, scale, reference0, reference1);
        writeFlags(fixture.video(), receipt);
        rowEditIsKept(fixture, scale);
        writeFlags(fixture.video(), receipt);
    }
}

// Row 1: inside a render the shared flags hold the receipt's values.
TEST(Processed8RenderOverlap, FlagsStayPutInsideARender)
{
    assertRowIsGreenAtBothScales(1);
}

// Row 2: a render that chooses its path inside another render takes the path, and makes the bytes, it makes alone.
TEST(Processed8RenderOverlap, OverlappedRenderKeepsItsPathAndBytes)
{
    assertRowIsGreenAtBothScales(2);
}

// Row 3: an edit of a flag during a render is still there after it.
TEST(Processed8RenderOverlap, AnEditDuringARenderIsKept)
{
    assertRowIsGreenAtBothScales(3);
}
