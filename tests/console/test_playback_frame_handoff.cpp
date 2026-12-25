#include "../common/minitest.h"
#include "../../platform/qt/PlaybackFrameHandoff.h"
#include <algorithm>
#include "../common/repo_paths.h"
#include <QFile>
#include <memory>
#include <thread>
#include "../../src/mlv_include.h"

namespace {
using playback_frame_handoff::Presenter;
using playback_frame_handoff::Row;
using playback_frame_handoff::Recorder;
constexpr Row held { 17, 51, 51, 48, 1808, 2268, 904, 1134, 2, 4, -1, Presenter::CudaDirect };
}

TEST(PlaybackFrameHandoff, RetainsRequestedAndSelectedInputsAndBothSizes)
{
    Recorder trace;
    trace.begin( true );
    trace.note( held );
    trace.note( { 18, 52, 53, -1, 0, 0, 0, 0, 0, 0, -1, Presenter::None, 3 } );
    ASSERT_EQ( 2u, trace.seen() );
    ASSERT_EQ( std::string("17,51,51,48,1808,2268,904,1134,2,4,-1,1,0;18,52,53,-1,0,0,0,0,0,0,-1,0,3"), trace.batch( 0 ) );
    ASSERT_TRUE( trace.batch( 2 ).empty() );
}

TEST(PlaybackFrameHandoff, DisabledAndLaterSessionsNeverInheritRecords)
{
    Recorder trace;
    trace.note( held );
    ASSERT_EQ( 0u, trace.seen() );
    trace.begin( true );
    trace.note( held );
    trace.begin( false );
    trace.note( held );
    ASSERT_FALSE( trace.enabled() );
    ASSERT_EQ( 0u, trace.size() );
    trace.begin( true );
    ASSERT_TRUE( trace.enabled() );
    ASSERT_EQ( 0u, trace.seen() );
    ASSERT_TRUE( trace.batch( 0 ).empty() );
}

TEST(PlaybackFrameHandoff, BoundedBatchesKeepLargeSerialsAndExposeOverflow)
{
    Recorder trace;
    trace.begin( true );
    Row row = held;
    row.serial = UINT64_MAX;
    trace.note( row );
    for( std::size_t i = 0; i < Recorder::limit; ++i ) trace.note( held );
    ASSERT_EQ( Recorder::limit, trace.size() );
    ASSERT_EQ( Recorder::limit + 1, trace.seen() );
    const auto first = trace.batch( 0 );
    ASSERT_TRUE( first.find( "18446744073709551615," ) == 0 );
    ASSERT_EQ( 7, std::count( first.begin(), first.end(), ';' ) );
    ASSERT_EQ( std::string("17,51,51,48,1808,2268,904,1134,2,4,-1,1,0"), trace.batch( Recorder::limit - 1 ) );
    ASSERT_TRUE( trace.batch( Recorder::limit ).empty() );
}

TEST(PlaybackFrameHandoff, AFailedAttemptDoesNotIdentifyThePresenter)
{
    using playback_frame_handoff::presenter;
    const auto direct = QStringLiteral("direct_device_bayer16");
    const auto fallback = QStringLiteral("gl_r16_bilinear_shader");
    ASSERT_TRUE(presenter(true, true, true, false, direct) == Presenter::CudaDirect);
    ASSERT_TRUE(presenter(true, true, true, false, QStringLiteral("retained_device_bayer16")) == Presenter::CudaRetained);
    ASSERT_TRUE(presenter(true, true, true, false, QStringLiteral("gl_r16_bridge")) == Presenter::CudaBridge);
    ASSERT_TRUE(presenter(true, true, true, false, QStringLiteral("gl_compute_r16_zero_readback")) == Presenter::GlCompute);
    ASSERT_TRUE(presenter(true, true, false, true, fallback) == Presenter::Bilinear);
    ASSERT_TRUE(presenter(true, false, true, false, direct) == Presenter::None);
    ASSERT_TRUE(presenter(false, true, true, false, direct) == Presenter::Unknown);
    ASSERT_TRUE(presenter(true, true, true, true, direct) == Presenter::Unknown);
    ASSERT_TRUE(presenter(true, true, true, false, fallback) == Presenter::Unknown);
    ASSERT_TRUE(presenter(true, true, false, true, direct) == Presenter::Unknown);
    ASSERT_TRUE(presenter(true, true, false, false, direct) == Presenter::Unknown);
    ASSERT_TRUE(presenter(true, true, true, false, QString()) == Presenter::Unknown);
}

