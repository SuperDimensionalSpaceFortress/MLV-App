/*!
 * \file test_processed8_render_overlap.cpp
 * \brief PROCESSED8-RENDER-OVERLAP-BYTES-RACE-1.
 *        The main thread and the processed8 read-ahead worker render reduced Dual ISO pictures of one clip at the same
 *        time, and the user can edit the receipt meanwhile. A render must not write the receipt's raw-fix flags
 *        (focus_pixels, bad_pixels, vertical_stripes, pattern_noise) of the shared llrawproc object: the other render
 *        reads them to choose its path, and an edit made meanwhile is lost when they are written back. A render must also
 *        keep the path it chose when a flag is edited, and its picture must not be cached as a picture with that edit, nor
 *        as one without it when the edit is undone before the render ends.
 *
 *        The stage-group hook (video_mlv.h) runs on the rendering thread between the reduced reconstruction and the
 *        debayer. It fires only when MLVAPP_STAGE_TIMING was set at process start, so all rows run in one re-exec of this
 *        binary (the pattern of test_dual_iso_applied_stage_log.cpp). The child prints one line per row and scale; each
 *        test below reads its own row. No order here depends on time: every wait is for a condition, and its limit only
 *        ends a hang. Where an edit has to fall between two statements, video_mlv.c has a seam that only this build has.
 */

#include "../common/minitest.h"
#include "../common/repo_paths.h"

#include "mlv_pipeline_fixture.h"

#include "../../platform/qt/DisplayPreviewCachePolicy.h"
#include "../../src/debug/StageTiming.h"
#include "../../src/mlv/llrawproc/llrawproc.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QProcess>
#include <QProcessEnvironment>
#include <QRegularExpression>
#include <QString>
#include <QStringList>
#include <QTemporaryDir>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

extern "C" void (*g_mlv_render_overlap_test_seam)(mlvObject_t * video, const char * where);   // MLV_RENDER_OVERLAP_TEST_SEAM

namespace
{

const char * const kOverlapChildVar = "MLVAPP_TEST_PROCESSED8_RENDER_OVERLAP_CHILD";   // the parent's temporary folder
const char * const kTimingFileName = "stage-timing.log";                                // which holds this file
const char * const kParentFileName = "made-by-the-overlap-parent";                      // and this one, made by the parent

// CI stops a pipeline shard after 240 s without a word about the row that hung, so the child has to end well before that.
const int kCiShardLimitMs = 240000;
const int kAllLimitsMs = 200000;
struct ProcessLimits
{
    int start_ms;
    int child_ms;    // then the child ends itself (ChildDeadline)
    int finish_ms;
    int kill_ms;
    int destructor_ms;   // ~QProcess waits this long for a child that is still there
    int total() const { return start_ms + finish_ms + kill_ms + destructor_ms; }
};
const ProcessLimits kLimits = { 10000, 130000, 140000, 10000, 30000 };
const auto kHangLimit = std::chrono::seconds(7);   // one wait inside the child

// The parent's clock for the child starts at about the time the child's process does, so the child counts from there too.
const auto kProcessStart = std::chrono::steady_clock::now();

int childTimeLeftMs(long long since_process_start_ms)
{
    return static_cast<int>(std::max<long long>(0, kLimits.child_ms - since_process_start_ms));
}

// Calls `expired` unless it is destroyed within `limit`. A thread whose render never returns is joined without a limit, so
// without this the child would stand there until the parent kills it, and print nothing.
class ChildDeadline
{
public:
    ChildDeadline(std::chrono::milliseconds limit, std::function<void()> expired)
        : m_thread([this, limit, expired] {
              std::unique_lock<std::mutex> lock(m_mutex);
              if (!m_cv.wait_for(lock, limit, [this] { return m_done; })) expired();
          })
    {
    }
    ~ChildDeadline()
    {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_done = true;
        }
        m_cv.notify_all();
        m_thread.join();
    }

private:
    std::mutex m_mutex;
    std::condition_variable m_cv;
    bool m_done = false;
    std::thread m_thread;   // last, so it starts when the others are there
};

using ReceiptFlags = std::array<int, 4>;   // focus_pixels, bad_pixels, vertical_stripes, pattern_noise
const ReceiptFlags kAllOff = { 0, 0, 0, 0 };

ReceiptFlags readFlags(const mlvObject_t * video)
{
    const llrawprocObject_t * shared = video->llrawproc;
    return { shared->focus_pixels, shared->bad_pixels, shared->vertical_stripes, shared->pattern_noise };
}

// The setters of the app and of the receipt loader, in the order of ReceiptFlags.
void (* const kFlagSetters[4])(mlvObject_t *, int) = { &llrpSetFocusPixelMode, &llrpSetBadPixelMode, &llrpSetVerticalStripeMode,
                                                       &llrpSetPatternNoiseMode };

void writeFlags(mlvObject_t * video, const ReceiptFlags & flags)
{
    for (std::size_t i = 0; i < flags.size(); ++i) kFlagSetters[i](video, flags[i]);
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
    int fixes_ran = 0;
};

Picture renderPicture(const MlvPipelineFixture & fixture, uint64_t frame, int scale)
{
    Picture picture;
    picture.pixels.resize(static_cast<std::size_t>(fixture.width() / scale)
                          * static_cast<std::size_t>(fixture.height() / scale) * 3u);
    picture.ok = mlvRenderScaledRgb16ForTesting(fixture.video(), frame, picture.pixels.data(), scale, 1);
    picture.path = mlv_phase4bv2_last_path_taken();
    picture.fixes_ran = llrpGetLastPreDualIsoFixCompleted();
    return picture;
}

// The playback entry points, which put caches around the render.
enum class Entry { Rgb8, Rgb16, Rgb8FromRaw };

