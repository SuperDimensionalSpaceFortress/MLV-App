/* CI-FLAKE-AMAZE-SCRATCH-GROWS-AFTER-SCALE-1: every reduced Dual ISO route that
 * runs the coordinate-sensitive fixes at full resolution first and then
 * reconstructs a smaller frame. Each route is parked just before its reduced
 * recon while another thread reads the receipt settings the whole object shares:
 * they must be the receipt's own, whatever the route knows about its source. */

#include "../common/hash_helpers.h"
#include "../common/minitest.h"
#include "mlv_pipeline_fixture.h"
#include "playback_path_test_state.h"

#include "../../src/mlv/llrawproc/llrawproc.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <iterator>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <QDir>
#include <QFile>
#include <QString>
#include <QTemporaryDir>

extern "C" void dualisoSetAmazeThreadCreateFailureForTesting(int thread_index);

namespace
{

struct SharedSettings
{
    int focus_pixels = -1;
    int bad_pixels = -1;
    int vertical_stripes = -1;
    int pattern_noise = -1;
};

SharedSettings readSharedSettings(mlvObject_t * video)
{
    SharedSettings settings;
    pthread_mutex_lock(&video->llrawproc_mutex);
    settings.focus_pixels = video->llrawproc->focus_pixels;
    settings.bad_pixels = video->llrawproc->bad_pixels;
    settings.vertical_stripes = video->llrawproc->vertical_stripes;
    settings.pattern_noise = video->llrawproc->pattern_noise;
    pthread_mutex_unlock(&video->llrawproc_mutex);
    return settings;
}

std::string describe(const SharedSettings & settings)
{
    return std::to_string(settings.focus_pixels) + "/" + std::to_string(settings.bad_pixels)
        + "/" + std::to_string(settings.vertical_stripes) + "/" + std::to_string(settings.pattern_noise);
}

void assertAllSettingsOn(const SharedSettings & settings)
{
    ASSERT_EQ(1, settings.focus_pixels);
    ASSERT_EQ(1, settings.bad_pixels);
    ASSERT_EQ(1, settings.vertical_stripes);
    ASSERT_EQ(1, settings.pattern_noise);
}

struct CorrectedRoute
{
    const char * name;
    int scale;
    bool from_decoded_raw;
    bool x_only;        /* MLVAPP_DISABLE_PHASE4BV3=1 */
    int expected_path;  /* mlv_phase4bv2_last_path_taken() */
};

const CorrectedRoute kCorrectedRoutes[] = {
    { "x2 full-XY",                  2, false, false, 4 },
    { "x4 full-XY",                  4, false, false, 3 },
    { "x4 X-only",                   4, false, true,  2 },
    { "x2 full-XY from decoded raw", 2, true,  false, 4 },
    { "x4 full-XY from decoded raw", 4, true,  false, 3 },
    { "x4 X-only from decoded raw",  4, true,  true,  2 },
};

struct RouteRun
{
    bool parked = false;
    int release = 0;
    SharedSettings during;
    SharedSettings after;
    int path = -1;
    int render_failed = -1;
    int outcome = -1;
    int fixes_completed = -1;
    std::vector<uint8_t> image;
};

/* Ends the render thread on every exit path: releases the park, then joins. */
class ScopedRenderThread
{
public:
    ScopedRenderThread(mlvObject_t * video, std::thread thread)
        : m_video(video), m_thread(std::move(thread)) {}
    ~ScopedRenderThread() { finish(); }
    void finish()
    {
        mlvSetReducedReconPauseForTesting(m_video, 0, 0);
        if (m_thread.joinable()) { m_thread.join(); }
    }
    ScopedRenderThread(const ScopedRenderThread &) = delete;
    ScopedRenderThread & operator=(const ScopedRenderThread &) = delete;

private:
    mlvObject_t * m_video;
    std::thread m_thread;
};

void openFixtureWithSettings(MlvPipelineFixture & fixture, const SharedSettings & settings, int bad_pixel_search = 0)
{
    QString error_message;
    ASSERT_TRUE(fixture.openTinyDualIso(&error_message));
    ASSERT_TRUE(fixture.loadReceipt(QStringLiteral("tests/fixtures/receipts/tiny_dual_iso_hq.marxml"), &error_message));
    fixture.receipt().setFocusPixels(settings.focus_pixels);
    fixture.receipt().setBadPixels(settings.bad_pixels);
    fixture.receipt().setBpsMethod(bad_pixel_search);
    fixture.receipt().setVerticalStripes(settings.vertical_stripes);
    fixture.receipt().setPatternNoise(settings.pattern_noise);
    ASSERT_TRUE(fixture.applyReceipt(&error_message));
    ASSERT_TRUE(llrpHQDualIso(fixture.video()));
}

void openFixtureWithAllSettingsOn(MlvPipelineFixture & fixture)
{
    openFixtureWithSettings(fixture, SharedSettings{ 1, 1, 1, 1 });
}

void selectRoute(const CorrectedRoute & route)
{
    playbackPathTestSetEnv("MLVAPP_ENABLE_DUAL_ISO_X2_FULLRES_FIXES", "1");
    playbackPathTestSetEnv("MLVAPP_ENABLE_DUAL_ISO_X4_FULLRES_FIXES", "1");
    playbackPathTestUnsetEnv("MLVAPP_DISABLE_PHASE4BV2");
    if (route.x_only)
    {
        playbackPathTestSetEnv("MLVAPP_DISABLE_PHASE4BV3", "1");
    }
    else
    {
        playbackPathTestUnsetEnv("MLVAPP_DISABLE_PHASE4BV3");
    }
    playbackPathTestResetEnvCaches();
    mlvSetPlaybackAggressivePreviewMode(0);
}

/* One render of `frame` over `route` on its own thread, parked before its
 * reduced recon while this thread reads the shared settings. */
RouteRun renderParked(MlvPipelineFixture & fixture, const CorrectedRoute & route, uint64_t frame, bool fail_recon)
{
    RouteRun run;
    mlvObject_t * const video = fixture.video();
    const int full_w = fixture.width();
    const int full_h = fixture.height();
    /* A fixture none of the routes accepts would check nothing. */
    ASSERT_TRUE((full_w % 4) == 0 && (full_h % 4) == 0 && full_h >= 16);
    ASSERT_TRUE(frame < getMlvFrames(video));

    std::vector<uint16_t> raw;
    if (route.from_decoded_raw)
    {
        raw.resize(static_cast<std::size_t>(full_w) * static_cast<std::size_t>(full_h));
        ASSERT_EQ(0, getMlvRawFrameUint16(video, frame, raw.data()));
    }
    const std::size_t out_bytes = static_cast<std::size_t>(full_w / route.scale)
        * static_cast<std::size_t>(full_h / route.scale) * 3u;

    std::exception_ptr render_error;
    mlvSetReducedReconPauseForTesting(video, 1, frame);
    {
        ScopedRenderThread render(video, std::thread([&]() {
            try
            {
                if (route.from_decoded_raw)
                {
                    run.image.assign(out_bytes, 0);
                    run.render_failed =
                        getMlvProcessedFrame8ScaledFromRaw16(video, frame, raw.data(), run.image.data(), 1, route.scale) ? 0 : 1;
                }
                else
                {
                    run.image = fixture.renderFrame8Scaled(frame, 1, route.scale);
                    run.render_failed = mlvLastFrameRenderFailed();
                }
                run.path = mlv_phase4bv2_last_path_taken();
                run.outcome = llrpGetLastDualIsoOutcome();
                run.fixes_completed = llrpGetLastPreDualIsoFixCompleted();
            }
            catch (...)
            {
                render_error = std::current_exception();
            }
        }));
        run.parked = mlvWaitForReducedReconPausedForTesting(video, 60000) != 0;
        run.during = readSharedSettings(video);
        if (fail_recon)
        {
            dualisoSetAmazeThreadCreateFailureForTesting(0);
        }
        render.finish();
    }
    if (fail_recon)
    {
        dualisoSetAmazeThreadCreateFailureForTesting(-1);
    }
    if (render_error)
    {
        std::rethrow_exception(render_error);
    }
    run.release = video->reduced_recon_test_release;
    run.after = readSharedSettings(video);
    std::printf("ReducedReconReceiptSettings %s%s: parked=%d during=%s after=%s path=%d outcome=%d failed=%d sha256=%s\n",
                route.name, fail_recon ? " (failing recon)" : "", run.parked ? 1 : 0,
                describe(run.during).c_str(), describe(run.after).c_str(), run.path, run.outcome, run.render_failed,
                sha256_bytes(run.image.data(), run.image.size()).c_str());
    std::fflush(stdout);
    return run;
}

} // namespace

