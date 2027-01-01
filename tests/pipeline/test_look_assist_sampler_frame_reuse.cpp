// LOOK-ASSIST-SAMPLER-FINISH-TIME-1: the dynamic Look Assist sampler repairs each sampled Dual ISO frame once. The white balance
// patch of that frame reads the repaired Bayer frame that the thumbnail was made from (video_mlv.h, mlvAnalysisFrameReuseBegin).

#include "../common/minitest.h"
#include "../common/repo_paths.h"
#include "curve_engine_faults.h"

#include "../../platform/qt/DynamicLookAssistSampler.h"
#include "../../platform/qt/ReceiptSettings.h"
#include "../../src/batch/LookAssistAnalysis.h"
#include "../../src/batch/ReceiptApplier.h"
#include "../../src/mlv_include.h"
extern "C" {
#include "../../src/mlv/llrawproc/step_alloc.h"
}

#include <QDir>
#include <QTemporaryDir>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <iterator>
#include <memory>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#ifdef Q_OS_WIN
#include <windows.h>
#include <malloc.h>
#endif

using namespace lookassist;

namespace {

using Sampler = DynamicLookAssistSampler;

const char *const tinyFixture = "tests/fixtures/clips/tiny_dual_iso.mlv";
const char *const largeFixture = "tests/fixtures/clips/large_dual_iso.mlv";

struct ReuseMode
{
    explicit ReuseMode(int mode) { mlvSetAnalysisFrameReuseModeForTest(mode); }
    ~ReuseMode() { mlvSetAnalysisFrameReuseModeForTest(MLV_ANALYSIS_FRAME_REUSE_ON); }
    ReuseMode(const ReuseMode &) = delete;
    ReuseMode &operator=(const ReuseMode &) = delete;
};

struct Armed
{
    Armed(const mlvObject_t *clip, uint64_t frame) { mlvAnalysisFrameReuseBegin(clip, frame); }
    ~Armed() { mlvAnalysisFrameReuseEnd(); }
    Armed(const Armed &) = delete;
    Armed &operator=(const Armed &) = delete;
};

// One private clip with HQ Dual ISO on, as the sampler opens one.
struct DualIsoClip
{
    mlvObject_t *clip = nullptr;
    processingObject_t *proc = nullptr;

    explicit DualIsoClip(const char *fixture)
    {
        clip = Sampler::openPrivateClipForSampling(repo_file_path(QString::fromLatin1(fixture)));
        if (!clip) return;
        proc = initProcessingObject();
        setMlvProcessing(clip, proc);
        disableMlvCaching(clip);
        setMlvCpuCores(clip, 1);
        clip->llrawproc->diso_validity = DISO_VALID;
        clip->llrawproc->diso1 = 100;
        clip->llrawproc->diso2 = 800;
        ReceiptSettings receipt;
        receipt.setRawFixesEnabled(true);
        receipt.setDualIsoForced(DISO_VALID);
        receipt.setDualIso(1);
        receipt.setDarkFrameEnabled(0);
        ReceiptApplier::applyToMlv(&receipt, clip, proc);
        // A frame is kept in the Bayer buffer that a thumbnail leaves on its thread. This thumbnail gets that buffer, and its decode is
        // stopped before it reads anything.
        const ReceiptApplier::AnalysisIoScope stopped([] { return true; });
        std::vector<uint16_t> thumbnail(size_t(clip->RAWI.xRes / 8) * (clip->RAWI.yRes / 8) * 3);
        int width = 0, height = 0, scale = 0;
        get_mlv_raw_frame_debayered_isolated_analysis_scaled(clip, 0, thumbnail.data(), 8, 1, &width, &height, &scale);
    }
    DualIsoClip(const DualIsoClip &) = delete;
    DualIsoClip &operator=(const DualIsoClip &) = delete;
    ~DualIsoClip()
    {
        if (clip) freeMlvObject(clip);
        if (proc) processingFreeClone(proc);
    }

