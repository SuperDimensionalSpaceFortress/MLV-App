// DUALISO-DIM-STRETCH-FROZEN-ROW-PHASE-1: some Dual ISO clips move their bright/dark row pattern by one sensor row per
// camera frame. On a dim frame the per-frame probe measures nothing; the resolver then kept the cached pattern, which is
// wrong 3 frames in 4. These rows drive the llrawproc entry points on an in-memory clip with its own frame index and read
// the resolved pattern through state that existed before the repair, so all but the rows that use a test hook (PausedRun, and
// the one without memory) compile on the code before it. The rows named Red* fail on the code before their repair by an assertion about
// the row pattern. The model functions have their own rows in test_dual_iso_phase_model.cpp.
#include "../common/minitest.h"

#include "../../platform/qt/DynamicLookAssistSampler.h"
#include "../../src/mlv_include.h"
#include "../../src/mlv/llrawproc/dualiso.h"
#include "../../src/mlv/llrawproc/llrawproc_object.h"
#include "../../src/mlv/pipeline_stage_capture.h"
#include "../../src/processing/playback_downsample.h"

#include <QByteArray>
#include <QDir>
#include <QFile>
#include <QTemporaryDir>
#include <QtGlobal>

#ifdef Q_OS_WIN
#include <fcntl.h>
#include <io.h>
#include <sys/stat.h>
#endif

#include <algorithm>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#ifdef Q_OS_WIN  // the fake GPU backend exists only there
extern "C" int llrpInstallFakeGpuPlaybackReconBackendForTesting(int install);
extern "C" int llrpResetGpuExportBackendForTesting(void);
extern "C" void llrpFakeGpuBackendInjectRunFailureForTesting(int rc, int cuda_code, const char * name);
#endif

namespace {

const int kPatterns[4][4] = {{1, 1, 0, 0}, {1, 0, 0, 1}, {0, 0, 1, 1}, {0, 1, 1, 0}};
constexpr int kSize = 128;
constexpr int kBlack = 1024;
constexpr uint32_t kFrames = 1024;

// A clip that moves by one row per camera frame: the pattern index falls by one (iso_patterns order).
int movingPattern(uint32_t cameraFrame) { return static_cast<int>((2u - cameraFrame) & 3u); }

enum class Light { Decided, Undecided, Black };

// A textured frame with a few highlights. Decided: bright rows 150 and dark rows 9 over black. Undecided: 12 and 2.
std::vector<uint16_t> makeFrame(int pattern, Light light, int width = kSize, int height = kSize)
{
    std::vector<uint16_t> frame(static_cast<size_t>(width) * static_cast<size_t>(height), kBlack);
    if (light == Light::Black) return frame;
    for (int y = 0; y < height; ++y)
    {
        const int signal = kPatterns[pattern][y & 3] ? (light == Light::Decided ? 150 : 12)
                                                     : (light == Light::Decided ? 9 : 2);
        for (int x = 0; x < width; ++x)
        {
            double scene = 0.1 + 1.8 * static_cast<double>((x / 8 + y / 8) % 16) / 15.0;
            if (((x * 7 + y * 13) % 97) == 0) scene *= 12.0;
            const int noise = ((x * 3 + y * 5) & 7) - 4;
            frame[static_cast<size_t>(y) * static_cast<size_t>(width) + static_cast<size_t>(x)] =
                static_cast<uint16_t>(kBlack + static_cast<int>(signal * scene) + noise);
        }
    }
    return frame;
}

struct Worker
{
    Worker() { llrpInitWorkerState(&state); }
    ~Worker() { llrpFreeWorkerState(&state); }
    llrawprocWorkerState_t state;
};

// An environment variable for one row. The phase switch is read once, so it is read again on both edges.
struct ScopedEnv
{
    ScopedEnv(const char * envName, const char * value)
        : name(envName), had(qEnvironmentVariableIsSet(envName)), old(qgetenv(envName))
    {
        if (value) qputenv(name, value); else qunsetenv(name);
        dualiso_debug_reset_phase_verify_env_cache();
    }
    ~ScopedEnv()
    {
        if (had) qputenv(name, old); else qunsetenv(name);
        dualiso_debug_reset_phase_verify_env_cache();
    }
    const char * name;
    bool had;
    QByteArray old;
};

// The pattern index the resolver settled on in the last run on this thread, -1 = none.
int resolvedPattern()
{
    dualiso_full20bit_timing_t timing;
    dualiso_debug_get_full20bit_timing(&timing);
    return (timing.pattern_resolved <= -1 && timing.pattern_resolved >= -4) ? -timing.pattern_resolved - 1 : -1;
}

dualiso_full20bit_timing_t lastTiming()
{
    dualiso_full20bit_timing_t timing;
    dualiso_debug_get_full20bit_timing(&timing);
    return timing;
}

// DUALISO_FULL20_PATTERN_SOURCE_CACHED_NEGATIVE_PREDICTED, as a number: this file also compiles on code without the name.
constexpr int kPredictedSource = 8;

uint64_t pictureHash(const std::vector<uint16_t> & picture)
{
    uint64_t hash = 1469598103934665603ull;
    for (const uint16_t value : picture) hash = (hash ^ value) * 1099511628211ull;
    return hash;
}

#ifdef Q_OS_WIN
// What the C stream stderr receives while body runs.
QByteArray stderrOf(const std::function<void()> & body)
{
    QTemporaryDir dir;
    const QByteArray name = QDir(dir.path()).filePath(QStringLiteral("stderr.txt")).toLocal8Bit();
    struct Restore
    {
        int own;
        ~Restore()
        {
            std::fflush(stderr);
            _dup2(own, _fileno(stderr));
            _close(own);
        }
    };
    {
        std::fflush(stderr);
        const Restore restore{_dup(_fileno(stderr))};
        const int file = _open(name.constData(), _O_CREAT | _O_WRONLY | _O_TEXT, _S_IREAD | _S_IWRITE);
        _dup2(file, _fileno(stderr));
        _close(file);
        body();
    }
    QFile text(QString::fromLocal8Bit(name));
    return text.open(QIODevice::ReadOnly) ? text.readAll() : QByteArray("(cannot be read)");
}
#endif

// One in-memory clip. An mlvObject takes half a second to make (it owns a processing object), so the rows share it; each row
// starts from a fresh llrawproc object (as a newly opened clip does) and a fresh frame index.
struct Clip
{
    mlvObject_t * video;
    ScopedEnv phase{"MLVAPP_DISO_PER_FRAME_PHASE", nullptr};
    ScopedEnv gpuPlayback{"MLVAPP_GPU_PLAYBACK_RECON", nullptr};
    ScopedEnv gpuExport{"MLVAPP_GPU_EXPORT", "0"};

    Clip()
    {
        static mlvObject_t * const shared = initMlvObject();  // kept until the process ends
        video = shared;
        ASSERT_TRUE(video != nullptr);
        // Both new parts exist before one of the last row is replaced.
        llrawprocObject_t * const fresh = initLLRawProcObject();
        ASSERT_TRUE(fresh != nullptr);
        frame_index_t * const index = static_cast<frame_index_t *>(calloc(kFrames, sizeof(frame_index_t)));
        ASSERT_TRUE(index != nullptr);
        freeLLRawProcObject(video);
        video->llrawproc = fresh;
        std::memset(&video->RAWI, 0, sizeof(video->RAWI));
        video->RAWI.xRes = kSize;
        video->RAWI.yRes = kSize;
        struct raw_info & raw = video->RAWI.raw_info;
        raw.width = kSize;
        raw.height = kSize;
        raw.pitch = kSize * 14 / 8;
        raw.frame_size = raw.pitch * raw.height;
        raw.bits_per_pixel = 14;
        raw.black_level = kBlack;
        raw.white_level = 15000;
        raw.active_area.x2 = kSize;
        raw.active_area.y2 = kSize;
        raw.cfa_pattern = 0x02010100;
        video->MLVI.videoClass = MLV_VIDEO_CLASS_RAW;
        setMlvCpuCores(video, 1);

        for (uint32_t i = 0; i < kFrames; ++i) index[i].frame_number = i;
        free(video->video_index);
        video->video_index = index;
        video->frames = kFrames;

        llrawprocObject_t * l = video->llrawproc;
        l->fix_raw = 1;
        l->vertical_stripes = 0;
        l->bad_pixels = 0;
        l->diso_validity = 2;
        l->dual_iso = 1;
        l->diso1 = 100;
        l->diso2 = 1600;
        l->diso_averaging = 1;
        l->diso_alias_map = 1;
        l->diso_frblending = 1;
        l->diso_auto_correction = -1;
        l->diso_ev_correction = 1.0;
        l->diso_black_delta = -1;
        mlv_pipeline_capture_set_current_frame(0);
    }

    uint32_t camera(uint64_t index) const { return video->video_index[index].frame_number; }

    // A full-resolution frame through the worker entry; returns the resolved pattern index.
    int run(uint64_t index, int pattern, Light light, llrawprocWorkerState_t * worker = nullptr)
    {
        return runPixels(index, makeFrame(pattern, light), worker);
    }
    int runPixels(uint64_t index, std::vector<uint16_t> frame, llrawprocWorkerState_t * worker = nullptr)
    {
        mlv_pipeline_capture_set_current_frame(index);
        applyLLRawProcObjectWorker(video, frame.data(), frame.size() * sizeof(uint16_t), worker, 0);
        if (!worker) picture = pictureHash(frame);
        return resolvedPattern();
    }
    int runMoving(uint64_t index, Light light, llrawprocWorkerState_t * worker = nullptr)
    {
        return run(index, movingPattern(camera(index)), light, worker);
    }

    // A reduced frame, as the preview-scale routes run it; returns the resolved pattern index, -2 when it was refused.
    int runReduced(uint64_t index, std::vector<uint16_t> frame, int width, int height,
                   int flags = LLRP_WITH_DIMS_FULLRES_FIXES_APPLIED | LLRP_WITH_DIMS_NO_PUBLISH)
    {
        mlv_pipeline_capture_set_current_frame(index);
        if (!applyLLRawProcObjectWorker_with_dims(video, frame.data(), frame.size() * sizeof(uint16_t),
                                                  width, height, nullptr, flags)) return -2;
        picture = pictureHash(frame);
        return resolvedPattern();
    }

    uint64_t picture = 0;  // of the last run on the calling thread's own worker

    llrawproc_runtime_state_t shared() const
    {
        llrawproc_runtime_state_t state = {};
        ASSERT_TRUE(llrpGetSharedRuntimeState(video, &state) != 0);
        return state;
    }

    int cached() const { return video->llrawproc->diso_pattern; }
    void setCached(int patternIndex) { video->llrawproc->diso_pattern = -(patternIndex + 1); }

    // Frames 0..15, decided, each with its own pattern: the clip shows its law.
    void learnMoving()
    {
        for (uint64_t i = 0; i < 16; ++i) ASSERT_EQ(movingPattern(camera(i)), runMoving(i, Light::Decided));
    }
};

std::string row(uint32_t cameraFrame, int pattern)
{
    std::ostringstream text;
    text << "camera frame " << cameraFrame << " row pattern " << pattern;
    return text.str();
}

// Some frames of the clip lie packed in a file, as in a real one, so the readers of the application can decode them.
struct PackedFrames
{
    mlvObject_t * video;
    QTemporaryDir dir;
    FILE * handle = nullptr;

