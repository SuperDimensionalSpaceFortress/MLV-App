// DUALISO-DIM-STRETCH-FROZEN-ROW-PHASE-1: some Dual ISO clips move their bright/dark row pattern by one sensor row per
// camera frame. On a dim frame the per-frame probe measures nothing; the resolver then kept the cached pattern, which is
// wrong 3 frames in 4. These rows drive the llrawproc entry points on an in-memory clip with its own frame index and read
// the resolved pattern through state that existed before the repair, so the whole file compiles on the code before it.
// The rows named Red* fail there by an assertion about the row pattern. The model functions have their own rows in
// test_dual_iso_phase_model.cpp.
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
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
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
extern "C" void dualisoSetAmazeThreadCreateFailureForTesting(int thread_index);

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
        std::vector<uint16_t> frame = makeFrame(pattern, light);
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

// The frame states a reader needs, with no cache worker: only the last picture read is kept.
struct EmptyCache
{
    mlvObject_t * video;
    std::vector<uint8_t> states;
    explicit EmptyCache(mlvObject_t * v) : video(v), states(kFrames, MLV_FRAME_NOT_CACHED)
    {
        video->cached_frames = states.data();
        video->current_cached_frame_active = 0;
    }
    ~EmptyCache() { video->cached_frames = nullptr; video->current_cached_frame_active = 0; }
    uint64_t read(uint64_t index)
    {
        std::vector<uint16_t> rgb(static_cast<size_t>(kSize) * kSize * 3);
        getMlvRawFrameDebayered(video, index, rgb.data());
        return pictureHash(rgb);
    }
};

// A running cache of debayered frames whose window is one frame. Its workers are gone before the clip gets its fields back.
struct OneFrameCache
{
    mlvObject_t * video;
    std::vector<uint8_t> states;
    std::vector<uint16_t> picture;
    uint16_t * places[1];
    uint16_t ** const oldSlots;
    const uint64_t oldLimit, oldStart;