    // An internal dark frame that is loaded already, so that no file is read. Its values are not all the same.
    void loadDarkFrame()
    {
        llrpSetDarkFrameMode(clip, 2);
        auto *raw = clip->llrawproc;
        const size_t pixels = size_t(clip->RAWI.xRes) * clip->RAWI.yRes;
        raw->dark_frame_size = uint32_t(pixels * sizeof(uint16_t));
        raw->dark_frame_data = static_cast<uint16_t *>(calloc(raw->dark_frame_size + 4, 1));
        ASSERT_TRUE(raw->dark_frame_data != nullptr);
        for (size_t i = 0; i < pixels; ++i) raw->dark_frame_data[i] = uint16_t(i % 7);
        raw->dark_frame_loaded_mode = 2;
        raw->dark_frame_hdr.black_level = 0;
    }
};

// One serial run over the frames 0 (the anchor) and 1, on this thread. repairs: the raw correction runs of frame 1 alone.
struct OneFrame
{
    bool ok = false;
    uint64_t repairs = 0;
    LookAssistKeyframeCurve curve;
};

const LookAssistKeyframe patchAnchor{0, 0, 5600, 0};       // frame 1 gets a white balance patch
const LookAssistKeyframe noPatchAnchor{0, 140, 5600, 0};   // and here it gets none

OneFrame sampleOneFrame(DualIsoClip &dual, const LookAssistKeyframe &anchor,
                        const std::function<bool()> &cancelled = std::function<bool()>())
{
    OneFrame run;
    LookAssistDynamicConfig config;
    config.sampleIntervalSeconds = 0.01;
    run.ok = ReceiptApplier::sampleDynamicLookAssistCurve(
        dual.clip, dual.proc, 0, 1, anchor, LookAssistWhiteBalanceBounds{}, 4, 1, config, &run.curve, cancelled,
        [](int completed, int) { if (completed == 1) llrpResetDebugRunCount(); });   // after the anchor
    run.repairs = llrpGetDebugRunCount();
    return run;
}

// One decode through the entry that the thumbnail and the patch solve both use, with everything it tells its caller.
struct Decode
{
    int failed = 1;
    int bitShift = -1;
    uint64_t repairs = 0;
    int levelsKnown = 0, bitDepth = 0, black = 0, white = 0;
    int dark = 0, outcome = 0;
    std::vector<uint16_t> bayer;

    bool sameFrame(const Decode &other) const
    {
        return std::tie(failed, bitShift, levelsKnown, bitDepth, black, white, dark, outcome, bayer)
            == std::tie(other.failed, other.bitShift, other.levelsKnown, other.bitDepth, other.black, other.white, other.dark,
                        other.outcome, other.bayer);
    }
};

// As both callers do it: they clear the levels first.
Decode decode(mlvObject_t *clip, uint64_t frame)
{
    Decode d;
    d.bayer.assign(size_t(clip->RAWI.xRes) * clip->RAWI.yRes, 0xABCD);
    llrpResetLastOutputLevelsForCurrentThread();
    const uint64_t before = llrpGetDebugRunCount();
    d.failed = getMlvRawFrameProcessedUint16Direct(clip, frame, d.bayer.data(), &d.bitShift);
    d.repairs = llrpGetDebugRunCount() - before;
    d.levelsKnown = llrpLastOutputLevelsForCurrentThread(clip, &d.bitDepth, &d.black, &d.white);
    d.dark = llrpDarkFrameAppliedForCurrentThread(clip);
    d.outcome = llrpGetLastDualIsoOutcome();
    return d;
}

std::string digestOf(const LookAssistKeyframeCurve &curve)
{
    Sampler::Result result;
    result.curve = curve;
    return result.recordFields().section(QStringLiteral("curve_sha256="), 1).section(QLatin1Char(' '), 0, 0).toStdString();
}

} // namespace

// RED on 7b2e2883e: the count is 2.
TEST(LookAssistSamplerFrameReuse, OneSampledFrameIsRepairedOnceWithAPatchAndWithoutOne)
{
    DualIsoClip dual(tinyFixture);
    ASSERT_TRUE(dual.clip != nullptr);
    struct Case { LookAssistKeyframe anchor; uint64_t without; };
    for (const Case &c : {Case{patchAnchor, 2}, Case{noPatchAnchor, 1}})
    {
        const OneFrame kept = sampleOneFrame(dual, c.anchor);
        const ReuseMode off(MLV_ANALYSIS_FRAME_REUSE_OFF);
        const OneFrame twice = sampleOneFrame(dual, c.anchor);
        ASSERT_TRUE(kept.ok && twice.ok);
        ASSERT_EQ(c.without, twice.repairs);   // the second repair is the one of the patch solve, so there was a patch or none
        ASSERT_EQ(uint64_t(1), kept.repairs);
        ASSERT_EQ(twice.curve.serialize().toStdString(), kept.curve.serialize().toStdString());
    }
    // No memory for the copy: the frame is decoded again, and the curve is the same.
    const ReuseMode noMemory(MLV_ANALYSIS_FRAME_REUSE_NO_MEMORY);
    const OneFrame again = sampleOneFrame(dual, patchAnchor);
    ASSERT_TRUE(again.ok);
    ASSERT_EQ(uint64_t(2), again.repairs);
}