    PackedFrames(mlvObject_t * v, const std::vector<std::pair<uint32_t, std::vector<uint16_t>>> & frames) : video(v)
    {
        ASSERT_TRUE(dir.isValid());
        const QByteArray path = QDir(dir.path()).filePath(QStringLiteral("frames.raw")).toLocal8Bit();
        FILE * out = std::fopen(path.constData(), "wb");
        ASSERT_TRUE(out != nullptr);
        uint64_t offset = 0;
        for (const auto & entry : frames)
        {
            std::vector<uint16_t> frame = entry.second;
            std::vector<uint16_t> packed(frame.size() * 14 / 16);
            dng_pack_image_bits(packed.data(), frame.data(), kSize, kSize, 14, 0);
            ASSERT_EQ(packed.size(), std::fwrite(packed.data(), sizeof(uint16_t), packed.size(), out));
            video->video_index[entry.first].frame_offset = offset;
            video->video_index[entry.first].frame_size = static_cast<uint32_t>(packed.size() * sizeof(uint16_t));
            offset += packed.size() * sizeof(uint16_t);
        }
        std::fclose(out);
        FILE ** const files = static_cast<FILE **>(calloc(1, sizeof(FILE *)));
        char * const name = strdup(path.constData());  // the DNG header names its source
        pthread_mutex_t * const mutex = static_cast<pthread_mutex_t *>(calloc(1, sizeof(pthread_mutex_t)));
        handle = std::fopen(path.constData(), "rb");
        ASSERT_TRUE(files != nullptr && name != nullptr && mutex != nullptr && handle != nullptr);
        pthread_mutex_init(mutex, nullptr);
        files[0] = handle;
        video->file = files;
        video->filenum = 1;
        video->path = name;
        video->main_file_mutex = mutex;
    }
    ~PackedFrames()
    {
        if (handle) std::fclose(handle);
        free(video->path);
        video->path = nullptr;
        free(video->file);
        video->file = nullptr;
        video->filenum = 0;
        if (video->main_file_mutex) pthread_mutex_destroy(video->main_file_mutex);
        free(video->main_file_mutex);
        video->main_file_mutex = nullptr;
    }
};

// Exports a dim frame that has its own pattern as an uncompressed DNG; returns the pattern index the export settled on.
int exportedPattern(Clip & clip, uint32_t exported)
{
    const PackedFrames source(clip.video, {{exported, makeFrame(movingPattern(clip.camera(exported)), Light::Undecided)}});
    int32_t par[4] = {1, 1, 1, 1};
    dngObject_t * dng = initDngObject(clip.video, UNCOMPRESSED_RAW, 24.0, par);
    ASSERT_TRUE(dng != nullptr);
    QByteArray dngPath = QDir(source.dir.path()).filePath(QStringLiteral("frame.dng")).toLocal8Bit();
    mlv_pipeline_capture_set_current_frame(exported + 1);  // what an earlier render left on this thread
    const int saved = saveDngFrame(clip.video, dng, exported, dngPath.data(), nullptr);
    const int resolved = resolvedPattern();
    freeDngObject(dng);
    ASSERT_EQ(0, saved);
    return resolved;
}

} // namespace

TEST(DualIsoPhaseLaw, Red1CpuUndecidedFramesOfAMovingClipFollowItsOwnLaw)
{
    Clip clip;
    clip.learnMoving();
    for (uint64_t i = 16; i < 28; ++i)
    {
        const int resolved = clip.runMoving(i, Light::Undecided);
        ASSERT_EQ(0, lastTiming().phase_probe_succeeded);  // the frame is undecided indeed
        ASSERT_EQ(row(clip.camera(i), movingPattern(clip.camera(i))), row(clip.camera(i), resolved));
        ASSERT_EQ(LLRP_DUAL_ISO_OUTCOME_APPLIED, llrpGetLastDualIsoOutcome());
        ASSERT_EQ(-(movingPattern(15) + 1), clip.cached());  // the last MEASURED pattern: a prediction is not cached
    }
}

#ifdef Q_OS_WIN
TEST(DualIsoPhaseLaw, Red2GpuPreparedStateOfUndecidedFramesFollowsTheLaw)
{
    Clip clip;
    ScopedEnv recon("MLVAPP_GPU_PLAYBACK_RECON", "1");
    ScopedEnv asyncH2d("MLVAPP_GPU_PLAYBACK_RECON_ASYNC_H2D", "0");
    ScopedEnv validate("MLVAPP_GPU_PLAYBACK_RECON_VALIDATE_OUTPUT", "0");
    ScopedEnv retain("MLVAPP_GPU_PLAYBACK_RECON_RETAIN_DEVICE_OUTPUT", "1");
    struct FakeBackend
    {
        FakeBackend() { llrpInstallFakeGpuPlaybackReconBackendForTesting(1); }
        ~FakeBackend()
        {
            llrpInstallFakeGpuPlaybackReconBackendForTesting(0);
            llrpResetGpuExportBackendForTesting();
        }
    } backend;
    struct TextureRoute
    {
        TextureRoute() { set(1); }
        ~TextureRoute() { set(0); }
        static void set(int on)
        {
            llrpSetGpuPlaybackReconAllowedForCurrentThread(on);
            llrpSetGpuPlaybackReconTexturePresentPreferredForCurrentThread(on);
            llrpSetGpuPlaybackReconTexturePrepareOnlyForCurrentThread(on);
        }
    } route;

    for (uint64_t i = 0; i < 28; ++i)
    {
        const int expected = movingPattern(clip.camera(i));
        (void)clip.runMoving(i, i < 16 ? Light::Decided : Light::Undecided);
        ASSERT_EQ(static_cast<int>(DUALISO_FULL20_PATH_GPU_PREPARE), lastTiming().path_kind);
        llrpGpuPlaybackRetainedDeviceBayer16_t retained = {};
        if (llrpGpuPlaybackReconGetLastRetainedDeviceBayer16(&retained) && retained.valid)
            llrpGpuPlaybackReconReleaseRetainedDeviceBayer16(retained.token);
        llrpGpuPlaybackReconState_t state = {};
        ASSERT_TRUE(llrpGpuPlaybackReconGetLastPreparedState(&state) != 0);
        for (int y = 0; y < 4; ++y) ASSERT_EQ(kPatterns[expected][y], state.is_bright[y]);
    }
}
#endif

TEST(DualIsoPhaseLaw, Red3JumpsBetweenUndecidedFramesKeepTheLaw)
{
    Clip clip;
    clip.learnMoving();
    for (const uint64_t i : {900u, 21u, 902u, 23u, 455u, 1u, 1022u, 16u})
        ASSERT_EQ(row(clip.camera(i), movingPattern(clip.camera(i))),
                  row(clip.camera(i), clip.runMoving(i, Light::Undecided)));
}

TEST(DualIsoPhaseLaw, Red4TheLawFollowsTheCameraFrameNumberAndNotTheIndex)
{
    Clip clip;
    // Two holes in the camera numbers (3 frames lost at index 10, 6 at index 20) and one repeated frame (index 23).
    for (uint32_t i = 0; i < kFrames; ++i)
        clip.video->video_index[i].frame_number = i + (i >= 10 ? 3u : 0u) + (i >= 20 ? 6u : 0u) - (i >= 23 ? 1u : 0u);
    ASSERT_EQ(clip.camera(22), clip.camera(23));
    clip.learnMoving();
    for (uint64_t i = 16; i < 28; ++i)
        ASSERT_EQ(row(clip.camera(i), movingPattern(clip.camera(i))),
                  row(clip.camera(i), clip.runMoving(i, Light::Undecided)));
}

TEST(DualIsoPhaseLaw, Red5CdngExportNamesItsOwnFrameAndNotTheThreadsLastOne)
{
    Clip clip;
    clip.learnMoving();
    ASSERT_NE(-(movingPattern(18) + 1), clip.cached());
    ASSERT_EQ(row(18, movingPattern(18)), row(18, exportedPattern(clip, 18)));
}

TEST(DualIsoPhaseLaw, Red6FramesFinishedOutOfOrderByTwoWorkersTeachTheSameLaw)
{
    Clip clip;
    // Worker A takes the even frames and worker B the odd ones, B from the last to the first.
    const auto inParallel = [&clip](uint64_t first, uint64_t count, Light light)
    {
        std::vector<int> resolved(static_cast<size_t>(count), -9);
        const auto work = [&](bool odd)
        {
            Worker worker;
            for (uint64_t k = 0; k < count / 2; ++k)
            {
                const uint64_t offset = odd ? count - 1 - 2 * k : 2 * k;
                resolved[static_cast<size_t>(offset)] = clip.runMoving(first + offset, light, &worker.state);
            }
        };
        std::thread a(work, false);
        std::thread b(work, true);
        a.join();
        b.join();
        for (uint64_t k = 0; k < count; ++k)
            ASSERT_EQ(row(clip.camera(first + k), movingPattern(clip.camera(first + k))),
                      row(clip.camera(first + k), resolved[static_cast<size_t>(k)]));
    };
    inParallel(0, 16, Light::Decided);
    inParallel(16, 12, Light::Undecided);
}

TEST(DualIsoPhaseLaw, FixedPatternClipKeepsItsPatternWithoutARedetect)
{
    Clip clip;
    for (uint64_t i = 0; i < 28; ++i)
    {
        ASSERT_EQ(1, clip.run(i, 1, i < 16 ? Light::Decided : Light::Undecided));
        const dualiso_full20bit_timing_t timing = lastTiming();
        ASSERT_EQ(0, timing.phase_probe_decisive);  // set when the probe names another pattern than the cached one
        ASSERT_EQ(0, timing.phase_probe_redetected);
        ASSERT_EQ(-2, clip.cached());
    }
}

TEST(DualIsoPhaseLaw, NothingLearnedKeepsTheCachedPattern)
{
    Clip clip;
    clip.setCached(2);
    for (uint64_t i = 0; i < 8; ++i)
    {
        ASSERT_EQ(2, clip.runMoving(i, Light::Undecided));
        ASSERT_EQ(static_cast<int>(DUALISO_FULL20_PATTERN_SOURCE_CACHED_NEGATIVE), lastTiming().pattern_source);
    }
}

TEST(DualIsoPhaseLaw, BlackFrameTakesTheLawOnlyOnceItIsKnown)
{
    Clip clip;
    clip.setCached(2);
    ASSERT_EQ(2, clip.runMoving(1, Light::Black));
    clip.learnMoving();
    for (uint64_t i = 16; i < 20; ++i) ASSERT_EQ(movingPattern(clip.camera(i)), clip.runMoving(i, Light::Black));
}

// The clip shows the law for frames 0..16 and then its rows stay at pattern 2: frame 17 is measured so, frame 18 is dim.
TEST(DualIsoPhaseLaw, Red7AMeasuredContradictionEndsTheTrustAtOnce)
{
    Clip clip;
    for (uint64_t i = 0; i < 17; ++i) ASSERT_EQ(movingPattern(clip.camera(i)), clip.runMoving(i, Light::Decided));
    ASSERT_EQ(1, movingPattern(17));
    ASSERT_EQ(2, clip.run(17, 2, Light::Decided));
    ASSERT_EQ(0, movingPattern(18));  // what the old law still says
    ASSERT_EQ(row(18, 2), row(18, clip.run(18, 2, Light::Undecided)));
}

// The same change seen by the other route: the reduced frames taught the law, a full-resolution frame contradicts it.
TEST(DualIsoPhaseLaw, Red7bAContradictionByTheOtherRouteEndsTheTrustToo)
{
    Clip clip;
    clip.setCached(2);
    for (uint64_t i = 0; i < 17; ++i)
        ASSERT_EQ(movingPattern(clip.camera(i)),
                  clip.runReduced(i, makeFrame(movingPattern(clip.camera(i)), Light::Decided), kSize, kSize));
    ASSERT_EQ(movingPattern(18), clip.runReduced(18, makeFrame(movingPattern(18), Light::Undecided), kSize, kSize));
    ASSERT_EQ(2, clip.run(17, 2, Light::Decided));
    ASSERT_EQ(row(18, 2), row(18, clip.runReduced(18, makeFrame(2, Light::Undecided), kSize, kSize)));
}

TEST(DualIsoPhaseLaw, AContradictedLawComesBackOnlyFromNewAgreeingFrames)
{
    Clip clip;
    for (uint64_t i = 0; i < 17; ++i) ASSERT_EQ(movingPattern(clip.camera(i)), clip.runMoving(i, Light::Decided));
    const int wrong = (movingPattern(17) + 1) & 3;
    ASSERT_EQ(wrong, clip.run(17, wrong, Light::Decided));  // the measured pattern is used as it is
    for (uint64_t i = 18; i < 34; ++i)
    {
        // No prediction as long as the contradiction is among the votes: a dim frame keeps the last measured pattern.
        const int last = -clip.cached() - 1;
        ASSERT_EQ(last, clip.runMoving(i, Light::Undecided));
        ASSERT_EQ(movingPattern(clip.camera(i)), clip.runMoving(i, Light::Decided));
    }
    ASSERT_EQ(movingPattern(35), clip.runMoving(35, Light::Undecided));

    // A clip that really runs one row off its old law from here on.
    const auto shifted = [&](uint64_t i) { return (movingPattern(clip.camera(i)) + 1) & 3; };
    for (uint64_t i = 40; i < 56; ++i) ASSERT_EQ(shifted(i), clip.run(i, shifted(i), Light::Decided));
    for (uint64_t i = 56; i < 64; ++i) ASSERT_EQ(shifted(i), clip.run(i, shifted(i), Light::Undecided));
}

TEST(DualIsoPhaseLaw, Red8TwoFramesShownAgainAndAgainProveNoLaw)
{
    Clip clip;
    clip.setCached(2);
    for (int again = 0; again < 4; ++again)
    {
        ASSERT_EQ(2, clip.run(0, 2, Light::Decided));
        ASSERT_EQ(1, clip.run(1, 1, Light::Decided));
    }
    ASSERT_EQ(row(2, 1), row(2, clip.run(2, 1, Light::Undecided)));  // two pairs fit any step: the cache is kept
    ASSERT_NE(kPredictedSource, lastTiming().pattern_source);
}