Picture renderThroughEntry(const MlvPipelineFixture & fixture, Entry entry, uint64_t frame, int scale)
{
    Picture picture;
    picture.ok = 1;
    if (entry == Entry::Rgb16)
    {
        picture.pixels = fixture.renderFrame16Scaled(frame, 1, scale);
    }
    else if (entry == Entry::Rgb8)
    {
        const std::vector<uint8_t> bytes = fixture.renderFrame8Scaled(frame, 1, scale);
        picture.pixels.assign(bytes.begin(), bytes.end());
    }
    else
    {
        std::vector<uint16_t> raw(static_cast<std::size_t>(fixture.width()) * static_cast<std::size_t>(fixture.height()));
        std::vector<uint8_t> bytes(static_cast<std::size_t>(fixture.width() / scale)
                                   * static_cast<std::size_t>(fixture.height() / scale) * 3u);
        picture.ok = getMlvRawFrameUint16(fixture.video(), frame, raw.data()) == 0
                  && getMlvProcessedFrame8ScaledFromRaw16(fixture.video(), frame, raw.data(), bytes.data(), 1, scale);
        picture.pixels.assign(bytes.begin(), bytes.end());
    }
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

bool samePicture(const Picture & a, const Picture & b)
{
    return a.ok && b.ok && a.path == b.path && a.pixels == b.pixels;
}

void report(int row, int scale, bool green, const std::string & detail)
{
    static auto last = std::chrono::steady_clock::now();
    const auto now = std::chrono::steady_clock::now();
    std::printf("[OVERLAP] row=%d scale=%d %s %s\n", row, scale, green ? "GREEN" : "RED", detail.c_str());
    // for whoever has to keep this file cheap; no test reads it
    std::printf("[OVERLAP-MS] row=%d scale=%d since_last=%d\n", row, scale,
                static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(now - last).count()));
    std::fflush(stdout);
    last = now;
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

// Calls `action` once, the first time a render comes to the seam called `where`.
struct ScopedSeam
{
    static inline ScopedSeam * active = nullptr;
    const char * where;
    std::function<void(mlvObject_t *)> action;
    int fired = 0;

    ScopedSeam(const char * where_, std::function<void(mlvObject_t *)> action_) : where(where_), action(std::move(action_))
    {
        active = this;
        g_mlv_render_overlap_test_seam = &ScopedSeam::run;
    }
    ~ScopedSeam() { g_mlv_render_overlap_test_seam = nullptr; }
    static void run(mlvObject_t * video, const char * at)
    {
        if (active->fired || std::strcmp(at, active->where) != 0) return;
        active->fired = 1;
        active->action(video);
    }
};

// The product's decode hold: while it is armed, a render stops after it chose its path and before it decodes. Once closed
// it stays off, so a hook that comes after the cleanup cannot stop anybody.
struct DecodeHold
{
    std::mutex & m;
    void (*set)(int) = &mlvSetRawUint16ForegroundHoldBeforeDecodeForTesting;
    bool closed = false;

    explicit DecodeHold(std::mutex & guard) : m(guard) {}
    void arm()
    {
        std::lock_guard<std::mutex> lock(m);
        if (!closed) set(1);
    }
    void close()
    {
        std::lock_guard<std::mutex> lock(m);
        closed = true;
        set(0);
    }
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
    DecodeHold hold{ m };
    bool a_in_window = false;
    bool a_done = false;
    bool b_done = false;
    bool b_was_held = false;

    static void holdUntilBHasChosen(void * opaque)
    {
        Overlap * overlap = static_cast<Overlap *>(opaque);
        overlap->hold.arm();   // A has decoded already, so only B stops there
        std::unique_lock<std::mutex> lock(overlap->m);
        overlap->a_in_window = true;
        overlap->cv.notify_all();
        const auto limit = std::chrono::steady_clock::now() + kHangLimit;
        // the hold has no condition variable a test can wait on, so its count is read again and again
        while (!overlap->b_done && !overlap->hold.closed && std::chrono::steady_clock::now() < limit)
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
        overlap.hold.close();
        thread_a.join();
        thread_b.join();
    }
    const bool same = samePicture(a, reference0) && samePicture(b, reference1);
    report(2, scale, overlap.b_was_held && same,
           "held=" + std::to_string(overlap.b_was_held ? 1 : 0) + " A: " + describeDifference(a, reference0) + " B: "
               + describeDifference(b, reference1) + " reference_path=" + std::to_string(reference1.path));
}

void turnStripesOn(void * video) { llrpSetVerticalStripeMode(static_cast<mlvObject_t *>(video), 1); }

void rowEditIsKept(MlvPipelineFixture & fixture, int scale)
{
    WindowHook hook;
    hook.owner = std::this_thread::get_id();
    hook.context = fixture.video();
    hook.action = &turnStripesOn;
    {
        ScopedWindowHook scoped(&hook);
        renderPicture(fixture, 0, scale);
    }
    const int after = llrpGetVerticalStripeMode(fixture.video());
    report(3, scale, hook.fired && after == 1, "vertical_stripes_after=" + std::to_string(after) + " edit=1");
}

// Runs `render` on its own thread and calls `edit` while it stands between its choice of a path and its decode. Returns
// whether it stood there.
template <typename Edit, typename Render>
bool editBetweenChoiceAndDecode(const Edit & edit, const Render & render, Picture * picture)
{
    std::mutex m;
    std::condition_variable cv;
    DecodeHold hold(m);
    bool done = false;
    bool held = false;
    hold.arm();
    std::thread renderer([&] {
        *picture = render();
        std::lock_guard<std::mutex> lock(m);
        done = true;
        cv.notify_all();
    });
    {
        std::unique_lock<std::mutex> lock(m);
        const auto limit = std::chrono::steady_clock::now() + kHangLimit;
        while (!done && !held && std::chrono::steady_clock::now() < limit)
        {
            held = mlvRawUint16ForegroundHeldCountForTesting() == 1;
            if (!held) cv.wait_for(lock, std::chrono::milliseconds(1));
        }
        if (held) edit();
    }
    hold.close();
    renderer.join();
    return held;
}

// All four repairs are off when the render chooses its path. It must end on that path, with the bytes it makes when nobody
// edits, and the edit must be there afterwards. With check_next the next render must be the one the edited receipt gives.
template <typename Render>
void rowEditAfterTheChoice(MlvPipelineFixture & fixture, int row, int scale, int expected_path, bool check_next,
                           const Render & render)
{
    mlvObject_t * video = fixture.video();
    writeFlags(video, kAllOff);
    invalidateMlvProcessedPreviewCache(video);
    const Picture unedited = render();
    Picture edited;
    if (check_next)
    {
        turnStripesOn(video);
        invalidateMlvProcessedPreviewCache(video);
        edited = render();
    }

    writeFlags(video, kAllOff);
    invalidateMlvProcessedPreviewCache(video);
    Picture got;
    const bool held = editBetweenChoiceAndDecode([video] { turnStripesOn(video); }, render, &got);
    const int after = llrpGetVerticalStripeMode(video);
    bool green = held && unedited.path == expected_path && samePicture(got, unedited) && after == 1;
    std::string detail = "held=" + std::to_string(held ? 1 : 0) + " edited_during: " + describeDifference(got, unedited)
                       + " expected_path=" + std::to_string(expected_path) + " vertical_stripes_after=" + std::to_string(after);
    if (check_next)
    {
        const Picture next = render();   // no invalidation here: a cached picture without the edit would show up
        const bool edit_shows = edited.path != unedited.path || edited.fixes_ran != unedited.fixes_ran;
        green = green && edit_shows && samePicture(next, edited) && next.fixes_ran == edited.fixes_ran;
        detail += " next: " + describeDifference(next, edited) + " next_expected_path=" + std::to_string(edited.path)
                + " next_fixes_ran=" + std::to_string(next.fixes_ran);
    }
    report(row, scale, green, detail);
}

// The edit comes after the reduced reconstruction, so the picture cannot have it. The same frame asked for again must have
// it: the first picture may not be in a cache as a picture of the edited receipt. The from-raw entry only fills the cache of
// the 8-bit entry, so that one asks again.
void rowEditIsNotHiddenByACache(MlvPipelineFixture & fixture, int row, int scale, Entry entry, bool direct8)
{
    const Entry asks_again = (entry == Entry::Rgb16) ? Entry::Rgb16 : Entry::Rgb8;
    mlvObject_t * video = fixture.video();
    writeFlags(video, kAllOff);
    invalidateMlvProcessedPreviewCache(video);
    WindowHook hook;
    hook.owner = std::this_thread::get_id();
    hook.context = video;
    // more than the stripes: at x4 the route stays the same, so the edit has to change bytes
    hook.action = [](void * context) { writeFlags(static_cast<mlvObject_t *>(context), { 0, 1, 1, 1 }); };
    Picture first;
    {
        ScopedWindowHook scoped(&hook);
        first = renderThroughEntry(fixture, entry, 0, scale);
    }
    const bool took_direct8 = getMlvLastProcessed8DirectPathActive() != 0;
    const Picture again = renderThroughEntry(fixture, asks_again, 0, scale);
    invalidateMlvProcessedPreviewCache(video);
    const Picture fresh = renderThroughEntry(fixture, asks_again, 0, scale);
    const bool edit_shows = first.pixels != fresh.pixels;
    report(row, scale, hook.fired && took_direct8 == direct8 && edit_shows && samePicture(again, fresh),
           "fired=" + std::to_string(hook.fired) + " direct8=" + std::to_string(took_direct8 ? 1 : 0) + " edit_shows="
               + std::to_string(edit_shows ? 1 : 0) + " again: " + describeDifference(again, fresh) + " expected_path="
               + std::to_string(fresh.path));
}

// An edit as the app makes it: the setter, then the caches are emptied.
void editFlag(mlvObject_t * video, std::size_t flag, int value)
{
    kFlagSetters[flag](video, value);
    invalidateMlvProcessedPreviewCache(video);
}

bool mutexIsFree(pthread_mutex_t * mutex)
{
    if (pthread_mutex_trylock(mutex) != 0) return false;
    pthread_mutex_unlock(mutex);
    return true;
}

// A setter takes both locks. Row 27 shows that it holds the second one while it writes.
bool aSetterCanRun(mlvObject_t * video)
{
    return mutexIsFree(&video->llrawproc_mutex) && mutexIsFree(&video->fix_flags_mutex);
}

// Two repairs change over while a render reads the flags: bad pixels are on, focus pixels go on, then bad pixels go off. One
// of the two is on the whole time, so the render may not take the way without repairs. The edit comes in after the first
// flag is read, unless the reader holds a setters' lock there: then it waits, and the picture is that of the first receipt.
// Where the way without repairs is another path (rows 4 and 6 show which), the path is the verdict. With one path for both it
// is the bytes, and that takes two more renders.
template <typename Render>
void rowFlagsAreReadTogether(MlvPipelineFixture & fixture, int row, int scale, int expected_path, bool compare_bytes,
                             const Render & render)
{
    mlvObject_t * video = fixture.video();
    const ReceiptFlags bad_pixels_on = { 0, 1, 0, 0 };
    Picture bare;
    Picture repaired;
    if (compare_bytes)
    {
        writeFlags(video, kAllOff);
        invalidateMlvProcessedPreviewCache(video);
        bare = render();
        writeFlags(video, bad_pixels_on);
        invalidateMlvProcessedPreviewCache(video);
        repaired = render();
    }
    writeFlags(video, bad_pixels_on);
    invalidateMlvProcessedPreviewCache(video);
    bool came_between = false;
    Picture got;
    int fired = 0;
    {
        ScopedSeam seam("between-flag-reads", [&](mlvObject_t * edited) {
            if (!aSetterCanRun(edited)) return;
            came_between = true;
            llrpSetFocusPixelMode(edited, 1);
            llrpSetBadPixelMode(edited, 0);
        });
        got = render();
        fired = seam.fired;
    }
    bool green = fired && got.ok && got.path == expected_path;
    std::string detail = "seam=" + std::to_string(fired) + " came_between=" + std::to_string(came_between ? 1 : 0)
                       + " path=" + std::to_string(got.path) + " expected_path=" + std::to_string(expected_path);
    if (compare_bytes)
    {
        const bool repair_shows = bare.pixels != repaired.pixels;
        green = green && repair_shows && samePicture(got, repaired);
        detail += " repair_shows=" + std::to_string(repair_shows ? 1 : 0) + " got: " + describeDifference(got, repaired);
    }
    report(row, scale, green, detail);
    writeFlags(video, kAllOff);
}

// Where the edit of a row comes in: a seam of video_mlv.c, or, without one, right after the reconstruction.
struct UndoneEdit
{
    int row;
    const char * seam;
};

// One flag is switched on and back off while a render stands between its lookup and its store. All flags then read as
// before, but nobody can tell whether the picture has the edit. So the same request again must render, not find a cached
// picture, and come out as without any edit. One flag is enough here: row 26 shows that each of the four is counted.
void rowsUndoneEditIsNotCached(MlvPipelineFixture & fixture, int scale, Entry entry, bool direct8, std::size_t flag,
                               const std::vector<UndoneEdit> & edits)
{
    const Entry asks_again = (entry == Entry::Rgb16) ? Entry::Rgb16 : Entry::Rgb8;
    mlvObject_t * video = fixture.video();
    writeFlags(video, kAllOff);
    invalidateMlvProcessedPreviewCache(video);
    const Picture fresh = renderThroughEntry(fixture, asks_again, 0, scale);
    for (const UndoneEdit & place : edits)
    {
        struct Edit { mlvObject_t * video; std::size_t flag; } edit = { video, flag };
        WindowHook on_and_off;
        on_and_off.owner = std::this_thread::get_id();
        on_and_off.context = &edit;
        on_and_off.action = [](void * context) {
            const Edit * e = static_cast<Edit *>(context);
            editFlag(e->video, e->flag, 1);
            editFlag(e->video, e->flag, 0);
        };
        invalidateMlvProcessedPreviewCache(video);
        if (place.seam)
        {
            ScopedSeam seam(place.seam, [&](mlvObject_t *) { WindowHook::run(&on_and_off); });
            renderThroughEntry(fixture, entry, 0, scale);
        }
        else
        {
            ScopedWindowHook scoped(&on_and_off);
            renderThroughEntry(fixture, entry, 0, scale);
        }
        const bool took_direct8 = getMlvLastProcessed8DirectPathActive() != 0;
        WindowHook renders;
        renders.owner = std::this_thread::get_id();
        renders.action = [](void *) {};
        Picture again;
        {
            ScopedWindowHook scoped(&renders);
            again = renderThroughEntry(fixture, asks_again, 0, scale);
        }
        report(place.row, scale, on_and_off.fired && took_direct8 == direct8 && readFlags(video) == kAllOff && renders.fired
                                     && samePicture(again, fresh),
               "expected_path=" + std::to_string(fresh.path) + " flag" + std::to_string(flag) + ": edited="
                   + std::to_string(on_and_off.fired) + " direct8=" + std::to_string(took_direct8 ? 1 : 0) + " rendered_again="
                   + std::to_string(renders.fired) + " " + describeDifference(again, fresh));
    }
}

// Row 26: each change of each of the four flags is counted once, and a setter that changes nothing is not.
void rowEveryFlagIsCounted(MlvPipelineFixture & fixture)
{
    mlvObject_t * video = fixture.video();
    writeFlags(video, kAllOff);
    std::string counted;
    for (void (* const set)(mlvObject_t *, int) : kFlagSetters)
    {
        const uint64_t before = mlv_receipt_fix_flag_changes(video);
        for (const int value : { 0, 1, 1, 0 })
        {
            set(video, value);
            counted += std::to_string(mlv_receipt_fix_flag_changes(video) - before);
        }
        counted += " ";
    }
    report(26, 1, counted == "0112 0112 0112 0112 ", "counted=" + counted);
}

// A picture as RenderFrameThread::drawFrame hands it to the window, and MainWindow's display cache with one entry. The key
// is that of MainWindow::presentPlaybackPreparedFrame for a frame the CPU processed.
struct Drawn
{
    Picture picture;
    bool edited = false;
    uint64_t key = 0;
};

template <typename Render>
Drawn drawFrame(const mlvObject_t * video, uint64_t frame, const Render & render)
{
    Drawn drawn;
    const uint64_t at_entry = mlv_receipt_fix_flag_changes(video);
    drawn.picture = render();
    drawn.key = video->current_processed_frame_8bit_active
        ? video->current_processed_frame_8bit_signature
        : (video->current_processed_frame_active ? video->current_processed_frame_signature : frame);
    drawn.edited = mlv_receipt_fix_flag_changes(video) != at_entry;
    return drawn;
}

struct DisplayCache
{
    bool valid = false;
    int hits = 0;
    Drawn entry;

    Picture present(const Drawn & drawn)
    {
        const bool takes = displayPreviewCacheTakesFrame(true, false, drawn.edited);
        if (takes && valid && entry.key == drawn.key)
        {
            ++hits;
            return entry.picture;
        }
        if (takes)
        {
            valid = true;
            entry = drawn;
        }
        return drawn.picture;
    }
};

// Row 15: the same with a picture that is really wrong. Focus pixels are on, so the render repairs the full frame. Bad
// pixels are switched on after its choice of a path, so the repair has them too, and off again after its reconstruction.
// Row 25: the window shows that picture, then one whose undone edit came after its reconstruction. Neither has a signature,
// so both have the frame number as their display key, and the second may not be replaced by the first.
void rowUndoneEditInThePicture(MlvPipelineFixture & fixture, int row, int display_row, int scale)
{
    mlvObject_t * video = fixture.video();
    const auto render = [&] { return renderThroughEntry(fixture, Entry::Rgb8, 0, scale); };
    writeFlags(video, { 1, 0, 0, 0 });
    invalidateMlvProcessedPreviewCache(video);
    const Picture fresh = render();
    invalidateMlvProcessedPreviewCache(video);
    WindowHook hook;
    hook.context = video;
    hook.action = [](void * context) { editFlag(static_cast<mlvObject_t *>(context), 1, 0); };
    bool held = false;
    const Drawn first = drawFrame(video, 0, [&] {
        Picture picture;
        ScopedWindowHook scoped(&hook);
        held = editBetweenChoiceAndDecode([video] { editFlag(video, 1, 1); },
                                          [&] {
                                              hook.owner = std::this_thread::get_id();
                                              return render();
                                          },
                                          &picture);
        return picture;
    });
    const Picture & edited = first.picture;
    const Drawn unedited = drawFrame(video, 0, render);
    const Picture & again = unedited.picture;
    report(row, scale, held && hook.fired && edited.pixels != fresh.pixels && samePicture(again, fresh),
           "held=" + std::to_string(held ? 1 : 0) + " undone=" + std::to_string(hook.fired) + " edited: "
               + describeDifference(edited, fresh) + " again: " + describeDifference(again, fresh) + " expected_path="
               + std::to_string(fresh.path));

    invalidateMlvProcessedPreviewCache(video);
    WindowHook on_and_off;
    on_and_off.owner = std::this_thread::get_id();
    on_and_off.context = video;
    on_and_off.action = [](void * context) {
        editFlag(static_cast<mlvObject_t *>(context), 1, 1);
        editFlag(static_cast<mlvObject_t *>(context), 1, 0);
    };
    const Drawn second = drawFrame(video, 0, [&] {
        ScopedWindowHook scoped(&on_and_off);
        return render();
    });
    DisplayCache display;
    const Picture shown_first = display.present(first);
    const Picture shown_second = display.present(second);
    const int hits_of_edited = display.hits;
    // frames nobody edited are kept and found as before
    display.present(unedited);
    const Picture shown_kept = display.present(unedited);
    const bool same_key = first.key == 0 && second.key == 0;
    report(display_row, scale, on_and_off.fired && same_key && samePicture(second.picture, fresh) && samePicture(shown_first, edited)
                                   && samePicture(shown_second, fresh) && hits_of_edited == 0 && display.hits == 1
                                   && samePicture(shown_kept, fresh),
           "undone=" + std::to_string(on_and_off.fired) + " frame_only_keys=" + std::to_string(same_key ? 1 : 0)
               + " hits_of_edited=" + std::to_string(hits_of_edited) + " hits_of_unedited="
               + std::to_string(display.hits - hits_of_edited) + " shown_second: " + describeDifference(shown_second, fresh));
}

// The same in the read-ahead worker, which stores under the state of the request that started it. Nothing empties the caches
// here, as with the bare setter: that would drop the worker's picture anyway. The worker is kept from making frame 1 for the
// first request of frame 0. The second request finds frame 0 in the cache, so only the worker decodes and stands in the hold.
void rowReadAheadKeepsItsReceipt(MlvPipelineFixture & fixture, int row, int scale)
{
    struct Worker
    {
        mlvObject_t * video;
        std::thread::id requester;
        int renders;
        static void run(void * opaque)
        {
            Worker * worker = static_cast<Worker *>(opaque);
            if (std::this_thread::get_id() == worker->requester) return;
            ++worker->renders;
            llrpSetBadPixelMode(worker->video, 0);
        }
    };
    static Worker worker;   // it outlives the hook, whatever the read-ahead worker still does
    worker = { fixture.video(), std::thread::id(), 0 };
    const uint32_t idle_ms = static_cast<uint32_t>(std::chrono::milliseconds(kHangLimit).count() / 2);
    writeFlags(worker.video, { 1, 0, 0, 0 });
    invalidateMlvProcessedPreviewCache(worker.video);
    const Picture fresh = renderThroughEntry(fixture, Entry::Rgb8, 1, scale);
    invalidateMlvProcessedPreviewCache(worker.video);
    qputenv("MLVAPP_EXPERIMENTAL_PROCESSED8_PREFETCH", "1");
    mlvSetProcessed8PrefetchPrepareFailuresForTesting(worker.video, 1);
    renderThroughEntry(fixture, Entry::Rgb8, 0, scale);
    bool idle = mlvWaitForProcessed8PrefetchIdleForTesting(worker.video, idle_ms) != 0;
    mlvSetProcessed8PrefetchPrepareFailuresForTesting(worker.video, 0);

    std::mutex m;
    DecodeHold hold(m);
    bool held = false;
    int request_hit = 0;
    mlvSetLlrawprocStageGroupWriteHookForTest(&Worker::run, &worker);
    hold.arm();
    // on a thread of its own: if it did decode, it would stand in the hold too
    std::thread requester([&] {
        worker.requester = std::this_thread::get_id();
        renderThroughEntry(fixture, Entry::Rgb8, 0, scale);
        request_hit = getMlvLastProcessed8CacheHit();
    });
    const auto limit = std::chrono::steady_clock::now() + kHangLimit;
    while (!held && std::chrono::steady_clock::now() < limit)
    {
        held = mlvRawUint16ForegroundHeldCountForTesting() == 1;
        if (!held) std::this_thread::yield();
    }
    if (held) llrpSetBadPixelMode(worker.video, 1);
    hold.close();
    requester.join();
    idle = mlvWaitForProcessed8PrefetchIdleForTesting(worker.video, idle_ms) != 0 && idle;
    mlvSetLlrawprocStageGroupWriteHookForTest(nullptr, &worker);   // a late call may still come with the old function

    const Picture got = renderThroughEntry(fixture, Entry::Rgb8, 1, scale);
    const int prefetched = getMlvLastProcessed8PrefetchHit();
    idle = mlvWaitForProcessed8PrefetchIdleForTesting(worker.video, idle_ms) != 0 && idle;
    qputenv("MLVAPP_EXPERIMENTAL_PROCESSED8_PREFETCH", "0");
    report(row, scale, idle && held && request_hit && worker.renders == 1 && samePicture(got, fresh),
           "idle=" + std::to_string(idle ? 1 : 0) + " held=" + std::to_string(held ? 1 : 0) + " request_hit="
               + std::to_string(request_hit) + " worker_renders=" + std::to_string(worker.renders) + " prefetched_hit="
               + std::to_string(prefetched) + " frame1: " + describeDifference(got, fresh) + " expected_path="
               + std::to_string(fresh.path));
}

// The worker has rendered frame 1 and stands before its store. A flag goes on and back off there, with the bare setters: an
// invalidation would drop the picture anyway. The worker may not store it.
void rowReadAheadLooksRightBeforeItsStore(MlvPipelineFixture & fixture, int row, int scale)
{
    mlvObject_t * video = fixture.video();
    const uint32_t idle_ms = static_cast<uint32_t>(std::chrono::milliseconds(kHangLimit).count() / 2);
    writeFlags(video, kAllOff);
    invalidateMlvProcessedPreviewCache(video);
    const Picture fresh = renderThroughEntry(fixture, Entry::Rgb8, 1, scale);
    invalidateMlvProcessedPreviewCache(video);
    qputenv("MLVAPP_EXPERIMENTAL_PROCESSED8_PREFETCH", "1");
    mlvSetProcessed8PrefetchPauseBeforeStoreForTesting(video, 1);
    renderThroughEntry(fixture, Entry::Rgb8, 0, scale);
    const bool paused = mlvWaitForProcessed8PrefetchPausedBeforeStoreForTesting(video, idle_ms) != 0;
    llrpSetFocusPixelMode(video, 1);
    llrpSetFocusPixelMode(video, 0);
    mlvSetProcessed8PrefetchPauseBeforeStoreForTesting(video, 0);
    bool idle = mlvWaitForProcessed8PrefetchIdleForTesting(video, idle_ms) != 0;
    const Picture got = renderThroughEntry(fixture, Entry::Rgb8, 1, scale);
    const int prefetched = getMlvLastProcessed8PrefetchHit();
    idle = mlvWaitForProcessed8PrefetchIdleForTesting(video, idle_ms) != 0 && idle;
    qputenv("MLVAPP_EXPERIMENTAL_PROCESSED8_PREFETCH", "0");
    report(row, scale, paused && idle && !prefetched && samePicture(got, fresh),
           "paused=" + std::to_string(paused ? 1 : 0) + " idle=" + std::to_string(idle ? 1 : 0) + " prefetched_hit="
               + std::to_string(prefetched) + " frame1: " + describeDifference(got, fresh) + " expected_path="
               + std::to_string(fresh.path));
}

// Another thread switches a flag on and back off, with the bare setters, when an 8-bit store of `frame` has compared the
// count and has not made its entry ready. If the store lets a setter run there, it stands still until the edit is over. If
// not, the edit waits by itself. Its first write notes whether the setter holds the short lock and whether the entry is ready.
struct EditInsideAStore
{
    static inline EditInsideAStore * active = nullptr;
    const uint64_t frame;
    const std::thread::id not_on;   // the stores of this thread are left alone
    std::atomic<bool> came{ false };
    std::thread editor;
    bool wrote = false;
    bool locked_at_write = false;
    bool ready_at_write = false;

    EditInsideAStore(uint64_t frame_, std::thread::id not_on_) : frame(frame_), not_on(not_on_)
    {
        active = this;
        g_mlv_render_overlap_test_seam = &EditInsideAStore::run;
    }
    ~EditInsideAStore() { finish(); }
    void finish()
    {
        if (editor.joinable()) editor.join();
        g_mlv_render_overlap_test_seam = nullptr;
    }
    static void run(mlvObject_t * video, const char * at)
    {
        EditInsideAStore & edit = *active;
        if (std::strcmp(at, "in-8bit-store") == 0)
        {
            if (std::this_thread::get_id() == edit.not_on || edit.came.exchange(true)) return;
            const bool open = aSetterCanRun(video);
            edit.editor = std::thread([video] {
                llrpSetFocusPixelMode(video, 1);
                llrpSetFocusPixelMode(video, 0);
            });
            if (open) edit.editor.join();
        }
        else if (std::strcmp(at, "flag-write") == 0 && !edit.wrote)
        {
            edit.wrote = true;
            edit.locked_at_write = !mutexIsFree(&video->fix_flags_mutex);
            for (int slot = 0; slot < MLV_PROCESSED_8BIT_CACHE_SLOTS; ++slot)
            {
                if (video->processed_8bit_cache_active[slot] && video->processed_8bit_cache_state[slot] == 1   // ready
                    && video->processed_8bit_cache_frame[slot] == edit.frame) edit.ready_at_write = true;
            }
        }
    }
    std::string describe() const
    {
        return "came=" + std::to_string(came ? 1 : 0) + " locked_at_write=" + std::to_string(locked_at_write ? 1 : 0)
             + " ready_at_write=" + std::to_string(ready_at_write ? 1 : 0);
    }
};

// Rows 27 to 29: the three 8-bit stores of the thread that renders. The edit comes after the entry is ready, or the next
// request renders again.
void rowAnEditWaitsForTheStore(MlvPipelineFixture & fixture, int row, int scale, Entry entry, bool direct8)
{
    mlvObject_t * video = fixture.video();
    writeFlags(video, kAllOff);
    invalidateMlvProcessedPreviewCache(video);
    const Picture fresh = renderThroughEntry(fixture, Entry::Rgb8, 0, scale);
    invalidateMlvProcessedPreviewCache(video);
    EditInsideAStore edit(0, std::thread::id());
    renderThroughEntry(fixture, entry, 0, scale);
    edit.finish();
    const bool took_direct8 = getMlvLastProcessed8DirectPathActive() != 0;
    WindowHook renders;
    renders.owner = std::this_thread::get_id();
    renders.action = [](void *) {};
    Picture again;
    {
        ScopedWindowHook scoped(&renders);
        again = renderThroughEntry(fixture, Entry::Rgb8, 0, scale);
    }
    report(row, scale, edit.came && edit.wrote && edit.locked_at_write && (edit.ready_at_write || renders.fired)
                           && took_direct8 == direct8 && readFlags(video) == kAllOff && samePicture(again, fresh),
           edit.describe() + " direct8=" + std::to_string(took_direct8 ? 1 : 0) + " rendered_again="
               + std::to_string(renders.fired) + " " + describeDifference(again, fresh));
}

// Row 30: the same for frame 1 in the read-ahead worker, which the request of frame 0 starts.
void rowAnEditWaitsForTheReadAheadStore(MlvPipelineFixture & fixture, int row, int scale)
{
    mlvObject_t * video = fixture.video();
    const uint32_t idle_ms = static_cast<uint32_t>(std::chrono::milliseconds(kHangLimit).count() / 2);
    writeFlags(video, kAllOff);
    invalidateMlvProcessedPreviewCache(video);
    const Picture fresh = renderThroughEntry(fixture, Entry::Rgb8, 1, scale);
    invalidateMlvProcessedPreviewCache(video);
    qputenv("MLVAPP_EXPERIMENTAL_PROCESSED8_PREFETCH", "1");
    EditInsideAStore edit(1, std::this_thread::get_id());
    renderThroughEntry(fixture, Entry::Rgb8, 0, scale);
    bool idle = mlvWaitForProcessed8PrefetchIdleForTesting(video, idle_ms) != 0;
    edit.finish();
    const Picture got = renderThroughEntry(fixture, Entry::Rgb8, 1, scale);
    const int prefetched = getMlvLastProcessed8PrefetchHit();
    idle = mlvWaitForProcessed8PrefetchIdleForTesting(video, idle_ms) != 0 && idle;
    qputenv("MLVAPP_EXPERIMENTAL_PROCESSED8_PREFETCH", "0");
    report(row, scale, edit.came && edit.wrote && edit.locked_at_write && (edit.ready_at_write || !prefetched) && idle
                           && samePicture(got, fresh),
           edit.describe() + " idle=" + std::to_string(idle ? 1 : 0) + " prefetched_hit=" + std::to_string(prefetched)
               + " frame1: " + describeDifference(got, fresh));
}

// Rows 31 and 32: this thread holds llrawproc_mutex, as read-ahead does while it searches a frame for bad pixels. A render on
// another thread has to choose its route while the lock is still held. The limit only ends the wait of a render that cannot.
template <typename Render>
void rowTheChoiceDoesNotWait(MlvPipelineFixture & fixture, int row, int scale, int expected_path, const Render & render)
{
    mlvObject_t * video = fixture.video();
    writeFlags(video, kAllOff);
    invalidateMlvProcessedPreviewCache(video);
    std::mutex m;
    std::condition_variable cv;
    bool chosen = false;
    bool chosen_while_held = false;
    Picture got;
    ScopedSeam seam("flags-read", [&](mlvObject_t *) {
        std::lock_guard<std::mutex> lock(m);
        chosen = true;
        cv.notify_all();
    });
    pthread_mutex_lock(&video->llrawproc_mutex);
    std::thread renderer([&] { got = render(); });
    {
        std::unique_lock<std::mutex> lock(m);
        chosen_while_held = cv.wait_for(lock, kHangLimit / 2, [&] { return chosen; });
    }
    pthread_mutex_unlock(&video->llrawproc_mutex);
    renderer.join();
    report(row, scale, chosen_while_held && got.ok && got.path == expected_path,
           "chosen_while_held=" + std::to_string(chosen_while_held ? 1 : 0) + " path=" + std::to_string(got.path)
               + " expected_path=" + std::to_string(expected_path));
}

// Row 33: the two 16-bit stores hold the short lock from the comparison to the ready entry, and not the long one.
void rowThe16BitStoresHoldTheShortLock(MlvPipelineFixture & fixture, int row, int scale)
{
    static std::string seen;
    seen.clear();
    invalidateMlvProcessedPreviewCache(fixture.video());
    g_mlv_render_overlap_test_seam = [](mlvObject_t * video, const char * where) {
        if (std::strncmp(where, "in-16bit-", 9) != 0) return;
        seen += std::string(where + 9) + (mutexIsFree(&video->fix_flags_mutex) ? " short=free" : " short=held")
              + (mutexIsFree(&video->llrawproc_mutex) ? " long=free " : " long=held ");
    };
    renderThroughEntry(fixture, Entry::Rgb16, 0, scale);
    g_mlv_render_overlap_test_seam = nullptr;
    report(row, scale, seen == "exact-store short=held long=free ring-store short=held long=free ", seen);
}

// The test entry point refuses what the reduced renderer does not make. The clip is not opened a second time for this.
void rowUnsupportedScales(MlvPipelineFixture & fixture)
{
    std::vector<uint16_t> pixels(static_cast<std::size_t>(fixture.width()) * static_cast<std::size_t>(fixture.height()) * 3u);
    std::string rendered;
    for (const int scale : { -1, 0, 1, 3, 5, 6, 7, 9, 16 })
    {
        if (mlvRenderScaledRgb16ForTesting(fixture.video(), 0, pixels.data(), scale, 1)) rendered += std::to_string(scale) + ",";
    }
    // As many pixels in another shape, or the decoder refuses the frame first: 2 and 4 do not divide this height.
    std::string unaligned;
    auto & shape = fixture.video()->RAWI;
    const auto width = shape.xRes;
    const auto height = shape.yRes;
    shape.xRes = static_cast<uint16_t>(width * 4);
    shape.yRes = static_cast<uint16_t>(height / 4);
    const int odd_height = shape.yRes;
    for (const int scale : { 2, 4 })
    {
        if (mlvRenderScaledRgb16ForTesting(fixture.video(), 0, pixels.data(), scale, 1)) unaligned += std::to_string(scale) + ",";
    }
    shape.xRes = width;
    shape.yRes = height;
    const bool same_pixels = height % 4 == 0 && odd_height % 2 == 1;
    report(10, 3, rendered.empty() && same_pixels && unaligned.empty(),
           "rendered_scales=" + rendered + " odd_height=" + std::to_string(odd_height) + " rendered_with_it=" + unaligned);
}

// What the variable says about this process. Only a folder that a parent made makes it the child.
enum class Role { Parent, Child, Foreign };

Role roleFor(const QString & value, const QString & timing_file)
{
    if (value.isEmpty()) return Role::Parent;
    const bool parents_folder = QFileInfo(value).isDir() && !timing_file.isEmpty()
                             && timing_file == QDir(value).filePath(QString::fromLatin1(kTimingFileName))
                             && QFileInfo(QDir(value).filePath(QString::fromLatin1(kParentFileName))).isFile();
    return parents_folder ? Role::Child : Role::Foreign;
}

// The parent's mark in its folder.
bool markAsParentsFolder(const QString & folder)
{
    QFile mark(QDir(folder).filePath(QString::fromLatin1(kParentFileName)));
    return mark.open(QIODevice::WriteOnly);
}

// The environment of the child. No switch of the app comes through from outside: one of them could turn off the route a row
// looks at. MLVAPP_TEST_ variables say where the fixtures are.
QProcessEnvironment childEnvironment(const QProcessEnvironment & outside, const QString & folder)
{
    QProcessEnvironment env = outside;
    for (const QString & name : outside.keys())
    {
        if (name.startsWith(QStringLiteral("MLVAPP_"), Qt::CaseInsensitive)
            && !name.startsWith(QStringLiteral("MLVAPP_TEST_"), Qt::CaseInsensitive))
        {
            env.remove(name);
        }
    }
    env.insert(QString::fromLatin1(kOverlapChildVar), folder);
    env.insert(QStringLiteral("MLVAPP_STAGE_TIMING"), QStringLiteral("1"));
    env.insert(QStringLiteral("MLVAPP_STAGE_TIMING_FILE"), QDir(folder).filePath(QString::fromLatin1(kTimingFileName)));
    env.insert(QStringLiteral("MLVAPP_DISABLE_RAW_UINT16_PREFETCH"), QStringLiteral("1"));   // a ring hit skips the hold
    env.insert(QStringLiteral("MLVAPP_EXPERIMENTAL_PROCESSED8_PREFETCH"), QStringLiteral("0"));   // row 16 turns it on
    // test_main.cpp sets this to 1 too late for its own process, so only a child would run on one OpenMP thread
    env.remove(QStringLiteral("OMP_NUM_THREADS"));
    return env;
}

Role roleOfThisProcess()
{
    return roleFor(qEnvironmentVariable(kOverlapChildVar), qEnvironmentVariable("MLVAPP_STAGE_TIMING_FILE"));
}

// Empty when the row has exactly one verdict for each of `scales`, each GREEN, and no other line; otherwise what is wrong.
// The verdict is the third field. The text behind it is for people only. A line that names no row, or names it in another
// spelling than report() does (04), could be about any row, so it is wrong for all of them.
std::string judgeRow(const QString & output, int row, const std::vector<int> & scales)
{
    static const QRegularExpression named(QStringLiteral("^\\[OVERLAP\\] row=([1-9][0-9]*) "));
    static const QRegularExpression form(QStringLiteral("^\\[OVERLAP\\] row=[1-9][0-9]* scale=([1-9][0-9]*) (GREEN|RED)( .*)?$"));
    std::vector<int> missing = scales;
    std::string wrong;
    for (const QString & raw_line : output.split(QLatin1Char('\n')))
    {
        const QString line = raw_line.trimmed();
        if (!line.startsWith(QStringLiteral("[OVERLAP]"))) continue;
        const QRegularExpressionMatch name = named.match(line);
        if (name.hasMatch() && name.captured(1) != QString::number(row)) continue;
        const QRegularExpressionMatch match = form.match(line);
        const auto open = match.hasMatch() ? std::find(missing.begin(), missing.end(), match.captured(1).toInt()) : missing.end();
        if (open == missing.end() || match.captured(2) != QStringLiteral("GREEN"))
        {
            wrong += "not a wanted GREEN verdict: " + line.toStdString() + "\n";
            continue;
        }
        missing.erase(open);
    }
    for (const int scale : missing) wrong += "no GREEN verdict for scale " + std::to_string(scale) + "\n";
    return wrong;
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
        if (!dir.isValid() || !markAsParentsFolder(dir.path())) return run;
        QProcess child;
        child.setProcessEnvironment(childEnvironment(QProcessEnvironment::systemEnvironment(), dir.path()));
        child.setProcessChannelMode(QProcess::MergedChannels);
        child.start(QCoreApplication::applicationFilePath(),
                    { QStringLiteral("--gtest_filter=Processed8RenderOverlap.ChildRunsTheRowsUnderTheReExec") });
        if (!child.waitForStarted(kLimits.start_ms)) return run;
        run.finished = child.waitForFinished(kLimits.finish_ms);
        if (!run.finished)
        {
            child.kill();
            child.waitForFinished(kLimits.kill_ms);
        }
        run.output = QString::fromLocal8Bit(child.readAll());
        run.exit_code = child.exitCode();
        return run;
    }();
    return result;
}