// Four frames, with the store off, and on with one worker and with four. The repairs of all threads are counted, so
// that the case proves that it had patches to solve. The digest is the one of the sampler's record. A child against this process
// is ChildCurveEqualsTheInProcessCurve in test_look_assist_sampler_process.cpp.
TEST(LookAssistSamplerFrameReuse, TheCurveAndItsDigestAreTheSameWithTheStoreOnAndOff)
{
    std::vector<std::unique_ptr<DualIsoClip>> clips;
    std::vector<mlvObject_t *> others;
    for (int i = 0; i < 4; ++i)
    {
        clips.push_back(std::make_unique<DualIsoClip>(largeFixture));
        ASSERT_TRUE(clips.back()->clip != nullptr);
        if (i > 0) others.push_back(clips.back()->clip);
    }
    struct Run { uint64_t repairs = 0; int samples = 0, workers = 0; bool measured = false; LookAssistKeyframeCurve curve; };
    const auto sample = [&](int mode, const std::vector<mlvObject_t *> &parallel, int downscale, int temperature) {
        const ReuseMode set(mode);
        Run run;
        std::atomic<uint64_t> repairs{0};
        std::atomic<int> samples{0};
        LookAssistDynamicConfig config;
        config.sampleIntervalSeconds = 0.06;
        llrpResetDebugRunCount();
        const bool ok = ReceiptApplier::sampleDynamicLookAssistCurve(
            clips[0]->clip, clips[0]->proc, 0, 3, LookAssistKeyframe{0, 0, temperature, 0}, LookAssistWhiteBalanceBounds{}, downscale, 1,
            config, &run.curve, std::function<bool()>(),
            [&](int, int) { repairs += llrpGetDebugRunCount(); llrpResetDebugRunCount(); ++samples; },   // on each sampling thread
            parallel, &run.workers, nullptr, &run.measured);
        ASSERT_TRUE(ok && run.measured);
        run.repairs = repairs + llrpGetDebugRunCount();
        run.samples = samples;
        return run;
    };
    // Which picture has a patch follows from the thumbnail, so the first of these settings that gives one is taken.
    bool hadPatches = false;
    for (const auto &[downscale, temperature] : {std::pair(2, 5600), std::pair(4, 5600), std::pair(2, 3000), std::pair(4, 8000)})
    {
        const Run off = sample(MLV_ANALYSIS_FRAME_REUSE_OFF, {}, downscale, temperature);
        ASSERT_TRUE(off.samples >= 4);   // enough for the extra workers
        if (off.repairs == uint64_t(off.samples)) continue;   // one for each frame, the anchor's among them: no patch
        hadPatches = true;
        for (const auto &parallel : {std::vector<mlvObject_t *>(), others})
        {
            const Run on = sample(MLV_ANALYSIS_FRAME_REUSE_ON, parallel, downscale, temperature);
            ASSERT_EQ(int(parallel.size()) + 1, on.workers);
            ASSERT_EQ(uint64_t(on.samples), on.repairs);
            ASSERT_EQ(off.curve.serialize().toStdString(), on.curve.serialize().toStdString());
            ASSERT_EQ(digestOf(off.curve), digestOf(on.curve));
        }
        break;
    }
    ASSERT_TRUE(hadPatches);
}

// The copy says everything about its frame that the frame's own run said, and the solve on it gives the balance of a fresh decode.
TEST(LookAssistSamplerFrameReuse, ACopyWithADarkFrameTellsWhatItsOwnRunTold)
{
    DualIsoClip dual(tinyFixture);
    ASSERT_TRUE(dual.clip != nullptr);
    dual.loadDarkFrame();
    const Decode fresh = decode(dual.clip, 1);
    ASSERT_EQ(0, fresh.failed);
    ASSERT_TRUE(fresh.levelsKnown && fresh.dark);
    ASSERT_EQ(int(LLRP_DUAL_ISO_OUTCOME_APPLIED), fresh.outcome);

    const int x = getMlvWidth(dual.clip) / 2, y = getMlvHeight(dual.clip) / 2;
    const auto solve = [&](int &temperature, int &tint) {
        llrpResetDebugRunCount();
        temperature = tint = -12345;
        return findMlvWhiteBalanceIsolated(dual.clip, 1, x, y, &temperature, &tint, 0);
    };
    int freshTemperature = 0, freshTint = 0;
    const int freshSolved = solve(freshTemperature, freshTint);
    ASSERT_EQ(uint64_t(1), llrpGetDebugRunCount());
    {
        const Armed armed(dual.clip, 1);
        const Decode first = decode(dual.clip, 1);
        ASSERT_EQ(uint64_t(1), first.repairs);
        ASSERT_TRUE(first.sameFrame(fresh));
        const Decode copy = decode(dual.clip, 1);
        ASSERT_EQ(uint64_t(0), copy.repairs);
        ASSERT_TRUE(copy.sameFrame(fresh));
        int temperature = 0, tint = 0;
        const int solved = solve(temperature, tint);
        ASSERT_EQ(uint64_t(0), llrpGetDebugRunCount());
        ASSERT_EQ(freshSolved, solved);
        ASSERT_EQ(freshTemperature, temperature);
        ASSERT_EQ(freshTint, tint);
        ASSERT_TRUE(llrpDarkFrameAppliedForCurrentThread(dual.clip));
        // The solve debayers over its input. The next copy is still the frame.
        ASSERT_TRUE(decode(dual.clip, 1).sameFrame(fresh));
    }
    // The sampler accepts the sample after the copy: its check asks for the dark frame and for the reconstruction.
    const OneFrame kept = sampleOneFrame(dual, patchAnchor);
    ASSERT_TRUE(kept.ok);
    ASSERT_EQ(uint64_t(1), kept.repairs);
    const ReuseMode off(MLV_ANALYSIS_FRAME_REUSE_OFF);
    const OneFrame twice = sampleOneFrame(dual, patchAnchor);
    ASSERT_TRUE(twice.ok);
    ASSERT_EQ(uint64_t(2), twice.repairs);
    ASSERT_EQ(twice.curve.serialize().toStdString(), kept.curve.serialize().toStdString());
}