TEST(ReducedReconReceiptSettings, StayVisibleToOtherThreadsOnEveryCorrectedRoute)
{
    ScopedPlaybackPathTestState playback_path_state(
        ScopedPlaybackPathTestState::Processed8PrefetchPolicy::Disabled);

    /* All routes render and print before the first check, so a failure shows
     * which of the six are affected. */
    std::vector<RouteRun> runs;
    for (const CorrectedRoute & route : kCorrectedRoutes)
    {
        selectRoute(route);
        MlvPipelineFixture fixture;
        openFixtureWithAllSettingsOn(fixture);
        runs.push_back(renderParked(fixture, route, 0, false));
    }

    for (std::size_t i = 0; i < runs.size(); ++i)
    {
        const RouteRun & run = runs[i];
        ASSERT_TRUE(run.parked);
        ASSERT_EQ(1, run.release);
        ASSERT_EQ(0, run.render_failed);
        ASSERT_EQ(1, run.fixes_completed);
        ASSERT_EQ(kCorrectedRoutes[i].expected_path, run.path);
        ASSERT_EQ(static_cast<int>(LLRP_DUAL_ISO_OUTCOME_APPLIED), run.outcome);
        const std::set<uint8_t> levels(run.image.begin(), run.image.end());
        ASSERT_TRUE(levels.size() > 16);
        assertAllSettingsOn(run.during);
        assertAllSettingsOn(run.after);
    }
}