void assertRowIsGreen(int row, const std::vector<int> & scales)
{
    // The child runs its own test only, so a row that finds the variable was not started by a parent here.
    if (roleOfThisProcess() != Role::Parent)
    {
        std::cerr << kOverlapChildVar << " is set in this process, so row " << row << " cannot be judged. Unset it.\n";
        ASSERT_TRUE(roleOfThisProcess() == Role::Parent);
    }
    const ChildResult & run = runRowsOnce();
    for (const QString & line : run.output.split(QLatin1Char('\n')))
    {
        if (line.startsWith(QStringLiteral("[OVERLAP] row=%1 ").arg(row))) std::cout << line.trimmed().toStdString() << "\n";
    }
    if (!run.finished || run.exit_code != 0) std::cerr << run.output.toStdString() << "\n";
    ASSERT_TRUE(run.finished);
    ASSERT_EQ(0, run.exit_code);
    ASSERT_EQ(std::string(), judgeRow(run.output, row, scales));
}

} // namespace

// Runs only under the re-exec (without the variable it is a no-op pass). A RED row is printed, not asserted, so one run
// shows all of them.
TEST(Processed8RenderOverlap, ChildRunsTheRowsUnderTheReExec)
{
    if (roleOfThisProcess() == Role::Parent) return;
    ASSERT_TRUE(roleOfThisProcess() == Role::Child);
    ASSERT_TRUE(mlv_stage_timing_enabled());
    const auto since_start = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - kProcessStart);
    const ChildDeadline deadline(std::chrono::milliseconds(childTimeLeftMs(since_start.count())), [] {
        std::printf("[OVERLAP] the child ran out of time in the row after the last one above\n");
        std::fflush(stdout);
        std::_Exit(3);
    });

    MlvPipelineFixture fixture;
    QString error_message;
    ASSERT_TRUE(fixture.openTinyDualIso(&error_message));
    ASSERT_TRUE(fixture.loadReceipt(QStringLiteral("tests/fixtures/receipts/tiny_dual_iso_hq.marxml"), &error_message));
    ASSERT_TRUE(fixture.applyReceipt(&error_message));
    const ReceiptFlags receipt = readFlags(fixture.video());
    ASSERT_EQ(1, receipt[0]);   // focus_pixels: the full-resolution repairs are on
    ASSERT_EQ(0, receipt[2]);   // vertical_stripes: the edit of rows 3 to 9 turns it on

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

        const auto reduced = [&] { return renderPicture(fixture, 0, scale); };
        rowEditAfterTheChoice(fixture, 4, scale, (scale == 4) ? 3 : 5, true, reduced);
        writeFlags(fixture.video(), receipt);
    }
    // This receipt allows the direct 8-bit route.
    rowEditIsNotHiddenByACache(fixture, 7, 4, Entry::Rgb16, false);
    rowEditIsNotHiddenByACache(fixture, 8, 4, Entry::Rgb8, true);
    rowEditIsNotHiddenByACache(fixture, 9, 4, Entry::Rgb8FromRaw, true);
    rowsUndoneEditIsNotCached(fixture, 4, Entry::Rgb16, false, 0,
                              { { 11, nullptr }, { 19, "before-16bit-exact-store" }, { 20, "before-16bit-ring-store" } });
    rowsUndoneEditIsNotCached(fixture, 4, Entry::Rgb8, true, 1, { { 12, nullptr }, { 21, "before-8bit-store" } });
    rowsUndoneEditIsNotCached(fixture, 4, Entry::Rgb8FromRaw, true, 2, { { 13, nullptr }, { 22, "before-8bit-store" } });
    rowUndoneEditInThePicture(fixture, 15, 25, 4);
    rowReadAheadKeepsItsReceipt(fixture, 16, 4);
    rowReadAheadLooksRightBeforeItsStore(fixture, 24, 4);
    rowAnEditWaitsForTheStore(fixture, 27, 4, Entry::Rgb8, true);
    rowAnEditWaitsForTheStore(fixture, 28, 4, Entry::Rgb8FromRaw, true);
    rowAnEditWaitsForTheReadAheadStore(fixture, 30, 4);
    rowThe16BitStoresHoldTheShortLock(fixture, 33, 4);
    rowEveryFlagIsCounted(fixture);

    // Row 17: the two dispatchers, for a decoded frame at x4 and for a file frame at x2. With this switch off the x2 one has
    // no way of its own with repairs, so it must leave the reduced routes (path 0; without repairs it is 5).
    rowFlagsAreReadTogether(fixture, 17, 4, 3, true, [&] { return renderThroughEntry(fixture, Entry::Rgb8FromRaw, 0, 4); });
    qputenv("MLVAPP_ENABLE_DUAL_ISO_X2_FULLRES_FIXES", "0");
    mlv_phase4bv_reset_env_cache_for_testing();
    rowFlagsAreReadTogether(fixture, 17, 2, 0, false, [&] { return renderPicture(fixture, 0, 2); });
    qunsetenv("MLVAPP_ENABLE_DUAL_ISO_X2_FULLRES_FIXES");
    mlv_phase4bv_reset_env_cache_for_testing();
    // Rows 31 and 32: the same four decisions as rows 17 and 18.
    rowTheChoiceDoesNotWait(fixture, 31, 4, 3, [&] { return renderThroughEntry(fixture, Entry::Rgb8FromRaw, 0, 4); });
    rowTheChoiceDoesNotWait(fixture, 31, 2, 5, [&] { return renderPicture(fixture, 0, 2); });

    // Row 5: the half-size x2 route. Row 6: the quarter-size x2 picture and the half-size x1 picture of the 8-bit entry
    // when it goes through the 16-bit one, which a little sharpening makes it do.
    mlvSetPlaybackProxyLevel(0);
    rowEditAfterTheChoice(fixture, 5, 2, 4, false, [&] { return renderPicture(fixture, 0, 2); });
    mlvSetPlaybackProxyLevel(-1);
    processingSetSharpening(fixture.processing(), 0.01);
    rowEditAfterTheChoice(fixture, 6, 2, 11, true, [&] { return renderThroughEntry(fixture, Entry::Rgb8, 0, 2); });
    rowEditAfterTheChoice(fixture, 6, 1, 7, false, [&] { return renderThroughEntry(fixture, Entry::Rgb8, 0, 1); });
    rowsUndoneEditIsNotCached(fixture, 4, Entry::Rgb8, false, 3, { { 14, nullptr }, { 23, "before-8bit-store" } });
    // Row 18: the two routes that choose before the dispatcher does, quarter size at x2 (path 11 without repairs) and half
    // size at x1 (7).
    rowFlagsAreReadTogether(fixture, 18, 2, 4, false, [&] { return renderThroughEntry(fixture, Entry::Rgb8, 0, 2); });
    rowFlagsAreReadTogether(fixture, 18, 1, 0, false, [&] { return renderThroughEntry(fixture, Entry::Rgb8, 0, 1); });
    rowTheChoiceDoesNotWait(fixture, 32, 2, 11, [&] { return renderThroughEntry(fixture, Entry::Rgb8, 0, 2); });
    rowTheChoiceDoesNotWait(fixture, 32, 1, 7, [&] { return renderThroughEntry(fixture, Entry::Rgb8, 0, 1); });
    rowAnEditWaitsForTheStore(fixture, 29, 4, Entry::Rgb8, false);
    rowUnsupportedScales(fixture);
}

