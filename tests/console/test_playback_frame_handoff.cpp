#include "../common/minitest.h"
#include "../../platform/qt/PlaybackAvSyncPolicy.h"
#include "../../platform/qt/PlaybackFrameHandoff.h"
#include "../../platform/qt/BadFramePlaybackPolicy.h"
#include <algorithm>
#include <array>
#include <cstdio>
#include "../common/repo_paths.h"
#include <QFile>
#include <QJsonObject>
#include <QRegularExpression>
#include <memory>
#include <thread>
#include <utility>
#include <vector>
#include "../../src/mlv_include.h"

namespace {
using playback_frame_handoff::Presenter;
using playback_frame_handoff::Row;
using playback_frame_handoff::Recorder;
constexpr Row held { 17, 51, 51, 48, 1808, 2268, 904, 1134, 2, 4, -1, Presenter::CudaDirect };
// The app sets it once at its start. It is off by default.
struct ObservationOn
{
    ObservationOn() { mlvSetCpuDebayerObservation( 1 ); }
    ~ObservationOn() { mlvSetCpuDebayerObservation( 0 ); }
};
}

TEST(PlaybackFrameHandoff, RetainsRequestedAndSelectedInputsAndBothSizes)
{
    Recorder trace;
    trace.begin( true );
    trace.note( held );
    trace.note( { 18, 52, 53, -1, 0, 0, 0, 0, 0, 0, -1, Presenter::None, 3, 1234567890123, true, true } );
    ASSERT_EQ( 2u, trace.seen() );
    ASSERT_EQ( std::string("17,51,51,48,1808,2268,904,1134,2,4,-1,1,0,0,0,0;18,52,53,-1,0,0,0,0,0,0,-1,0,3,1234567890123,1,1"), trace.batch( 0 ) );
    ASSERT_TRUE( trace.batch( 2 ).empty() );
    // One value for each column that the header line names.
    const std::string columns = Recorder::columns(), first = trace.batch( 1 );
    ASSERT_EQ( std::count( columns.begin(), columns.end(), ',' ), std::count( first.begin(), first.end(), ',' ) );
}

// The stage clock counts seconds since the machine started. Up to 30 days a time keeps its microsecond.
TEST(PlaybackFrameHandoff, AStageTimeIsRoundedToItsNearestMicrosecond)
{
    using playback_frame_handoff::microseconds;
    ASSERT_TRUE( microseconds( 0.0 ) == 0 );
    for( std::int64_t us = 1; us < 2592000000000; us = us * 3 + 1 )
    {
        ASSERT_TRUE( microseconds( double( us ) / 1e6 ) == us );
        ASSERT_TRUE( microseconds( ( double( us ) + 0.4 ) / 1e6 ) == us );
        ASSERT_TRUE( microseconds( ( double( us ) - 0.4 ) / 1e6 ) == us );
    }
}

// Review finding A1 of 51d54655. The app hands over the return of the swap when it has one at or before the presenter's return
// (playback_av_sync::presentHandOffStageTime), and the row must say which of the two its time is.
TEST(PlaybackFrameHandoff, ATimeIsNamedAfterTheMomentTheAppTook)
{
    using playback_frame_handoff::isSwapReturn;
    const double presenter = 100.0;
    for( const double swap : { 0.0, 99.5, 99.9999999, 100.0, 100.0000001, 140.0 } )
    {
        const double taken = playback_av_sync::presentHandOffStageTime( presenter, swap );
        ASSERT_EQ( swap > 0.0 && swap <= presenter, isSwapReturn( taken, swap ) );
    }
    ASSERT_FALSE( isSwapReturn( 0.0, 0.0 ) );
}

// The order of the calls is MainWindow's: hold, tick, drop, then the frame's normal row, which a closed session refuses.
TEST(PlaybackFrameHandoff, AFrameWhoseOwnTickStopsPlayGetsExactlyOneRow)
{
    struct Frame { std::uint64_t serial; };
    struct Context { int request; };
    for( const bool stops : { false, true } )
    {
        playback_frame_handoff::Unrecorded<Frame, Context> unrecorded;
        std::vector<std::uint64_t> rows, closedWith;
        bool active = true;
        const auto write = [&]( std::uint64_t display, const Frame &frame, const Context &context ) {
            if( !active ) return;
            rows.push_back( display );
            rows.push_back( frame.serial );
            rows.push_back( std::uint64_t( context.request ) );
        };
        const auto stop = [&]() {
            unrecorded.writeTo( write );
            closedWith = rows;
            active = false;
        };
        {
            const Frame frame { 17 };
            const Context context { 51 };
            unrecorded.hold( 50, frame, context );
            if( stops ) stop();
            unrecorded.drop();
            write( 50, frame, context );
        }
        ASSERT_TRUE( rows == ( std::vector<std::uint64_t>{ 50, 17, 51 } ) );
        // A stop outside a tick finds no frame: this one is gone and has its row.
        stop();
        ASSERT_TRUE( rows == ( std::vector<std::uint64_t>{ 50, 17, 51 } ) );
        ASSERT_TRUE( closedWith == rows );
    }
}

