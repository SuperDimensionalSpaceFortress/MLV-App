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

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <QString>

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

void openFixtureWithAllSettingsOn(MlvPipelineFixture & fixture)
{
    QString error_message;
    ASSERT_TRUE(fixture.openTinyDualIso(&error_message));
    ASSERT_TRUE(fixture.loadReceipt(QStringLiteral("tests/fixtures/receipts/tiny_dual_iso_hq.marxml"), &error_message));
    fixture.receipt().setFocusPixels(1);
    fixture.receipt().setBadPixels(1);
    fixture.receipt().setVerticalStripes(1);
    fixture.receipt().setPatternNoise(1);
    ASSERT_TRUE(fixture.applyReceipt(&error_message));
    ASSERT_TRUE(llrpHQDualIso(fixture.video()));
}

void selectRoute(const CorrectedRoute & route)
{
    playbackPathTestSetEnv("MLVAPP_ENABLE_DUAL_ISO_X2_FULLRES_FIXES", "1");
    playbackPathTestSetEnv("MLVAPP_ENABLE_DUAL_ISO_X4_FULLRES_FIXES", "1");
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

/* A route may call its source corrected only when the corrections really ran.
 * Here the receipt has a focus pixel map and the thread cannot get its copy of
 * it, so the full-resolution pass ends without that correction: the reduced
 * recon must refuse the frame. With the copy back, the next frame is corrected. */
TEST(ReducedReconReceiptSettings, AFrameWhoseCorrectionWasLeftOutIsNotReconstructedReduced)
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
        openFixtureWithAllSettingsOn(fixture);
        llrawprocObject_t * const shared = fixture.video()->llrawproc;
        pixel_xy * const pixels = static_cast<pixel_xy *>(std::calloc(1, sizeof(pixel_xy)));
        ASSERT_TRUE(pixels != nullptr);
        pixels->x = 64;
        pixels->y = 64;
        pthread_mutex_lock(&fixture.video()->llrawproc_mutex);
        std::free(shared->focus_pixel_map.pixels);
        shared->focus_pixel_map.pixels = pixels;
        shared->focus_pixel_map.count = 1;
        shared->focus_pixel_map.capacity = 1;
        shared->focus_pixel_map_version++;
        shared->fpm_status = 2;
        pthread_mutex_unlock(&fixture.video()->llrawproc_mutex);

        llrpFailPixelMapCopyForTesting(1);
        uncorrected.push_back(renderParked(fixture, route, 0, false));
        llrpFailPixelMapCopyForTesting(0);
        corrected.push_back(renderParked(fixture, route, 1, false));
    }

    for (std::size_t i = 0; i < uncorrected.size(); ++i)
    {
        ASSERT_TRUE(uncorrected[i].parked);
        ASSERT_EQ(0, uncorrected[i].render_failed);
        ASSERT_EQ(0, uncorrected[i].path);
        assertAllSettingsOn(uncorrected[i].during);
        ASSERT_TRUE(corrected[i].parked);
        ASSERT_EQ(0, corrected[i].render_failed);
        ASSERT_EQ(kCorrectedRoutes[i].expected_path, corrected[i].path);
    }
}