TEST(LookAssistSamplerFrameReuse, NothingElseGetsTheStoredFrame)
{
    DualIsoClip dual(tinyFixture), other(tinyFixture);
    ASSERT_TRUE(dual.clip != nullptr && other.clip != nullptr);
    const Decode zero = decode(dual.clip, 0);
    const Decode one = decode(dual.clip, 1);
    ASSERT_TRUE(zero.failed == 0 && one.failed == 0);
    ASSERT_FALSE(zero.bayer == one.bayer);
    {
        const Armed armed(dual.clip, 1);
        ASSERT_EQ(uint64_t(1), decode(dual.clip, 1).repairs);
        // Another frame, before and after the copy. It is not stored either.
        for (int pass = 0; pass < 2; ++pass)
        {
            const Decode another = decode(dual.clip, 0);
            ASSERT_EQ(uint64_t(1), another.repairs);
            ASSERT_TRUE(another.sameFrame(zero));
            ASSERT_EQ(uint64_t(0), decode(dual.clip, 1).repairs);
        }
        // A thumbnail of another frame takes the buffer in which the frame is kept.
        std::vector<uint16_t> thumbnail(size_t(dual.clip->RAWI.xRes / 4) * (dual.clip->RAWI.yRes / 4) * 3);
        int width = 0, height = 0, scale = 0;
        ASSERT_TRUE(get_mlv_raw_frame_debayered_isolated_analysis_scaled(dual.clip, 0, thumbnail.data(), 4, 1, &width, &height, &scale));
        ASSERT_TRUE(decode(dual.clip, 1).sameFrame(one));
        ASSERT_EQ(uint64_t(0), decode(dual.clip, 1).repairs);
        ASSERT_EQ(uint64_t(1), decode(other.clip, 1).repairs);   // another clip, of the same file
        // Another thread, which counts its own runs.
        Decode there;
        std::thread([&] { there = decode(dual.clip, 1); }).join();
        ASSERT_EQ(uint64_t(1), there.repairs);
        ASSERT_TRUE(there.sameFrame(one));
        // The chroma smooth override asks for another picture.
        llrpResetDebugRunCount();
        std::vector<uint16_t> smooth(one.bayer.size());
        int shift = 0;
        ASSERT_EQ(0, getMlvRawFrameProcessedUint16DirectWithChromaSmooth(dual.clip, 1, smooth.data(), &shift, CS_OFF));
        ASSERT_EQ(uint64_t(1), llrpGetDebugRunCount());
        // A caller that was stopped gets no copy: its decode is refused, as without the store.
        {
            const ReceiptApplier::AnalysisIoScope stopped([] { return true; });
            ASSERT_TRUE(decode(dual.clip, 1).failed != 0);
        }
    }
    ASSERT_EQ(uint64_t(1), decode(dual.clip, 1).repairs);   // after the end

    // A decode that failed leaves nothing, and the next one is a real one. (Its reads were stopped, which marks no frame as bad.)
    const Armed armed(dual.clip, 1);
    {
        const ReceiptApplier::AnalysisIoScope stopped([] { return true; });
        ASSERT_TRUE(decode(dual.clip, 1).failed != 0);
    }
    const Decode after = decode(dual.clip, 1);
    ASSERT_EQ(uint64_t(1), after.repairs);
    ASSERT_TRUE(after.sameFrame(one));
    // The question whether to stop is the caller's code. When it ends the store, nothing of the store is read any more.
    {
        const ReceiptApplier::AnalysisIoScope ends([] { mlvAnalysisFrameReuseEnd(); return false; });
        const Decode ended = decode(dual.clip, 1);
        ASSERT_EQ(uint64_t(1), ended.repairs);
        ASSERT_TRUE(ended.sameFrame(one));
    }
    // When it stores another frame instead, neither frame is taken for the other one.
    mlvAnalysisFrameReuseBegin(dual.clip, 1);
    ASSERT_EQ(uint64_t(1), decode(dual.clip, 1).repairs);
    bool asked = false;
    const ReceiptApplier::AnalysisIoScope replaces([&] {
        if (!asked)
        {
            asked = true;
            mlvAnalysisFrameReuseBegin(dual.clip, 0);
            decode(dual.clip, 0);
        }
        return false;
    });
    ASSERT_TRUE(decode(dual.clip, 1).sameFrame(one));
    ASSERT_TRUE(asked);
    const Decode replaced = decode(dual.clip, 0);
    ASSERT_EQ(uint64_t(0), replaced.repairs);
    ASSERT_TRUE(replaced.sameFrame(zero));
}

