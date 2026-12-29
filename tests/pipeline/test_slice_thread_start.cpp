// GRADE-THREAD-START-UNCHECKED-1: applyProcessingObject and debayerEasy cut a frame into slices and start one worker for each. A
// refused start was not noticed, so that slice of the picture kept what was in the buffer before, and the frame counted as good.
//
// The seam is in this program only: the __wrap_pthread_create of test_cache_thread_detach.cpp asks sliceThreadStartIsRefused first.
#include "../common/minitest.h"

#include <QtGlobal>

#ifdef Q_OS_WIN

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include <pthread.h>

extern "C" {
#include "../../src/debayer/debayer.h"
#include "../../src/processing/raw_processing.h"
}

bool sliceThreadStartIsRefused(pthread_t * thread);

namespace
{
constexpr int kThreads = 4;
constexpr int kWidth = 64;
constexpr int kHeight = 50;            // slices of 12, 12, 12 and 14 rows in both functions
constexpr uint16_t kUnwritten = 0xA5A5;

struct Starts
{
    bool counted = false;
    int refuse_at = -1;                // index of the start to refuse, -1 for none
    bool and_all_later = false;
    int attempts = 0;
    int refusals = 0;
};

thread_local Starts t_starts;          // only the starts that the test's own thread makes

// Counts and refuses the starts of this thread until the end of the scope.
struct StartScope
{
    StartScope(int refuse_at, bool and_all_later) { t_starts = Starts{ true, refuse_at, and_all_later, 0, 0 }; }
    ~StartScope() { t_starts.counted = false; }
    StartScope(const StartScope &) = delete;
};

struct Frame
{
    std::vector<uint16_t> output;
    std::vector<uint16_t> graded_input;    // applyProcessingObject writes to its input too
    int attempts = 0;
    int refusals = 0;
};

struct Processing
{
    processingObject_t * const object = initProcessingObject();
    Processing()
    {
        ASSERT_TRUE(object != nullptr);
        processingSetShadows(object, 0.30);        // with these two every slice reads its part of the blur image
        processingSetHighlights(object, -0.20);
    }
    ~Processing() { freeProcessingObject(object); }
    Processing(const Processing &) = delete;
};

uint16_t sample(int x, int y, int channel)
{
    return static_cast<uint16_t>((1000 + x * 173 + y * 911 + channel * 4001 + ((x ^ y) * 29)) % 60000);
}

Frame grade(processingObject_t * processing, int refuse_at = -1, bool and_all_later = false)
{
    Frame frame;
    for (int y = 0; y < kHeight; ++y)
        for (int x = 0; x < kWidth; ++x)
            for (int c = 0; c < 3; ++c) frame.graded_input.push_back(sample(x, y, c));
    frame.output.assign(frame.graded_input.size(), kUnwritten);
    const StartScope scope(refuse_at, and_all_later);
    applyProcessingObject(processing, kWidth, kHeight, frame.graded_input.data(), frame.output.data(), kThreads, 1, 0);
    frame.attempts = t_starts.attempts;
    frame.refusals = t_starts.refusals;
    return frame;
}

Frame debayer(int type, int refuse_at = -1, bool and_all_later = false)
{
    std::vector<float> bayer;
    for (int y = 0; y < kHeight; ++y)
        for (int x = 0; x < kWidth; ++x) bayer.push_back(static_cast<float>(sample(x, y, 0)));
    Frame frame;
    frame.output.assign(bayer.size() * 3, kUnwritten);
    const StartScope scope(refuse_at, and_all_later);
    debayerEasy(frame.output.data(), bayer.data(), kWidth, kHeight, kThreads, type);
    frame.attempts = t_starts.attempts;
    frame.refusals = t_starts.refusals;
    return frame;
}

// The first row of the picture that differs, -1 when none does.
int firstOtherRow(const std::vector<uint16_t> & expected, const std::vector<uint16_t> & actual)
{
    for (std::size_t i = 0; i < expected.size(); ++i)
        if (expected[i] != actual[i]) return static_cast<int>(i / (kWidth * 3));
    return -1;
}

// Renders with the start n refused, alone and with every later one, for the first, a middle and the last slice, and compares each
// frame with one whose starts all succeed. Every case runs and is named, so a failure lists all the cases that are wrong.
template <typename Render>
std::string brokenFrames(const std::string & what, Render render)
{
    const Frame whole = render(-1, false);
    const Frame again = render(-1, false);
    ASSERT_TRUE(whole.output == again.output && whole.graded_input == again.graded_input);   // the comparison is stable
    std::string broken;
    for (const int n : { 0, 1, 3 })
    {
        for (const bool and_all_later : { false, true })
        {
            const Frame frame = render(n, and_all_later);
            const int row = firstOtherRow(whole.output, frame.output);
            const int input_row = firstOtherRow(whole.graded_input, frame.graded_input);
            minitest::note_assertion();
            std::string wrong;
            if (row >= 0) wrong += " first other output row=" + std::to_string(row) + (frame.output[row * kWidth * 3] == kUnwritten ? " (unwritten)" : "");
            if (input_row >= 0) wrong += " first other input row=" + std::to_string(input_row);
            // Only for a whole picture: one refusal shows that the seam was reached, n + 1 starts that none follows a refusal.
            if (wrong.empty() && (frame.refusals != 1 || frame.attempts != n + 1))
                wrong = " refusals=" + std::to_string(frame.refusals) + " attempts=" + std::to_string(frame.attempts);
            if (!wrong.empty()) broken += "[" + what + " n=" + std::to_string(n) + (and_all_later ? " and all later:" : " only:") + wrong + "] ";
        }
    }
    return broken;
}
} // namespace

