// PLAYBACK-CUDA-BLUR-UPLOAD-STALL-CODE-1: playback_smoke.blur_upload_split (PlaybackBlurUploadSplit.h) and the "steady" it
// shares with slip_summary (PlaybackSlipHistogram.h).

#include "../common/minitest.h"

#include "../../platform/qt/PlaybackBlurUploadSplit.h"
#include "../../platform/qt/PlaybackSlipHistogram.h"

#include <string>

namespace {

// The members of GpuPresentSetupTiming that fromTiming() reads (that header needs OpenGL).
struct LapsStandIn
{
    double gen_ms = 0.0, bufferdata_ms = 0.0, map_ms = 0.0, pack_ms = 0.0, unmap_ms = 0.0, texsub_ms = 0.0;
};
struct TimingStandIn
{
    double blur_upload_ms = 0.0;
    LapsStandIn blur_laps;
    bool blur_steady_upload = false;
};

playback_blur_split::Sample upload(double totalMs, int frame, bool sampling = false)
{
    TimingStandIn st;
    st.blur_upload_ms = totalMs;
    st.blur_steady_upload = true;
    st.blur_laps = {0.001, 0.002, totalMs - 1.0, 0.5, 0.003, 0.25};
    playback_blur_split::Sample s = playback_blur_split::fromTiming(st);
    s.frame = frame;
    s.samplingActive = sampling;
    return s;
}

} // namespace

TEST(PlaybackBlurUploadSplit, TheLineIsTheSlowestSteadyUploadOfTheSession)
{
    playback_blur_split::Slowest slowest;
    slowest.note(upload(2.0, 5));
    slowest.note(upload(796.936, 51, true));
    slowest.note(upload(796.936, 60));   // equal: the first one stays
    slowest.note(upload(3.0, 70));
    playback_blur_split::Sample notSteady = upload(900.0, 80);
    notSteady.known = false;
    slowest.note(notSteady);
    ASSERT_EQ(std::string("playback_smoke.blur_upload_split session=7 frame=51 total_ms=796.936 gen_ms=0.001 "
                          "bufferdata_ms=0.002 map_ms=795.936 pack_ms=0.500 unmap_ms=0.003 texsub_ms=0.250 sampling_active=1"),
              slowest.line(7).toStdString());
}

TEST(PlaybackBlurUploadSplit, ASessionWithoutASteadyUploadSaysSo)
{
    playback_blur_split::Slowest slowest;
    slowest.note(upload(12.0, 3, true));
    slowest.reset();
    slowest.note(playback_blur_split::fromTiming(TimingStandIn()));
    ASSERT_EQ(std::string("playback_smoke.blur_upload_split session=1 frame=-1 total_ms=0.000 gen_ms=0.000 bufferdata_ms=0.000 "
                          "map_ms=0.000 pack_ms=0.000 unmap_ms=0.000 texsub_ms=0.000 sampling_active=0"),
              slowest.line(1).toStdString());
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