// A reconstruction that failed is not kept: the next caller tries it again, as without the store.
TEST(LookAssistSamplerFrameReuse, AFrameWhoseRepairFailedIsNotKept)
{
    DualIsoClip dual(tinyFixture);
    ASSERT_TRUE(dual.clip != nullptr);
    dual.clip->llrawproc->analysis_calibration = {1, -1, 0.0, 0, 0, 0, 0};   // no reconstruction can use this match
    const Armed armed(dual.clip, 1);
    for (int pass = 0; pass < 2; ++pass)
    {
        const Decode failed = decode(dual.clip, 1);
        ASSERT_EQ(int(LLRP_DUAL_ISO_OUTCOME_NOT_APPLIED), failed.outcome);
        ASSERT_EQ(uint64_t(1), failed.repairs);
    }
}

namespace {

// Each scratch allocation of one run fails once. No such run may be kept, and the next caller gets a real decode.
void failEachStepAllocationOnce(int dualIso)
{
    DualIsoClip dual(tinyFixture);
    ASSERT_TRUE(dual.clip != nullptr);
    dual.loadDarkFrame();
    auto *raw = dual.clip->llrawproc;
    raw->dark_frame_version = 1;   // no worker has it yet, so each run copies it
    raw->dual_iso = dualIso;
    if (dualIso == DISO_OFF) raw->diso_validity = DISO_INVALID;   // these two corrections are skipped on a Dual ISO frame
    raw->pattern_noise = 1;
    raw->vertical_stripes = 2;
    raw->chroma_smooth = 2;
    raw->focus_pixels = 1;
    raw->focus_pixel_map.pixels = static_cast<pixel_xy *>(calloc(1, sizeof(pixel_xy)));
    ASSERT_TRUE(raw->focus_pixel_map.pixels != nullptr);
    raw->focus_pixel_map.pixels[0] = {((dual.clip->VIDF.panPosX + 7) & ~7) + dual.clip->RAWI.xRes / 2,
                                      (dual.clip->VIDF.panPosY & ~1) + dual.clip->RAWI.yRes / 2};
    raw->focus_pixel_map.count = raw->focus_pixel_map.capacity = 1;
    raw->fpm_status = 2;
    raw->bad_pixels = 1;
    const auto run = [&] {
        llrpResetBpmStatus(dual.clip);   // each run searches the bad pixels itself
        return decode(dual.clip, 1);
    };

    const Decode fresh = run();
    ASSERT_EQ(0, fresh.failed);
    llrp_step_allocation_fail_nth_for_testing(0);
    ASSERT_TRUE(run().sameFrame(fresh));
    const int calls = llrp_step_allocation_fail_nth_for_testing(0);
    int silent = 0, changed = 0;
    for (int nth = 1; nth <= calls; ++nth)
    {
        const Armed armed(dual.clip, 1);
        llrp_step_allocation_fail_nth_for_testing(nth);
        const Decode without = run();
        llrp_step_allocation_fail_nth_for_testing(0);
        ASSERT_TRUE(llrp_step_allocation_failed());
        llrpLastRunResult_t result;
        const int reusable = llrpGetLastRunResultForCurrentThread(dual.clip, &result);
        if (without.failed == 0 && without.outcome != LLRP_DUAL_ISO_OUTCOME_NOT_APPLIED)
        {
            ++silent;
            // The next caller, once: the store asks nothing but the answer that is checked below for every allocation.
            if (!without.sameFrame(fresh) && ++changed == 1)
            {
                const Decode next = run();
                ASSERT_EQ(uint64_t(1), next.repairs);
                ASSERT_TRUE(next.sameFrame(fresh));
            }
        }
        ASSERT_EQ(0, reusable);
    }
    printf("step allocations=%d silent=%d changed=%d\n", calls, silent, changed);
    ASSERT_TRUE(changed > 0);
}

} // namespace

// RED on 2896920d6 with the counted allocations: the next caller gets the frame that lacks the correction (0 repairs).
TEST(LookAssistSamplerFrameReuse, AFrameWithALeftOutStepIsNotKeptHq) { failEachStepAllocationOnce(DISO_20BIT); }
TEST(LookAssistSamplerFrameReuse, AFrameWithALeftOutStepIsNotKeptFast) { failEachStepAllocationOnce(DISO_FAST); }
TEST(LookAssistSamplerFrameReuse, AFrameWithALeftOutStepIsNotKeptWithoutDualIso) { failEachStepAllocationOnce(DISO_OFF); }