/* A reduced recon that fails leaves the route through its fallback exits. The
 * settings are the receipt's own there too, and the next render takes the
 * corrected route again. */
TEST(ReducedReconReceiptSettings, StayVisibleWhenTheReducedReconFails)
{
    ScopedPlaybackPathTestState playback_path_state(
        ScopedPlaybackPathTestState::Processed8PrefetchPolicy::Disabled);
    struct ScopedAmazeFailureReset
    {
        ~ScopedAmazeFailureReset() { dualisoSetAmazeThreadCreateFailureForTesting(-1); }
    } amaze_failure_reset;

    for (const CorrectedRoute & route : kCorrectedRoutes)
    {
        selectRoute(route);
        MlvPipelineFixture fixture;
        openFixtureWithAllSettingsOn(fixture);
        const RouteRun failed = renderParked(fixture, route, 0, true);
        ASSERT_TRUE(failed.parked);
        ASSERT_NE(route.expected_path, failed.path);
        assertAllSettingsOn(failed.during);
        assertAllSettingsOn(failed.after);

        /* The other frame: the processed8 cache holds the fallback of frame 0. */
        const RouteRun recovered = renderParked(fixture, route, 1, false);
        ASSERT_TRUE(recovered.parked);
        ASSERT_EQ(0, recovered.render_failed);
        ASSERT_EQ(route.expected_path, recovered.path);
        assertAllSettingsOn(recovered.during);
        assertAllSettingsOn(recovered.after);
    }
}

