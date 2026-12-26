// ASYNC-SINGLEFRAME-1141-1: a Dynamic Look Assist result that meets a single-frame export, with the real sampler, pump and
// landing helper (platform/qt/ExportClipHold.h). The sampler needs the clip-open functions, so these cases are here and not
// in the console suite. The jobs name no clip: the sampler then reports a failed sampling, which it delivers over the same
// queued callback and with the same generation as a curve.
#include "../common/minitest.h"

#include "../../platform/qt/DynamicLookAssistSampler.h"
#include "../../platform/qt/ExportClipHold.h"

#include <QCoreApplication>
#include <QObject>

#include <functional>
#include <vector>

using look_assist_pump::AnalysisPump;
using look_assist_pump::AnalysisWorker;

namespace
{

using Result = DynamicLookAssistSampler::Result;

struct Landings
{
    std::vector<uint64_t> generations;
    std::vector<const void *> identities;
};

uint64_t startSampling( DynamicLookAssistSampler &sampler, AnalysisPump &pump, QObject &receiver, const void *identity,
                        Landings &landings )
{
    DynamicLookAssistSampler::Job job;
    job.receiptIdentity = identity;
    return sampler.start( job, &receiver,
                          export_clip_hold::heldSamplerLanding( pump, sampler, [&landings]( const Result &result )
    {
        landings.generations.push_back( result.generation );
        landings.identities.push_back( result.receiptIdentity );
    } ) );
}

// The worker has queued the callback, and the event loop (the dialog's, in the app) delivers it.
bool deliver( DynamicLookAssistSampler &sampler )
{
    const bool idle = sampler.waitForIdle( 30000 );
    QCoreApplication::processEvents();
    return idle;
}

} // namespace

// Case 1, with a real generation.
TEST(LookAssistDynamicPipeline, ASamplerResultThatArrivesDuringAnExportLandsOnceAfterIt)
{
    AnalysisPump pump;
    DynamicLookAssistSampler sampler;
    QObject receiver;
    bool exportInProgress = false;
    const int receipt = 0;
    Landings landings;

    // Control: with no export the result lands at once, so what the hold does below is the hold's doing.
    startSampling( sampler, pump, receiver, &receipt, landings );
    ASSERT_TRUE( deliver( sampler ) );
    ASSERT_EQ( 1, static_cast<int>( landings.generations.size() ) );

    const uint64_t generation = startSampling( sampler, pump, receiver, &receipt, landings );
    export_clip_hold::DialogHold hold( pump, exportInProgress );
    ASSERT_TRUE( deliver( sampler ) );
    ASSERT_EQ( 1, static_cast<int>( landings.generations.size() ) );
    export_clip_hold::runHeld( hold.release() );
    ASSERT_EQ( 2, static_cast<int>( landings.generations.size() ) );
    ASSERT_EQ( generation, landings.generations.back() );
    ASSERT_TRUE( landings.identities.back() == &receipt );
    QCoreApplication::processEvents();
    ASSERT_TRUE( pump.releaseExternalHold().isEmpty() );
    ASSERT_EQ( 2, static_cast<int>( landings.generations.size() ) );
}

// Case 2: the clip changes (which cancels the sampler) or a newer sampling starts while the result is held.
TEST(LookAssistDynamicPipeline, AHeldSamplerResultOfAnEarlierClipNeverLands)
{
    AnalysisPump pump;
    DynamicLookAssistSampler sampler;
    QObject receiver;
    bool exportInProgress = false;
    const int firstReceipt = 0;
    const int secondReceipt = 0;
    Landings landings;

    startSampling( sampler, pump, receiver, &firstReceipt, landings );
    {
        export_clip_hold::DialogHold hold( pump, exportInProgress );
        ASSERT_TRUE( deliver( sampler ) );
        sampler.cancel();
        const auto held = hold.release();
        ASSERT_EQ( 1, static_cast<int>( held.size() ) );   // it was held, so the drop below is the generation's doing
        export_clip_hold::runHeld( held );
    }
    ASSERT_TRUE( landings.generations.empty() );
    ASSERT_TRUE( pump.releaseExternalHold().isEmpty() );   // dropped, not kept for later

    // The next clip's result lands, and only that one.
    startSampling( sampler, pump, receiver, &firstReceipt, landings );
    uint64_t newer = 0;
    {
        export_clip_hold::DialogHold hold( pump, exportInProgress );
        ASSERT_TRUE( deliver( sampler ) );
        newer = startSampling( sampler, pump, receiver, &secondReceipt, landings );
        ASSERT_TRUE( deliver( sampler ) );
        const auto held = hold.release();
        ASSERT_EQ( 2, static_cast<int>( held.size() ) );
        export_clip_hold::runHeld( held );
    }
    ASSERT_EQ( 1, static_cast<int>( landings.generations.size() ) );
    ASSERT_EQ( newer, landings.generations.front() );
    ASSERT_TRUE( landings.identities.front() == &secondReceipt );
}

// Case 3: an analysis session held the result, and it is handed back while an export is open. The sampler has dropped the
// callback by then; the receiver it was delivered to is gone too.
TEST(LookAssistDynamicPipeline, ASamplerResultHeldByASessionThatMeetsAnExportLandsOnceAfterIt)
{
    AnalysisPump pump;
    AnalysisWorker worker;
    DynamicLookAssistSampler sampler;
    bool exportInProgress = false;
    const int receipt = 0;
    Landings landings;
    QVector<std::function<void()>> fromSession;
    {
        QObject receiver;
        startSampling( sampler, pump, receiver, &receipt, landings );
        ASSERT_TRUE( sampler.waitForIdle( 30000 ) );
        pump.beginSession( &worker );
        QCoreApplication::processEvents();
        fromSession = pump.endSession();
    }
    ASSERT_EQ( 1, static_cast<int>( fromSession.size() ) );
    export_clip_hold::DialogHold hold( pump, exportInProgress );
    export_clip_hold::runHeld( fromSession );
    fromSession.clear();
    ASSERT_TRUE( landings.generations.empty() );
    const auto held = hold.release();
    ASSERT_EQ( 1, static_cast<int>( held.size() ) );
    export_clip_hold::runHeld( held );
    // The receiver's end moved the sampler on, as a clip change does, so the late result changes nothing.
    ASSERT_TRUE( landings.generations.empty() );
    ASSERT_TRUE( pump.releaseExternalHold().isEmpty() );

    // The same way back with the receiver alive: it lands once.
    QObject receiver;
    startSampling( sampler, pump, receiver, &receipt, landings );
    ASSERT_TRUE( sampler.waitForIdle( 30000 ) );
    pump.beginSession( &worker );
    QCoreApplication::processEvents();
    fromSession = pump.endSession();
    ASSERT_EQ( 1, static_cast<int>( fromSession.size() ) );
    export_clip_hold::DialogHold secondHold( pump, exportInProgress );
    export_clip_hold::runHeld( fromSession );
    fromSession.clear();
    ASSERT_TRUE( landings.generations.empty() );
    export_clip_hold::runHeld( secondHold.release() );
    ASSERT_EQ( 1, static_cast<int>( landings.generations.size() ) );
}
