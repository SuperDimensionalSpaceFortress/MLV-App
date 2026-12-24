// PLAYBACK-CUDA-BLUR-UPLOAD-STALL-CODE-1: playback_smoke.blur_upload_split (PlaybackBlurUploadSplit.h) and the "steady" it
// shares with slip_summary (PlaybackSlipHistogram.h).

#include "../common/minitest.h"

#include "../../platform/qt/PlaybackBlurUploadSplit.h"
#include "../../platform/qt/PlaybackSlipHistogram.h"

#include <chrono>
#include <string>

namespace {

using playback_blur_split::Sampling;

// The members of GpuPresentSetupTiming that fromTiming() reads (that header needs OpenGL).
struct LapsStandIn
{
    double gen_ms = 0.0, bind_ms = 0.0, bufferdata_ms = 0.0, map_ms = 0.0, pack_ms = 0.0, unmap_ms = 0.0, texsub_ms = 0.0,
           client_ms = 0.0;
    const char * route = "none";
};
struct TimingStandIn
{
    double blur_upload_ms = 0.0;
    LapsStandIn blur_laps;
    bool blur_steady_upload = false;
};

playback_blur_split::Sample upload(double totalMs, int frame, Sampling sampling = Sampling::No)
{
    TimingStandIn st;
    st.blur_upload_ms = totalMs;
    st.blur_steady_upload = true;
    st.blur_laps = {0.001, 0.125, 0.002, totalMs - 1.0, 0.5, 0.003, 0.25, 0.0, "pbo"};
    playback_blur_split::Sample s = playback_blur_split::fromTiming(st, sampling);
    s.frame = frame;
    return s;
}

} // namespace

TEST(PlaybackBlurUploadSplit, TheLineIsTheSlowestSteadyUploadOfTheSession)
{
    playback_blur_split::Slowest slowest;
    slowest.note(upload(2.0, 5));
    slowest.note(upload(796.936, 51, Sampling::Yes));
    slowest.note(upload(796.936, 60));   // equal: the first one stays
    slowest.note(upload(3.0, 70));
    playback_blur_split::Sample notSteady = upload(900.0, 80);
    notSteady.known = false;
    slowest.note(notSteady);
    ASSERT_EQ(std::string("playback_smoke.blur_upload_split session=7 frame=51 total_ms=796.936 route=pbo gen_ms=0.001 "
                          "bind_ms=0.125 bufferdata_ms=0.002 map_ms=795.936 pack_ms=0.500 unmap_ms=0.003 texsub_ms=0.250 "
                          "client_ms=0.000 other_ms=0.119 sampling_active=1"),
              slowest.line(7).toStdString());
}

TEST(PlaybackBlurUploadSplit, ASessionWithoutASteadyUploadSaysSo)
{
    playback_blur_split::Slowest slowest;
    slowest.note(upload(12.0, 3, Sampling::Yes));
    slowest.reset();
    slowest.note(playback_blur_split::fromTiming(TimingStandIn(), Sampling::Yes));
    ASSERT_EQ(std::string("playback_smoke.blur_upload_split session=1 frame=-1 total_ms=0.000 route=none gen_ms=0.000 "
                          "bind_ms=0.000 bufferdata_ms=0.000 map_ms=0.000 pack_ms=0.000 unmap_ms=0.000 texsub_ms=0.000 "
                          "client_ms=0.000 other_ms=0.000 sampling_active=0"),
              slowest.line(1).toStdString());
}

// The buffer could not be mapped and the client-memory upload that followed was the slow one.
TEST(PlaybackBlurUploadSplit, AClientUploadAfterAFailedBufferIsNamed)
{
    TimingStandIn st;
    st.blur_upload_ms = 804.0;
    st.blur_steady_upload = true;
    st.blur_laps.map_ms = 1.0;
    st.blur_laps.pack_ms = 2.0;
    st.blur_laps.client_ms = 800.0;
    st.blur_laps.route = "pbo_then_client";
    playback_blur_split::Sample s = playback_blur_split::fromTiming(st, Sampling::Unknown);
    s.frame = 51;
    playback_blur_split::Slowest slowest;
    slowest.note(s);
    ASSERT_EQ(std::string("playback_smoke.blur_upload_split session=2 frame=51 total_ms=804.000 route=pbo_then_client "
                          "gen_ms=0.000 bind_ms=0.000 bufferdata_ms=0.000 map_ms=1.000 pack_ms=2.000 unmap_ms=0.000 "
                          "texsub_ms=0.000 client_ms=800.000 other_ms=1.000 sampling_active=unknown"),
              slowest.line(2).toStdString());
}

// A part is the time of its own call. What passes between two calls (800 here) is in no part, so it lands in other_ms.
TEST(PlaybackBlurUploadSplit, APauseBetweenTwoCallsBelongsToNeither)
{
    using Clock = std::chrono::steady_clock;
    Clock::time_point clock;
    const auto now = [&clock] { return clock; };
    const auto pass = [&clock](int ms) { clock += std::chrono::milliseconds(ms); };
    double bufferDataMs = 0.0, mapMs = 0.0;
    playback_blur_split::timeCall(&bufferDataMs, now, [&] { pass(2); });
    pass(800);
    playback_blur_split::timeCall(&mapMs, now, [&] { pass(1); });
    pass(30);
    playback_blur_split::timeCall(&mapMs, now, [&] { pass(4); });
    ASSERT_NEAR(2.0, bufferDataMs, 1e-9);
    ASSERT_NEAR(5.0, mapMs, 1e-9);
    bool called = false;
    playback_blur_split::timeCall(nullptr, [] { return Clock::now(); }, [&] { called = true; });
    ASSERT_TRUE(called);
}