namespace
{

/* Every route: the first frame must leave the reduced recon for the
 * full-resolution fallback, the second must be reconstructed reduced. */
void assertRefusedThenReduced(const std::vector<RouteRun> & refused, const std::vector<RouteRun> & reduced)
{
    ASSERT_EQ(std::size(kCorrectedRoutes), refused.size());
    ASSERT_EQ(refused.size(), reduced.size());
    for (std::size_t i = 0; i < refused.size(); ++i)
    {
        ASSERT_TRUE(refused[i].parked);
        ASSERT_EQ(0, refused[i].render_failed);
        ASSERT_EQ(0, refused[i].path);
        ASSERT_TRUE(reduced[i].parked);
        ASSERT_EQ(0, reduced[i].render_failed);
        ASSERT_EQ(kCorrectedRoutes[i].expected_path, reduced[i].path);
    }
}

/* A map with one pixel is there, and the rendering thread cannot get its copy. */
void checkFailedMapCopy(const SharedSettings & settings,
                        pixel_map llrawprocObject_t::* map,
                        uint32_t llrawprocObject_t::* version,
                        int llrawprocObject_t::* status)
{
    ScopedPlaybackPathTestState playback_path_state(
        ScopedPlaybackPathTestState::Processed8PrefetchPolicy::Disabled);
    struct ScopedPixelMapCopyFailureReset
    {
        ~ScopedPixelMapCopyFailureReset() { llrpFailPixelMapCopyForTesting(0); }
    } copy_failure_reset;

    std::vector<RouteRun> uncorrected;
    std::vector<RouteRun> corrected;
    for (const CorrectedRoute & route : kCorrectedRoutes)
    {
        selectRoute(route);
        MlvPipelineFixture fixture;
        openFixtureWithSettings(fixture, settings);
        llrawprocObject_t * const shared = fixture.video()->llrawproc;
        pixel_xy * const pixels = static_cast<pixel_xy *>(std::calloc(1, sizeof(pixel_xy)));
        ASSERT_TRUE(pixels != nullptr);
        pixels->x = 64;
        pixels->y = 64;
        pthread_mutex_lock(&fixture.video()->llrawproc_mutex);
        std::free((shared->*map).pixels);
        (shared->*map).pixels = pixels;
        (shared->*map).count = 1;
        (shared->*map).capacity = 1;
        (shared->*version)++;
        shared->*status = 2;
        pthread_mutex_unlock(&fixture.video()->llrawproc_mutex);

        llrpFailPixelMapCopyForTesting(1);
        uncorrected.push_back(renderParked(fixture, route, 0, false));
        llrpFailPixelMapCopyForTesting(0);
        corrected.push_back(renderParked(fixture, route, 1, false));
        ASSERT_EQ(describe(settings), describe(uncorrected.back().during));
    }
    assertRefusedThenReduced(uncorrected, corrected);
}

/* The pixel map files are looked for in the current folder. */
class ScopedMapFolder
{
public:
    ScopedMapFolder() : m_before(QDir::currentPath()) { m_entered = m_dir.isValid() && QDir::setCurrent(m_dir.path()); }
    ~ScopedMapFolder() { QDir::setCurrent(m_before); }
    bool entered() const { return m_entered; }
    ScopedMapFolder(const ScopedMapFolder &) = delete;
    ScopedMapFolder & operator=(const ScopedMapFolder &) = delete;

private:
    QTemporaryDir m_dir;
    QString m_before;
    bool m_entered = false;
};

QString mapFileName(const mlvObject_t * video, const char * suffix)
{
    return QString::asprintf("%x_%ix%i%s", video->IDNT.cameraModel, video->RAWI.raw_info.width,
                             video->RAWI.raw_info.height, suffix);
}

bool writeMapFile(const QString & name)
{
    QFile file(name);
    return file.open(QIODevice::WriteOnly) && file.write("64 64\n") == 6;
}

const uint32_t kCameraWithFocusPattern = 0x80000331;    /* EOS M */
const uint32_t kCameraWithoutFocusPattern = 0x80000285; /* 5D Mark III */
const int kRawWidthWithFocusPattern = 1808;             /* the 1080p pattern; the clip's own width has none */
const int kBlackLevelWithoutBadPixels = 1500;           /* the clip's own, 2047, makes the normal search find 180 */
const int kAggressiveSearch = 1;
const int kForcedSearch = 2;                            /* bad_pixels: search every frame */

/* One way the full-resolution pass comes by a pixel map. */
struct MapSource
{
    const char * name;
    SharedSettings settings;
    int bad_pixel_search;
    uint32_t camera;
    const char * map_file; /* suffix, or null for none */
    int raw_width = 0;     /* 0 = the clip's own */
    int black_level = 0;   /* 0 = the clip's own */
};

void openFixtureWithMapSource(MlvPipelineFixture & fixture, const MapSource & source)
{
    openFixtureWithSettings(fixture, source.settings, source.bad_pixel_search);
    fixture.video()->IDNT.cameraModel = source.camera;
    if (source.raw_width) { fixture.video()->RAWI.raw_info.width = source.raw_width; }
    if (source.black_level) { fixture.video()->RAWI.raw_info.black_level = source.black_level; }
}

struct MapState
{
    int status = -1;
    int build_failed = -1;
    std::size_t count = 0;
};

/* The state of the one map that the source's receipt uses. */
MapState readMapState(mlvObject_t * video, const MapSource & source)
{
    const llrawprocObject_t * const shared = video->llrawproc;
    const bool focus = source.settings.focus_pixels != 0;
    MapState state;
    pthread_mutex_lock(&video->llrawproc_mutex);
    const pixel_map & map = focus ? shared->focus_pixel_map : shared->bad_pixel_map;
    state.status = focus ? shared->fpm_status : shared->bpm_status;
    state.build_failed = map.build_failed;
    state.count = map.count;
    pthread_mutex_unlock(&video->llrawproc_mutex);
    std::printf("ReducedReconReceiptSettings map from %s: status=%d build_failed=%d pixels=%zu\n",
                source.name, state.status, state.build_failed, state.count);
    std::fflush(stdout);
    return state;
}

enum class MapFailure
{
    FirstAllocation,
    UnreadableFile, /* a folder has the name of the map file */
};

/* The map cannot be built for the first frame, so pixels that need the
 * correction do not get it. Nobody resets the map: the next frame builds it. */
void checkFailedMapBuild(const MapSource & source, MapFailure failure)
{
    ScopedPlaybackPathTestState playback_path_state(
        ScopedPlaybackPathTestState::Processed8PrefetchPolicy::Disabled);
    struct ScopedMapAllocationFailureReset
    {
        ~ScopedMapAllocationFailureReset() { pixelprocFailMapAllocationForTesting(0); }
    } allocation_failure_reset;
    const ScopedMapFolder folder;
    ASSERT_TRUE(folder.entered());

    std::vector<RouteRun> uncorrected;
    std::vector<RouteRun> corrected;
    for (const CorrectedRoute & route : kCorrectedRoutes)
    {
        selectRoute(route);
        MlvPipelineFixture fixture;
        openFixtureWithMapSource(fixture, source);
        const QString map_file = source.map_file ? mapFileName(fixture.video(), source.map_file) : QString();
        QFile::remove(map_file);

        if (failure == MapFailure::UnreadableFile)
        {
            ASSERT_TRUE(QDir().mkdir(map_file));
            uncorrected.push_back(renderParked(fixture, route, 0, false));
            ASSERT_EQ(1, readMapState(fixture.video(), source).build_failed);
            ASSERT_TRUE(QDir().rmdir(map_file));
            ASSERT_TRUE(writeMapFile(map_file));
        }
        else
        {
            if (source.map_file) { ASSERT_TRUE(writeMapFile(map_file)); }
            pixelprocFailMapAllocationForTesting(1);
            uncorrected.push_back(renderParked(fixture, route, 0, false));
            pixelprocFailMapAllocationForTesting(0);
        }

        corrected.push_back(renderParked(fixture, route, 1, false));
        const MapState built = readMapState(fixture.video(), source);
        ASSERT_EQ(0, built.build_failed);
        if (source.settings.bad_pixels == kForcedSearch)
        {
            ASSERT_EQ(1, built.status); /* a forced search drops its map after each frame */
        }
        else
        {
            ASSERT_EQ(2, built.status);
            ASSERT_TRUE(built.count > 0);
            if (source.map_file) { ASSERT_EQ(static_cast<std::size_t>(1), built.count); }
        }
    }
    assertRefusedThenReduced(uncorrected, corrected);
}

} // namespace