// Row 1: inside a render the shared flags hold the receipt's values.
TEST(Processed8RenderOverlap, FlagsStayPutInsideARender)
{
    assertRowIsGreen(1, { 4, 2 });
}

// Row 2: a render that chooses its path inside another render takes the path, and makes the bytes, it makes alone.
TEST(Processed8RenderOverlap, OverlappedRenderKeepsItsPathAndBytes)
{
    assertRowIsGreen(2, { 4, 2 });
}

// Row 3: an edit of a flag during a render is still there after it.
TEST(Processed8RenderOverlap, AnEditDuringARenderIsKept)
{
    assertRowIsGreen(3, { 4, 2 });
}

// Row 4: an edit between a render's choice of a path and its reconstruction does not move that render to another path.
TEST(Processed8RenderOverlap, AnEditAfterTheChoiceDoesNotMoveTheRender)
{
    assertRowIsGreen(4, { 4, 2 });
}

// Rows 5 and 6: the same on the other reduced routes this clip reaches.
TEST(Processed8RenderOverlap, AnEditAfterTheChoiceDoesNotMoveTheOtherRoutes)
{
    assertRowIsGreen(5, { 2 });
    assertRowIsGreen(6, { 2, 1 });
}

// Rows 7 to 9: a picture made before an edit is not cached as one made after it (16-bit, direct 8-bit, 8-bit from a decoded
// frame). Row 6 covers the 8-bit cache behind the 16-bit render.
TEST(Processed8RenderOverlap, AnEditDuringARenderIsNotHiddenByThe16BitCache)
{
    assertRowIsGreen(7, { 4 });
}