    OneFrameCache(mlvObject_t * v, uint64_t frame)
        : video(v), states(kFrames, MLV_FRAME_NOT_CACHED), picture(static_cast<size_t>(kSize) * kSize * 3),
          places{picture.data()}, oldSlots(v->rgb_raw_frames), oldLimit(v->cache_limit_frames), oldStart(v->cache_start_frame)
    {
        video->cached_frames = states.data();
        video->rgb_raw_frames = places;
        video->cache_limit_frames = 1;
        video->cache_start_frame = frame;
        video->cache_next = 0;
        video->current_cached_frame_active = 0;
        video->is_active = 1;
        mlvCacheSetStop(video, 0);
    }
    ~OneFrameCache()
    {
        mlvCacheSetWorkerBeforePublishPauseForTesting(0);
        mlvCacheSetStop(video, 1);
        (void)idle();
        mlvCacheSetStop(video, 0);
        video->is_active = 0;
        video->cached_frames = nullptr;
        video->rgb_raw_frames = oldSlots;
        video->cache_limit_frames = oldLimit;
        video->cache_start_frame = oldStart;
        video->current_cached_frame_active = 0;
    }
    static bool within10s(const std::function<bool()> & done)
    {
        for (int i = 0; i < 10000 && !done(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        return done();
    }
    bool idle() const { return within10s([this] { return mlvCacheWorkerCount(video) == 0; }); }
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
        ASSERT_EQ(0, timing.phase_probe_decisive);  // the full detector runs only behind this flag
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
// drawn with the cached pattern. When the law comes to name the probe's pattern, the frame is drawn with it, so anew.
TEST(DualIsoPhaseLaw, Red25cAFrameThatRefusedTheLawIsDrawnAnewWhenTheLawChanges)
{
    Clip clip;
    clip.learnMoving();
    ASSERT_EQ(2, movingPattern(16));
    const auto drawFlat16 = [&clip]
    {
        std::vector<uint16_t> flat = flatDimFrame(1);
        mlv_pipeline_capture_set_current_frame(16);
        applyLLRawProcObjectWorker(clip.video, flat.data(), flat.size() * sizeof(uint16_t), nullptr, 0);
        return resolvedPattern();
    };
    ASSERT_EQ(movingPattern(15), drawFlat16());
    const uint64_t key = mlvProcessedFrameSignatureWithScale(clip.video, 5, 1);
    ASSERT_EQ(movingPattern(18), clip.runMoving(18, Light::Decided));  // as long as the law stands, it is kept
    ASSERT_EQ(key, mlvProcessedFrameSignatureWithScale(clip.video, 5, 1));
    for (uint64_t i = 19; i < 36; ++i) ASSERT_EQ(1, clip.run(i, 1, Light::Decided));
    ASSERT_EQ(1, drawFlat16());
    ASSERT_EQ(kPredictedSource, lastTiming().pattern_source);
    ASSERT_NE(key, mlvProcessedFrameSignatureWithScale(clip.video, 5, 1));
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
    ASSERT_EQ(row(18, 1), row(18, clip.runReduced(18, makeFrame(1, Light::Undecided), kSize, kSize)));
    ASSERT_EQ(row(18, 1), row(18, clip.run(18, 1, Light::Undecided)));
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

// Frame 16 is dim and is drawn with the law, which is wrong for it: the clip stopped moving there. Frame 17 is measured and
// contradicts the law. Frame 16 must then be drawn anew by every cache of finished frames.
TEST(DualIsoPhaseLaw, Red16AFrameDrawnWithAContradictedLawIsNotServedAgain)
{
    Clip clip;
    clip.learnMoving();
    ASSERT_NE(3, movingPattern(16));
    const PackedFrames source(clip.video, {{16, makeFrame(3, Light::Undecided)}});
    EmptyCache cache(clip.video);
    std::vector<uint8_t> & states = cache.states;
    const auto read16 = [&cache] { return cache.read(16); };
    const auto key16 = [&clip] { return mlvProcessedFrameSignatureWithScale(clip.video, 16, 1); };

    const uint64_t drawnWithTheLaw = read16();
    ASSERT_EQ(row(16, movingPattern(16)), row(16, resolvedPattern()));
    ASSERT_EQ(LLRP_DUAL_ISO_OUTCOME_APPLIED, llrpGetLastDualIsoOutcome());
    states[5] = MLV_FRAME_IS_CACHED;  // a frame the cache workers left
    const uint32_t generation = clip.video->cache_generation;
    const uint64_t key = key16();
    const uint64_t settings = getMlvLlrawprocSettingsFingerprint(clip.video);
    ASSERT_EQ(movingPattern(15), clip.runMoving(15, Light::Decided));  // an agreeing frame retires nothing
    ASSERT_EQ(key, key16());
    ASSERT_EQ(drawnWithTheLaw, read16());
    ASSERT_EQ(static_cast<int>(MLV_FRAME_IS_CACHED), static_cast<int>(states[5]));
    ASSERT_EQ(generation, clip.video->cache_generation);

    std::thread([&clip] {
        Worker worker;
        (void)clip.run(17, 3, Light::Decided, &worker.state);
    }).join();
    ASSERT_NE(key, key16());
    const uint64_t storedOnce = key16();  // this thread still holds the old picture: no key it stores it under
    ASSERT_NE(storedOnce, key16());       // is found again
    ASSERT_NE(settings, getMlvLlrawprocSettingsFingerprint(clip.video));  // a decoded slot of the renderer is refused

    const uint64_t shownAgain = read16();
    clip.video->current_cached_frame_active = 0;
    const uint64_t drawnAnew = read16();
    ASSERT_EQ(row(16, 3), row(16, resolvedPattern()));
    ASSERT_NE(drawnWithTheLaw, drawnAnew);
    ASSERT_EQ(drawnAnew, shownAgain);
    ASSERT_EQ(static_cast<int>(MLV_FRAME_NOT_CACHED), static_cast<int>(states[5]));
    ASSERT_EQ(generation + 1, clip.video->cache_generation);  // a frame in flight is refused
    ASSERT_EQ(key16(), key16());
    ASSERT_NE(key, key16());
}

// Without a frame drawn with the law, a contradiction concerns no picture: a clip without dim frames keeps its caches.
TEST(DualIsoPhaseLaw, AContradictionWithoutADimFrameRetiresNoCachedFrame)
{
    Clip clip;
    clip.learnMoving();
    const uint64_t key = mlvProcessedFrameSignatureWithScale(clip.video, 5, 1);
    for (int again = 0; again < 3; ++again)
    {
        ASSERT_EQ(3, clip.run(17, 3, Light::Decided));
        ASSERT_EQ(key, mlvProcessedFrameSignatureWithScale(clip.video, 5, 1));
        clip.learnMoving();
    }
    for (uint64_t i = 18; i < 34; ++i) (void)clip.runMoving(i, Light::Decided);  // the law is trusted again
    (void)clip.runMoving(16, Light::Undecided);
    ASSERT_EQ(row(16, movingPattern(16)), row(16, resolvedPattern()));
    ASSERT_EQ(key, mlvProcessedFrameSignatureWithScale(clip.video, 5, 1));
    ASSERT_EQ(3, clip.run(37, 3, Light::Decided));
    ASSERT_NE(key, mlvProcessedFrameSignatureWithScale(clip.video, 5, 1));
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
    for (uint64_t i = 19; i < 35; ++i) ASSERT_EQ(movingPattern(clip.camera(i)), clip.runMoving(i, Light::Decided));
    ASSERT_EQ(row(18, movingPattern(18)), row(18, clip.runMoving(18, Light::Undecided)));  // sixteen new ones do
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

// Frame 1 is the only odd frame among the votes, so with it the law says pattern 0 for frame 33. Then frame 32 pushes it
// out: even frames alone say nothing about an odd one. Frame 35 settles it, and frame 33 has pattern 2. The even frames
// were predicted all the time, so "the clip still has a law" must not keep the picture of frame 33.
TEST(DualIsoPhaseLaw, Red18AFrameWhosePredictionChangedIsNotServedAgain)
{
    Clip clip;
    ASSERT_EQ(0, clip.run(1, 0, Light::Decided));
    for (uint64_t i = 2; i <= 30; i += 2) ASSERT_EQ(0, clip.run(i, 0, Light::Decided));
    ASSERT_EQ(row(33, 0), row(33, clip.run(33, 2, Light::Undecided)));
    const uint64_t key = mlvProcessedFrameSignatureWithScale(clip.video, 33, 1);
    ASSERT_EQ(0, clip.run(32, 0, Light::Decided));
    ASSERT_EQ(0, clip.run(34, 0, Light::Undecided));
    ASSERT_EQ(2, clip.run(35, 2, Light::Decided));
    ASSERT_EQ(row(33, 2), row(33, clip.run(33, 2, Light::Undecided)));
    ASSERT_NE(key, mlvProcessedFrameSignatureWithScale(clip.video, 33, 1));
}

// Frame 16 is drawn before the clip has shown its law, so with the cached pattern. The eighth vote names another pattern for
// it. On a clip whose rows do not move, the law names the cached pattern, and nothing is drawn anew.
TEST(DualIsoPhaseLaw, Red19AFrameDrawnBeforeTheLawWasKnownIsDrawnAnewWithIt)
{
    for (const bool moving : {true, false})
    {
        Clip clip;
        const auto pattern = [moving](uint32_t frame) { return moving ? movingPattern(frame) : 1; };
        for (uint64_t i = 0; i < 7; ++i) ASSERT_EQ(pattern(i), clip.run(i, pattern(i), Light::Decided));
        ASSERT_EQ(pattern(6), clip.run(16, pattern(16), Light::Undecided));
        const auto key16 = [&clip] { return mlvProcessedFrameSignatureWithScale(clip.video, 16, 1); };
        const uint64_t key = key16();
        ASSERT_EQ(pattern(5), clip.run(5, pattern(5), Light::Decided));  // a repeated pair teaches nothing
        ASSERT_EQ(key, key16());
        ASSERT_EQ(pattern(7), clip.run(7, pattern(7), Light::Decided));
        const uint64_t learned = key16();
        ASSERT_EQ(moving, key != learned);
        ASSERT_EQ(pattern(16), clip.run(16, pattern(16), Light::Undecided));
        ASSERT_EQ(pattern(8), clip.run(8, pattern(8), Light::Decided));
        ASSERT_EQ(learned, key16());  // drawn with the law as it is: kept from here on
    }
}

// A cache worker draws frame 16 with the law; before it publishes, frame 17 contradicts the law. No read has seen that yet,
// and a reader may wait for exactly this frame.
TEST(DualIsoPhaseLaw, Red20AFrameInFlightWhenTheLawFallsIsNotPublished)
{
    Clip clip;
    clip.learnMoving();
    const PackedFrames source(clip.video, {{16, makeFrame(3, Light::Undecided)}});
    std::vector<uint16_t> published;
    {
        OneFrameCache cache(clip.video, 16);
        mlvCacheSetWorkerBeforePublishPauseForTesting(1);
        add_mlv_cache_thread(clip.video);
        ASSERT_TRUE(OneFrameCache::within10s([] { return mlvCacheWorkerBeforePublishPausedForTesting() != 0; }));
        ASSERT_EQ(3, clip.run(17, 3, Light::Decided));
        mlvCacheSetWorkerBeforePublishPauseForTesting(0);
        ASSERT_TRUE(cache.idle());
        ASSERT_EQ(static_cast<int>(MLV_FRAME_IS_CACHED), static_cast<int>(cache.states[16]));
        published = cache.picture;
    }
    std::vector<uint8_t> states(kFrames, MLV_FRAME_NOT_CACHED);
    clip.video->cached_frames = states.data();
    std::vector<uint16_t> anew(published.size());
    getMlvRawFrameDebayered(clip.video, 16, anew.data());
    clip.video->cached_frames = nullptr;
    clip.video->current_cached_frame_active = 0;
    ASSERT_EQ(row(16, 3), row(16, resolvedPattern()));
    ASSERT_EQ(pictureHash(anew), pictureHash(published));
}

// The cached frames are dropped while the last worker, still counted, is leaving: it fills nothing. The next read must start
// a new one, or the window stays empty.
TEST(DualIsoPhaseLaw, Red21TheCacheFillsAgainWhenItsLastWorkerWasLeaving)
{
    Clip clip;
    clip.learnMoving();
    const PackedFrames source(clip.video, {{16, makeFrame(3, Light::Undecided)}});
    OneFrameCache cache(clip.video, 16);
    mlv_cache_ensure_window(clip.video, 16);
    ASSERT_TRUE(cache.idle());
    ASSERT_EQ(movingPattern(16), clip.run(16, 3, Light::Undecided));
    cache.states[16] = MLV_FRAME_IS_CACHED;
    ASSERT_EQ(3, clip.run(17, 3, Light::Decided));

    clip.video->cache_thread_count = 1;
    mlv_cache_ensure_window(clip.video, 16);
    const int whileLeaving = cache.states[16];
    clip.video->cache_thread_count = 0;
    ASSERT_EQ(static_cast<int>(MLV_FRAME_NOT_CACHED), whileLeaving);
    mlv_cache_ensure_window(clip.video, 16);
    ASSERT_TRUE(cache.idle());
    ASSERT_EQ(static_cast<int>(MLV_FRAME_IS_CACHED), static_cast<int>(cache.states[16]));
}

// A clip with dim frames and two frames that measure another pattern, played in a loop. The first pass may retire cached frames
// at each contradiction; after it nothing new is measured, so the caches must come to rest.
TEST(DualIsoPhaseLaw, Red22cAClipPlayedInALoopStopsRetiringItsCachedFrames)
{
    Clip clip;
    uint64_t keys[4];
    for (uint64_t & key : keys)
    {
        for (uint64_t i = 0; i < 64; ++i)
        {
            const bool odd = i == 20 || i == 45;
            (void)clip.run(i, (movingPattern(clip.camera(i)) + (odd ? 1 : 0)) & 3, i % 5 == 4 ? Light::Undecided : Light::Decided);
        }
        key = mlvProcessedFrameSignatureWithScale(clip.video, 5, 1);
    }
    ASSERT_EQ(keys[0], keys[1]);
    ASSERT_EQ(keys[0], keys[2]);
    ASSERT_EQ(keys[0], keys[3]);
}

// The first worker after the drop cannot allocate its memory and leaves. The next read must try again.
TEST(DualIsoPhaseLaw, Red23TheCacheFillsAgainAfterAWorkerThatCouldNotStart)
{
    Clip clip;
    clip.learnMoving();
    const PackedFrames source(clip.video, {{16, makeFrame(3, Light::Undecided)}});
    OneFrameCache cache(clip.video, 16);
    mlv_cache_ensure_window(clip.video, 16);
    ASSERT_TRUE(cache.idle());
    ASSERT_EQ(movingPattern(16), clip.run(16, 3, Light::Undecided));
    cache.states[16] = MLV_FRAME_IS_CACHED;
    ASSERT_EQ(3, clip.run(17, 3, Light::Decided));

    mlvCacheSetAllocationFailureForTesting(1);
    mlv_cache_ensure_window(clip.video, 16);
    const bool left = cache.idle();
    mlvCacheSetAllocationFailureForTesting(0);
    ASSERT_TRUE(left);
    ASSERT_EQ(static_cast<int>(MLV_FRAME_NOT_CACHED), static_cast<int>(cache.states[16]));
    mlv_cache_ensure_window(clip.video, 16);
    ASSERT_TRUE(cache.idle());
    ASSERT_EQ(static_cast<int>(MLV_FRAME_IS_CACHED), static_cast<int>(cache.states[16]));
}

// A reader waits for frame 16. While it waits, frame 17 contradicts the law and the picture drawn with it is published.
TEST(DualIsoPhaseLaw, Red24AReaderThatWaitsDoesNotTakeAWithdrawnPicture)
{
    Clip clip;
    clip.learnMoving();
    const PackedFrames source(clip.video, {{16, makeFrame(3, Light::Undecided)}});
    struct Amaze
    {
        mlvObject_t * v;
        const int old;
        explicit Amaze(mlvObject_t * video) : v(video), old(video->use_amaze) { v->use_amaze = 1; }
        ~Amaze() { v->use_amaze = old; }
    } amaze(clip.video);
    OneFrameCache cache(clip.video, 16);
    ASSERT_EQ(movingPattern(16), clip.run(16, 3, Light::Undecided));
    std::fill(cache.picture.begin(), cache.picture.end(), uint16_t(7));  // stands for the picture drawn with the law
    std::vector<uint16_t> shown(cache.picture.size());

    clip.video->cache_thread_count = 1;  // a worker that is still at work, as the reader sees it
    std::thread reader([&] { getMlvRawFrameDebayered(clip.video, 16, shown.data()); });
    const bool waits = OneFrameCache::within10s([&clip] {
        pthread_mutex_lock(&clip.video->g_mutexFind);
        const bool asked = clip.video->cache_next == 16;  // its last step before it waits
        pthread_mutex_unlock(&clip.video->g_mutexFind);
        return asked;
    });
    pthread_mutex_lock(&clip.video->g_mutexFind);
    const int contradicting = clip.run(17, 3, Light::Decided);
    cache.states[16] = MLV_FRAME_IS_CACHED;
    pthread_mutex_unlock(&clip.video->g_mutexFind);
    reader.join();
    clip.video->cache_thread_count = 0;
    ASSERT_TRUE(waits);
    ASSERT_EQ(3, contradicting);
    ASSERT_TRUE(shown != cache.picture);
}

// While the law may not be asked, a dim frame is drawn with the cached pattern. Once the law is asked again and names another
// pattern for it, no cache serves that picture.
TEST(DualIsoPhaseLaw, Red25AFrameDrawnWhileTheLawWasNotAskedIsDrawnAnewWithIt)
{
    Clip clip;
    clip.learnMoving();
    const PackedFrames source(clip.video, {{18, makeFrame(movingPattern(18), Light::Undecided)}});
    EmptyCache cache(clip.video);
    clip.video->llrawproc->diso_pattern = 0;
    std::vector<uint16_t> seed = makeFrame(1, Light::Decided);
    llrpEnsureDualIsoPatternSeeded(clip.video, seed.data(), kSize, kSize);
    const uint64_t withTheSeed = cache.read(18);
    ASSERT_EQ(row(18, 1), row(18, resolvedPattern()));
    ASSERT_EQ(withTheSeed, cache.read(18));
    ASSERT_EQ(movingPattern(19), clip.runMoving(19, Light::Decided));
    ASSERT_NE(withTheSeed, cache.read(18));
    ASSERT_EQ(row(18, movingPattern(18)), row(18, resolvedPattern()));
}

// The other times when a frame is drawn without the answer of the law. The key of frame 5 stands for every cached picture.
TEST(DualIsoPhaseLaw, Red25bEveryDimFrameDrawnWithoutTheLawIsDrawnAnewOnceTheLawNamesAnotherPattern)
{
    const auto key = [](Clip & clip) { return mlvProcessedFrameSignatureWithScale(clip.video, 5, 1); };
    {
        Clip clip;  // the one-time histogram match is pending; a reduced frame does not end that
        clip.learnMoving();
        clip.video->llrawproc->diso_auto_correction = -2;
        clip.video->llrawproc->diso_ev_correction = 1.0;
        clip.video->llrawproc->diso_black_delta = -1;
        ASSERT_EQ(movingPattern(15), clip.runReduced(16, makeFrame(movingPattern(16), Light::Undecided), kSize, kSize));
        clip.video->llrawproc->diso_auto_correction = -1;  // a part of the key by itself
        const uint64_t before = key(clip);
        ASSERT_EQ(movingPattern(17), clip.runMoving(17, Light::Decided));
        ASSERT_NE(before, key(clip));
    }
    {
        Clip clip;  // a picture drawn with the law, then a pattern the law has not seen
        clip.learnMoving();
        ASSERT_EQ(movingPattern(18), clip.runMoving(18, Light::Undecided));
        const uint64_t before = key(clip);
        clip.video->llrawproc->diso_pattern = 0;
        std::vector<uint16_t> seed = makeFrame(1, Light::Decided);
        llrpEnsureDualIsoPatternSeeded(clip.video, seed.data(), kSize, kSize);
        ASSERT_EQ(row(18, 1), row(18, clip.run(18, 1, Light::Undecided)));  // so it would be drawn now
        ASSERT_NE(before, key(clip));
    }
    {
        Clip clip;  // only reduced votes after such a pattern: the full law stays unasked and nothing is drawn anew
        clip.learnMoving();
        clip.video->llrawproc->diso_pattern = 0;
        std::vector<uint16_t> seed = makeFrame(1, Light::Decided);
        llrpEnsureDualIsoPatternSeeded(clip.video, seed.data(), kSize, kSize);
        ASSERT_EQ(1, clip.run(18, 1, Light::Undecided));
        const uint64_t before = key(clip);
        for (uint64_t i = 20; i < 32; ++i)
        {
            ASSERT_EQ(1, clip.runReduced(i, makeFrame(1, Light::Decided), kSize, kSize));
            ASSERT_EQ(before, key(clip));
        }
    }
}

// A recon that failed and a DNG export leave no cached picture, so a later contradiction retires nothing.
TEST(DualIsoPhaseLaw, Red26AFrameThatNoCacheHoldsRetiresNoCachedFrame)
{
    for (const bool exported : {false, true})
    {
        Clip clip;
        clip.learnMoving();
        if (exported) ASSERT_EQ(movingPattern(16), exportedPattern(clip, 16));
        else
        {
            clip.video->llrawproc->diso_averaging = 0;
            dualisoSetAmazeThreadCreateFailureForTesting(0);
            (void)clip.runMoving(16, Light::Undecided);
            dualisoSetAmazeThreadCreateFailureForTesting(-1);
            clip.video->llrawproc->diso_averaging = 1;
            ASSERT_EQ(LLRP_DUAL_ISO_OUTCOME_NOT_APPLIED, llrpGetLastDualIsoOutcome());
        }
        const uint64_t key = mlvProcessedFrameSignatureWithScale(clip.video, 5, 1);
        ASSERT_EQ(3, clip.run(17, 3, Light::Decided));
        ASSERT_EQ(key, mlvProcessedFrameSignatureWithScale(clip.video, 5, 1));
    }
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
    ASSERT_EQ(1, clip.runReduced(17, makeFrame(1, Light::Decided), kSize, kSize));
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
        ASSERT_EQ(row(18, 1), row(18, show(18, 1, Light::Undecided)));
        ASSERT_EQ(1, movingPattern(13));
        ASSERT_EQ(1, show(13, 1, Light::Decided));
        ASSERT_EQ(row(18, 1), row(18, show(18, 1, Light::Undecided)));
        ASSERT_EQ(movingPattern(19), show(19, movingPattern(19), Light::Decided));  // a new pair
        ASSERT_EQ(row(20, movingPattern(20)), row(20, show(20, movingPattern(20), Light::Undecided)));
    }
}

// Two places in the clip carry camera number 0. The second one shows a pair that was measured before, so it must not push
// the contradiction of frame 17 out of the votes.
TEST(DualIsoPhaseLaw, Red28ARepeatedCameraNumberInAnotherPlaceIsNoNewEvidence)
{
    Clip clip;
    clip.video->video_index[33].frame_number = 0;
    for (uint32_t i = 0; i < 33; ++i)
    {
        const int pattern = i == 17 ? 3 : movingPattern(i);
        ASSERT_EQ(pattern, clip.run(i, pattern, Light::Decided));
    }
    ASSERT_EQ(movingPattern(0), clip.run(33, movingPattern(0), Light::Decided));
    ASSERT_EQ(0, movingPattern(34));  // what the law without frame 17 says
    ASSERT_EQ(row(34, 2), row(34, clip.run(34, 2, Light::Undecided)));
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

TEST(DualIsoPhaseLaw, AHeldBadFrameTakesTheNumberOfThePictureShown)
{
    Clip clip;
    ASSERT_EQ(0, mlvFrameHealthInit(clip.video));
    struct Health { mlvObject_t * v; ~Health() { mlvFrameHealthFree(v); } } health{clip.video};
    clip.learnMoving();
    ASSERT_EQ(movingPattern(17), clip.runMoving(17, Light::Undecided));
    ASSERT_EQ(1, mlvMarkFrameBad(clip.video, 18));
    ASSERT_EQ(1, mlvMarkFrameBad(clip.video, 19));
    // Frames 18 and 19 are damaged: the viewer decodes frame 17 for both and announces the requested index.
    ASSERT_EQ(movingPattern(17), clip.run(18, movingPattern(17), Light::Undecided));
    ASSERT_EQ(movingPattern(17), clip.run(19, movingPattern(17), Light::Undecided));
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