TEST(DualIsoPhaseLaw, Red8bTheOrderInWhichTwoFramesFinishDoesNotChangeTheAnswer)
{
    // The rows stop moving at frame 16, so pair (16, 3) contradicts the law and pair (15, 3) does not.
    int answers[2] = {-9, -9};
    for (int order = 0; order < 2; ++order)
    {
        Clip clip;
        for (uint64_t i = 0; i < 15; ++i) ASSERT_EQ(movingPattern(clip.camera(i)), clip.runMoving(i, Light::Decided));
        ASSERT_EQ(3, clip.run(order ? 16 : 15, 3, Light::Decided));
        ASSERT_EQ(3, clip.run(order ? 15 : 16, 3, Light::Decided));
        answers[order] = clip.run(17, 3, Light::Undecided);
    }
    ASSERT_EQ(row(17, 3), row(17, answers[0]));
    ASSERT_EQ(row(17, 3), row(17, answers[1]));
}

// A DNG folder and an MC RAW clip number their frames 0, 1, 2 ... as they lie there. Camera frames 0..16 and 20 have the
// indices 0..17: a law over those numbers says pattern 1 for the last one, the camera wrote pattern 2.
TEST(DualIsoPhaseLaw, Red9AClipWithoutCameraNumbersBehavesAsBefore)
{
    for (const uint16_t flag : {uint16_t(MLV_VIDEO_CLASS_FLAG_DNGSEQ), uint16_t(MLV_VIDEO_CLASS_FLAG_MCRAW)})
    {
        Clip clip;
        clip.video->MLVI.videoClass = static_cast<uint16_t>(MLV_VIDEO_CLASS_RAW | flag);
        for (uint64_t i = 0; i < 17; ++i) ASSERT_EQ(movingPattern(clip.camera(i)), clip.runMoving(i, Light::Decided));
        ASSERT_EQ(1, movingPattern(17));
        ASSERT_EQ(2, movingPattern(20));
        ASSERT_EQ(row(20, 2), row(20, clip.run(17, 2, Light::Undecided)));
        ASSERT_NE(kPredictedSource, lastTiming().pattern_source);
    }
}

#ifdef Q_OS_WIN
// Rows 32 and 16 over black, no texture: the cheap probe names the pattern, the full detector refuses the frame.
static std::vector<uint16_t> flatDimFrame(int pattern)
{
    std::vector<uint16_t> frame(static_cast<size_t>(kSize) * kSize);
    for (int y = 0; y < kSize; ++y)
        std::fill_n(frame.begin() + y * kSize, kSize, static_cast<uint16_t>(kBlack + (kPatterns[pattern][y & 3] ? 32 : 16)));
    return frame;
}

TEST(DualIsoPhaseLaw, Red10APredictionIsNotTakenForAMeasurementByTheCpuFallback)
{
    Clip clip;
    ScopedEnv recon("MLVAPP_GPU_PLAYBACK_RECON", "1");
    ScopedEnv asyncH2d("MLVAPP_GPU_PLAYBACK_RECON_ASYNC_H2D", "0");
    ScopedEnv validate("MLVAPP_GPU_PLAYBACK_RECON_VALIDATE_OUTPUT", "0");
    struct FakeBackend
    {
        FakeBackend()
        {
            llrpInstallFakeGpuPlaybackReconBackendForTesting(1);
            llrpSetGpuPlaybackReconAllowedForCurrentThread(1);
        }
        ~FakeBackend()
        {
            llrpSetGpuPlaybackReconAllowedForCurrentThread(0);
            llrpInstallFakeGpuPlaybackReconBackendForTesting(0);
            llrpResetGpuExportBackendForTesting();
        }
    } backend;

    clip.learnMoving();
    ASSERT_EQ(static_cast<int>(DUALISO_FULL20_PATH_GPU_PREPARE), lastTiming().path_kind);  // the GPU took frame 15
    const int measured = clip.cached();
    ASSERT_EQ(-(movingPattern(15) + 1), measured);

    // The GPU refuses dim frame 16 after its row pattern was predicted; the CPU resolves the same frame again.
    std::vector<uint16_t> dim = flatDimFrame(movingPattern(16));
    llrpFakeGpuBackendInjectRunFailureForTesting(3, 0, nullptr);
    mlv_pipeline_capture_set_current_frame(16);
    applyLLRawProcObjectWorker(clip.video, dim.data(), dim.size() * sizeof(uint16_t), nullptr, 0);
    ASSERT_EQ(static_cast<int>(DUALISO_FULL20_PATH_CPU_FULL20), lastTiming().path_kind);
    ASSERT_EQ(movingPattern(16), resolvedPattern());
    ASSERT_EQ(kPredictedSource, lastTiming().pattern_source);  // and not "the cached pattern was confirmed"
    ASSERT_EQ(measured, clip.cached());

    ASSERT_EQ(2, clip.run(17, 2, Light::Decided));
    ASSERT_EQ(row(18, 2), row(18, clip.run(18, 2, Light::Undecided)));
}

// The cheap probe names a pattern for frame 16 that the full detector does not confirm and the law contradicts: the frame is
// drawn with the cached pattern. On frame 36 the law names the probe's pattern too, and the frame is drawn with it.
TEST(DualIsoPhaseLaw, AFrameWhoseProbeContradictsTheLawIsNotDrawnWithIt)
{
    Clip clip;
    clip.learnMoving();
    ASSERT_EQ(2, movingPattern(16));
    ASSERT_EQ(movingPattern(15), clip.runPixels(16, flatDimFrame(1)));
    ASSERT_NE(kPredictedSource, lastTiming().pattern_source);
    const auto shifted = [&](uint64_t i) { return (movingPattern(clip.camera(i)) + 3) & 3; };
    for (uint64_t i = 19; i < 35; ++i) ASSERT_EQ(shifted(i), clip.run(i, shifted(i), Light::Decided));
    ASSERT_EQ(1, shifted(36));
    ASSERT_NE(-2, clip.cached());
    ASSERT_EQ(1, clip.runPixels(36, flatDimFrame(1)));
    ASSERT_EQ(kPredictedSource, lastTiming().pattern_source);
}

// The log switch is read on the paths that read it before the repair, and on no other: an explicit pattern that matches
// its frame reads nothing, so a switch set after that frame still counts.
TEST(DualIsoPhaseLaw, Red11AnExplicitPatternDoesNotReadTheLogSwitch)
{
    Clip clip;
    ScopedEnv log("MLVAPP_LOG_DISO_PHASE", nullptr);
    clip.video->llrawproc->diso_pattern = 2;
    (void)clip.run(0, 1, Light::Decided);
    ASSERT_EQ(1, lastTiming().phase_probe_succeeded);
    ASSERT_EQ(0, lastTiming().phase_probe_decisive);
    qputenv("MLVAPP_LOG_DISO_PHASE", "1");  // without a reset of the switches: the first read decides
    clip.setCached(1);
    const QByteArray text = stderrOf([&] { (void)clip.run(1, 3, Light::Decided); });
    ASSERT_TRUE(text.contains("[DISO_PHASE] per-frame re-detect: cached=1"));
}
#endif

// A Dynamic Look Assist sample names the calibration it was measured with and is refused when that has changed since. A dim
// frame rendered meanwhile measures nothing, so it must not change it.
TEST(DualIsoPhaseLaw, Red12ADimFrameDoesNotChangeTheCalibrationOfASample)
{
    Clip clip;
    clip.learnMoving();
    const QByteArray before = DynamicLookAssistSampler::calibrationId(clip.shared());
    ASSERT_EQ(-4, clip.shared().diso_pattern);
    ASSERT_NE(-1, clip.shared().diso_black_delta);
    ASSERT_EQ(2, clip.runMoving(16, Light::Undecided));  // drawn with its own pattern, -3 as a cached one
    ASSERT_TRUE(before == DynamicLookAssistSampler::calibrationId(clip.shared()));
}

// The thumbnail and preview routes detect a full-resolution frame without a frame number when the cache is empty. The law
// has not seen that measurement, so it does not outrank it until a numbered frame is measured again.
TEST(DualIsoPhaseLaw, Red13ASeededPatternOutranksTheLaw)
{
    Clip clip;
    clip.learnMoving();
    clip.video->llrawproc->diso_pattern = 0;
    std::vector<uint16_t> seed = makeFrame(1, Light::Decided);
    llrpEnsureDualIsoPatternSeeded(clip.video, seed.data(), kSize, kSize);
    ASSERT_EQ(-2, clip.cached());
    // Black: a frame that the full detector can read would contradict the law itself.
    ASSERT_EQ(row(18, 1), row(18, clip.runReduced(18, makeFrame(1, Light::Black), kSize, kSize)));
    ASSERT_EQ(row(18, 1), row(18, clip.run(18, 1, Light::Black)));
    ASSERT_EQ(movingPattern(19), clip.runMoving(19, Light::Decided));
    ASSERT_EQ(movingPattern(20), clip.runMoving(20, Light::Undecided));
}

// The one-time histogram match reads the row pattern and its result is kept for the clip, so it runs as before the repair.
TEST(DualIsoPhaseLaw, Red14APendingHistogramMatchTakesNoPrediction)
{
    Clip clip;
    clip.learnMoving();
    const int cached = -clip.cached() - 1;
    clip.video->llrawproc->diso_auto_correction = -2;
    clip.video->llrawproc->diso_ev_correction = 1.0;
    clip.video->llrawproc->diso_black_delta = -1;
    ASSERT_EQ(cached, clip.runMoving(16, Light::Undecided));
}

// The viewer shows frame 18 in place of a frame marked bad; a DNG export reads the entry itself, whatever its mark.
TEST(DualIsoPhaseLaw, Red15AnExportOfAFrameMarkedBadUsesItsOwnNumber)
{
    Clip clip;
    ASSERT_EQ(0, mlvFrameHealthInit(clip.video));
    struct Health { mlvObject_t * v; ~Health() { mlvFrameHealthFree(v); } } health{clip.video};
    clip.learnMoving();
    (void)clip.runMoving(14, Light::Decided);  // so the cached pattern is not the one expected below
    ASSERT_NE(-(movingPattern(19) + 1), clip.cached());
    ASSERT_EQ(1, mlvMarkFrameBad(clip.video, 19));
    ASSERT_EQ(row(19, movingPattern(19)), row(19, exportedPattern(clip, 19)));
}

// Frame 17 contradicts the law, then the clip is played again from its start: every frame it shows was measured before.
TEST(DualIsoPhaseLaw, Red22AReplayDoesNotBringAContradictedLawBack)
{
    Clip clip;
    clip.learnMoving();
    ASSERT_EQ(3, clip.run(17, 3, Light::Decided));
    for (int again = 0; again < 3; ++again)
    {
        clip.learnMoving();
        ASSERT_EQ(row(18, movingPattern(15)), row(18, clip.run(18, movingPattern(15), Light::Undecided)));  // the cache
        ASSERT_NE(kPredictedSource, lastTiming().pattern_source);
    }
    for (uint64_t i = 20; i < 36; ++i) ASSERT_EQ(movingPattern(clip.camera(i)), clip.runMoving(i, Light::Decided));
    ASSERT_EQ(row(38, movingPattern(38)), row(38, clip.runMoving(38, Light::Undecided)));  // sixteen new ones do
    ASSERT_EQ(kPredictedSource, lastTiming().pattern_source);
    // But not on a frame beside the one that contradicts it: that one is drawn as by master, with the cached pattern.
    ASSERT_EQ(row(18, movingPattern(35)), row(18, clip.run(18, 3, Light::Undecided)));
    ASSERT_NE(kPredictedSource, lastTiming().pattern_source);
}

// The same with a contradiction by the other route: eight full frames, one reduced frame, the full frames again.
TEST(DualIsoPhaseLaw, Red22bAReplayDoesNotOutlastAContradictionByTheOtherRoute)
{
    Clip clip;
    for (int again = 0; again < 2; ++again)
    {
        for (uint64_t i = 0; i < 8; ++i) ASSERT_EQ(movingPattern(clip.camera(i)), clip.runMoving(i, Light::Decided));
        if (!again) ASSERT_EQ(3, clip.runReduced(16, makeFrame(3, Light::Decided), kSize, kSize));
    }
    ASSERT_EQ(2, movingPattern(20));  // what the law of the full frames still says
    ASSERT_EQ(row(20, 3), row(20, clip.run(20, 3, Light::Undecided)));
}