TEST(PlaybackFrameHandoff, RendererKeepsTheFinalSelectionAndResetsReusedSlots)
{
    auto source = [](const QString &name) {
        QFile file(repo_file_path(QStringLiteral("platform/qt/") + name));
        ASSERT_TRUE(file.open(QIODevice::ReadOnly | QIODevice::Text));
        return QString::fromUtf8(file.readAll());
    };
    const QString renderer = source(QStringLiteral("RenderFrameThread.cpp"));
    const QString metadata = source(QStringLiteral("RenderFrameThread.h"));
    const int retry = renderer.indexOf(QStringLiteral("goto bad_frame_redraw;"));
    const int select = renderer.indexOf(QStringLiteral("slot.renderInputFrame = static_cast<int64_t>( frameNumber );"));
    ASSERT_TRUE(retry >= 0 && select > retry);
    ASSERT_TRUE(renderer.contains(QStringLiteral("frame->renderInputFrame = slot.renderInputFrame;")));
    ASSERT_TRUE(metadata.contains(QStringLiteral("frameNumber = 0;\n            cpuDebayerObservation = 0;\n            renderInputFrame = -1;\n            requestSerial = 0;")));

    const QString gui = source(QStringLiteral("MainWindow.cpp"));
    const int reserve = gui.indexOf(QStringLiteral("m_playbackHandoffs.begin("));
    const int start = gui.indexOf(QStringLiteral("m_playbackSmokeStartTime = mlv_stage_timing_now();"));
    const int count = gui.indexOf(QStringLiteral("++m_playbackSmokePresentedFrames;"));
    const int note = gui.indexOf(QStringLiteral("m_playbackHandoffs.note("));
    const int stop = gui.indexOf(QStringLiteral("m_playbackSmokeActive = false;\n    m_playbackPresentTrace.end();"));
    const int dump = gui.indexOf(QStringLiteral("playback_smoke.handoff_batch session="));
    ASSERT_TRUE(reserve >= 0 && reserve < start && start < count && count < note && note < stop && stop < dump);
    ASSERT_EQ(1, gui.count(QStringLiteral("m_playbackHandoffs.note(")));
    ASSERT_TRUE(gui.contains(QStringLiteral("readyFrame.requestSerial, displayFrame, readyFrame.frameNumber, readyFrame.renderInputFrame,")));
}

// The console target stubs the pixel kernels. This exercises the actual
// dispatch and recording boundary, without inferring rendered image quality.
TEST(PlaybackFrameHandoff, CpuObservationFollowsOneFullSizeAttemptOnThisThread)
{
    auto video = std::make_unique<mlvObject_t>();
    video->RAWI.xRes = video->RAWI.yRes = 64;
    auto draw = [&](int method, int size, uint64_t source) {
        std::vector<float> scratch(size * size, 0.0f);
        std::vector<uint16_t> out(3 * size * size);
        return get_mlv_raw_frame_debayered_from_processed_raw_u16_dims(
            video.get(), source, size, size, scratch.data(), out.data(),
            method, 0, 1, 0, "synthetic");
    };
    mlvBeginCpuDebayerObservation(video.get(), 7);
    ASSERT_TRUE(draw(1, 64, 7));
    ASSERT_EQ(int(MLV_CPU_AMAZE), mlvEndCpuDebayerObservation());
    ASSERT_EQ(int(MLV_CPU_UNOBSERVED), mlvEndCpuDebayerObservation());
    mlvBeginCpuDebayerObservation(video.get(), 7);
    ASSERT_TRUE(draw(0, 64, 7));
    ASSERT_EQ(int(MLV_CPU_BILINEAR), mlvEndCpuDebayerObservation());
    mlvBeginCpuDebayerObservation(video.get(), 7);
    ASSERT_TRUE(draw(0, 32, 7));
    ASSERT_EQ(int(MLV_CPU_UNOBSERVED), mlvEndCpuDebayerObservation());
    mlvBeginCpuDebayerObservation(video.get(), 7);
    ASSERT_TRUE(draw(1, 64, 8));
    ASSERT_EQ(int(MLV_CPU_AMBIGUOUS), mlvEndCpuDebayerObservation());
    mlvBeginCpuDebayerObservation(video.get(), 7);
    mlvNoteCpuDebayerCacheHit(video.get(), 7);
    ASSERT_TRUE(draw(1, 64, 7));
    ASSERT_EQ(int(MLV_CPU_AMBIGUOUS), mlvEndCpuDebayerObservation());
    mlvBeginCpuDebayerObservation(video.get(), 7);
    mlvNoteCpuDebayerCacheHit(video.get(), 7);
    mlvBeginCpuDebayerObservation(video.get(), 8);
    std::thread worker([&]() { mlvNoteCpuDebayerCacheHit(video.get(), 8); });
    worker.join();
    ASSERT_EQ(int(MLV_CPU_UNOBSERVED), mlvEndCpuDebayerObservation());
    mlvBeginCpuDebayerObservation(video.get(), 8);
    mlvNoteCpuDebayerCacheHit(video.get(), 8);
    ASSERT_EQ(int(MLV_CPU_CACHE), mlvEndCpuDebayerObservation());
}