// Asked by __wrap_pthread_create before anything else. The handle of a refused start is 0: code that joins it all the same meets no
// random value.
bool sliceThreadStartIsRefused(pthread_t * thread)
{
    if (!t_starts.counted) return false;
    const int index = t_starts.attempts++;
    if (index != t_starts.refuse_at && !(t_starts.and_all_later && index > t_starts.refuse_at)) return false;
    ++t_starts.refusals;
    *thread = 0;
    return true;
}

TEST(SliceThreadStart, AGradedFrameIsWholeWhenAStartIsRefused)
{
    const Processing processing;
    const std::string broken = brokenFrames("grade", [&](int n, bool and_all_later) { return grade(processing.object, n, and_all_later); });
    if (!broken.empty()) minitest::fail(__FILE__, __LINE__, "a refused start leaves the graded frame whole", broken);
}

TEST(SliceThreadStart, ASimpleDebayeredFrameIsWholeWhenAStartIsRefused)
{
    std::string broken;
    for (const int type : { 3, 2 })
        broken += brokenFrames("type " + std::to_string(type), [&](int n, bool and_all_later) { return debayer(type, n, and_all_later); });
    if (!broken.empty()) minitest::fail(__FILE__, __LINE__, "a refused start leaves the debayered frame whole", broken);
}

TEST(SliceThreadStart, AFrameWithoutARefusalStartsEveryWorker)
{
    const Processing processing;
    for (const Frame & frame : { grade(processing.object), debayer(3), debayer(2) })
    {
        ASSERT_EQ(kThreads, frame.attempts);
        ASSERT_EQ(0, frame.refusals);
    }
}

#else

TEST(SliceThreadStart, AGradedFrameIsWholeWhenAStartIsRefused) { SKIP_TEST("the seam is linked on Windows only"); }
TEST(SliceThreadStart, ASimpleDebayeredFrameIsWholeWhenAStartIsRefused) { SKIP_TEST("the seam is linked on Windows only"); }
TEST(SliceThreadStart, AFrameWithoutARefusalStartsEveryWorker) { SKIP_TEST("the seam is linked on Windows only"); }

#endif