// A clip with dim frames and two frames that measure another pattern, played in a loop: every measured frame shows another
// pattern than the one before it, so all of them vote in the first pass, and every later pass draws the same patterns.
TEST(DualIsoPhaseLaw, AClipPlayedInALoopIsDrawnTheSameOnEveryLaterPass)
{
    Clip clip;
    std::vector<int> passes[4];
    for (std::vector<int> & pass : passes)
        for (uint64_t i = 0; i < 64; ++i)
        {
            const bool odd = i == 20 || i == 45;
            pass.push_back(clip.run(i, (movingPattern(clip.camera(i)) + (odd ? 1 : 0)) & 3,
                                    i % 5 == 4 ? Light::Undecided : Light::Decided));
        }
    ASSERT_TRUE(passes[1] == passes[2]);
    ASSERT_TRUE(passes[1] == passes[3]);
}

// A seeded pattern is newer than the full-resolution votes. One reduced vote tells the full law nothing about it.
TEST(DualIsoPhaseLaw, Red17AReducedVoteDoesNotReviveTheFullLawOverASeededPattern)
{
    Clip clip;
    clip.learnMoving();
    clip.video->llrawproc->diso_pattern = 0;
    std::vector<uint16_t> seed = makeFrame(1, Light::Decided);
    llrpEnsureDualIsoPatternSeeded(clip.video, seed.data(), kSize, kSize);
    ASSERT_EQ(-2, clip.cached());
    ASSERT_EQ(3, clip.runReduced(19, makeFrame(3, Light::Decided), kSize, kSize));  // votes: not the cached pattern
    ASSERT_EQ(row(18, 1), row(18, clip.run(18, 1, Light::Undecided)));
    ASSERT_EQ(row(18, 1), row(18, clip.runReduced(18, makeFrame(1, Light::Undecided), kSize, kSize)));
}

// A seeded pattern stops the law until a frame says something new. Frame 13 was measured before, with the same pattern.
TEST(DualIsoPhaseLaw, Red27AReplayDoesNotReviveALawStoppedByASeededPattern)
{
    for (const bool reduced : {false, true})
    {
        Clip clip;
        clip.setCached(2);
        const auto show = [&clip, reduced](uint64_t i, int pattern, Light light) {
            return reduced ? clip.runReduced(i, makeFrame(pattern, light), kSize, kSize) : clip.run(i, pattern, light);
        };
        for (uint32_t i = 0; i < 16; ++i) ASSERT_EQ(movingPattern(i), show(i, movingPattern(i), Light::Decided));
        clip.video->llrawproc->diso_pattern = 0;
        std::vector<uint16_t> seed = makeFrame(1, Light::Decided);
        llrpEnsureDualIsoPatternSeeded(clip.video, seed.data(), kSize, kSize);
        // Black: a frame that the full detector can read would contradict the law itself.
        ASSERT_EQ(row(18, 1), row(18, show(18, 1, Light::Black)));
        ASSERT_EQ(1, movingPattern(13));
        ASSERT_EQ(1, show(13, 1, Light::Decided));
        ASSERT_EQ(row(18, 1), row(18, show(18, 1, Light::Black)));
        ASSERT_EQ(movingPattern(19), show(19, movingPattern(19), Light::Decided));  // a new pair
        ASSERT_EQ(row(20, movingPattern(20)), row(20, show(20, movingPattern(20), Light::Undecided)));
    }
}

// Two places in the clip carry camera number 1. The second one shows a pair that was measured before, so it must not push
// the contradiction of frame 17 out of the votes.
TEST(DualIsoPhaseLaw, Red28ARepeatedCameraNumberInAnotherPlaceIsNoNewEvidence)
{
    Clip clip;
    clip.video->video_index[33].frame_number = 1;
    for (uint32_t i = 0; i < 33; ++i)
    {
        const int pattern = i == 17 ? 3 : movingPattern(i);
        ASSERT_EQ(pattern, clip.run(i, pattern, Light::Decided));
    }
    ASSERT_NE(movingPattern(1), movingPattern(32));  // so the full detector names it and it could vote
    ASSERT_EQ(movingPattern(1), clip.run(33, movingPattern(1), Light::Decided));
    ASSERT_EQ(0, movingPattern(34));  // what the law without frame 17 says
    ASSERT_EQ(row(34, 1), row(34, clip.run(34, 1, Light::Undecided)));
    ASSERT_NE(kPredictedSource, lastTiming().pattern_source);
}

// Frame 18 is bad, so frame 17 was decoded in its place. Frame 17 is marked bad too before the raw processing asks which frame
// it holds: the answer is 16 by then, but the pixels are those of 17. So a run that announces another frame than the one the
// clip names casts no vote. (A reader that asks for the good frame itself measures that one.) Its pattern stops the law, though,
// so the next dim frame is drawn as by master; sixteen new votes bring the law back.
TEST(DualIsoPhaseLaw, Red29AHeldFrameDoesNotVote)
{
    Clip clip;
    ASSERT_EQ(0, mlvFrameHealthInit(clip.video));
    struct Health { mlvObject_t * v; ~Health() { mlvFrameHealthFree(v); } } health{clip.video};
    clip.learnMoving();
    ASSERT_EQ(1, mlvMarkFrameBad(clip.video, 18));
    ASSERT_EQ(1, mlvMarkFrameBad(clip.video, 17));
    ASSERT_EQ(1, movingPattern(17));
    const int votes = clip.video->llrawproc->diso_phase.count[DUALISO_PHASE_SOURCE_FULL];
    ASSERT_EQ(1, clip.run(18, 1, Light::Decided));
    ASSERT_EQ(votes, clip.video->llrawproc->diso_phase.count[DUALISO_PHASE_SOURCE_FULL]);
    ASSERT_EQ(row(20, 1), row(20, clip.runMoving(20, Light::Undecided)));  // the cache
    // Frame 21 shows the cached pattern and casts no vote; the frames 22 to 37 do.
    for (uint64_t i = 21; i < 38; ++i) ASSERT_EQ(movingPattern(clip.camera(i)), clip.runMoving(i, Light::Decided));
    ASSERT_NE(-(movingPattern(42) + 1), clip.cached());
    ASSERT_EQ(row(42, movingPattern(42)), row(42, clip.runMoving(42, Light::Undecided)));
    ASSERT_EQ(kPredictedSource, lastTiming().pattern_source);
}

#ifdef Q_OS_WIN
// A run on a second thread that has started (its place in the order of the runs is taken) and can not end before finish():
// with the phase log on, every run writes a line to stderr after its row pattern is resolved, and this thread owns stderr.
struct RunHeldOpen
{
    RunHeldOpen(Clip & clip, uint64_t index, int pattern) : video(clip.video)
    {
        worker.state.seeded_runtime_state.diso_pattern = kNotStarted;
        _lock_file(stderr);
        thread = std::thread([this, &clip, index, pattern] { (void)clip.run(index, pattern, Light::Decided, &worker.state); });
        for (bool started = false; !started; std::this_thread::yield())
        {
            // Copied from the clip in the same locked section that gives the run its place.
            pthread_mutex_lock(&video->llrawproc_mutex);
            started = worker.state.seeded_runtime_state.diso_pattern != kNotStarted;
            pthread_mutex_unlock(&video->llrawproc_mutex);
        }
    }
    ~RunHeldOpen() { finish(); }
    void finish()
    {
        if (!thread.joinable()) return;
        _unlock_file(stderr);
        thread.join();
    }
    static constexpr int kNotStarted = 99;
    ScopedEnv log{"MLVAPP_LOG_DISO_PHASE", "1"};
    mlvObject_t * video;
    Worker worker;
    std::thread thread;
};

// Two runs measure frame 0 at once. Reduced frame 8 contradicts the law and starts between them, so it counts, whichever of
// the two ends first.
TEST(DualIsoPhaseLaw, Red31TwoRunsOfOneFrameKeepTheOlderStart)
{
    Clip clip;
    clip.setCached(1);
    RunHeldOpen older(clip, 0, movingPattern(0));
    ASSERT_EQ(3, clip.runReduced(8, makeFrame(3, Light::Decided), kSize, kSize));
    for (uint32_t i = 1; i < 8; ++i) ASSERT_EQ(movingPattern(i), clip.run(i, movingPattern(i), Light::Decided));
    ASSERT_EQ(movingPattern(0), clip.run(0, movingPattern(0), Light::Decided));
    older.finish();
    ASSERT_EQ(3, movingPattern(11));  // what the law of the full frames says
    ASSERT_EQ(2, clip.run(11, 2, Light::Undecided));
    ASSERT_NE(kPredictedSource, lastTiming().pattern_source);
}

// The same with a seeded pattern: frame 17 was measured by a run that is older than the seed, so the second run of it is no
// new evidence and the law stays stopped.
TEST(DualIsoPhaseLaw, Red31bTheSecondRunOfAFrameDoesNotReviveALawStoppedBetweenThem)
{
    Clip clip;
    clip.learnMoving();
    RunHeldOpen older(clip, 17, movingPattern(17));
    clip.video->llrawproc->diso_pattern = 0;
    std::vector<uint16_t> seed = makeFrame(0, Light::Decided);
    llrpEnsureDualIsoPatternSeeded(clip.video, seed.data(), kSize, kSize);
    ASSERT_EQ(-1, clip.cached());
    ASSERT_EQ(movingPattern(17), clip.runMoving(17, Light::Decided));
    older.finish();
    ASSERT_EQ(-2, clip.cached());
    ASSERT_EQ(0, movingPattern(18));  // what the law says
    ASSERT_EQ(row(18, 1), row(18, clip.run(18, 1, Light::Undecided)));
    ASSERT_NE(kPredictedSource, lastTiming().pattern_source);
}

// Flat dim frames, which the cheap probe reads and the full detector refuses, and two decided frames, played three times. A
// flat frame is no evidence, also when the cheap probe happens to name the cached pattern.
TEST(DualIsoPhaseLaw, Red33AFrameTheFullDetectorRefusesDoesNotVoteWhenItMatchesTheCache)
{
    Clip clip;
    clip.setCached(0);
    std::vector<int> passes[3];
    for (std::vector<int> & pass : passes)
        for (uint32_t i = 0; i < 38; ++i)
        {
            const bool flat = i % 4 == 1 && i < 32;
            std::vector<uint16_t> frame = flat ? flatDimFrame(1)
                                        : makeFrame(i == 32 ? 0 : i == 37 ? 1 : static_cast<int>(i & 3u),
                                                    i == 32 || i == 37 ? Light::Decided : Light::Undecided);
            mlv_pipeline_capture_set_current_frame(i);
            applyLLRawProcObjectWorker(clip.video, frame.data(), frame.size() * sizeof(uint16_t), nullptr, 0);
            pass.push_back(resolvedPattern());
            ASSERT_NE(kPredictedSource, lastTiming().pattern_source);  // two measured frames are no law
        }
    ASSERT_TRUE(passes[1] == passes[2]);
}
#endif

// Sixteen bright frames on which the cheap probe names pattern 0 and the full detector pattern 2, shown while pattern 0 is
// cached. The probe reads every 8th column of every 4th row quad only. Its word keeps the cache, as before the repair, but it is
// no evidence for a law.
TEST(DualIsoPhaseLaw, Red34AFrameOnWhichProbeAndDetectorDisagreeDoesNotVote)
{
    Clip clip;
    ASSERT_EQ(2, clip.run(0, 2, Light::Decided));
    ASSERT_EQ(0, clip.run(1, 0, Light::Decided));
    std::vector<uint16_t> disagree(static_cast<size_t>(kSize) * kSize, kBlack);
    for (int y = 0; y < kSize; ++y)
        for (int x = 0; x < kSize; ++x)
        {
            uint16_t & value = disagree[static_cast<size_t>(y) * kSize + x];
            const bool probed = y % 16 < 4 && x % 8 == (y % 2 ? 0 : 1);
            if (probed && y % 4 < 2) value = 2000;
            if (!probed && x % 2 != y % 2 && x >= 64 && y % 4 >= 2) value = 4200;
        }
    for (uint32_t i = 2; i < 18; ++i)
    {
        std::vector<uint16_t> frame = disagree;
        mlv_pipeline_capture_set_current_frame(i);
        applyLLRawProcObjectWorker(clip.video, frame.data(), frame.size() * sizeof(uint16_t), nullptr, 0);
        ASSERT_EQ(1, lastTiming().phase_implied_pattern);
        ASSERT_EQ(0, resolvedPattern());
    }
    ASSERT_EQ(2, clip.run(0, 2, Light::Decided));
    ASSERT_EQ(row(18, 2), row(18, clip.run(18, 2, Light::Undecided)));
    ASSERT_NE(kPredictedSource, lastTiming().pattern_source);
}