// A pixel map file that is there and cannot be read may be read the next time. A clip that has no such file is the usual case.
TEST(LookAssistSamplerFrameReuse, AFrameWithoutItsPixelMapFileIsNotKept)
{
    DualIsoClip dual(tinyFixture);
    ASSERT_TRUE(dual.clip != nullptr);
    dual.clip->llrawproc->dual_iso = DISO_FAST;
    dual.clip->llrawproc->bad_pixels = 3;   // the map file, which is looked for in the current folder
    const QTemporaryDir folder;
    ASSERT_TRUE(folder.isValid());
    struct CurrentFolder
    {
        const QString before = QDir::currentPath();
        ~CurrentFolder() { QDir::setCurrent(before); }
    } restore;
    ASSERT_TRUE(QDir::setCurrent(folder.path()));
    for (const int unreadable : {0, 1})
    {
        if (unreadable)   // a folder of that name: it is there, and no program can read it as a file
            ASSERT_TRUE(QDir().mkdir(QString::asprintf("%x_%ix%i.bpm", dual.clip->IDNT.cameraModel,
                                                       dual.clip->RAWI.raw_info.width, dual.clip->RAWI.raw_info.height)));
        llrpResetBpmStatus(dual.clip);
        const Armed armed(dual.clip, 1);
        ASSERT_EQ(uint64_t(1), decode(dual.clip, 1).repairs);
        ASSERT_EQ(uint64_t(unreadable), decode(dual.clip, 1).repairs);
    }
}

// The three times of a Fast Dual ISO run belong to the whole process. The renderer reads them after its own run, and a sampler can work
// beside it. A copy did no Fast work, so it writes none of them. A real run sets all three to zero and then to its own, as on master.
// RED on 75301356f: after the copy the three times of playback are zero.
TEST(LookAssistSamplerFrameReuse, ACopyLeavesTheFastDualIsoTimesOfPlaybackAlone)
{
    const auto times = [] {
        return std::make_tuple(llrpGetLastDualIsoPreviewHistogramMilliseconds(), llrpGetLastDualIsoPreviewRegressionMilliseconds(),
                               llrpGetLastDualIsoPreviewRowscaleMilliseconds());
    };
    const auto allPublished = [] {
        ASSERT_TRUE(llrpGetLastDualIsoPreviewHistogramMilliseconds() > 0.0);
        ASSERT_TRUE(llrpGetLastDualIsoPreviewRegressionMilliseconds() > 0.0);
        ASSERT_TRUE(llrpGetLastDualIsoPreviewRowscaleMilliseconds() > 0.0);
    };
    const auto allZero = [] {
        ASSERT_EQ(0.0, llrpGetLastDualIsoPreviewHistogramMilliseconds());
        ASSERT_EQ(0.0, llrpGetLastDualIsoPreviewRegressionMilliseconds());
        ASSERT_EQ(0.0, llrpGetLastDualIsoPreviewRowscaleMilliseconds());
    };
    DualIsoClip sampled(tinyFixture), playback(tinyFixture);
    ASSERT_TRUE(sampled.clip != nullptr && playback.clip != nullptr);
    sampled.clip->llrawproc->dual_iso = playback.clip->llrawproc->dual_iso = DISO_FAST;
    const Armed armed(sampled.clip, 1);
    ASSERT_EQ(uint64_t(1), decode(sampled.clip, 1).repairs);

    // Playback publishes on its own thread, through its own entry. Then the sampler takes its copy, and then playback reads.
    int failed = 1;
    std::thread([&] {
        std::vector<uint16_t> bayer(size_t(playback.clip->RAWI.xRes) * playback.clip->RAWI.yRes);
        int shift = 0;
        failed = getMlvRawFrameProcessedUint16(playback.clip, 0, bayer.data(), &shift);
    }).join();
    ASSERT_EQ(0, failed);
    allPublished();
    const auto published = times();
    ASSERT_EQ(uint64_t(0), decode(sampled.clip, 1).repairs);
    ASSERT_TRUE(times() == published);

    // Real runs, here of a frame that is not kept: one without Dual ISO leaves three zeros, and a Fast one its own times.
    playback.clip->llrawproc->dual_iso = DISO_OFF;
    ASSERT_EQ(uint64_t(1), decode(playback.clip, 0).repairs);
    allZero();
    ASSERT_EQ(uint64_t(0), decode(sampled.clip, 1).repairs);
    allZero();   // nor does a copy bring back those of its frame's own run
    ASSERT_EQ(uint64_t(1), decode(sampled.clip, 0).repairs);
    allPublished();
}

#ifdef Q_OS_WIN