/* A route may call its source corrected only when the corrections really ran.
 * With the copy of the map back, the next frame is corrected. */
TEST(ReducedReconReceiptSettings, AFrameWhoseCorrectionWasLeftOutIsNotReconstructedReduced)
{
    checkFailedMapCopy(SharedSettings{ 1, 1, 1, 1 }, &llrawprocObject_t::focus_pixel_map,
                       &llrawprocObject_t::focus_pixel_map_version, &llrawprocObject_t::fpm_status);
}

/* Bad pixels are the only correction here, so nothing else can refuse the frame. */
TEST(ReducedReconReceiptSettings, AFrameWhoseBadPixelsWereLeftOutIsNotReconstructedReduced)
{
    checkFailedMapCopy(SharedSettings{ 0, 1, 0, 0 }, &llrawprocObject_t::bad_pixel_map,
                       &llrawprocObject_t::bad_pixel_map_version, &llrawprocObject_t::bpm_status);
}

TEST(ReducedReconReceiptSettings, AFocusPatternThatCouldNotBeBuiltKeepsTheFrameFullResolution)
{
    checkFailedMapBuild({ "focus pattern", { 1, 0, 0, 0 }, 0, kCameraWithFocusPattern, nullptr,
                          kRawWidthWithFocusPattern }, MapFailure::FirstAllocation);
}