// Only even frames were measured, so the law fits a step of one row up and of one row down: frame 15 can show pattern 1 or 3.
// It shows pattern 0, which is cached. That contradicts both steps, although the law names no single pattern for frame 15.
TEST(DualIsoPhaseLaw, Red35AFrameThatFitsNoStepOfAnOpenLawEndsTheTrust)
{
    Clip clip;
    for (uint32_t i = 0; i < 16; i += 2) ASSERT_EQ(movingPattern(i), clip.runMoving(i, Light::Decided));
    ASSERT_EQ(0, movingPattern(14));
    ASSERT_EQ(0, clip.run(15, 0, Light::Decided));
    ASSERT_EQ(2, movingPattern(16));  // what both steps say
    ASSERT_EQ(row(16, 0), row(16, clip.run(16, 0, Light::Undecided)));
    ASSERT_NE(kPredictedSource, lastTiming().pattern_source);
}

// Even frames only again: two steps fit. Reduced frame 17 shows pattern 1 and rules one of them out; full frame 19 shows pattern
// 1, which is cached by then and fits only the step that was ruled out. So no step is left for frame 20.
TEST(DualIsoPhaseLaw, Red37AFrameThatFitsOnlyAStepTheOtherSourceRuledOutEndsTheTrust)
{
    Clip clip;
    for (uint32_t i = 0; i < 16; i += 2) ASSERT_EQ(movingPattern(i), clip.runMoving(i, Light::Decided));
    ASSERT_EQ(1, clip.runReduced(17, makeFrame(1, Light::Decided), kSize, kSize, LLRP_WITH_DIMS_FULLRES_FIXES_APPLIED));
    ASSERT_EQ(-2, clip.cached());
    ASSERT_EQ(1, clip.run(19, 1, Light::Decided));
    ASSERT_EQ(2, movingPattern(20));  // what both steps say
    ASSERT_EQ(row(20, 1), row(20, clip.run(20, 1, Light::Undecided)));
    ASSERT_NE(kPredictedSource, lastTiming().pattern_source);
}

// The same without a reduced frame: frames 17 and 19 both show the cached pattern 1. Each fits one of the two steps, together
// they fit none.
TEST(DualIsoPhaseLaw, Red37bTwoFramesThatFitDifferentStepsOfAnOpenLawEndTheTrust)
{
    Clip clip;
    for (uint32_t i = 0; i < 16; i += 2) ASSERT_EQ(movingPattern(i), clip.runMoving(i, Light::Decided));
    clip.setCached(1);
    ASSERT_EQ(1, clip.run(17, 1, Light::Decided));
    ASSERT_EQ(1, clip.run(19, 1, Light::Decided));
    ASSERT_EQ(row(20, 1), row(20, clip.run(20, 1, Light::Undecided)));
    ASSERT_NE(kPredictedSource, lastTiming().pattern_source);
}

// Reduced frame 16 contradicts the law of the full frames, so it is not used. Meanwhile full frame 17 shows the cached pattern 3
// and contradicts it too. Newer reduced frames push the first contradiction out; the second one still counts.
TEST(DualIsoPhaseLaw, Red37cAContradictionShownWhileTheLawIsStoppedStillCountsAfterwards)
{
    Clip clip;
    clip.learnMoving();
    ASSERT_EQ(-4, clip.cached());
    ASSERT_EQ(3, clip.runReduced(16, makeFrame(3, Light::Decided), kSize, kSize));
    ASSERT_NE(3, movingPattern(17));
    ASSERT_EQ(3, clip.run(17, 3, Light::Decided));
    for (uint32_t i = 18; i < 44; ++i)
        ASSERT_EQ(movingPattern(i), clip.runReduced(i, makeFrame(movingPattern(i), Light::Decided), kSize, kSize));
    ASSERT_EQ(-4, clip.cached());
    ASSERT_EQ(row(44, 3), row(44, clip.run(44, 3, Light::Undecided)));
    ASSERT_NE(kPredictedSource, lastTiming().pattern_source);
}

// Frame 16 contradicts the law, so no step fits any more. Frame 20 contradicts it too and shows the cached pattern. Frame 33
// pushes frame 16 out of the votes; frame 20 is still among them.
TEST(DualIsoPhaseLaw, Red37dAContradictionShownWhileNoStepFitsStillCountsAfterwards)
{
    Clip clip;
    clip.learnMoving();
    ASSERT_EQ(3, clip.run(16, 3, Light::Decided));
    for (uint32_t i = 17; i < 20; ++i) ASSERT_EQ(movingPattern(i), clip.runMoving(i, Light::Decided));
    ASSERT_EQ(-4, clip.cached());
    ASSERT_NE(3, movingPattern(20));
    ASSERT_EQ(3, clip.run(20, 3, Light::Decided));
    for (uint32_t i = 21; i < 34; ++i) ASSERT_EQ(movingPattern(i), clip.runMoving(i, Light::Decided));
    ASSERT_EQ(-2, clip.cached());
    ASSERT_EQ(row(34, 1), row(34, clip.run(34, 1, Light::Undecided)));
    ASSERT_NE(kPredictedSource, lastTiming().pattern_source);
}

namespace {

// The last row pattern of a sequence on a clip of its own, and the one the rule of master gives: a clip marked as a DNG folder
// uses no law and is drawn as by master (the "without" digests of OnlyDimFramesDrawnWithTheLawDifferFromAClipWithoutOne).
struct Drawn { int here; int master; };
Drawn drawBoth(const std::function<int(Clip &)> & sequence)
{
    Drawn drawn = {-9, -9};
    { Clip clip; drawn.here = sequence(clip); }
    Clip clip;
    clip.video->MLVI.videoClass = static_cast<uint16_t>(MLV_VIDEO_CLASS_RAW | MLV_VIDEO_CLASS_FLAG_DNGSEQ);
    drawn.master = sequence(clip);
    return drawn;
}

// Frame n is `pattern` and master draws it so; the PR may not draw it worse.
void expectNotWorseThanMaster(uint32_t n, int pattern, const std::function<int(Clip &)> & sequence)
{
    const Drawn drawn = drawBoth(sequence);
    ASSERT_EQ(row(n, pattern), row(n, drawn.master));
    ASSERT_EQ(row(n, pattern), row(n, drawn.here));
}

// The full detector names the pattern of an Undecided frame; it can not read a Black one. The rows below that are not about the
// detector use both, so that they do not pass only because the detector contradicts the law.
const Light kDimLights[] = {Light::Undecided, Light::Black};

int runDim(Clip & clip, uint64_t index, int pattern, Light light, bool reduced)
{
    return reduced ? clip.runReduced(index, makeFrame(pattern, light), kSize, kSize) : clip.run(index, pattern, light);
}

struct BadFrames
{
    explicit BadFrames(mlvObject_t * v) : video(v) { ASSERT_EQ(0, mlvFrameHealthInit(video)); }
    ~BadFrames() { mlvFrameHealthFree(video); }
    mlvObject_t * video;
};

struct PausedRun;
PausedRun * g_pausedRun = nullptr;
thread_local int g_pauseAt = -1;

// A run on a second thread that stops at one place of the resolver until finish(). A run that never comes to that place just
// ends. No clock is involved.
struct PausedRun
{
    PausedRun(Clip & clip, uint64_t index, int pattern, Light light, int place)
    {
        g_pausedRun = this;
        dualiso_debug_set_phase_test_hook(&PausedRun::hook);
        thread = std::thread([this, &clip, index, pattern, light, place] {
            g_pauseAt = place;
            const int result = clip.run(index, pattern, light, &worker.state);
            const std::lock_guard<std::mutex> lock(mutex);
            resolved = result;
            ended = true;
            changed.notify_all();
        });
        std::unique_lock<std::mutex> lock(mutex);
        changed.wait(lock, [this] { return paused || ended; });
    }
    ~PausedRun() { finish(); }

    int finish()
    {
        if (thread.joinable())
        {
            {
                const std::lock_guard<std::mutex> lock(mutex);
                released = true;
                changed.notify_all();
            }
            thread.join();
            dualiso_debug_set_phase_test_hook(nullptr);
            g_pausedRun = nullptr;
        }
        return resolved;
    }

    static void hook(int place)
    {
        if (place != g_pauseAt) return;
        g_pauseAt = -1;
        PausedRun & self = *g_pausedRun;
        std::unique_lock<std::mutex> lock(self.mutex);
        self.paused = true;
        self.changed.notify_all();
        self.changed.wait(lock, [&self] { return self.released; });
    }

    Worker worker;
    std::mutex mutex;
    std::condition_variable changed;
    bool paused = false;
    bool ended = false;
    bool released = false;
    int resolved = -9;
    std::thread thread;
};

// A bright frame with pattern 3 whose pixels at the places of the cheap probe show nothing. Bright rows 5000, dark rows 1250, 1500
// on the probe's pixels, black 1024.
std::vector<uint16_t> frameTheProbeMisses()
{
    std::vector<uint16_t> frame(static_cast<size_t>(kSize) * kSize);
    for (int y = 0; y < kSize; ++y)
        for (int x = 0; x < kSize; ++x)
            frame[static_cast<size_t>(y) * kSize + x] = static_cast<uint16_t>(
                y % 16 < 4 && x % 8 == (y % 2 ? 0 : 1) ? 1500 : kPatterns[3][y & 3] ? 5000 : 1250);
    return frame;
}

} // namespace

// Frame 16 is bright and shows pattern 3, and the pixels the cheap probe reads show nothing: the full detector names 3, the law
// says 2.
TEST(DualIsoPhaseLaw, Red38ABrightFrameTheCheapProbeMissesIsNotDrawnAgainstItsOwnPixels)
{
    const std::vector<uint16_t> frame = frameTheProbeMisses();
    ASSERT_EQ(2, movingPattern(16));
    for (const bool reduced : {false, true})
        expectNotWorseThanMaster(16, 3, [&](Clip & clip) {
            clip.learnMoving();
            const int resolved = reduced ? clip.runReduced(16, frame, kSize, kSize) : clip.runPixels(16, frame);
            ASSERT_EQ(0, lastTiming().phase_probe_succeeded);
            return resolved;
        });
}

// Frame 2 shows the cached pattern 3 before the first vote of the clip, and it contradicts the law of the frames 3..11. Played
// again, frame 0 is drawn as before. The place of frame 2 in the sequence makes no difference.
TEST(DualIsoPhaseLaw, Red39AContradictionBeforeTheFirstVoteIsSeenByTheReplay)
{
    ASSERT_NE(3, movingPattern(2));
    ASSERT_NE(3, movingPattern(0));
    for (const Light light : kDimLights)
        for (const bool moved : {false, true})
            expectNotWorseThanMaster(0, 3, [&](Clip & clip) {
                clip.setCached(3);
                ASSERT_EQ(3, clip.run(0, 3, light));
                if (!moved) ASSERT_EQ(3, clip.run(2, 3, Light::Decided));
                for (uint64_t i = 3; i < 12; ++i) ASSERT_EQ(movingPattern(clip.camera(i)), clip.runMoving(i, Light::Decided));
                if (moved) ASSERT_EQ(3, clip.run(2, 3, Light::Decided));
                return clip.run(0, 3, light);
            });
}

// Dim frame 16 is under way when frame 17 contradicts the law on another thread. Place 0: the run has started and has not looked
// at its frame. Place 1: it has the law's pattern and has not drawn the frame yet.
TEST(DualIsoPhaseLaw, Red40ARunUnderWayDoesNotUseALawThatWasStoppedMeanwhile)
{
    for (const Light light : kDimLights)
        for (const int place : {0, 1})
            expectNotWorseThanMaster(16, 3, [&](Clip & clip) {
                clip.learnMoving();
                PausedRun paused(clip, 16, 3, light, place);
                ASSERT_EQ(3, clip.run(17, 3, Light::Decided));
                return paused.finish();
            });
}

// Seven votes. Frame 7 contradicts them and is under way when frame 8 makes the law complete on another thread.
TEST(DualIsoPhaseLaw, Red40bAContradictionUnderWayAtTheEighthVoteIsNotLost)
{
    ASSERT_EQ(1, movingPattern(9));
    for (const Light light : kDimLights)
        for (const int place : {0, 1})
            expectNotWorseThanMaster(9, 2, [&](Clip & clip) {
                for (uint64_t i = 0; i < 7; ++i) ASSERT_EQ(movingPattern(clip.camera(i)), clip.runMoving(i, Light::Decided));
                PausedRun paused(clip, 7, 0, Light::Decided, place);
                ASSERT_EQ(2, clip.run(8, 2, Light::Decided));
                ASSERT_EQ(0, paused.finish());
                return clip.run(9, 2, light);
            });
}