TEST(Processed8RenderOverlap, AnEditDuringARenderIsNotHiddenByTheDirect8Cache)
{
    assertRowIsGreen(8, { 4 });
}

TEST(Processed8RenderOverlap, AnEditDuringARenderIsNotHiddenByTheFromRawCache)
{
    assertRowIsGreen(9, { 4 });
}

// Row 10, reported as scale 3: the test entry point refuses what the reduced renderer does not make.
TEST(Processed8RenderOverlap, TheTestEntryPointTakesSupportedScalesOnly)
{
    assertRowIsGreen(10, { 3 });
}

// Rows 11 to 14: a flag switched on and back off within one render. Its picture is in no cache afterwards (16-bit, direct
// 8-bit, 8-bit from a decoded frame, 8-bit behind the 16-bit render).
TEST(Processed8RenderOverlap, AnUndoneEditIsNotHiddenByThe16BitCache)
{
    assertRowIsGreen(11, { 4 });
}

TEST(Processed8RenderOverlap, AnUndoneEditIsNotHiddenByTheDirect8Cache)
{
    assertRowIsGreen(12, { 4 });
}

TEST(Processed8RenderOverlap, AnUndoneEditIsNotHiddenByTheFromRawCache)
{
    assertRowIsGreen(13, { 4 });
}