namespace {

// What one thread of this program asks malloc, calloc and realloc for, and how much of it that thread holds. One request can find the
// memory scarce: the first one of scarceBytes fails when the thread would then hold more than scarceLimit. After it there is enough.
struct Asked
{
    size_t bytes;
    long long held;   // before this request
};

struct ThreadMemory
{
    std::atomic<DWORD> thread{0};   // 0: nothing is counted
    Asked asked[1 << 16];
    size_t count;
    long long held;
    size_t scarceBytes;
    long long scarceLimit;
    int refused;

    bool here() const
    {
        const DWORD counted = thread.load(std::memory_order_relaxed);
        return counted != 0 && counted == GetCurrentThreadId();
    }
    void start(size_t bytes = 0, long long limit = 0)
    {
        count = 0;
        held = 0;
        scarceBytes = bytes;
        scarceLimit = limit;
        refused = 0;
        thread = GetCurrentThreadId();
    }
    void stop() { thread = 0; }
    bool refuses(size_t bytes)
    {
        if (count < std::size(asked)) asked[count] = {bytes, held};
        ++count;
        if (!scarceBytes || bytes != scarceBytes) return false;
        scarceBytes = 0;
        if (held + static_cast<long long>(bytes) <= scarceLimit) return false;
        ++refused;
        return true;
    }
    void *got(void *memory)
    {
        if (memory) held += static_cast<long long>(_msize(memory));
        return memory;
    }
    void leaves(void *memory) { if (memory) held -= static_cast<long long>(_msize(memory)); }
};
ThreadMemory threadMemory;

} // namespace

// malloc itself is wrapped in curve_engine_faults.cpp, which calls these two.
bool look_assist_sampler_faults::refusesMalloc(size_t bytes) { return threadMemory.here() && threadMemory.refuses(bytes); }
void look_assist_sampler_faults::gotFromMalloc(void *memory) { if (threadMemory.here()) threadMemory.got(memory); }

extern "C" void *__real_calloc(size_t, size_t);
extern "C" void *__real_realloc(void *, size_t);
extern "C" void __real_free(void *);

extern "C" void *__wrap_calloc(size_t count, size_t size)
{
    if (!threadMemory.here()) return __real_calloc(count, size);
    return threadMemory.refuses(count * size) ? nullptr : threadMemory.got(__real_calloc(count, size));
}
extern "C" void *__wrap_realloc(void *memory, size_t bytes)
{
    if (!threadMemory.here()) return __real_realloc(memory, bytes);
    if (threadMemory.refuses(bytes)) return nullptr;
    const long long before = threadMemory.held;
    threadMemory.leaves(memory);
    void *const moved = __real_realloc(memory, bytes);
    if (!moved && bytes) threadMemory.held = before;   // the old block is still there
    return threadMemory.got(moved);
}
extern "C" void __wrap_free(void *memory)
{
    if (threadMemory.here()) threadMemory.leaves(memory);
    __real_free(memory);
}

namespace {

// Frame 1 of patchAnchor, which gets a white balance patch, with the memory that its sample asks for.
struct CountedSample
{
    std::string curve;
    std::vector<Asked> asked;
    int refused = 0;
};

CountedSample countedSample(DualIsoClip &dual, int mode, size_t scarceBytes = 0, long long scarceLimit = 0)
{
    const ReuseMode set(mode);
    LookAssistDynamicConfig config;
    config.sampleIntervalSeconds = 0.01;
    LookAssistKeyframeCurve curve;
    const bool ok = ReceiptApplier::sampleDynamicLookAssistCurve(
        dual.clip, dual.proc, 0, 1, patchAnchor, LookAssistWhiteBalanceBounds{}, 4, 1, config, &curve, std::function<bool()>(),
        [&](int completed, int) {   // 1: after the anchor, 2: after frame 1
            if (completed == 1) threadMemory.start(scarceBytes, scarceLimit);
            else threadMemory.stop();
        });
    threadMemory.stop();
    ASSERT_TRUE(ok);
    ASSERT_TRUE(threadMemory.count <= std::size(threadMemory.asked));
    return {curve.serialize().toStdString(), std::vector<Asked>(threadMemory.asked, threadMemory.asked + threadMemory.count),
            threadMemory.refused};
}

} // namespace