// Frame 18 is bad and frame 17 is shown in its place, bright and with pattern 2, which the law contradicts. The picture is
// measured and becomes the cached pattern, so the law may not outrank it on the next dim frame.
TEST(DualIsoPhaseLaw, Red41AHeldBrightFrameThatContradictsTheLawStopsIt)
{
    ASSERT_EQ(1, movingPattern(17));
    ASSERT_EQ(1, movingPattern(21));
    for (const Light light : kDimLights)
        for (const bool heldReduced : {false, true})
            for (const bool dimReduced : {false, true})
                expectNotWorseThanMaster(21, 2, [&](Clip & clip) {
                    const BadFrames health(clip.video);
                    clip.learnMoving();
                    ASSERT_EQ(1, mlvMarkFrameBad(clip.video, 18));
                    ASSERT_EQ(2, heldReduced ? clip.runReduced(18, makeFrame(2, Light::Decided), kSize, kSize,
                                                               LLRP_WITH_DIMS_FULLRES_FIXES_APPLIED)
                                             : clip.run(18, 2, Light::Decided));
                    ASSERT_EQ(-3, clip.cached());
                    return runDim(clip, 21, 2, light, dimReduced);
                });
}

// The clip changes to another law, one row off, and is then played from its start again. Frame 3 is measured again and
// contradicts the newer law; its pair is known and casts no vote. The dim frame after it is drawn with the pattern just measured.
TEST(DualIsoPhaseLaw, Red42AMeasurementOfTheReplayOutranksALawItContradicts)
{
    const auto second = [](uint64_t i) { return (movingPattern(static_cast<uint32_t>(i)) + 1) & 3; };
    const auto bothLaws = [&](Clip & clip) {
        clip.learnMoving();
        for (uint64_t i = 20; i < 37; ++i) ASSERT_EQ(second(i), clip.run(i, second(i), Light::Decided));
    };
    {
        Clip clip;
        bothLaws(clip);
        ASSERT_EQ(second(38), clip.run(38, second(38), Light::Undecided));  // the second law is in use
        ASSERT_EQ(kPredictedSource, lastTiming().pattern_source);
    }
    ASSERT_EQ(2, second(5));
    for (const Light light : kDimLights)
        expectNotWorseThanMaster(5, 3, [&](Clip & clip) {
            bothLaws(clip);
            ASSERT_EQ(3, clip.run(3, 3, Light::Decided));
            return clip.run(5, 3, light);
        });
    // Frame 3 itself, dim this time: what was measured on it before outranks the law too.
    ASSERT_EQ(0, second(3));
    for (const Light light : kDimLights)
        expectNotWorseThanMaster(3, 3, [&](Clip & clip) {
            bothLaws(clip);
            return clip.run(3, 3, light);
        });
}

// Reduced frames, which leave the cached pattern 3 alone. Frame 1 and the even frames teach one law. Frame 3 fits it and shows the
// cached pattern, so it is not put to the full detector. Frames 32 and 7 then push frame 1 out: the votes left fit another law, and
// frame 3 contradicts that one.
TEST(DualIsoPhaseLaw, Red43AFrameThatConfirmedOneLawStillContradictsTheNextOne)
{
    for (const Light light : kDimLights)
        expectNotWorseThanMaster(11, 3, [&](Clip & clip) {
            clip.setCached(3);
            const auto decided = [&clip](uint64_t i, int pattern) {
                ASSERT_EQ(pattern, clip.runReduced(i, makeFrame(pattern, Light::Decided), kSize, kSize));
            };
            decided(1, movingPattern(1));
            for (uint32_t i = 2; i < 32; i += 2) decided(i, movingPattern(i));
            decided(3, movingPattern(3));
            decided(32, movingPattern(32));
            decided(7, 1);
            return runDim(clip, 11, 3, light, true);
        });
}

// Dim frame 16 shows pattern 3 and the full detector can read it; the law says 2. What it read there counts on frame 17 too, which
// nobody can read.
TEST(DualIsoPhaseLaw, Red44ADimFrameTheDetectorReadsAgainstTheLawStopsIt)
{
    ASSERT_EQ(2, movingPattern(16));
    ASSERT_EQ(1, movingPattern(17));
    for (const bool reduced : {false, true})
        for (const Light light : kDimLights)
            expectNotWorseThanMaster(17, 3, [&](Clip & clip) {
                clip.learnMoving();
                ASSERT_EQ(3, runDim(clip, 16, 3, Light::Undecided, reduced));
                return runDim(clip, 17, 3, light, reduced);
            });
}

// The clip stands at pattern 3 up to frame 4. Sixteen newer frames all agree on another law, so nothing before them is among the
// votes any more. Frame 2 contradicts that law; without it frame 3 is the nearest to frame 0, and it fits the law by chance, but
// frame 4 behind it does not.
TEST(DualIsoPhaseLaw, Red45ALawIsNotUsedNextToFramesThatContradictIt)
{
    ASSERT_EQ(3, movingPattern(3));
    ASSERT_EQ(3, movingPattern(23));
    for (const Light light : kDimLights)
        for (const uint64_t from : {2u, 3u})
            expectNotWorseThanMaster(0, 3, [&](Clip & clip) {
                clip.setCached(3);
                for (uint64_t i = from; i < 5; ++i) ASSERT_EQ(3, clip.run(i, 3, Light::Decided));
                for (uint64_t i = 8; i < 24; ++i) ASSERT_EQ(movingPattern(clip.camera(i)), clip.runMoving(i, Light::Decided));
                return clip.run(0, 3, light);
            });
}

// The pixels of frame 17 show pattern 2, which contradicts the law. The clip names frame 16 for them, where the law says 2 as well.
TEST(DualIsoPhaseLaw, Red46AHeldFrameUnderAWrongNumberStopsTheLawToo)
{
    ASSERT_EQ(2, movingPattern(16));
    for (const Light light : kDimLights)
        expectNotWorseThanMaster(21, 2, [&](Clip & clip) {
            const BadFrames health(clip.video);
            clip.learnMoving();
            ASSERT_EQ(1, mlvMarkFrameBad(clip.video, 18));
            ASSERT_EQ(1, mlvMarkFrameBad(clip.video, 17));
            ASSERT_EQ(2, clip.run(18, 2, Light::Decided));
            return clip.run(21, 2, light);
        });
}

// Frame 110 (or frame 135) contradicts the law of the newer frames. Frame 127 lies between, was measured itself, and has seven
// measured frames on that side before the contradiction: its own measurement does not count as the eighth.
TEST(DualIsoPhaseLaw, Red47TheFrameItselfIsNotOneOfItsEightNeighbours)
{
    ASSERT_NE(1, movingPattern(110));
    ASSERT_NE(1, movingPattern(135));
    const struct { uint32_t against, first, last; int cached; } cases[] = {{110, 120, 136, 2}, {135, 119, 134, 0}};
    for (const Light light : kDimLights)
        for (const auto & c : cases)
        {
            ASSERT_NE(c.cached, movingPattern(127));
            expectNotWorseThanMaster(127, c.cached, [&](Clip & clip) {
                ASSERT_EQ(1, clip.run(c.against, 1, Light::Decided));
                for (uint64_t i = c.first; i <= c.last; ++i) ASSERT_EQ(movingPattern(clip.camera(i)), clip.runMoving(i, Light::Decided));
                return clip.run(127, c.cached, light);
            });
        }
}

// Sixteen even frames leave two steps open that agree on every even frame. Frame 15 fits only the one and frame 17 only the other,
// so no law explains the clip around frame 16.
TEST(DualIsoPhaseLaw, Red48TwoStepsThatEachExplainAPartAreNoLaw)
{
    ASSERT_EQ(2, movingPattern(16));
    for (const Light light : kDimLights)
        expectNotWorseThanMaster(16, 0, [&](Clip & clip) {
            ASSERT_EQ(1, clip.run(15, 1, Light::Decided));
            ASSERT_EQ(1, clip.run(17, 1, Light::Decided));
            for (uint64_t i = 32; i < 64; i += 2) ASSERT_EQ(movingPattern(clip.camera(i)), clip.runMoving(i, Light::Decided));
            return clip.run(16, 0, light);
        });
}

// As Red46, but frame 16 was measured before with the pattern that the held picture shows, once as a vote and once also as a
// sight: a pair that is known under a number that can be wrong still stops the law.
TEST(DualIsoPhaseLaw, Red49AHeldFrameStopsTheLawAlsoUnderANumberWithTheSamePattern)
{
    ASSERT_EQ(3, movingPattern(19));
    for (const Light light : kDimLights)
        for (const bool twice : {false, true})
            expectNotWorseThanMaster(21, 2, [&](Clip & clip) {
                const BadFrames health(clip.video);
                clip.learnMoving();
                for (int k = 0; k < (twice ? 2 : 1); ++k) ASSERT_EQ(2, clip.run(16, 2, Light::Decided));
                ASSERT_EQ(3, clip.run(19, 3, Light::Decided));
                ASSERT_EQ(1, mlvMarkFrameBad(clip.video, 18));
                ASSERT_EQ(1, mlvMarkFrameBad(clip.video, 17));
                ASSERT_EQ(2, clip.run(18, 2, Light::Decided));
                return clip.run(21, 2, light);
            });
}

// Frame 16 is marked bad while its run is under way, for example by a second reader. A dim one is then drawn as by master, and the
// measurement of a bright one casts no vote and stops the law.
TEST(DualIsoPhaseLaw, Red50AFrameMarkedBadDuringItsRunCountsAsHeld)
{
    for (const Light light : kDimLights)
        for (const int place : {0, 1})
            expectNotWorseThanMaster(16, 3, [&](Clip & clip) {
                const BadFrames health(clip.video);
                clip.learnMoving();
                PausedRun paused(clip, 16, 3, light, place);
                ASSERT_EQ(1, mlvMarkFrameBad(clip.video, 16));
                return paused.finish();
            });
    ASSERT_EQ(2, movingPattern(16));
    for (const Light light : kDimLights)
        expectNotWorseThanMaster(17, 2, [&](Clip & clip) {
            const BadFrames health(clip.video);
            clip.learnMoving();
            PausedRun paused(clip, 16, 2, Light::Decided, 0);
            ASSERT_EQ(1, mlvMarkFrameBad(clip.video, 16));
            ASSERT_EQ(2, paused.finish());
            return clip.run(17, 2, light);
        });
}

// Dim frame 16 is under way while a reduced frame that was measured before is drawn again with the same pattern. That is no new
// evidence, so the prediction stands.
TEST(DualIsoPhaseLaw, Red51AReplayThatChangesNothingDoesNotWithdrawAPrediction)
{
    Clip clip;
    clip.learnMoving();
    const std::vector<uint16_t> first = makeFrame(movingPattern(0), Light::Decided);
    ASSERT_EQ(movingPattern(0), clip.runReduced(0, first, kSize, kSize));
    PausedRun paused(clip, 16, movingPattern(16), Light::Black, 1);
    ASSERT_TRUE(paused.paused);
    ASSERT_EQ(movingPattern(0), clip.runReduced(0, first, kSize, kSize));
    ASSERT_EQ(row(16, movingPattern(16)), row(16, paused.finish()));
}

// As Red38, but there is no memory for the histograms of the full detector: it has not looked at the frame, so there is no prediction.
TEST(DualIsoPhaseLaw, Red52AFrameTheDetectorCouldNotLookAtTakesNoPrediction)
{
    const std::vector<uint16_t> frame = frameTheProbeMisses();
    for (const bool reduced : {false, true})
        expectNotWorseThanMaster(16, 3, [&](Clip & clip) {
            clip.learnMoving();
            dualiso_debug_set_identify_storage_fails(1);
            const int resolved = reduced ? clip.runReduced(16, frame, kSize, kSize) : clip.runPixels(16, frame);
            dualiso_debug_set_identify_storage_fails(0);
            return resolved;
        });
}

// Frame 16 is the one of Red38 and contradicts the law, but nothing on it is to be predicted: the law gives the cached pattern
// there, or there is no law yet. The full detector reads it all the same, because frame 17 behind it can not be read.
TEST(DualIsoPhaseLaw, Red53AContradictionCountsAlsoWhereTheLawWouldChangeNothing)
{
    const std::vector<uint16_t> frame = frameTheProbeMisses();
    ASSERT_EQ(1, movingPattern(17));
    for (const bool reduced : {false, true})
    {
        const auto shown16 = [&](Clip & clip) {
            (void)(reduced ? clip.runReduced(16, frame, kSize, kSize) : clip.runPixels(16, frame));
            ASSERT_EQ(0, lastTiming().phase_probe_succeeded);
        };
        for (const Light light : kDimLights)
        {
            expectNotWorseThanMaster(17, 2, [&](Clip & clip) {
                clip.learnMoving();
                ASSERT_EQ(movingPattern(20), clip.runMoving(20, Light::Decided));
                ASSERT_EQ(-(movingPattern(16) + 1), clip.cached());
                shown16(clip);
                return runDim(clip, 17, 2, light, reduced);
            });
            expectNotWorseThanMaster(17, 3, [&](Clip & clip) {
                for (uint64_t i = 0; i < 2; ++i) ASSERT_EQ(movingPattern(clip.camera(i)), clip.runMoving(i, Light::Decided));
                shown16(clip);
                for (uint64_t i = 2; i < 16; ++i) ASSERT_EQ(movingPattern(clip.camera(i)), clip.runMoving(i, Light::Decided));
                return runDim(clip, 17, 3, light, reduced);
            });
        }
    }
}