TEST(Processed8RenderOverlap, AnUndoneEditIsNotHiddenByTheIndirect8Cache)
{
    assertRowIsGreen(14, { 4 });
}

// Row 15: the same where the picture has the edit in it.
TEST(Processed8RenderOverlap, APictureWithAnUndoneEditIsNotServedAgain)
{
    assertRowIsGreen(15, { 4 });
}

// Row 16: a picture the read-ahead worker made with an edited flag is not served for the receipt without it.
TEST(Processed8RenderOverlap, ReadAheadStoresNoPictureOfAnotherReceipt)
{
    assertRowIsGreen(16, { 4 });
}

// Rows 17 and 18: a repair handed from one flag to another while a render reads them does not make the render go without.
TEST(Processed8RenderOverlap, ARepairThatChangesOverIsNotLeftOut)
{
    assertRowIsGreen(17, { 4, 2 });
}

TEST(Processed8RenderOverlap, ARepairThatChangesOverIsNotLeftOutByTheOtherRoutes)
{
    assertRowIsGreen(18, { 2, 1 });
}

// Rows 19 to 23: as rows 11 to 14, but the edit comes at the last moment before the entry is made ready.
TEST(Processed8RenderOverlap, AnUndoneEditRightBeforeThe16BitStoresIsSeen)
{
    assertRowIsGreen(19, { 4 });
    assertRowIsGreen(20, { 4 });
}