// RED on b30b1cee: the kept frame has 8201088 bytes of its own, so the picture for the patch solve gets no memory where it gets some
// without the store, and the sample is valid with the balance of its anchor.
TEST(LookAssistSamplerFrameReuse, AKeptFrameNeverTakesThePatchItsMemory)
{
    DualIsoClip dual(tinyFixture);
    ASSERT_TRUE(dual.clip != nullptr);
    const size_t pixels = size_t(dual.clip->RAWI.xRes) * dual.clip->RAWI.yRes;
    ASSERT_EQ(size_t(1808 * 2268), pixels);
    const size_t picture = pixels * 3 * sizeof(uint16_t);   // 24603264 bytes: the picture of the patch solve
    countedSample(dual, MLV_ANALYSIS_FRAME_REUSE_OFF);      // what a thread keeps between two frames is there from here on
    const CountedSample enough = countedSample(dual, MLV_ANALYSIS_FRAME_REUSE_OFF);
    long long limit = 0;
    int pictures = 0;
    for (const Asked &request : enough.asked)
        if (request.bytes == picture && ++pictures == 1) limit = request.held + static_cast<long long>(picture);
    ASSERT_EQ(1, pictures);

    // Just enough for a sample without the store, and one byte less, which is too little for both.
    std::string curves[2];
    for (const int missing : {0, 1})
    {
        const CountedSample without = countedSample(dual, MLV_ANALYSIS_FRAME_REUSE_OFF, picture, limit - missing);
        const CountedSample kept = countedSample(dual, MLV_ANALYSIS_FRAME_REUSE_ON, picture, limit - missing);
        ASSERT_EQ(missing, without.refused);
        ASSERT_EQ(missing, kept.refused);
        ASSERT_EQ(without.curve, kept.curve);
        curves[missing] = without.curve;
    }
    ASSERT_EQ(enough.curve, curves[0]);
    ASSERT_FALSE(curves[0] == curves[1]);   // so the patch solve did change the grade
}

// Every request of a sample, and not only the one above, finds at least as much memory with the store as without it: the requests are the
// same ones in the same order, without those of the second repair, and the thread holds no more at any of them.
// RED on b30b1cee: from the kept frame on, the thread holds its bytes as well.
TEST(LookAssistSamplerFrameReuse, NoRequestOfASampleFindsLessMemoryWithTheStore)
{
    DualIsoClip dual(tinyFixture);
    ASSERT_TRUE(dual.clip != nullptr);
    countedSample(dual, MLV_ANALYSIS_FRAME_REUSE_OFF);
    const std::vector<Asked> without = countedSample(dual, MLV_ANALYSIS_FRAME_REUSE_OFF).asked;
    const std::vector<Asked> kept = countedSample(dual, MLV_ANALYSIS_FRAME_REUSE_ON).asked;
    const auto noWorse = [](const Asked &with, const Asked &base) { return with.bytes == base.bytes && with.held <= base.held; };
    size_t first = 0, last = 0;
    while (first < kept.size() && first < without.size() && noWorse(kept[first], without[first])) ++first;
    while (last < kept.size() - first && noWorse(kept[kept.size() - 1 - last], without[without.size() - 1 - last])) ++last;
    printf("requests without=%zu kept=%zu first=%zu last=%zu\n", without.size(), kept.size(), first, last);
    ASSERT_TRUE(kept.size() > 0 && kept.size() < without.size());
    ASSERT_EQ(kept.size(), first + last);

    // A thread that has no buffer for a kept frame gets none for it. It decodes again.
    Decode decodes[2];
    size_t requests[2] = {0, 0};
    std::thread([&] {
        decode(dual.clip, 1);   // what a thread keeps between two frames
        const Armed armed(dual.clip, 1);
        for (int pass : {0, 1})
        {
            threadMemory.start();
            decodes[pass] = decode(dual.clip, 1);
            threadMemory.stop();
            requests[pass] = threadMemory.count;
        }
    }).join();
    ASSERT_EQ(uint64_t(1), decodes[1].repairs);
    ASSERT_TRUE(decodes[1].sameFrame(decodes[0]));
    ASSERT_EQ(requests[0], requests[1]);

    // malloc itself, which curve_engine_faults.cpp wraps for this file, asks here too and can be refused.
    threadMemory.start(4321);
    void *volatile refused = malloc(4321);
    threadMemory.stop();
    free(refused);
    ASSERT_EQ(1, threadMemory.refused);
}

#endif // Q_OS_WIN

// A sample that ends early, between its thumbnail and its patch solve, leaves nothing armed on the thread.
TEST(LookAssistSamplerFrameReuse, ASampleThatEndsEarlyLeavesNothingBehind)
{
    DualIsoClip dual(tinyFixture);
    ASSERT_TRUE(dual.clip != nullptr);
    bool anchorDone = false;
    llrpResetDebugRunCount();
    LookAssistDynamicConfig config;
    config.sampleIntervalSeconds = 0.01;
    LookAssistKeyframeCurve curve;
    const bool ok = ReceiptApplier::sampleDynamicLookAssistCurve(
        dual.clip, dual.proc, 0, 1, patchAnchor, LookAssistWhiteBalanceBounds{}, 4, 1, config, &curve,
        [&] { return anchorDone && llrpGetDebugRunCount() > 0; },
        [&](int completed, int) { if (completed == 1) { llrpResetDebugRunCount(); anchorDone = true; } });
    ASSERT_FALSE(ok);
    ASSERT_EQ(uint64_t(1), llrpGetDebugRunCount());   // the thumbnail's repair was made, the patch solve was not started
    ASSERT_EQ(uint64_t(1), decode(dual.clip, 1).repairs);
}