// The one-time histogram match of a run that is under way reads the row pattern, also when another run has ended the need for
// one meanwhile: no prediction.
TEST(DualIsoPhaseLaw, APendingHistogramMatchUnderWayTakesNoPrediction)
{
    Clip clip;
    clip.learnMoving();
    llrawprocObject_t * const l = clip.video->llrawproc;
    l->diso_auto_correction = -2;
    l->diso_ev_correction = 1.0;
    l->diso_black_delta = -1;
    PausedRun paused(clip, 16, movingPattern(16), Light::Undecided, 0);
    ASSERT_TRUE(paused.paused);
    pthread_mutex_lock(&clip.video->llrawproc_mutex);
    l->diso_auto_correction = -1;
    l->diso_ev_correction = -4.0;
    l->diso_black_delta = 0;
    pthread_mutex_unlock(&clip.video->llrawproc_mutex);
    ASSERT_EQ(movingPattern(15), paused.finish());
}

#ifdef Q_OS_WIN
// The pixels of frame 17 under a mark that makes the clip name frame 16: the log line claims neither number.
TEST(DualIsoPhaseLaw, Red36TheLogLineOfAHeldFrameNamesNoFrame)
{
    Clip clip;
    ASSERT_EQ(0, mlvFrameHealthInit(clip.video));
    struct Health { mlvObject_t * v; ~Health() { mlvFrameHealthFree(v); } } health{clip.video};
    clip.learnMoving();
    ScopedEnv log("MLVAPP_LOG_DISO_PHASE", "1");
    ASSERT_TRUE(stderrOf([&] { (void)clip.runMoving(17, Light::Undecided); }).contains("[DISO_PHASE] frame=17 "));
    ASSERT_EQ(1, mlvMarkFrameBad(clip.video, 17));
    ASSERT_TRUE(stderrOf([&] { (void)clip.runMoving(17, Light::Undecided); }).contains("[DISO_PHASE] frame=-1 "));
}
#endif

// Frame 17 was decoded and is marked bad before the raw processing asks for its number: the clip then names frame 16, whose
// pattern is not the one of these pixels. The frame is drawn with the cached pattern, as before the repair.
TEST(DualIsoPhaseLaw, Red32AFrameMarkedBadAfterItsDecodeTakesNoPrediction)
{
    Clip clip;
    ASSERT_EQ(0, mlvFrameHealthInit(clip.video));
    struct Health { mlvObject_t * v; ~Health() { mlvFrameHealthFree(v); } } health{clip.video};
    clip.learnMoving();
    ASSERT_EQ(1, mlvMarkFrameBad(clip.video, 17));
    ASSERT_NE(movingPattern(15), movingPattern(16));
    ASSERT_EQ(movingPattern(15), clip.runMoving(17, Light::Undecided));  // the last measured one
    ASSERT_NE(kPredictedSource, lastTiming().pattern_source);
    ASSERT_EQ(movingPattern(18), clip.runMoving(18, Light::Undecided));  // the law itself still holds
}

// A clip that can not remember its pairs is asked once and not on every frame: the walk over its index is not repeated.
TEST(DualIsoPhaseLaw, Red30AClipThatGetsNoLawIsNotAskedAgain)
{
    Clip clip;
    clip.video->video_index[1000].frame_number = 0xFFFFFFFFu;
    ASSERT_EQ(movingPattern(0), clip.runMoving(0, Light::Decided));
    clip.video->video_index[1000].frame_number = 1000;  // a second walk would now find nothing wrong
    clip.learnMoving();
    ASSERT_EQ(movingPattern(15), clip.runMoving(16, Light::Undecided));
    ASSERT_NE(kPredictedSource, lastTiming().pattern_source);
}

// One damaged number in the index makes the clip span four billion frames: it gets no law and behaves as before.
TEST(DualIsoPhaseLaw, AClipWithADamagedCameraNumberUsesNoLaw)
{
    Clip clip;
    clip.video->video_index[1000].frame_number = 0xFFFFFFFFu;
    clip.learnMoving();
    ASSERT_EQ(movingPattern(15), clip.runMoving(16, Light::Undecided));
    ASSERT_NE(kPredictedSource, lastTiming().pattern_source);
}

TEST(DualIsoPhaseLaw, OnlyEvenFramesSeenPredictNothingForAnOddFrame)
{
    Clip clip;
    for (uint64_t i = 0; i < 32; i += 2) ASSERT_EQ(movingPattern(clip.camera(i)), clip.runMoving(i, Light::Decided));
    ASSERT_EQ(movingPattern(30), clip.runMoving(33, Light::Undecided));  // the cache, as before the repair
    ASSERT_EQ(movingPattern(36), clip.runMoving(36, Light::Undecided));  // an even frame is known
}

TEST(DualIsoPhaseLaw, ADecidedFrameOutranksTheLaw)
{
    Clip clip;
    clip.learnMoving();
    for (int shift = 1; shift < 4; ++shift)
    {
        clip.learnMoving();
        const int measured = (movingPattern(17) + shift) & 3;
        ASSERT_EQ(measured, clip.run(17, measured, Light::Decided));
    }
}

TEST(DualIsoPhaseLaw, ARepeatedlyRenderedFrameDoesNotBlurTheLaw)
{
    Clip clip;
    clip.learnMoving();
    for (int again = 0; again < 40; ++again) ASSERT_EQ(movingPattern(15), clip.runMoving(15, Light::Decided));
    ASSERT_EQ(movingPattern(18), clip.runMoving(18, Light::Undecided));
}

TEST(DualIsoPhaseLaw, AFreshPatternRequestKeepsTheLawOfTheClip)
{
    Clip clip;
    clip.learnMoving();
    clip.video->llrawproc->diso_pattern = 0;  // what the GUI and a receipt set
    ASSERT_EQ(movingPattern(16), clip.runMoving(16, Light::Decided));
    ASSERT_EQ(movingPattern(18), clip.runMoving(18, Light::Undecided));
}

// Frames 18 and 19 are damaged. A reader that decodes the good frame 17 and announces the requested index, as the playback
// worker does, gets no prediction: the clip can not tell it from a frame marked bad after its decode (Red32), and the picture is
// the one from before the repair. A reader that announces 17 gets the prediction of frame 17.
TEST(DualIsoPhaseLaw, AHeldBadFrameIsPredictedOnlyUnderTheNumberOfThePictureShown)
{
    Clip clip;
    ASSERT_EQ(0, mlvFrameHealthInit(clip.video));
    struct Health { mlvObject_t * v; ~Health() { mlvFrameHealthFree(v); } } health{clip.video};
    clip.learnMoving();
    ASSERT_EQ(movingPattern(17), clip.runMoving(17, Light::Undecided));
    ASSERT_EQ(1, mlvMarkFrameBad(clip.video, 18));
    ASSERT_EQ(1, mlvMarkFrameBad(clip.video, 19));
    for (const uint64_t requested : {18u, 19u})
    {
        ASSERT_EQ(movingPattern(15), clip.run(requested, movingPattern(17), Light::Undecided));  // the last measured one
        ASSERT_NE(kPredictedSource, lastTiming().pattern_source);
        ASSERT_EQ(movingPattern(17), clip.runMoving(17, Light::Undecided));
        ASSERT_EQ(kPredictedSource, lastTiming().pattern_source);
    }
}

TEST(DualIsoPhaseLaw, NoFrameNumberMeansNoVoteAndNoPrediction)
{
    Clip clip;
    clip.learnMoving();
    const int cached = -clip.cached() - 1;
    // An index past the clip on the thread, then a clip without an index.
    ASSERT_EQ(cached, [&] {
        std::vector<uint16_t> frame = makeFrame((cached + 1) & 3, Light::Undecided);
        mlv_pipeline_capture_set_current_frame(kFrames);
        applyLLRawProcObjectWorker(clip.video, frame.data(), frame.size() * sizeof(uint16_t), nullptr, 0);
        return resolvedPattern();
    }());
    frame_index_t * const index = clip.video->video_index;
    clip.video->video_index = nullptr;
    const int withoutIndex = clip.run(18, movingPattern(18), Light::Undecided);
    clip.video->video_index = index;
    ASSERT_EQ(cached, withoutIndex);
}

TEST(DualIsoPhaseLaw, ExplicitPatternIsNeverReplacedAndNeverVotes)
{
    Clip clip;
    for (int core = 1; core <= 4; ++core)
    {
        clip.video->llrawproc->diso_pattern = core;
        for (uint64_t i = 0; i < 16; ++i) (void)clip.runMoving(i, Light::Decided);
        ASSERT_EQ(core, clip.cached());
    }
    clip.setCached(2);
    ASSERT_EQ(2, clip.runMoving(18, Light::Undecided));  // nothing was learned
    ASSERT_EQ(2, clip.runMoving(17, Light::Undecided));

    clip.learnMoving();
    for (int core = 1; core <= 4; ++core)
    {
        clip.video->llrawproc->diso_pattern = core;
        for (uint64_t i = 16; i < 20; ++i) (void)clip.runMoving(i, Light::Undecided);
        ASSERT_EQ(core, clip.cached());
        ASSERT_EQ(core, lastTiming().pattern_resolved);
    }
}

TEST(DualIsoPhaseLaw, KillSwitchStopsVotesAndPredictions)
{
    Clip clip;
    clip.learnMoving();
    const int cached = -clip.cached() - 1;
    {
        ScopedEnv off("MLVAPP_DISO_PER_FRAME_PHASE", "0");
        for (uint64_t i = 16; i < 20; ++i) ASSERT_EQ(cached, clip.runMoving(i, Light::Undecided));
    }

    Clip untaught;
    untaught.setCached(2);
    {
        ScopedEnv off("MLVAPP_DISO_PER_FRAME_PHASE", "0");
        for (uint64_t i = 0; i < 16; ++i) ASSERT_EQ(2, untaught.runMoving(i, Light::Decided));
    }
    ASSERT_EQ(2, untaught.runMoving(17, Light::Undecided));
    ASSERT_EQ(2, untaught.runMoving(18, Light::Undecided));
}

TEST(DualIsoPhaseLaw, IsolatedAnalysisNeitherVotesNorPredicts)
{
    const auto isolated = [](Clip & clip, uint64_t index, Light light)
    {
        std::vector<uint16_t> frame = makeFrame(movingPattern(clip.camera(index)), light);
        Worker worker;
        mlv_pipeline_capture_set_current_frame(index);
        applyLLRawProcObjectWorkerIsolatedAnalysis(clip.video, frame.data(), frame.size() * sizeof(uint16_t),
                                                   &worker.state, 0);
        return frame;
    };
    std::vector<uint16_t> untaughtPicture;
    {
        Clip clip;
        clip.setCached(2);
        for (uint64_t i = 0; i < 16; ++i) (void)isolated(clip, i, Light::Decided);
        ASSERT_EQ(-3, clip.cached());
        ASSERT_EQ(2, clip.runMoving(17, Light::Undecided));  // it taught nothing
        ASSERT_EQ(2, clip.runMoving(18, Light::Undecided));
        untaughtPicture = isolated(clip, 19, Light::Undecided);
    }
    Clip clip;
    clip.learnMoving();
    ASSERT_TRUE(untaughtPicture == isolated(clip, 19, Light::Undecided));  // the law does not reach it
}