/* This camera has no pattern to fall back on. */
TEST(ReducedReconReceiptSettings, AFocusMapFileThatCouldNotBeLoadedKeepsTheFrameFullResolution)
{
    checkFailedMapBuild({ ".fpm file", { 1, 0, 0, 0 }, 0, kCameraWithoutFocusPattern, ".fpm" },
                        MapFailure::FirstAllocation);
}

/* The built-in pattern steps in for the file, and it is not the file's map: the
 * first frame is refused, and the next one gets the file. */
TEST(ReducedReconReceiptSettings, AFocusMapFileReplacedByThePatternIsLoadedForTheNextFrame)
{
    checkFailedMapBuild({ ".fpm file and pattern", { 1, 0, 0, 0 }, 0, kCameraWithFocusPattern, ".fpm",
                          kRawWidthWithFocusPattern }, MapFailure::FirstAllocation);
}

/* The clip has hot pixels that the aggressive search finds. */
TEST(ReducedReconReceiptSettings, ABadPixelSearchThatRanOutOfMemoryKeepsTheFrameFullResolution)
{
    checkFailedMapBuild({ "bad pixel search", { 0, 1, 0, 0 }, kAggressiveSearch, kCameraWithoutFocusPattern, nullptr },
                        MapFailure::FirstAllocation);
}

TEST(ReducedReconReceiptSettings, AForcedBadPixelSearchThatRanOutOfMemorySearchesTheNextFrame)
{
    checkFailedMapBuild({ "forced search", { 0, kForcedSearch, 0, 0 }, kAggressiveSearch, kCameraWithoutFocusPattern,
                          nullptr }, MapFailure::FirstAllocation);
}

TEST(ReducedReconReceiptSettings, ABadPixelMapFileThatCouldNotBeLoadedKeepsTheFrameFullResolution)
{
    checkFailedMapBuild({ ".bpm file", { 0, 3, 0, 0 }, 0, kCameraWithoutFocusPattern, ".bpm" },
                        MapFailure::FirstAllocation);
}

/* A map file that is there and cannot be read is not the same as no map file. */
TEST(ReducedReconReceiptSettings, AnUnreadableFocusMapFileKeepsTheFrameFullResolution)
{
    checkFailedMapBuild({ "unreadable .fpm", { 1, 0, 0, 0 }, 0, kCameraWithoutFocusPattern, ".fpm" },
                        MapFailure::UnreadableFile);
}

TEST(ReducedReconReceiptSettings, AnUnreadableBadPixelMapFileKeepsTheFrameFullResolution)
{
    checkFailedMapBuild({ "unreadable .bpm", { 0, 3, 0, 0 }, 0, kCameraWithoutFocusPattern, ".bpm" },
                        MapFailure::UnreadableFile);
}

/* The next pass frees a map that could not be built and builds it again. The
 * built-in pattern has filled this one, so a cache key computed on another
 * thread in that moment has pixels to read: it has to wait. */