TEST(Processed8RenderOverlap, AnUndoneEditRightBeforeThe8BitStoresIsSeen)
{
    assertRowIsGreen(21, { 4 });
    assertRowIsGreen(22, { 4 });
    assertRowIsGreen(23, { 4 });
}

// Row 24: the same for the read-ahead worker.
TEST(Processed8RenderOverlap, AnUndoneEditRightBeforeTheReadAheadStoreIsSeen)
{
    assertRowIsGreen(24, { 4 });
}

// Row 25: the window's display cache does not show a picture with an undone edit in place of a later one without it.
TEST(Processed8RenderOverlap, TheDisplayCacheKeepsNoPictureOfAnUndoneEdit)
{
    assertRowIsGreen(25, { 4 });
}

// Row 26, reported as scale 1: every change of each of the four flags is counted.
TEST(Processed8RenderOverlap, EveryChangeOfAFlagIsCounted)
{
    assertRowIsGreen(26, { 1 });
}

// Rows 27 to 30: an edit that comes when a store has already compared the count waits until the entry is ready.
TEST(Processed8RenderOverlap, AnEditWaitsForThe8BitStores)
{
    assertRowIsGreen(27, { 4 });
    assertRowIsGreen(28, { 4 });
    assertRowIsGreen(29, { 4 });
}

TEST(Processed8RenderOverlap, AnEditWaitsForTheReadAheadStore)
{
    assertRowIsGreen(30, { 4 });
}

// Rows 31 and 32: a render chooses its route while another thread holds llrawproc_mutex.
TEST(Processed8RenderOverlap, TheChoiceOfARouteDoesNotWaitForLlrawproc)
{
    assertRowIsGreen(31, { 4, 2 });
    assertRowIsGreen(32, { 2, 1 });
}

TEST(Processed8RenderOverlap, The16BitStoresHoldTheShortLock)
{
    assertRowIsGreen(33, { 4 });
}

// Row 25 runs the decision, not the window. That the window asks it for both the lookup and the store, and that drawFrame
// compares the count around everything it renders, is read from the source.
TEST(Processed8RenderOverlap, TheWindowAsksForTheLookupAndTheStore)
{
    std::string taken;
    for (int bits = 0; bits < 8; ++bits)
    {
        if (displayPreviewCacheTakesFrame(bits & 4, bits & 2, bits & 1)) taken += std::to_string(bits) + " ";
    }
    ASSERT_EQ(std::string("4 "), taken);

    const auto read = [](const QString & path) {
        QFile file(repo_file_path(path));
        return file.open(QIODevice::ReadOnly) ? QString::fromUtf8(file.readAll()) : QString();
    };
    const QString window = read(QStringLiteral("platform/qt/MainWindow.cpp"));
    ASSERT_EQ(1, window.count(QStringLiteral("displayCacheTakesFrame = displayPreviewCacheTakesFrame(")));
    ASSERT_EQ(1, window.count(QStringLiteral("task.readyFrame.rawFixEditedDuringRender );")));
    ASSERT_EQ(2, window.count(QStringLiteral("if( displayCacheTakesFrame )")));
    ASSERT_EQ(0, window.count(QStringLiteral("displayPreviewCachingAllowed && !framePresentedByViewport")));

    const QString render = read(QStringLiteral("platform/qt/RenderFrameThread.cpp"));
    const auto from = render.indexOf(QStringLiteral("void RenderFrameThread::drawFrame("));
    ASSERT_TRUE(from >= 0);
    const auto sample = render.indexOf(QStringLiteral("rawFixChangesAtDrawFrameEntry = mlv_receipt_fix_flag_changes("), from);
    const auto first_render = render.indexOf(QStringLiteral("getMlvProcessedFrame"), from);
    const auto last_signature = render.indexOf(QStringLiteral("slot.processedFrame16Signature ="), from);
    const auto compared = render.indexOf(QStringLiteral("slot.rawFixEditedDuringRender ="), from);
    ASSERT_TRUE(sample > from);
    ASSERT_TRUE(first_render > sample);
    ASSERT_TRUE(last_signature > first_render);
    ASSERT_TRUE(compared > last_signature);
    ASSERT_EQ(1, render.count(QStringLiteral("frame->rawFixEditedDuringRender = slot.rawFixEditedDuringRender;")));
}