// The shrink maps output row y to source rows of the same y % 4, so a reduced frame has the full frame's pattern index and
// the law of the full frames is a valid fallback for it.
TEST(DualIsoPhaseLaw, EveryShrinkKeepsTheRowPatternIndex)
{
    const int width = 512, height = 512;
    typedef std::function<int(const uint16_t *, uint16_t *, int *, int *)> Shrink;
    const struct { const char * name; Shrink run; } shrinks[] = {
        {"tent x2", [=](const uint16_t * in, uint16_t * o, int * w, int * h)
            { return pl_downsample_bayer_to_bayer_phase_tent(in, width, height, o, 2, w, h, 1); }},
        {"tent x4", [=](const uint16_t * in, uint16_t * o, int * w, int * h)
            { return pl_downsample_bayer_to_bayer_phase_tent(in, width, height, o, 4, w, h, 1); }},
        {"x2", [=](const uint16_t * in, uint16_t * o, int * w, int * h)
            { return pl_downsample_bayer_to_bayer_2x(in, width, height, o, w, h, 1); }},
        {"x4", [=](const uint16_t * in, uint16_t * o, int * w, int * h)
            { return pl_downsample_bayer_to_bayer_4x(in, width, height, o, w, h, 1); }},
        {"x4 columns only", [=](const uint16_t * in, uint16_t * o, int * w, int * h)
            { return pl_downsample_bayer_to_bayer_4x_x_only(in, width, height, o, w, h, 1); }},
        {"x8", [=](const uint16_t * in, uint16_t * o, int * w, int * h)
            { return pl_downsample_bayer_to_bayer_8x(in, width, height, o, w, h, 1); }},
    };
    for (const auto & shrink : shrinks)
        for (int pattern = 0; pattern < 4; ++pattern)
        {
            const std::vector<uint16_t> full = makeFrame(pattern, Light::Decided, width, height);
            std::vector<uint16_t> reduced(full.size());
            int w = 0, h = 0;
            ASSERT_EQ(0, shrink.run(full.data(), reduced.data(), &w, &h));
            double sum[4] = {0, 0, 0, 0};
            for (int y = 0; y < h; ++y)
                for (int x = 0; x < w; ++x) sum[y & 3] += reduced[static_cast<size_t>(y) * w + x] - kBlack;
            double darkest = 1e30, brightest = 0.0;
            for (int g = 0; g < 4; ++g)
            {
                if (kPatterns[pattern][g]) darkest = std::min(darkest, sum[g]);
                else brightest = std::max(brightest, sum[g]);
            }
            if (!(darkest > 4.0 * brightest))
                std::printf("[phase-law] %s loses pattern %d\n", shrink.name, pattern);
            ASSERT_TRUE(darkest > 4.0 * brightest);
        }
}

TEST(DualIsoPhaseLaw, ReducedFramesFallBackToTheFullLaw)
{
    Clip clip;
    clip.learnMoving();
    for (const int scale : {2, 4})
        for (uint64_t i = 16; i < 24; ++i)
        {
            const int pattern = movingPattern(clip.camera(i));
            const std::vector<uint16_t> full = makeFrame(pattern, Light::Undecided, kSize * scale, kSize * scale);
            std::vector<uint16_t> reduced(static_cast<size_t>(kSize) * kSize);
            int w = 0, h = 0;
            ASSERT_EQ(0, pl_downsample_bayer_to_bayer_phase_tent(full.data(), kSize * scale, kSize * scale,
                                                                 reduced.data(), scale, &w, &h, 1));
            ASSERT_EQ(row(clip.camera(i), pattern), row(clip.camera(i), clip.runReduced(i, reduced, w, h)));
        }
}

TEST(DualIsoPhaseLaw, ReducedVotesNeverReachTheFullLaw)
{
    Clip clip;
    clip.setCached(2);
    for (uint64_t i = 0; i < 16; ++i)
        ASSERT_EQ(movingPattern(clip.camera(i)),
                  clip.runReduced(i, makeFrame(movingPattern(clip.camera(i)), Light::Decided), kSize, kSize));
    for (uint64_t i = 16; i < 20; ++i)  // full-resolution frames, as an export or a pause renders them
        ASSERT_EQ(2, clip.runMoving(i, Light::Undecided));
    for (uint64_t i = 16; i < 20; ++i)  // the reduced route knows the law, without publishing it
        ASSERT_EQ(movingPattern(clip.camera(i)),
                  clip.runReduced(i, makeFrame(movingPattern(clip.camera(i)), Light::Undecided), kSize, kSize));
    ASSERT_EQ(-3, clip.cached());
}

TEST(DualIsoPhaseLaw, KillSwitchWithAFreshDetectionTeachesNothing)
{
    Clip clip;
    {
        ScopedEnv off("MLVAPP_DISO_PER_FRAME_PHASE", "0");
        for (uint64_t i = 0; i < 16; ++i)
        {
            clip.video->llrawproc->diso_pattern = 0;
            ASSERT_EQ(movingPattern(clip.camera(i)), clip.runMoving(i, Light::Decided));
        }
    }
    ASSERT_EQ(movingPattern(15), clip.runMoving(17, Light::Undecided));
    ASSERT_EQ(movingPattern(15), clip.runMoving(18, Light::Undecided));
}

namespace {

// One step of a comparison sequence. set: an action on the clip before the frame, empty = none.
struct Shot
{
    uint64_t index;
    int pattern;
    Light light;
    bool reduced;
    std::function<void(Clip &)> set;
};

struct ShotResult
{
    int resolved;
    int source;
    uint64_t picture;
    std::string calibration;
};

std::vector<ShotResult> play(const std::vector<Shot> & shots, uint16_t classFlag, const std::function<void(Clip &)> & start)
{
    Clip clip;
    clip.video->MLVI.videoClass = static_cast<uint16_t>(MLV_VIDEO_CLASS_RAW | classFlag);
    if (start) start(clip);
    std::vector<ShotResult> results;
    for (const Shot & shot : shots)
    {
        if (shot.set) shot.set(clip);
        const int resolved = shot.reduced ? clip.runReduced(shot.index, makeFrame(shot.pattern, shot.light), kSize, kSize)
                                          : clip.run(shot.index, shot.pattern, shot.light);
        const bool full20bit = clip.video->llrawproc->dual_iso == 1;  // the other modes leave the resolver's report alone
        results.push_back({full20bit ? resolved : -9, full20bit ? lastTiming().pattern_source : -9, clip.picture,
                           DynamicLookAssistSampler::calibrationId(clip.shared()).toStdString()});
    }
    return results;
}

uint64_t digest(const std::vector<ShotResult> & results)
{
    uint64_t hash = 1469598103934665603ull;
    const auto add = [&hash](uint64_t value) { hash = (hash ^ value) * 1099511628211ull; };
    for (const ShotResult & r : results)
    {
        add(static_cast<uint64_t>(r.resolved + 100));
        add(static_cast<uint64_t>(r.source));
        add(r.picture);
        for (const char c : r.calibration) add(static_cast<unsigned char>(c));
    }
    return hash;
}

} // namespace

// Each input class runs once on a native clip and once on the same clip marked as a DNG folder, which never uses a law and
// so behaves as the code before the repair. The only frames that may differ are dim ones drawn with the law, and the clip's
// calibration (row pattern, exposure match, black match) may differ on no frame at all. The printed digests are there to be
// compared with a build of that older code: this file compiles there, and its two digests must equal "without" here.
TEST(DualIsoPhaseLaw, OnlyDimFramesDrawnWithTheLawDifferFromAClipWithoutOne)
{
    const auto moving = [](uint64_t i) { return movingPattern(static_cast<uint32_t>(i)); };
    const auto shot = [](uint64_t i, int pattern, Light light, bool reduced = false,
                         std::function<void(Clip &)> set = nullptr) { return Shot{i, pattern, light, reduced, set}; };
    const auto setPattern = [](int value) { return [value](Clip & clip) { clip.video->llrawproc->diso_pattern = value; }; };
    const auto lawThenDim = [&](bool reduced)
    {
        std::vector<Shot> shots;
        for (uint64_t i = 0; i < 16; ++i) shots.push_back(shot(i, moving(i), Light::Decided, reduced));
        for (uint64_t i = 16; i < 24; ++i) shots.push_back(shot(i, moving(i), Light::Undecided, reduced));
        for (uint64_t i = 24; i < 28; ++i) shots.push_back(shot(i, moving(i), Light::Decided, reduced));
        return shots;
    };

    struct InputClass
    {
        std::string name;
        std::vector<Shot> shots;
        bool usesLaw;
        std::function<void(Clip &)> start;
    };
    std::vector<InputClass> classes;
    classes.push_back({"moving clip, then dim, then decided", lawThenDim(false), true, nullptr});
    classes.push_back({"the same, reduced frames", lawThenDim(true), true, setPattern(-3)});
    {
        std::vector<Shot> shots;
        for (uint64_t i = 0; i < 40; ++i) shots.push_back(shot(i, moving(i), Light::Decided));
        classes.push_back({"moving clip, all frames decided", shots, false, nullptr});
    }
    {
        std::vector<Shot> shots;
        for (uint64_t i = 0; i < 24; ++i) shots.push_back(shot(i, moving(i), Light::Undecided));
        classes.push_back({"dim from the first frame, cached pattern", shots, false, setPattern(-3)});
        classes.push_back({"dim from the first frame, no pattern yet", shots, false, nullptr});
    }
    {
        std::vector<Shot> shots;
        for (uint64_t i = 0; i < 16; ++i) shots.push_back(shot(i, moving(i), Light::Decided));
        for (uint64_t i = 16; i < 20; ++i) shots.push_back(shot(i, 0, Light::Black));
        classes.push_back({"moving clip, then black", shots, true, nullptr});
    }
    {
        std::vector<Shot> shots;
        for (uint64_t i = 0; i < 17; ++i) shots.push_back(shot(i, moving(i), Light::Decided));
        for (uint64_t i = 17; i < 33; ++i) shots.push_back(shot(i, 2, i % 2 ? Light::Decided : Light::Undecided));
        classes.push_back({"law contradicted, dim frames between", shots, false, nullptr});
    }
    for (int core = 1; core <= 5; ++core)
        classes.push_back({"explicit pattern " + std::to_string(core), lawThenDim(false), false, setPattern(core)});
    {
        std::vector<Shot> shots = lawThenDim(false);
        for (Shot & s : shots) s.set = setPattern(0);
        classes.push_back({"pattern asked afresh before every frame", shots, false, nullptr});
    }
    {
        std::vector<Shot> shots = lawThenDim(false);
        shots[16].set = [](Clip & clip) {
            clip.video->llrawproc->diso_auto_correction = -2;
            clip.video->llrawproc->diso_ev_correction = 1.0;
            clip.video->llrawproc->diso_black_delta = -1;
        };
        classes.push_back({"histogram match pending at a dim frame", shots, true, nullptr});
        shots[16].set = [](Clip & clip) {
            clip.video->llrawproc->diso_ev_correction = 1.0;
            clip.video->llrawproc->diso_black_delta = -1;
        };
        classes.push_back({"ISO match pending at a dim frame", shots, true, nullptr});
    }
    classes.push_back({"preview Dual ISO", lawThenDim(false), false, [](Clip & clip) { clip.video->llrawproc->dual_iso = 2; }});
    classes.push_back({"Dual ISO off", lawThenDim(false), false, [](Clip & clip) { clip.video->llrawproc->dual_iso = 0; }});
    for (uint32_t seed = 1; seed <= 8; ++seed)
    {
        // Any mix of frame, pattern, light and route; mostly on the law, so that it is trusted now and then.
        uint32_t state = seed * 2654435761u;
        const auto next = [&state](uint32_t range) { state = state * 1664525u + 1013904223u; return (state >> 16) % range; };
        std::vector<Shot> shots;
        for (int k = 0; k < 120; ++k)
        {
            const uint64_t i = next(8) ? static_cast<uint64_t>(k) : next(200);
            const int pattern = next(40) ? moving(i) : static_cast<int>(next(4));
            const Light light = next(3) ? Light::Decided : (next(4) ? Light::Undecided : Light::Black);
            shots.push_back(shot(i, pattern, light, next(5) == 0));
        }
        classes.push_back({"random sequence " + std::to_string(seed), shots, true, nullptr});
    }

    int classesWithLaw = 0;
    for (const InputClass & c : classes)
    {
        const std::vector<ShotResult> native = play(c.shots, 0, c.start);
        const std::vector<ShotResult> without = play(c.shots, MLV_VIDEO_CLASS_FLAG_DNGSEQ, c.start);
        int predicted = 0;
        for (size_t k = 0; k < c.shots.size(); ++k)
        {
            ASSERT_NE(kPredictedSource, without[k].source);
            ASSERT_EQ(c.name + " calibration " + without[k].calibration, c.name + " calibration " + native[k].calibration);
            if (native[k].source == kPredictedSource)
            {
                ++predicted;
                ASSERT_TRUE(c.shots[k].light != Light::Decided);
                continue;
            }
            ASSERT_EQ(row(static_cast<uint32_t>(c.shots[k].index), without[k].resolved),
                      row(static_cast<uint32_t>(c.shots[k].index), native[k].resolved));
            ASSERT_EQ(without[k].source, native[k].source);
            ASSERT_EQ(without[k].picture, native[k].picture);
        }
        if (!c.usesLaw) ASSERT_EQ(0, predicted);
        if (predicted) ++classesWithLaw;
        std::printf("[phase-compare] native=%016llx without=%016llx drawn-with-the-law=%d of %d: %s\n",
                    static_cast<unsigned long long>(digest(native)), static_cast<unsigned long long>(digest(without)),
                    predicted, static_cast<int>(c.shots.size()), c.name.c_str());
    }
    std::printf("[phase-compare] %d of %d classes drew a frame with the law\n", classesWithLaw,
                static_cast<int>(classes.size()));
}
