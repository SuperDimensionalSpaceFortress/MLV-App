#include "../common/minitest.h"
#include "../../platform/qt/PlaybackFrameHandoff.h"
#include <algorithm>
#include "../common/repo_paths.h"
#include <QFile>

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
    trace.note( { 18, 52, 53, -1, 0, 0, 0, 0, 0, 0, -1, Presenter::None } );
    ASSERT_EQ( 2u, trace.seen() );
    ASSERT_EQ( std::string("17,51,51,48,1808,2268,904,1134,2,4,-1,1;18,52,53,-1,0,0,0,0,0,0,-1,0"), trace.batch( 0 ) );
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
    ASSERT_EQ( std::string("17,51,51,48,1808,2268,904,1134,2,4,-1,1"), trace.batch( Recorder::limit - 1 ) );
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
    ASSERT_TRUE(metadata.contains(QStringLiteral("frameNumber = 0;\n            renderInputFrame = -1;\n            requestSerial = 0;")));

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