TEST(ReducedReconReceiptSettings, ACacheKeyWaitsWhileAFailedMapIsBuiltAgain)
{
    ScopedPlaybackPathTestState playback_path_state(
        ScopedPlaybackPathTestState::Processed8PrefetchPolicy::Disabled);
    const ScopedMapFolder folder;
    ASSERT_TRUE(folder.entered());
    const MapSource source = { "unreadable .fpm and pattern", { 1, 0, 0, 0 }, 0, kCameraWithFocusPattern, ".fpm",
                               kRawWidthWithFocusPattern };
    const CorrectedRoute & route = kCorrectedRoutes[1];
    selectRoute(route);
    MlvPipelineFixture fixture;
    openFixtureWithMapSource(fixture, source);
    mlvObject_t * const video = fixture.video();
    const QString map_file = mapFileName(video, source.map_file);
    ASSERT_TRUE(QDir().mkdir(map_file));
    renderParked(fixture, route, 0, false);
    const MapState failed = readMapState(video, source);
    ASSERT_EQ(1, failed.build_failed);
    ASSERT_EQ(2, failed.status);
    ASSERT_TRUE(failed.count > 1);
    ASSERT_TRUE(QDir().rmdir(map_file));
    ASSERT_TRUE(writeMapFile(map_file));

    std::atomic<bool> computed{ false };
    llrawprocObject_t * const shared = video->llrawproc;
    pthread_mutex_lock(&video->llrawproc_mutex);
    reset_fpm_status(&shared->focus_pixel_map, &shared->fpm_status);
    std::thread reader([&]() {
        mlvProcessedFrameSignatureWithScale(video, 1, route.scale);
        computed = true;
    });
    for (int i = 0; i < 100 && !computed; ++i)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    const bool computed_during_build = computed;
    prepare_focus_pixel_map(&shared->focus_pixel_map, &shared->fpm_status, video->IDNT.cameraModel,
                            video->RAWI.raw_info.width, video->RAWI.raw_info.height, 0, 0);
    pthread_mutex_unlock(&video->llrawproc_mutex);
    reader.join();

    ASSERT_FALSE(computed_during_build);
    const MapState built = readMapState(video, source);
    ASSERT_EQ(0, built.build_failed);
    ASSERT_EQ(static_cast<std::size_t>(1), built.count);
}

/* A correction that is on but has nothing to do is no reason to refuse. */
TEST(ReducedReconReceiptSettings, AFrameWithNoPixelToCorrectIsReconstructedReduced)
{
    ScopedPlaybackPathTestState playback_path_state(
        ScopedPlaybackPathTestState::Processed8PrefetchPolicy::Disabled);
    const ScopedMapFolder folder;
    ASSERT_TRUE(folder.entered());

    struct NothingToCorrect
    {
        MapSource source;
        int status;
    };
    const NothingToCorrect kinds[] = {
        { { "camera without a focus pattern", { 1, 0, 0, 0 }, 0, kCameraWithoutFocusPattern, nullptr }, 3 },
        { { "search that finds no bad pixel", { 0, 1, 0, 0 }, 0, kCameraWithoutFocusPattern, nullptr, 0,
            kBlackLevelWithoutBadPixels }, 3 },
        { { "no .bpm file",                   { 0, 3, 0, 0 }, 0, kCameraWithoutFocusPattern, nullptr }, 2 },
    };
    for (const NothingToCorrect & kind : kinds)
    {
        for (const CorrectedRoute & route : kCorrectedRoutes)
        {
            selectRoute(route);
            MlvPipelineFixture fixture;
            openFixtureWithMapSource(fixture, kind.source);
            const RouteRun run = renderParked(fixture, route, 0, false);
            const MapState state = readMapState(fixture.video(), kind.source);
            ASSERT_EQ(kind.status, state.status);
            ASSERT_EQ(0, state.build_failed);
            ASSERT_EQ(static_cast<std::size_t>(0), state.count);
            ASSERT_TRUE(run.parked);
            ASSERT_EQ(0, run.render_failed);
            ASSERT_EQ(route.expected_path, run.path);
        }
    }
}