// The judge of the rows, on made-up child output.
TEST(Processed8RenderOverlap, ARowNeedsOneGreenVerdictPerScale)
{
    const QString good4 = QStringLiteral("[OVERLAP] row=4 scale=4 GREEN held=1\n");
    const QString good2 = QStringLiteral("[OVERLAP] row=4 scale=2 GREEN held=1\n");
    const std::vector<int> scales = { 4, 2 };
    ASSERT_EQ(std::string(), judgeRow(good4 + good2, 4, scales));
    ASSERT_EQ(std::string(), judgeRow(QStringLiteral("[RUN] x\r\n[OVERLAP] row=4 scale=2 GREEN a\r\n[OVERLAP] row=4 scale=4 "
                                                     "GREEN b\r\n[OVERLAP] row=3 scale=4 RED c\r\n"), 4, scales));
    ASSERT_EQ(std::string(), judgeRow(good2, 4, { 2 }));

    const std::vector<QString> refused = {
        QString(),
        good4,
        good2,
        good4 + good4,
        good2 + good2,
        good4 + good2 + good2,
        good4 + QStringLiteral("[OVERLAP] row=4 scale=8 GREEN held=1\n"),
        good4 + QStringLiteral("[OVERLAP] row=4 scale=2 RED held=1\n"),
        good4 + QStringLiteral("[OVERLAP] row=4 scale=2 RED the reference was GREEN here\n"),
        good4 + QStringLiteral("[OVERLAP] row=4 scale=2 was GREEN here\n"),
        good4 + QStringLiteral("[OVERLAP] row=4 scale=2 GREENISH GREEN held=1\n"),
        good4 + good2 + QStringLiteral("[OVERLAP] row=4 scale=2 RED held=1\n"),
        good4 + QStringLiteral("note: [OVERLAP] row=4 scale=2 GREEN held=1\n"),
        good4 + QStringLiteral("[OVERLAP] row=40 scale=2 GREEN held=1\n"),
        good4 + good2 + QStringLiteral("[OVERLAP] row=04 scale=2 RED held=1\n"),
        good4 + good2 + QStringLiteral("[OVERLAP] row=04 scale=2 GREEN held=1\n"),
        good4 + good2 + QStringLiteral("[OVERLAP] row=+4 scale=2 RED held=1\n"),
        good4 + good2 + QStringLiteral("[OVERLAP] row= 4 scale=2 RED held=1\n"),
        good4 + good2 + QStringLiteral("[OVERLAP]  row=4 scale=2 RED held=1\n"),
        good4 + QStringLiteral("[OVERLAP] row=4 scale=02 GREEN held=1\n"),
        good4 + good2 + QStringLiteral("[OVERLAP] row=4\n"),
        good4 + good2 + QStringLiteral("[OVERLAP] the child ran out of time\n"),
    };
    std::string accepted;
    for (std::size_t i = 0; i < refused.size(); ++i)
    {
        if (judgeRow(refused[i], 4, scales).empty()) accepted += std::to_string(i) + " ";
    }
    ASSERT_EQ(std::string(), accepted);
}

// A variable left over from somewhere else makes no child, and no test here may pass because of it.
TEST(Processed8RenderOverlap, OnlyAParentMakesAChild)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString timing_file = dir.filePath(QString::fromLatin1(kTimingFileName));
    ASSERT_TRUE(roleFor(QString(), QString()) == Role::Parent);
    ASSERT_TRUE(roleFor(dir.path(), timing_file) == Role::Foreign);   // a folder that is there, but that no parent made
    ASSERT_TRUE(markAsParentsFolder(dir.path()));
    ASSERT_TRUE(roleFor(dir.path(), timing_file) == Role::Child);
    std::string accepted;
    for (const QString & value : { QStringLiteral("0"), QStringLiteral("1"), QStringLiteral("no"),
                                   dir.filePath(QStringLiteral("absent")), QDir::tempPath() })
    {
        if (roleFor(value, timing_file) != Role::Foreign) accepted += value.toStdString() + " ";
    }
    if (roleFor(dir.path(), QString()) != Role::Foreign) accepted += "no-timing-file ";
    ASSERT_EQ(std::string(), accepted);
}

// A switch of the app that is set where the tests run does not reach the child. Each of these would send a row another way.
TEST(Processed8RenderOverlap, NoSwitchFromOutsideReachesTheChild)
{
    QProcessEnvironment outside;
    for (const char * const name : { "MLVAPP_DISABLE_PHASE4BV2", "MLVAPP_DISABLE_PHASE4BV3", "MLVAPP_ENABLE_DUAL_ISO_X2_FULLRES_FIXES",
                                     "MLVAPP_ENABLE_DUAL_ISO_X4_FULLRES_FIXES", "MLVAPP_ENABLE_DUAL_ISO_FAST_X4_IN_HQ",
                                     "MLVAPP_DISABLE_QUARTERRES_X2_PREVIEW", "MLVAPP_DISABLE_HALFRES_X1_PREVIEW",
                                     "MLVAPP_PLAYBACK_AGGRESSIVE_PREVIEW", "MLVAPP_PROCESSED8_LOOKAHEAD", "OMP_NUM_THREADS" })
    {
        outside.insert(QString::fromLatin1(name), QStringLiteral("1"));
    }
    outside.insert(QStringLiteral("MLVAPP_STAGE_TIMING"), QStringLiteral("0"));
    outside.insert(QStringLiteral("MLVAPP_TEST_REPO_ROOT"), QStringLiteral("root"));
    outside.insert(QStringLiteral("PATH"), QStringLiteral("path"));
    QStringList names = childEnvironment(outside, QStringLiteral("folder")).keys();
    names.sort();
    ASSERT_EQ(std::string("MLVAPP_DISABLE_RAW_UINT16_PREFETCH MLVAPP_EXPERIMENTAL_PROCESSED8_PREFETCH MLVAPP_STAGE_TIMING "
                          "MLVAPP_STAGE_TIMING_FILE MLVAPP_TEST_PROCESSED8_RENDER_OVERLAP_CHILD MLVAPP_TEST_REPO_ROOT PATH"),
              names.join(QLatin1Char(' ')).toStdString());
    ASSERT_EQ(std::string("1"), childEnvironment(outside, QStringLiteral("folder"))
                                    .value(QStringLiteral("MLVAPP_STAGE_TIMING")).toStdString());
}

// The child ends itself when a row never comes back, and not when its rows are done.
TEST(Processed8RenderOverlap, TheDeadlineEndsAChildThatHangs)
{
    std::mutex m;
    std::condition_variable cv;
    bool ended = false;
    const auto end = [&] {
        std::lock_guard<std::mutex> lock(m);
        ended = true;
        cv.notify_all();
    };
    {
        const ChildDeadline deadline(std::chrono::hours(1), end);
    }
    ASSERT_TRUE(!ended);
    const ChildDeadline deadline(std::chrono::milliseconds(0), end);
    std::unique_lock<std::mutex> lock(m);
    ASSERT_TRUE(cv.wait_for(lock, kHangLimit, [&] { return ended; }));
}

// The hold and the cleanup in every order around the cleanup's limit, on a made-up clock. After the cleanup nothing may be
// held, or the thread that decodes next stands there for ever and the join behind the cleanup with it.
TEST(Processed8RenderOverlap, NothingIsHeldAfterTheCleanup)
{
    static int armed;
    const int limit_ms = 1000;
    std::string left_armed;
    for (int hook_ms = 0; hook_ms <= 2 * limit_ms; hook_ms += 250)
    {
        for (const bool hook_first : { true, false })   // the order when both come at the same time
        {
            armed = 0;
            std::mutex m;
            DecodeHold hold(m);
            hold.set = [](int on) { armed = on; };
            const bool hook_before = hook_ms < limit_ms || (hook_ms == limit_ms && hook_first);
            if (hook_before) hold.arm();
            ASSERT_EQ(hook_before ? 1 : 0, armed);
            hold.close();
            if (!hook_before) hold.arm();
            if (armed) left_armed += std::to_string(hook_ms) + (hook_first ? "a " : "b ");
        }
    }
    ASSERT_EQ(std::string(), left_armed);
}

// However long the rows take, the child ends itself before the parent gives up, and the parent has its answer before CI
// stops the shard. What the shard spent before this file is not in the sum: a test cannot know it.
TEST(Processed8RenderOverlap, TheChildEndsBeforeTheShardLimit)
{
    std::string late;
    for (int rows_ms = 0; rows_ms <= 2 * kCiShardLimitMs; rows_ms += 10000)
    {
        const int child_ms = std::min(rows_ms, kLimits.child_ms);
        const bool ends_itself = child_ms < kLimits.finish_ms;
        const int parent_ms = kLimits.start_ms
                            + (ends_itself ? child_ms : kLimits.finish_ms + kLimits.kill_ms + kLimits.destructor_ms);
        if (!ends_itself || parent_ms >= kAllLimitsMs) late += std::to_string(rows_ms) + " ";
    }
    ASSERT_EQ(std::string(), late);
    // the same however long the child takes to open its clip before it sets its deadline
    std::string late_setup;
    for (int setup_ms = 0; setup_ms <= kLimits.child_ms; setup_ms += 1000)
    {
        if (setup_ms + childTimeLeftMs(setup_ms) >= kLimits.finish_ms) late_setup += std::to_string(setup_ms) + " ";
    }
    ASSERT_EQ(std::string(), late_setup);
    ASSERT_TRUE(kLimits.kill_ms > 0);
    ASSERT_TRUE(kLimits.total() < kAllLimitsMs);
    // if every wait of the child ran out, it would still print its rows itself: per scale row 2 waits up to three limits
    // (its hook one, its main thread two, at the same time) and row 4 one; rows 5 and 6 wait three in all, row 15 one, and
    // row 16 one and three halves, row 24 three halves, row 30 two halves, and rows 31 and 32 one half for each of two scales
    const int half_waits = 2 * (2 * (2 + 1) + 3 + 1 + 1) + 3 + 3 + 2 + 4;
    ASSERT_TRUE(half_waits * std::chrono::duration_cast<std::chrono::milliseconds>(kHangLimit).count() / 2 < kLimits.child_ms);
}
