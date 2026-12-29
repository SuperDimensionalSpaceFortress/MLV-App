// DUALISO-DIM-STRETCH-FROZEN-ROW-PHASE-1: some Dual ISO clips move their bright/dark row pattern by one sensor row per
// camera frame. On a dim frame the per-frame probe measures nothing; the resolver then kept the cached pattern, which is
// wrong 3 frames in 4. These rows drive the llrawproc entry points on an in-memory clip with its own frame index and read
// the resolved pattern through state that existed before the repair, so the whole file compiles on the code before it.
// The rows named Red* fail there by an assertion about the row pattern. The model functions have their own rows in
// test_dual_iso_phase_model.cpp.
#include "../common/minitest.h"

#include "../../src/mlv_include.h"
#include "../../src/mlv/llrawproc/dualiso.h"
#include "../../src/mlv/llrawproc/llrawproc_object.h"
#include "../../src/mlv/pipeline_stage_capture.h"
#include "../../src/processing/playback_downsample.h"

#include <QByteArray>
#include <QDir>
#include <QTemporaryDir>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

extern "C" int llrpInstallFakeGpuPlaybackReconBackendForTesting(int install);
extern "C" int llrpResetGpuExportBackendForTesting(void);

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
        freeLLRawProcObject(video);
        video->llrawproc = initLLRawProcObject();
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

        // The new index is checked and filled before it replaces the one of the last row.
        frame_index_t * const index = static_cast<frame_index_t *>(calloc(kFrames, sizeof(frame_index_t)));
        ASSERT_TRUE(index != nullptr);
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
        return resolvedPattern();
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
        ASSERT_EQ(-(movingPattern(clip.camera(i)) + 1), clip.cached());
    }
}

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

    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    // The exported frame lies packed in a file, as in a clip: an undecided frame whose pattern is not the cached one.
    const uint32_t exported = 18;
    const int expected = movingPattern(clip.camera(exported));
    ASSERT_NE(-(expected + 1), clip.cached());
    std::vector<uint16_t> frame = makeFrame(expected, Light::Undecided);
    std::vector<uint16_t> packed(frame.size() * 14 / 16);
    dng_pack_image_bits(packed.data(), frame.data(), kSize, kSize, 14, 0);
    const QByteArray rawPath = QDir(dir.path()).filePath(QStringLiteral("frame.raw")).toLocal8Bit();
    FILE * out = std::fopen(rawPath.constData(), "wb");
    ASSERT_TRUE(out != nullptr);
    ASSERT_EQ(packed.size(), std::fwrite(packed.data(), sizeof(uint16_t), packed.size(), out));
    std::fclose(out);

    struct SourceFile
    {
        mlvObject_t * video;
        FILE * handle;
        SourceFile(mlvObject_t * v, const char * path) : video(v), handle(std::fopen(path, "rb"))
        {
            FILE ** const files = static_cast<FILE **>(calloc(1, sizeof(FILE *)));
            char * const name = strdup(path);
            ASSERT_TRUE(files != nullptr && name != nullptr);
            files[0] = handle;
            video->file = files;
            video->filenum = 1;
            video->path = name;  // the DNG header names its source
        }
        ~SourceFile()
        {
            if (handle) std::fclose(handle);
            free(video->path);
            video->path = nullptr;
            free(video->file);
            video->file = nullptr;
            video->filenum = 0;
        }
    } source(clip.video, rawPath.constData());
    ASSERT_TRUE(source.handle != nullptr);
    clip.video->video_index[exported].frame_size = static_cast<uint32_t>(packed.size() * sizeof(uint16_t));

    int32_t par[4] = {1, 1, 1, 1};
    dngObject_t * dng = initDngObject(clip.video, UNCOMPRESSED_RAW, 24.0, par);
    ASSERT_TRUE(dng != nullptr);
    QByteArray dngPath = QDir(dir.path()).filePath(QStringLiteral("frame.dng")).toLocal8Bit();
    mlv_pipeline_capture_set_current_frame(exported + 1);  // what an earlier render left on this thread
    const int saved = saveDngFrame(clip.video, dng, exported, dngPath.data(), nullptr);
    const int resolved = resolvedPattern();
    freeDngObject(dng);
    ASSERT_EQ(0, saved);
    ASSERT_EQ(row(clip.camera(exported), expected), row(clip.camera(exported), resolved));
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

TEST(DualIsoPhaseLaw, OneWrongVoteKeepsTheLawAndARealChangeIsLearnedAgain)
{
    Clip clip;
    clip.learnMoving();
    // A clip's first frame is detected afresh and does not vote, so frame 16 brings the 16th vote: a full run.
    ASSERT_EQ(movingPattern(16), clip.runMoving(16, Light::Decided));
    const int wrong = (movingPattern(17) + 1) & 3;
    ASSERT_EQ(wrong, clip.run(17, wrong, Light::Decided));  // the measured pattern is used as it is
    ASSERT_EQ(movingPattern(18), clip.runMoving(18, Light::Undecided));

    // From here on the clip runs one row off its old law.
    for (uint64_t i = 20; i < 40; ++i)
        ASSERT_EQ((movingPattern(clip.camera(i)) + 1) & 3,
                  clip.run(i, (movingPattern(clip.camera(i)) + 1) & 3, Light::Decided));
    for (uint64_t i = 40; i < 48; ++i)
        ASSERT_EQ((movingPattern(clip.camera(i)) + 1) & 3,
                  clip.run(i, (movingPattern(clip.camera(i)) + 1) & 3, Light::Undecided));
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
// the full slot is a valid fallback for it.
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