// The routes that slip_summary does not count: their first upload and the startup ones after it are not steady either.
TEST(PlaybackBlurUploadSplit, ARouteThatSlipSummaryDoesNotCountHasAStartupOfItsOwn)
{
    playback_blur_split::Slowest slowest;
    const int startup = playback_slip::kPresentSetupStartupSamples;
    const auto frameOf = [&slowest] { return slowest.line(1).section(QStringLiteral("frame="), 1).section(QLatin1Char(' '), 0, 0).toInt(); };
    playback_blur_split::Sample allocation = upload(60.0, 1);
    allocation.known = false;                                                  // into a texture made in the same call
    for (int session = 0; session < 2; ++session)
    {
        slowest.reset();
        slowest.noteUncounted(playback_blur_split::Sample(), startup);         // no upload: it takes no place
        slowest.noteUncounted(allocation, startup);
        for (int frame = 2; frame <= 1 + startup; ++frame) slowest.noteUncounted(upload(600.0, frame), startup);
        ASSERT_EQ(-1, frameOf());
        slowest.noteUncounted(upload(500.0, 2 + startup), startup);
        ASSERT_EQ(2 + startup, frameOf());
        slowest.noteUncounted(allocation, startup);
        slowest.noteUncounted(upload(400.0, 90), startup);
        ASSERT_EQ(2 + startup, frameOf());
        slowest.note(upload(700.0, 91));                                       // one line for all routes
        ASSERT_EQ(91, frameOf());
    }
}

// The activity count is odd while the sampler works; a present in which it changed is neither with nor without a sampler.
TEST(PlaybackBlurUploadSplit, SamplingIsKnownOnlyWhenItDidNotChangeInThePresent)
{
    using playback_blur_split::samplingDuring;
    ASSERT_TRUE(samplingDuring(0, 0) == Sampling::No);
    ASSERT_TRUE(samplingDuring(4, 4) == Sampling::No);
    ASSERT_TRUE(samplingDuring(5, 5) == Sampling::Yes);
    ASSERT_TRUE(samplingDuring(5, 6) == Sampling::Unknown);   // it ended
    ASSERT_TRUE(samplingDuring(4, 5) == Sampling::Unknown);   // it began
    ASSERT_TRUE(samplingDuring(4, 6) == Sampling::Unknown);   // it did both
}

// The first setup (the allocation) and the startup window are not steady; every measured setup after them is.
TEST(PlaybackBlurUploadSplit, SteadyMeansWhatSlipSummaryMeans)
{
    playback_slip::SlipHistogram h;
    ASSERT_FALSE(h.lastPresentSetupSteady());
    playback_slip::PresentSetupSample s;
    s.totalMs = 60.0;
    s.partsMs[static_cast<size_t>(playback_slip::SetupPart::BlurUpload)] = 60.0;
    for (int i = 0; i <= playback_slip::kPresentSetupStartupSamples; ++i)
    {
        s.displayFrame = i;
        h.notePresentSetup(s);
        ASSERT_FALSE(h.lastPresentSetupSteady());
    }
    s.displayFrame = 51;
    h.notePresentSetup(s);
    ASSERT_TRUE(h.lastPresentSetupSteady());
    ASSERT_EQ(1, h.finish(0.0, 0).presentSetupOver50Steady);
    // A present whose setup never ran is not a steady one.
    playback_slip::PresentSetupSample phantom;
    phantom.displayFrame = 52;
    h.notePresentSetup(phantom);
    ASSERT_FALSE(h.lastPresentSetupSteady());
}

// A setup block that no present reported (its attempt was replaced, or showed nothing) is steady by the same window.
TEST(PlaybackBlurUploadSplit, AnUnreportedSetupIsSteadyAfterTheStartupWindow)
{
    playback_slip::SlipHistogram h;
    playback_slip::PresentSetupSample s;
    s.totalMs = 60.0;
    h.noteUnreportedSetupBlock(s);                    // before the first reported setup: it takes no ordinal
    ASSERT_FALSE(h.lastPresentSetupSteady());
    s.displayFrame = 0;
    h.notePresentSetup(s);
    for (int i = 0; i < playback_slip::kPresentSetupStartupSamples; ++i)
    {
        h.noteUnreportedSetupBlock(s);
        ASSERT_FALSE(h.lastPresentSetupSteady());
    }
    h.noteUnreportedSetupBlock(s);
    ASSERT_TRUE(h.lastPresentSetupSteady());
    h.noteUnreportedSetupBlock(playback_slip::PresentSetupSample());   // it never ran
    ASSERT_FALSE(h.lastPresentSetupSteady());
    ASSERT_EQ(0, h.finish(0.0, 0).presentSetupOver50Steady);           // slip_summary's own counts are unchanged
}