TEST(PlaybackFrameHandoff, AHeldFrameIsWrittenOnceAndNeverAfterItIsLetGo)
{
    playback_frame_handoff::Unrecorded<int, int> unrecorded;
    int calls = 0;
    const auto count = [&]( std::uint64_t, const int &, const int & ) { ++calls; };
    const int frame = 1, context = 2;
    unrecorded.writeTo( count );
    ASSERT_EQ( 0, calls );
    unrecorded.hold( 5, frame, context );
    unrecorded.drop();
    unrecorded.writeTo( count );
    ASSERT_EQ( 0, calls );
    // It is let go before the write runs, so a stop inside the write finds nothing.
    unrecorded.hold( 5, frame, context );
    unrecorded.writeTo( [&]( std::uint64_t display, const int &f, const int &c ) {
        ASSERT_TRUE( display == 5 && &f == &frame && &c == &context );
        ++calls;
        unrecorded.writeTo( count );
    } );
    unrecorded.writeTo( count );
    ASSERT_EQ( 1, calls );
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

TEST(PlaybackFrameHandoff, TheFirstStopOfASessionCountsAndAnOpenPlayEndsWhenItsSessionCloses)
{
    Recorder trace;
    trace.noteStop( 5.0 );
    ASSERT_TRUE( trace.stopMs( 9.0 ) == 9.0 );
    trace.begin( true );
    ASSERT_TRUE( trace.stopMs( 261.0 ) == 261.0 );
    trace.noteStop( 161.0 );
    trace.noteStop( 200.0 );
    ASSERT_TRUE( trace.stopMs( 261.0 ) == 161.0 );
    trace.begin( true );
    ASSERT_TRUE( trace.stopMs( 300.0 ) == 300.0 );
}

TEST(PlaybackFrameHandoff, ACutInThatMovedStaysMovedUntilTheNextSession)
{
    Recorder trace;
    trace.noteCutInMoved();
    ASSERT_FALSE( trace.cutInMoved() );
    trace.begin( true );
    ASSERT_FALSE( trace.cutInMoved() );
    trace.noteCutInMoved();
    trace.noteCutInMoved();   // moved back
    ASSERT_TRUE( trace.cutInMoved() );
    trace.begin( false );
    trace.noteCutInMoved();
    ASSERT_FALSE( trace.cutInMoved() );
    trace.begin( true );
    ASSERT_FALSE( trace.cutInMoved() );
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
    ASSERT_EQ( std::string("17,51,51,48,1808,2268,904,1134,2,4,-1,1,0,0,0,0"), trace.batch( Recorder::limit - 1 ) );
    ASSERT_TRUE( trace.batch( Recorder::limit ).empty() );
}

TEST(PlaybackFrameHandoff, AFailedAttemptDoesNotIdentifyThePresenter)
{
    auto presenter = [](bool active, bool noReadback, bool amaze, bool bilinear, const QString &mode) {
        return playback_frame_handoff::presenter(false, active, noReadback, amaze, bilinear, mode);
    };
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

// The separate GPU AMaZE texture route sets none of the recon route's flags.
TEST(PlaybackFrameHandoff, TheSeparateAmazeTexturePresenterHasItsOwnCodeAndSize)
{
    using playback_frame_handoff::presenter;
    const auto direct = QStringLiteral("direct_device_bayer16");
    ASSERT_EQ(7, int(Presenter::AmazeTexture));
    ASSERT_TRUE(presenter(true, false, false, false, false, QString()) == Presenter::AmazeTexture);
    ASSERT_TRUE(presenter(true, true, true, true, false, direct) == Presenter::Unknown);
    ASSERT_TRUE(presenter(true, false, false, false, true, QString()) == Presenter::Unknown);
    ASSERT_TRUE(presenter(false, false, false, false, false, QString()) == Presenter::None);
    QFile file(repo_file_path(QStringLiteral("platform/qt/MainWindow.cpp")));
    ASSERT_TRUE(file.open(QIODevice::ReadOnly | QIODevice::Text));
    const QString gui = QString::fromUtf8(file.readAll());
    const int at = gui.indexOf(QStringLiteral("m_playbackHandoffs.note("));
    ASSERT_TRUE(at >= 0);
    const QString note = gui.mid(at, gui.indexOf(QStringLiteral("} );"), at) - at).simplified();
    ASSERT_TRUE(note.contains(QStringLiteral("presenter( gpuAmazeTexturePresentActive, gpuPlaybackReconTexturePresentActive,")));
    ASSERT_TRUE(note.contains(QStringLiteral(
        "gpuAmazeTexturePresentActive ? readyFrame.gpuAmazeTextureWidth : readyFrame.gpuPlaybackReconTextureWidth, "
        "gpuAmazeTexturePresentActive ? readyFrame.gpuAmazeTextureHeight : readyFrame.gpuPlaybackReconTextureHeight,")));
}

TEST(PlaybackFrameHandoff, OnlyTheExactOnValuesAskForTheRecord)
{
    const char *name = "MLVAPP_PLAYBACK_FRAME_HANDOFFS";
    const bool was = qEnvironmentVariableIsSet(name);
    const QByteArray before = qgetenv(name);
    const auto with = [&](const char *value) {
        qputenv(name, value);
        return playback_frame_handoff::switchedOn();
    };
    for (const char *on : { "1", "true", "on", "yes", " TRUE " }) ASSERT_TRUE(with(on));
    for (const char *off : { "1garbage", "2", "0", "false", "off", "no", "", " " }) ASSERT_FALSE(with(off));
    // The app reads it once: a value that changes later cannot turn on only a part of the record.
    qunsetenv(name);
    ASSERT_FALSE(playback_frame_handoff::switchedOn());
    const bool first = playback_frame_handoff::requested();
    ASSERT_TRUE(with(first ? "0" : "1") != first);
    ASSERT_TRUE(playback_frame_handoff::requested() == first);
    if (was) qputenv(name, before);
    else qunsetenv(name);
}

// Review finding 1 of r14 (O-01). What a thread's observation holds shows whether a call touched it: an attempt is left open on this
// thread with a cache hit in it, then the switch goes off and every entry runs. Each one that writes would change or close it.
TEST(PlaybackFrameHandoff, WithTheSwitchOffNoCallTouchesTheObservation)
{
    const char *name = "MLVAPP_PLAYBACK_FRAME_HANDOFFS";
    const bool was = qEnvironmentVariableIsSet(name);
    const QByteArray before = qgetenv(name);
    auto video = std::make_unique<mlvObject_t>();
    video->RAWI.xRes = video->RAWI.yRes = 64;
    std::vector<float> scratch(64 * 64, 0.0f);
    std::vector<uint16_t> out(3 * 64 * 64);
    const auto everyEntry = [&]() {
        mlvBeginCpuDebayerObservation(video.get(), 9);
        ASSERT_TRUE(get_mlv_raw_frame_debayered_from_processed_raw_u16_dims(
            video.get(), 9, 64, 64, scratch.data(), out.data(), 1, 0, 1, 0, "synthetic"));
        mlvNoteCpuBilinearKernel(64, 64);
        mlvNoteCpuDebayerCacheHit(video.get(), 9);
        return mlvEndCpuDebayerObservation();
    };
    for (const char *value : { static_cast<const char *>(nullptr), "off", "1garbage" })
    {
        if (value) qputenv(name, value);
        else qunsetenv(name);
        mlvSetCpuDebayerObservation(1);
        mlvBeginCpuDebayerObservation(video.get(), 7);
        mlvNoteCpuDebayerCacheHit(video.get(), 7);
        mlvSetCpuDebayerObservation(playback_frame_handoff::switchedOn());
        ASSERT_EQ(int(MLV_CPU_UNOBSERVED), everyEntry());
        mlvSetCpuDebayerObservation(1);
        ASSERT_EQ(int(MLV_CPU_CACHE), mlvEndCpuDebayerObservation());
    }
    // With it on the same calls are one attempt with three notes, which no single name describes.
    qputenv(name, "1");
    mlvSetCpuDebayerObservation(playback_frame_handoff::switchedOn());
    ASSERT_EQ(int(MLV_CPU_AMBIGUOUS), everyEntry());
    mlvSetCpuDebayerObservation(0);
    if (was) qputenv(name, before);
    else qunsetenv(name);
}

// A read leaves no trace, so the source is read for it: each function that names the state asks the switch in its first line, and
// no other file can name it. The app sets the switch before it makes the render thread.
TEST(PlaybackFrameHandoff, EveryFunctionThatNamesTheObservationAsksTheSwitchFirst)
{
    auto source = [](const QString &name) {
        QFile file(repo_file_path(name));
        ASSERT_TRUE(file.open(QIODevice::ReadOnly | QIODevice::Text));
        return QString::fromUtf8(file.readAll());
    };
    const QString cache = source(QStringLiteral("src/mlv/frame_caching.c"));
    const QString state = QStringLiteral("g_cpu_observation.");
    const QString guard = QStringLiteral("\n{\n    if (!g_cpu_observation_on) return");
    int functions = 0;
    for (int at = cache.indexOf(state); at >= 0; ++functions)
    {
        const int body = cache.lastIndexOf(QStringLiteral("\n{\n"), at);
        ASSERT_TRUE(body >= 0);
        ASSERT_EQ(guard.toStdString(), cache.mid(body, guard.size()).toStdString());
        at = cache.indexOf(state, cache.indexOf(QStringLiteral("\n}\n"), at));
    }
    ASSERT_EQ(4, functions);
    ASSERT_EQ(1, cache.count(QStringLiteral("g_cpu_observation;")));
    ASSERT_TRUE(cache.contains(QStringLiteral("\nstatic int g_cpu_observation_on = 0;\n")));
    ASSERT_EQ(1, cache.count(QStringLiteral("g_cpu_observation_on = on")));

    const QString gui = source(QStringLiteral("platform/qt/MainWindow.cpp"));
    // The record needs the frame telemetry as well as its own switch. Without either there is nothing to observe for.
    const int set = gui.indexOf(QStringLiteral(
        "mlvSetCpuDebayerObservation( playbackSmokeFrameTelemetryEnabled() && playback_frame_handoff::requested() );"));
    ASSERT_TRUE(gui.contains(QStringLiteral("m_playbackSmokeFrameTelemetry = playbackSmokeFrameTelemetryEnabled();")));
    const int thread = gui.indexOf(QStringLiteral("m_pRenderThread = new RenderFrameThread();"));
    ASSERT_TRUE(set >= 0 && set < thread);
    ASSERT_EQ(1, gui.count(QStringLiteral("mlvSetCpuDebayerObservation(")));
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
    const int start = gui.indexOf(QStringLiteral("m_playbackSmokeStartSample = mlv_stage_timing_sample();"));
    const int count = gui.indexOf(QStringLiteral("++m_playbackSmokePresentedFrames;"));
    const int note = gui.indexOf(QStringLiteral("m_playbackHandoffs.note("));
    const int stop = gui.indexOf(QStringLiteral("m_playbackSmokeActive = false;\n    m_playbackPresentTrace.end();"));
    const int dump = gui.indexOf(QStringLiteral("playback_smoke.handoff_batch session="));
    ASSERT_TRUE(reserve >= 0 && reserve < start && start < count && count < note && note < stop && stop < dump);
    ASSERT_EQ(1, gui.count(QStringLiteral("m_playbackHandoffs.note(")));
    ASSERT_TRUE(gui.contains(QStringLiteral("readyFrame.requestSerial, displayFrame, readyFrame.frameNumber, readyFrame.renderInputFrame,")));
}

// r25: a failed picture is recorded as one. The engine's status belongs to the thread and to its last render, so it is read directly
// after each render call whose picture can be published, and only with the switch on. The renderer is not linked here, so its source
// is read: a render call that is added without a read changes the list below.
TEST(PlaybackFrameHandoff, EveryPublishedPictureBringsItsOwnRenderStatusToItsRow)
{
    auto source = [](const QString &name) {
        QFile file(repo_file_path(QStringLiteral("platform/qt/") + name));
        ASSERT_TRUE(file.open(QIODevice::ReadOnly | QIODevice::Text));
        return QString::fromUtf8(file.readAll());
    };
    const QString renderer = source(QStringLiteral("RenderFrameThread.cpp"));
    const int label = renderer.indexOf(QStringLiteral("\nbad_frame_redraw:\n"));
    const int close = renderer.indexOf(QStringLiteral("mlvEndCpuDebayerObservation()"));
    ASSERT_TRUE(label >= 0 && label < close);
    QString attempt = renderer.mid(label, close - label);
    attempt.remove(QRegularExpression(QStringLiteral("/\\*.*?\\*/|//[^\\n]*"), QRegularExpression::DotMatchesEverythingOption));
    attempt = attempt.simplified();

    const QString now = QStringLiteral("renderFailed = renderFailedNow();");
    // An entry with an empty read returns whether it made a picture. A refusal goes on to a call that has the status.
    const std::vector<std::pair<QString, QString>> expected = {
        { QStringLiteral("getMlvProcessedFrame16Scaled"), now },
        { QStringLiteral("getMlvRawFrameFloat"), QStringLiteral("const bool rawFloatFailed = renderFailedNow();") },
        { QStringLiteral("getMlvRawFrameFloat"), now },
        { QStringLiteral("renderDebayered16FromSlot"),
          QStringLiteral("if( phase3ReconReuseOutcome != Debayered16ReconRefusal::None ) renderFailed = renderFailedNow();") },
        { QStringLiteral("getMlvProcessedFrame8ScaledFromReducedReconnedRaw16"), QString() },
        { QStringLiteral("getMlvProcessedFrame8ScaledFromReconnedRaw16"), QString() },
        { QStringLiteral("getMlvProcessedFrame8ScaledFromRaw16"), QString() },
        { QStringLiteral("getMlvProcessedFrame8Scaled"), now } };
    size_t found = 0;
    auto calls = QRegularExpression(QStringLiteral("\\b(getMlvProcessedFrame\\w*|getMlvRawFrame\\w*|renderDebayered16FromSlot)\\("))
                     .globalMatch(attempt);
    while (calls.hasNext())
    {
        const auto call = calls.next();
        ASSERT_TRUE(found < expected.size());
        ASSERT_EQ(expected[found].first.toStdString(), call.captured(1).toStdString());
        const QString after = attempt.mid(attempt.indexOf(QLatin1Char(';'), call.capturedEnd()) + 1).trimmed();
        ASSERT_TRUE(after.startsWith(expected[found].second));
        ++found;
    }
    ASSERT_EQ(expected.size(), found);
    // Each attempt starts clean and asks only for the record. The raw floats count when the GPU made the picture out of them. The
    // no-readback texture is made without a render here and has the status of the decode it was made from.
    ASSERT_EQ(1, attempt.count(QStringLiteral("bool renderFailed = false;")));
    ASSERT_EQ(1, attempt.count(QStringLiteral(
        "const auto renderFailedNow = []() { return playback_frame_handoff::requested() && mlvLastFrameRenderFailed() != 0; };")));
    ASSERT_EQ(1, renderer.count(QStringLiteral("mlvLastFrameRenderFailed(")));
    ASSERT_EQ(1, attempt.count(QStringLiteral("if ( usedGpuAmazeDebayer ) { renderFailed = rawFloatFailed;")));
    ASSERT_EQ(1, attempt.count(QStringLiteral(
        "const bool textureDecodeFailed = playback_frame_handoff::requested() && !reconProvenance.acquisitionSucceeded "
        "&& !mlvFrameIsKnownBad( m_pMlvObject, frameNumber );")));
    ASSERT_EQ(1, attempt.count(QStringLiteral("if( skipCpuDebayerForGpuTextureNoReadback ) { renderFailed = textureDecodeFailed;")));
    // Both travel with the frame from the slot to the ready frame. A reused slot starts clean. The window puts the status of the
    // picture it shows into renderFailed (TheWindowMarksEachPictureWithTheStatusOfItsInput), and the row takes that one alone.
    const QString metadata = source(QStringLiteral("RenderFrameThread.h"));
    const QString reset = metadata.mid(metadata.indexOf(QStringLiteral("void resetMetadata( void )")));
    for (const QString &name : { QStringLiteral("renderFailed"), QStringLiteral("textureDecodeFailed") })
    {
        ASSERT_TRUE(attempt.contains(QStringLiteral("slot.%1 = %1;").arg(name)));
        ASSERT_TRUE(renderer.contains(QStringLiteral("frame->%1 = slot.%1;").arg(name)));
        ASSERT_EQ(2, metadata.count(QStringLiteral("bool %1 = false;").arg(name)));
        ASSERT_TRUE(reset.contains(QStringLiteral(" %1 = false;").arg(name)));
    }
    const QString gui = source(QStringLiteral("MainWindow.cpp"));
    const QString note = gui.mid(gui.indexOf(QStringLiteral("m_playbackHandoffs.note("))).simplified();
    ASSERT_TRUE(note.left(note.indexOf(QStringLiteral("} );"))).contains(QStringLiteral(
        "m_lastPresentTailTiming.swap_return_stage_time ), readyFrame.renderFailed ")));
}

// r26: two routes leave the debayer to the window and the frame's RGB buffer unwritten. When no GPU route made a picture there, the
// window shows that buffer, as RGB16 or as RGB8. r30 (sol r29): the status is that of the input shown. The worker's Bayer has its
// own, and a render whose picture was not shown says nothing about it. Each case is one frame, written through the recorder.
TEST(PlaybackFrameHandoff, EachRouteHasTheStatusOfTheInputItShows)
{
    struct Case { const char *name; bool renderFailed, decodeFailed, leftToTheWindow, floatsShown, gpuShown; const char *mark; };
    const std::vector<Case> cases = {
        { "raw floats good, texture or offscreen render shown", false, false, true, true, true, "0" },
        { "raw floats failed, texture or offscreen render shown", true, false, true, true, true, "1" },
        { "raw floats good beside a failed worker decode", false, true, true, true, true, "0" },
        { "raw floats good, no GPU route shows", false, false, true, false, false, "1" },
        { "raw floats failed, no GPU route shows", true, false, true, false, false, "1" },
        { "raw floats failed, the worker's Bayer shown", true, false, true, false, true, "0" },
        { "recon texture the only picture, decode good", false, false, true, false, true, "0" },
        { "recon texture the only picture, decode failed", true, true, true, false, true, "1" },
        { "recon texture the only picture, no GPU route shows", false, false, true, false, false, "1" },
        { "Bayer readback good after a failed CPU render", true, false, false, false, true, "0" },
        { "Bayer readback of a failed decode after a good CPU render", false, true, false, false, true, "1" },
        { "Bayer readback good after a good CPU render", false, false, false, false, true, "0" },
        { "CPU render good, RGB buffer shown", false, false, false, false, false, "0" },
        { "CPU render good after a failed worker decode", false, true, false, false, false, "0" },
        { "CPU render failed, RGB buffer shown", true, false, false, false, false, "1" } };
    for( const bool on : { true, false } )
    {
        Recorder trace;
        trace.begin( on );
        for( const Case &c : cases )
        {
            Row row = held;
            row.renderFailed = playback_frame_handoff::pictureFailed(
                playback_frame_handoff::shownInput( c.floatsShown, c.gpuShown ), c.renderFailed, c.decodeFailed, c.leftToTheWindow );
            if( on && ( row.renderFailed ? "1" : "0" ) != std::string( c.mark ) ) std::fprintf( stderr, "wrong status: %s\n", c.name );
            trace.note( row );
        }
        ASSERT_EQ( on ? cases.size() : size_t( 0 ), trace.size() );
        if( !on ) continue;
        std::string marks, expected;
        for( std::size_t first = 0; first < trace.size(); first += Recorder::batchSize )
            for( const QString &row : QString::fromStdString( trace.batch( first ) ).split( QLatin1Char(';') ) )
                marks += row.section( QLatin1Char(','), -1 ).toStdString();
        for( const Case &c : cases ) expected += c.mark;
        ASSERT_EQ( expected, marks );
    }
}

// The window is not linked here, so its source is read: the decision stands after the last GPU route and before every use of the RGB
// buffer (RGB16 shader, prepared image, RGB8 fallback), changes this frame's own copy, and is asked only while rows are written.
// The two raw-float hand-offs stand before the line that notes them, and the five of the worker's Bayer between it and the mark.
TEST(PlaybackFrameHandoff, TheWindowMarksEachPictureWithTheStatusOfItsInput)
{
    auto source = [](const QString &name) {
        QFile file(repo_file_path(QStringLiteral("platform/qt/") + name));
        ASSERT_TRUE(file.open(QIODevice::ReadOnly | QIODevice::Text));
        return QString::fromUtf8(file.readAll()).remove(QRegularExpression(QStringLiteral("//[^\\n]*"))).simplified();
    };
    const QString gui = source(QStringLiteral("MainWindow.cpp"));
    const int begin = gui.indexOf(QStringLiteral("void MainWindow::presentPlaybackPreparedFrame( const PlaybackPrepResult &result ) {"));
    const int end = gui.indexOf(QStringLiteral(" finishPresentedFrame( display_frame, readyFrame,"), begin);
    ASSERT_TRUE(begin >= 0 && end > begin);
    const QString present = gui.mid(begin, end - begin);
    const QString mark = QStringLiteral(
        "if( m_playbackHandoffs.enabled() ) readyFrame.renderFailed = playback_frame_handoff::pictureFailed( "
        "playback_frame_handoff::shownInput( rawFloatsShown, framePresentedByViewport ), readyFrame.renderFailed, "
        "readyFrame.textureDecodeFailed, readyFrame.gpuAmazeTexturePresentCandidate || cpuAmazeSkippedForGpuTextureNoReadback );");
    ASSERT_EQ(1, present.count(mark));
    const QString floats = QStringLiteral("const bool rawFloatsShown = framePresentedByViewport;");
    ASSERT_EQ(1, present.count(floats));
    const QString handOff = QStringLiteral("framePresentedByViewport = notePresentHandOff(");
    const QString beforeFloats = present.left(present.indexOf(floats));
    ASSERT_EQ(2, beforeFloats.count(handOff));
    ASSERT_TRUE(beforeFloats.contains(QStringLiteral("presentAmazePostWbTexture(")));
    ASSERT_TRUE(beforeFloats.contains(QStringLiteral("fallbackRgb16.data(),")));
    ASSERT_FALSE(beforeFloats.contains(QStringLiteral("presentGpuPlaybackRecon")));
    const QString workerRoutes = present.mid(beforeFloats.size(), present.indexOf(mark) - beforeFloats.size());
    ASSERT_EQ(5, workerRoutes.count(handOff));
    ASSERT_FALSE(workerRoutes.contains(QStringLiteral("gpuAmazeTextureRawFrame")));
    ASSERT_FALSE(workerRoutes.contains(QStringLiteral("rgb16DisplaySource,")));
    ASSERT_EQ(1, gui.count(QStringLiteral("pictureFailed(")));
    ASSERT_EQ(1, present.count(QStringLiteral("RenderFrameThread::ReadyFrame readyFrame = task.readyFrame;")));
    const int at = present.indexOf(mark);
    for (const QString &route : { QStringLiteral("presentAmazePostWbTexture"), QStringLiteral("presentGpuPlaybackReconAmazePostWbTexture"),
                                  QStringLiteral("presentGpuPlaybackReconTexture("), QStringLiteral("gpuAmazeDebayerApplyGpuOffscreenPostWb("),
                                  QStringLiteral("GpuDisplayViewport::presentBayer16(") })
    {
        ASSERT_TRUE(present.contains(route));
        ASSERT_TRUE(present.lastIndexOf(route) < at);
    }
    for (const QString &use : { QStringLiteral("m_pGraphicsItem, rgb16DisplaySource,"), QStringLiteral("displayImage = result.preparedOwnedImage;"),
                                QStringLiteral("convert_rgb16_to_rgb8( rgb16DisplaySource,"), QStringLiteral("GpuDisplayViewport::presentImage(") })
        ASSERT_TRUE(present.indexOf(use) > at);
    // The renderer leaves the buffer unwritten in two places, and each says so in what the window asks.
    const QString renderer = source(QStringLiteral("RenderFrameThread.cpp"));
    ASSERT_EQ(1, renderer.count(QStringLiteral("slot.gpuAmazeTexturePresentCandidate = true;")));
    ASSERT_EQ(1, renderer.count(QStringLiteral("QStringLiteral(\"render_thread_cpu_amaze_debayer_skipped_for_gpu_tex_nr\"), true );")));
}

namespace {
struct TextureState { bool valid = false; int width = 0, height = 0; };
// The fields of RenderFrameThread's slot that name a texture, with the slot's own names.
struct TextureSlot
{
    bool usedGpuBilinearDebayer = false, usedGpuAmazeDebayer = false;
    QString gpuBilinearFallbackReason, gpuBilinearRendererDescription, gpuAmazeFallbackReason, gpuAmazeRendererDescription;
    bool gpuAmazeTexturePresentCandidate = false;
    std::vector<float> gpuAmazeTextureRawFrame;
    int gpuAmazeTextureWidth = 0, gpuAmazeTextureHeight = 0, gpuAmazeTextureBlackLevel = 0;
    std::array<double, 3> gpuAmazeTextureWbMultipliers{{1.0, 1.0, 1.0}};
    bool gpuPlaybackReconTexturePresentCandidate = false, gpuPlaybackReconTextureNoReadbackCandidate = false;
    std::vector<uint16_t> gpuPlaybackReconTextureInputBayerFrame, gpuPlaybackReconTextureBayerFrame;
    bool gpuPlaybackReconTextureInputBorrowedFromRawImage16 = false;
    TextureState gpuPlaybackReconTextureState;
    int gpuPlaybackReconTextureWidth = 0, gpuPlaybackReconTextureHeight = 0, gpuPlaybackReconTextureBlackLevel = 0;
    std::array<double, 3> gpuPlaybackReconTextureWbMultipliers{{1.0, 1.0, 1.0}};
    std::uint64_t gpuPlaybackReconTextureRetainedDeviceToken = 0;
    int gpuPlaybackReconAmazeOffloadSlot = -1;
    QJsonObject stageTimingTelemetry;
};
const QString skipKey = QStringLiteral("render_thread_cpu_amaze_debayer_skipped_for_gpu_tex_nr");

// An attempt that leaves the picture to the window: the raw floats of a frame, or the worker's Bayer as the only picture.
void leaveFloats( TextureSlot &slot )
{
    slot.gpuAmazeTexturePresentCandidate = slot.usedGpuAmazeDebayer = true;
    slot.gpuAmazeTextureRawFrame = { 1.0f, 2.0f };
    slot.gpuAmazeTextureWidth = 2;
    slot.gpuAmazeTextureHeight = 1;
    slot.stageTimingTelemetry.insert( QStringLiteral("gpu_amaze_texture_present_candidate"), true );
}
void leaveBayer( TextureSlot &slot )
{
    slot.gpuPlaybackReconTexturePresentCandidate = slot.gpuPlaybackReconTextureNoReadbackCandidate = slot.usedGpuAmazeDebayer = true;
    slot.gpuPlaybackReconTextureInputBayerFrame = slot.gpuPlaybackReconTextureBayerFrame = { 3, 4 };
    slot.gpuPlaybackReconTextureState = { true, 2, 1 };
    slot.gpuPlaybackReconTextureRetainedDeviceToken = 9;
    slot.gpuPlaybackReconAmazeOffloadSlot = 1;
    slot.stageTimingTelemetry.insert( skipKey, true );
}
// The window's own choice over such a slot: the raw floats, then the worker's Bayer, then the RGB buffer.
bool failedPictureOf( const TextureSlot &slot, bool renderFailed, bool decodeFailed, bool gpuDraws )
{
    const bool floats = gpuDraws && slot.gpuAmazeTexturePresentCandidate;
    const bool bayer = gpuDraws && ( slot.gpuPlaybackReconTexturePresentCandidate || slot.gpuPlaybackReconTextureNoReadbackCandidate );
    return playback_frame_handoff::pictureFailed(
        playback_frame_handoff::shownInput( floats, floats || bayer ), renderFailed, decodeFailed,
        slot.gpuAmazeTexturePresentCandidate || slot.stageTimingTelemetry.value( skipKey ).toBool() );
}
}

// r30 (sol r29). A render that finds its source newly bad is repeated in the same slot with another source. The first attempt had left
// a texture there. The second one's picture must be shown, with its own status, and what the slot still has to release must stay.
TEST(PlaybackFrameHandoff, ASecondAttemptInASlotTakesNoTextureOfTheFirst)
{
    for( const auto leave : { leaveFloats, leaveBayer } )
        for( const bool gpuDraws : { false, true } )
        {
            TextureSlot slot;
            leave( slot );
            slot.stageTimingTelemetry.insert( QStringLiteral("render_thread_worker_threads"), 8 );
            const std::uint64_t token = slot.gpuPlaybackReconTextureRetainedDeviceToken;
            const int offload = slot.gpuPlaybackReconAmazeOffloadSlot;
            BadFramePlaybackPolicy::dropTextureOfOtherSource( slot );
            // The second attempt writes the RGB buffer on the CPU, well or badly. The worker's decode of the first source had failed.
            ASSERT_FALSE( failedPictureOf( slot, false, true, gpuDraws ) );
            ASSERT_TRUE( failedPictureOf( slot, true, true, gpuDraws ) );
            ASSERT_FALSE( slot.usedGpuAmazeDebayer );
            ASSERT_TRUE( slot.gpuAmazeTextureRawFrame.empty() && slot.gpuPlaybackReconTextureInputBayerFrame.empty()
                         && slot.gpuPlaybackReconTextureBayerFrame.empty() && !slot.gpuPlaybackReconTextureState.valid );
            ASSERT_TRUE( slot.gpuPlaybackReconTextureRetainedDeviceToken == token );
            ASSERT_EQ( offload, slot.gpuPlaybackReconAmazeOffloadSlot );
            ASSERT_EQ( 8, slot.stageTimingTelemetry.value( QStringLiteral("render_thread_worker_threads") ).toInt() );
            // A texture of its own counts again: good when a GPU route draws it, else the unwritten RGB buffer is shown.
            leaveFloats( slot );
            ASSERT_EQ( !gpuDraws, failedPictureOf( slot, false, true, gpuDraws ) );
        }
}

// The renderer is not linked here, so its source is read. The slot's own reset lists its texture fields: each one is dropped, or is
// one of the seven that the slot still has to release. A telemetry key that an attempt sets to a fixed true is dropped too.
TEST(PlaybackFrameHandoff, TheRendererDropsTheWholeTextureWhereTheSourceChanges)
{
    auto source = [](const QString &name) {
        QFile file(repo_file_path(QStringLiteral("platform/qt/") + name));
        ASSERT_TRUE(file.open(QIODevice::ReadOnly | QIODevice::Text));
        return QString::fromUtf8(file.readAll()).remove(QRegularExpression(
            QStringLiteral("/\\*.*?\\*/|//[^\\n]*"), QRegularExpression::DotMatchesEverythingOption)).simplified();
    };
    const QString renderer = source(QStringLiteral("RenderFrameThread.cpp"));
    const QString drop = QStringLiteral("BadFramePlaybackPolicy::dropTextureOfOtherSource( slot );");
    ASSERT_EQ(2, renderer.count(drop));
    ASSERT_EQ(1, renderer.count(drop + QStringLiteral(" goto bad_frame_redraw;")));
    ASSERT_EQ(1, renderer.count(QStringLiteral("if( slot.rawImage16SourceFrame != frameNumber ) ") + drop));

    const QString policy = source(QStringLiteral("BadFramePlaybackPolicy.h"));
    const int at = policy.indexOf(QStringLiteral("void dropTextureOfOtherSource("));
    ASSERT_TRUE(at >= 0);
    const QString body = policy.mid(at, policy.indexOf(QStringLiteral("inline QString skippedStatusText("), at) - at);
    const QStringList kept = { QStringLiteral("gpuPlaybackReconTextureRetainedDeviceBayer16"),
        QStringLiteral("gpuPlaybackReconTextureRetainedDeviceWidth"), QStringLiteral("gpuPlaybackReconTextureRetainedDeviceHeight"),
        QStringLiteral("gpuPlaybackReconTextureRetainedDeviceToken"), QStringLiteral("gpuPlaybackReconAmazeOffloadSlot"),
        QStringLiteral("gpuPlaybackReconAmazeOffloadLaunchSeq"), QStringLiteral("gpuPlaybackReconAmazeInputUnverified") };
    const QString metadata = source(QStringLiteral("RenderFrameThread.h"));
    const int begin = metadata.indexOf(QStringLiteral("void resetMetadata( void )"));
    const QString reset = metadata.mid(begin, metadata.indexOf(QStringLiteral("queuedRequest = RenderRequest();"), begin) - begin);
    int dropped = 0, released = 0;
    auto fields = QRegularExpression(QStringLiteral("(?:^|[;{] )((?:usedGpu|gpuAmaze|gpuBilinear|gpuPlaybackRecon)\\w+)(?= =|\\.clear)"))
                      .globalMatch(reset);
    while (fields.hasNext())
    {
        const QString name = fields.next().captured(1);
        const bool isDropped = QRegularExpression(QStringLiteral("slot\\.%1( =|\\.clear)").arg(name)).match(body).hasMatch();
        if (isDropped == kept.contains(name)) std::fprintf(stderr, "texture field: %s\n", name.toLocal8Bit().constData());
        ASSERT_TRUE(isDropped != kept.contains(name));
        ++( isDropped ? dropped : released );
    }
    ASSERT_EQ(22, dropped);
    ASSERT_EQ(7, released);

    const int label = renderer.indexOf(QStringLiteral(" bad_frame_redraw: "));
    const QString attempt = renderer.mid(label, renderer.indexOf(QStringLiteral("goto bad_frame_redraw;")) - label);
    ASSERT_TRUE(label >= 0 && !attempt.isEmpty());
    QStringList keys = { QStringLiteral("render_thread_processed8_skipped_for_gpu_tex_nr") };
    auto always = QRegularExpression(QStringLiteral("insert\\( QStringLiteral\\(\"(\\w+)\"\\), true \\);")).globalMatch(attempt);
    while (always.hasNext()) keys << always.next().captured(1);
    ASSERT_TRUE(keys.contains(skipKey));
    for (const QString &key : keys)
        ASSERT_TRUE(body.contains(QStringLiteral("QStringLiteral(\"%1\")").arg(key)));
}

// The tick of a frame's own finish can stop Play. The stop then writes the row, from the same frame, with the same mark.
TEST(PlaybackFrameHandoff, TheRowThatAStopWritesCarriesTheMarkOfItsFrame)
{
    struct Frame { std::uint64_t serial; bool renderFailed; };
    for( const bool failed : { false, true } )
    {
        Recorder trace;
        trace.begin( true );
        playback_frame_handoff::Unrecorded<Frame, int> unrecorded;
        const Frame frame { 17, failed };
        const int context = 0;
        unrecorded.hold( 51, frame, context );
        unrecorded.writeTo( [&]( std::uint64_t display, const Frame &f, const int & ) {
            Row row = held;
            row.serial = f.serial;
            row.display = display;
            row.renderFailed = f.renderFailed;
            trace.note( row );
        } );
        unrecorded.drop();
        ASSERT_EQ( std::string("17,51,51,48,1808,2268,904,1134,2,4,-1,1,0,0,0,") + ( failed ? "1" : "0" ), trace.batch( 0 ) );
    }
}

// The console target stubs the pixel kernels. This exercises the actual
// dispatch and recording boundary, without inferring rendered image quality.
TEST(PlaybackFrameHandoff, CpuObservationFollowsOneFullSizeAttemptOnThisThread)
{
    const ObservationOn on;
    auto video = std::make_unique<mlvObject_t>();
    video->RAWI.xRes = video->RAWI.yRes = 64;
    auto draw = [&](int method, int size, uint64_t source) {
        const size_t pixels = size_t(size) * size_t(size);
        std::vector<float> scratch(pixels, 0.0f);
        std::vector<uint16_t> out(3 * pixels);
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

// Only one completed kernel identifies an attempt. A reduced kernel or an
// algorithm without a code of its own, before or after, makes it a mix.
TEST(PlaybackFrameHandoff, AnyOtherCompletedKernelMakesTheAttemptAmbiguous)
{
    const ObservationOn on;
    auto video = std::make_unique<mlvObject_t>();
    video->RAWI.xRes = video->RAWI.yRes = 64;
    std::vector<float> scratch(64 * 64, 0.0f);
    std::vector<uint16_t> out(3 * 64 * 64);
    auto draw = [&](int method, int size) {
        return get_mlv_raw_frame_debayered_from_processed_raw_u16_dims(
            video.get(), 7, size, size, scratch.data(), out.data(), method, 0, 1, 0, "synthetic");
    };
    auto reduced = [&]() {
        debayerBasicU16RecordingKernelMilliseconds(out.data(), reinterpret_cast<uint16_t *>(scratch.data()), 32, 32, 1, 0);
        return 1;
    };
    auto observe = [&](auto first, auto second) {
        mlvBeginCpuDebayerObservation(video.get(), 7);
        ASSERT_TRUE(first());
        ASSERT_TRUE(second());
        return mlvEndCpuDebayerObservation();
    };
    auto nothing = []() { return 1; };
    auto amaze = [&]() { return draw(1, 64); };
    auto bilinear = [&]() { return draw(0, 64); };
    ASSERT_EQ(int(MLV_CPU_AMAZE), observe(amaze, nothing));
    ASSERT_EQ(int(MLV_CPU_AMBIGUOUS), observe(amaze, [&]() { return draw(0, 32); }));
    ASSERT_EQ(int(MLV_CPU_AMBIGUOUS), observe([&]() { return draw(1, 32); }, amaze));
    ASSERT_EQ(int(MLV_CPU_AMBIGUOUS), observe(amaze, reduced));
    ASSERT_EQ(int(MLV_CPU_AMBIGUOUS), observe(reduced, bilinear));
    ASSERT_EQ(int(MLV_CPU_AMBIGUOUS), observe(amaze, [&]() { return draw(2, 64); }));
    ASSERT_EQ(int(MLV_CPU_AMBIGUOUS), observe([&]() { return draw(3, 64); }, bilinear));
    // No code of their own, and never a claim about AMaZE or bilinear.
    ASSERT_EQ(int(MLV_CPU_UNOBSERVED), observe(reduced, nothing));
    ASSERT_EQ(int(MLV_CPU_UNOBSERVED), observe([&]() { return draw(3, 64); }, nothing));
}

// Every way out of a render attempt closes it: the only jump goes back to the
// label, where the next attempt begins afresh, and nothing returns in between.
TEST(PlaybackFrameHandoff, EveryRenderAttemptIsBegunAndEnded)
{
    QFile file(repo_file_path(QStringLiteral("platform/qt/RenderFrameThread.cpp")));
    ASSERT_TRUE(file.open(QIODevice::ReadOnly | QIODevice::Text));
    const QString renderer = QString::fromUtf8(file.readAll());
    const QString begin = QStringLiteral("mlvBeginCpuDebayerObservation(");
    const QString end = QStringLiteral("mlvEndCpuDebayerObservation()");
    ASSERT_EQ(1, renderer.count(begin));
    ASSERT_EQ(1, renderer.count(end));
    const int label = renderer.indexOf(QStringLiteral("\nbad_frame_redraw:\n"));
    const int open = renderer.indexOf(begin);
    const int close = renderer.indexOf(end);
    ASSERT_TRUE(label >= 0 && label < open && open < close);
    ASSERT_EQ(1, renderer.mid(label, open - label).count(QLatin1Char(';')));
    int jumps = 0;
    for (const QString &line : renderer.mid(open, close - open).split(QLatin1Char('\n')))
    {
        const QString code = line.trimmed();
        ASSERT_FALSE(code.startsWith(QStringLiteral("return")));
        ASSERT_FALSE(code.startsWith(QStringLiteral("throw")));
        if (code.startsWith(QStringLiteral("goto")))
        {
            ASSERT_EQ(QStringLiteral("goto bad_frame_redraw;").toStdString(), code.toStdString());
            ++jumps;
        }
    }
    ASSERT_EQ(1, jumps);
}

// A run without the switch, the present-trace legs included, keeps the log it had.
TEST(PlaybackFrameHandoff, OnlyItsOwnSwitchTurnsTheRecordOn)
{
    QFile file(repo_file_path(QStringLiteral("platform/qt/MainWindow.cpp")));
    ASSERT_TRUE(file.open(QIODevice::ReadOnly | QIODevice::Text));
    const QString gui = QString::fromUtf8(file.readAll());
    const int at = gui.indexOf(QStringLiteral("m_playbackHandoffs.begin("));
    ASSERT_TRUE(at >= 0);
    ASSERT_EQ(1, gui.count(QStringLiteral("m_playbackHandoffs.begin(")));
    const QString call = gui.mid(at, gui.indexOf(QLatin1Char(';'), at) - at).simplified();
    ASSERT_EQ(std::string("m_playbackHandoffs.begin( m_playbackSmokeFrameTelemetry && playback_frame_handoff::requested() )"),
              call.toStdString());
    // The swap ring asks the same reader. Neither file reads the variable itself.
    QFile windowFile(repo_file_path(QStringLiteral("platform/qt/GpuDisplayWindow.cpp")));
    ASSERT_TRUE(windowFile.open(QIODevice::ReadOnly | QIODevice::Text));
    const QString window = QString::fromUtf8(windowFile.readAll());
    ASSERT_EQ(1, window.count(QStringLiteral("&& playback_frame_handoff::requested() )")));
    ASSERT_FALSE(window.contains(QStringLiteral("\"MLVAPP_PLAYBACK_FRAME_HANDOFFS\"")));
    ASSERT_FALSE(gui.contains(QStringLiteral("\"MLVAPP_PLAYBACK_FRAME_HANDOFFS\"")));
}

// A full-size bilinear kernel is one whoever calls it: the state-only render's
// shared helper, or the render thread's own direct calls.
TEST(PlaybackFrameHandoff, AFullSizeBilinearKernelIsNamedWhoeverCallsIt)
{
    const ObservationOn on;
    auto video = std::make_unique<mlvObject_t>();
    video->RAWI.xRes = video->RAWI.yRes = 64;
    std::vector<uint16_t> raw(64 * 64), out(3 * 64 * 64);
    auto observe = [&](int size) {
        mlvBeginCpuDebayerObservation(video.get(), 7);
        debayerBasicU16RecordingKernelMilliseconds(out.data(), raw.data(), size, size, 1, 0);
        return mlvEndCpuDebayerObservation();
    };
    ASSERT_EQ(int(MLV_CPU_BILINEAR), observe(64));
    ASSERT_EQ(int(MLV_CPU_UNOBSERVED), observe(32));
    // Outside a render attempt it leaves nothing behind.
    debayerBasicU16RecordingKernelMilliseconds(out.data(), raw.data(), 64, 64, 1, 0);
    ASSERT_EQ(int(MLV_CPU_UNOBSERVED), mlvEndCpuDebayerObservation());

    QFile file(repo_file_path(QStringLiteral("platform/qt/RenderFrameThread.cpp")));
    ASSERT_TRUE(file.open(QIODevice::ReadOnly | QIODevice::Text));
    const QString renderer = QString::fromUtf8(file.readAll());
    int calls = 0;
    for (const QString &kernel : { QStringLiteral(" debayerBasic("), QStringLiteral(" debayerBasicU16(") })
        for (int at = renderer.indexOf(kernel); at >= 0; at = renderer.indexOf(kernel, at + 1), ++calls)
        {
            const int next = renderer.indexOf(QLatin1Char(';'), at) + 1;
            ASSERT_TRUE(renderer.mid(next, 200).trimmed().startsWith(QStringLiteral("mlvNoteCpuBilinearKernel(")));
        }
    ASSERT_EQ(2, calls);
}
