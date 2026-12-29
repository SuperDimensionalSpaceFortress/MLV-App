// PLAYBACK-STARTUP-WAIT-PREWARM-1 r2 (both keys' blocker on 8f64fe85): the held-sink audio start, driven against a
// simulated WASAPI pull sink. The simulation keeps 1 ms slots: a ring the gate fills (Qt's ringbuffer, 170 ms) and a
// host buffer the device plays from, refilled every 10 ms period (Qt 6.10 QWASAPIAudioSinkStream). Open, close and
// resume are blocking calls that advance the clock with the device not running, the way IAudioClient::Start did on
// Bachelor (0.3-0.63 s). The A/V offset is read from what the simulated device actually plays, not from the engine.
#include "../common/minitest.h"

#include "../../platform/qt/PlaybackAudioStartPolicy.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <limits>
#include <string>
#include <thread>

using playback_audio_start::SinkPort;
using playback_audio_start::StartEngine;
using playback_audio_start::StartReport;

namespace
{

constexpr double kFps = 24000.0 / 1001.0; // 23.976
constexpr double kSilence = -1.0;

class SimulatedSink : public SinkPort
{
public:
    int hostSlots = 46;          // Bachelor's first fill (r1: processedUSecs 46.6 ms on the fast-resume legs)
    int ringSlots = 170;         // 32768 bytes at 48 kHz stereo 16-bit
    int periodMs = 10;
    double openCostMs = 300.0;
    double resumeCostMs = 0.5;
    const char *unhealthy = nullptr;

    int opens = 0;
    int closes = 0;
    int suspends = 0;
    int resumes = 0;

    double clock = 0.0;
    double lastAudibleAt = -1.0;
    double lastAudible = kSilence;

    void advance( double ms )
    {
        for( int i = 0; i < static_cast<int>( ms ); ++i ) tick();
    }

    double nowMs() override { return clock; }

    bool open( double primeMs ) override
    {
        ++opens;
        idle( openCostMs );
        m_host.clear();
        m_ring.clear();
        m_processed = 0.0;
        m_served = 0.0;
        m_gateOpen = false;
        m_primeLeft = primeMs;
        pull();
        refill();          // fillInitialHostBuffer
        m_running = true;  // IAudioClient::Start
        return true;
    }

    void close() override
    {
        ++closes;
        m_running = false;
        m_host.clear();
        m_ring.clear();
        m_gateOpen = false;
        m_primeLeft = 0.0;
    }

    void suspend() override
    {
        ++suspends;
        m_running = false;
    }

    void resume() override
    {
        ++resumes;
        idle( resumeCostMs );
        m_running = true;
    }

    void silence() override
    {
        m_gateOpen = false;
        m_primeLeft = 0.0;
    }

    void handOver( double contentMs ) override
    {
        m_gateOpen = true;
        m_gatePos = std::floor( contentMs );
        m_openPos = m_gatePos;
        pull(); // readyRead: Qt pulls at once
    }

    double processedMs() override { return m_processed; }
    double servedMs() override { return m_served; }
    const char *unhealthyReason() override { return unhealthy; }
    // r3 (adversary pass 7 A3): the content the gate served since its newest open
    double contentServedSinceOpenMs() override { return m_gateOpen ? m_gatePos - m_openPos : 0.0; }

private:
    void idle( double ms )
    {
        const bool was = m_running;
        m_running = false;
        advance( ms );
        m_running = was;
    }

    void tick()
    {
        clock += 1.0;
        if( !m_running ) return;
        if( !m_host.empty() )
        {
            lastAudible = m_host.front();
            lastAudibleAt = clock;
            m_host.pop_front();
        }
        if( static_cast<long long>( clock ) % periodMs == 0 ) refill();
    }

    void refill()
    {
        while( static_cast<int>( m_host.size() ) < hostSlots )
        {
            if( !m_ring.empty() )
            {
                m_host.push_back( m_ring.front() );
                m_ring.pop_front();
                m_processed += 1.0;
            }
            else
            {
                m_host.push_back( kSilence ); // AUDCLNT_BUFFERFLAGS_SILENT, not counted as processed
            }
        }
        pull();
    }

    void pull()
    {
        while( static_cast<int>( m_ring.size() ) < ringSlots )
        {
            if( m_gateOpen )
            {
                m_ring.push_back( m_gatePos );
                m_gatePos += 1.0;
                m_served += 1.0;
            }
            else if( m_primeLeft >= 1.0 )
            {
                m_ring.push_back( kSilence );
                m_primeLeft -= 1.0;
                m_served += 1.0;
            }
            else
            {
                break;
            }
        }
    }

    bool m_running = false;
    bool m_gateOpen = false;
    double m_gatePos = 0.0;
    double m_openPos = 0.0;
    double m_primeLeft = 0.0;
    double m_processed = 0.0;
    double m_served = 0.0;
    std::deque<double> m_host;
    std::deque<double> m_ring;
};

// What the simulated device plays now, minus where the video timeline is: frame \a frame was presented at \a presentMs.
double playedOffsetMs( const SimulatedSink &sink, int frame, double presentMs )
{
    const double videoMs = frame * 1000.0 / kFps + ( sink.lastAudibleAt - presentMs );
    return sink.lastAudible - videoMs;
}

} // namespace

TEST(PlaybackAudioStartEngine, APreparedFrameZeroWhoseResumeTakes600MsStaysWithin45Ms)
{
    // sol's catalogue row: prepared frame 0, prompt sync dispatch, resume takes 600 ms -> |A/V offset| <= 45 ms
    SimulatedSink sink;
    StartEngine engine(sink);
    engine.setFps(kFps);
    ASSERT_TRUE(engine.prepare());
    sink.advance(5000.0);
    engine.holdExpired();                 // held long enough to be suspended: the slow path
    ASSERT_TRUE(engine.isSuspended());
    sink.resumeCostMs = 600.0;
    const double presentMs = sink.clock;
    sink.advance(2.0);                    // prompt dispatch
    const StartReport report = engine.sync(0, presentMs);
    ASSERT_EQ(std::string("prepared"), std::string(report.mode));
    ASSERT_EQ(std::string("resumed"), std::string(report.sink));
    ASSERT_NEAR(600.0, report.resumeMs, 1.0);
    sink.advance(800.0);
    ASSERT_TRUE(sink.lastAudible >= 0.0);
    const double offset = playedOffsetMs(sink, 0, presentMs);
    ASSERT_TRUE(std::fabs(offset) <= 45.0);
    // the printed audible reading agrees with what plays
    ASSERT_TRUE(std::fabs(report.avOffsetAudibleMs - offset) <= 15.0);
}

TEST(PlaybackAudioStartEngine, AHeldSinkIsRunningSoTheFirstPresentHasNoDeviceCallAndStaysInSync)
{
    SimulatedSink sink;
    StartEngine engine(sink);
    engine.setFps(kFps);
    ASSERT_TRUE(engine.prepare());
    ASSERT_NEAR(46.0, engine.hostBufferMs(), 1e-9); // measured from the zeros of the first fill
    sink.advance(3000.0);
    const double presentMs = sink.clock;
    sink.advance(3.0);
    const StartReport report = engine.sync(120, presentMs);
    ASSERT_EQ(std::string("running"), std::string(report.sink));
    ASSERT_EQ(0, sink.resumes);
    ASSERT_EQ(1, sink.opens);
    ASSERT_NEAR(0.0, report.resumeMs, 1e-9);
    sink.advance(500.0);
    ASSERT_TRUE(std::fabs(playedOffsetMs(sink, 120, presentMs)) <= 45.0);
}

TEST(PlaybackAudioStartEngine, AStopPostedDuringTheReopenWinsTheHandover)
{
    // PLAYBACK-AV-SYNC-CONTINUOUS-1 (adversary A6 on 5a8f73b3): Drop Frame toggled off (a stop posted) while the sync's
    // re-open blocks for 300 ms: the session is asked again right before the handover, so the gate never opens for it
    SimulatedSink sink;
    StartEngine engine(sink);
    engine.setFps(kFps);
    sink.openCostMs = 300.0;   // never prepared: this sync re-opens
    const double presentMs = sink.clock;
    const double stopAt = presentMs + 10.0;
    const StartReport report = engine.sync(48, presentMs, [&]() { return sink.clock < stopAt; });
    ASSERT_EQ(std::string("stale"), std::string(report.sink));
    ASSERT_FALSE(engine.isPlaying());
    ASSERT_EQ(1, sink.opens);
    sink.advance(500.0);
    ASSERT_TRUE(sink.lastAudible <= 0.0);   // nothing but the silent prime ever reached the device
    // and the two-argument sync is the same handover as before (always current)
    SimulatedSink live;
    StartEngine liveEngine(live);
    liveEngine.setFps(kFps);
    const StartReport liveReport = liveEngine.sync(48, live.clock);
    ASSERT_EQ(std::string("opened"), std::string(liveReport.sink));
    ASSERT_TRUE(liveEngine.isPlaying());
}

TEST(PlaybackAudioStartEngine, AStopPostedAfterTheLatencyReadStillWinsTheHandover)
{
    // PLAYBACK-AV-SYNC-CONTINUOUS-1 (adversary A4 on 2e678116): the stop lands while the engine reads the sink's
    // latency, after the reopen: the session is asked as the last step before the gate opens.
    // r2 (deliberate re-pin, adversary pass 4 A7 on 50f4cb3f): the latency and the handover time are read INSIDE the commit,
    // after its session check (the gate open is timed after every sink read). A stop landing during those reads is
    // ordered after the handover (SessionStamp::invalidate waits for the commit; its queued silence follows): handed
    // over. A stop before the commit still wins (the reopen row above, and the stale case below).
    // r3 (deliberate re-pin, adversary pass 6 A4 on b881e24b): the reads run OUTSIDE the commit again (a stop's invalidate()
    // must never wait for a device read), so a stop landing during the latency read precedes the commit and wins, as the
    // row's name says: nothing is handed over.
    struct StopDuringLatencyRead : public SimulatedSink
    {
        bool *current = nullptr;
        double processedMs() override
        {
            if( current ) *current = false;
            return SimulatedSink::processedMs();
        }
    };
    bool current = true;
    StopDuringLatencyRead sink;
    StartEngine engine(sink);
    engine.setFps(kFps);
    engine.prepare();
    sink.advance(1000.0);
    sink.current = &current;   // armed only for the sync's own latency read
    const StartReport report = engine.sync(48, sink.clock, [&]() { return current; });
    ASSERT_FALSE(current);     // the stop landed during the latency read, before the commit
    ASSERT_FALSE(report.handedOver);
    ASSERT_EQ(std::string("stale"), std::string(report.sink));
    engine.stop();
    ASSERT_FALSE(engine.isPlaying());
    // a stop already in when the commit starts wins: nothing is handed over
    const StartReport stale = engine.sync(60, sink.clock, [&]() { return current; });
    ASSERT_EQ(std::string("stale"), std::string(stale.sink));
    ASSERT_FALSE(stale.handedOver);
    ASSERT_FALSE(engine.isPlaying());
}

TEST(PlaybackAudioStartEngine, AResumeAboveTheSlackReanchorsAtAnyFrame)
{
    // fable's catalogue row: a prepared resume_lag above the slack must still land within the slack
    for( double resumeMs : { 287.0, 450.0, 633.0 } )
    {
        SimulatedSink sink;
        StartEngine engine(sink);
        engine.setFps(kFps);
        engine.prepare();
        sink.advance(2000.0);
        engine.holdExpired();
        sink.resumeCostMs = resumeMs;
        const double presentMs = sink.clock;
        sink.advance(1.0);
        const StartReport report = engine.sync(240, presentMs);
        ASSERT_TRUE(report.resumeLagMs > playback_audio_start::kAudioResumeSlackMs);
        sink.advance(700.0);
        ASSERT_TRUE(std::fabs(playedOffsetMs(sink, 240, presentMs)) <= 45.0);
    }
}

TEST(PlaybackAudioStartEngine, AnUnhealthyHeldSinkIsReopenedAndStillLandsOnTheTimeline)
{
    // r2 row b: a device change or stream error between the prepare and the first present re-opens
    SimulatedSink sink;
    StartEngine engine(sink);
    engine.setFps(kFps);
    engine.prepare();
    sink.advance(1000.0);
    sink.unhealthy = "device_changed";
    sink.openCostMs = 600.0;
    const double presentMs = sink.clock;
    const StartReport report = engine.sync(48, presentMs);
    sink.unhealthy = nullptr;
    ASSERT_EQ(std::string("reopen"), std::string(report.mode));
    ASSERT_EQ(std::string("device_changed"), std::string(report.health));
    ASSERT_EQ(std::string("opened"), std::string(report.sink));
    ASSERT_EQ(2, sink.opens);
    ASSERT_EQ(1, sink.closes);
    ASSERT_NEAR(600.0, report.reopenMs, 1.0);
    sink.advance(500.0);
    ASSERT_TRUE(std::fabs(playedOffsetMs(sink, 48, presentMs)) <= 45.0);
}

TEST(PlaybackAudioStartEngine, StopKeepsTheSinkHeldAndAPausePlayCycleNeverReopens)
{
    SimulatedSink sink;
    StartEngine engine(sink);
    engine.setFps(kFps);
    engine.prepare();
    sink.advance(500.0);
    double presentMs = sink.clock;
    engine.sync(10, presentMs);
    sink.advance(1000.0);
    engine.stop();                         // pause: the gate closes, the sink keeps running
    ASSERT_TRUE(engine.isOpen());
    ASSERT_EQ(0, sink.closes);
    ASSERT_FALSE(engine.prepare());        // the paused present at another frame keeps it
    ASSERT_EQ(1, sink.opens);
    sink.advance(60.0);                    // Play again while the old content is still queued
    presentMs = sink.clock;
    const StartReport report = engine.sync(400, presentMs);
    ASSERT_EQ(std::string("running"), std::string(report.sink));
    ASSERT_TRUE(report.outLatencyMs > 46.0); // the queued tail of the old content is ahead of it
    sink.advance(600.0);
    ASSERT_TRUE(std::fabs(playedOffsetMs(sink, 400, presentMs)) <= 45.0);
}

TEST(PlaybackAudioStartEngine, AHeldSinkSuspendsOnlyAfterTheHoldAndThePlayAtPrepareResumesIt)
{
    SimulatedSink sink;
    StartEngine engine(sink);
    engine.prepare();
    engine.holdExpired();
    ASSERT_TRUE(engine.isSuspended());
    ASSERT_EQ(1, sink.suspends);
    engine.holdExpired();                  // once
    ASSERT_EQ(1, sink.suspends);
    ASSERT_FALSE(engine.prepare());        // Play's prepare resumes it off the first present's path
    ASSERT_FALSE(engine.isSuspended());
    ASSERT_EQ(1, sink.resumes);
    engine.reset();
    ASSERT_FALSE(engine.isOpen());
    ASSERT_EQ(1, sink.closes);
}

TEST(PlaybackAudioStartEngine, ThePrintedReadingsAreTheR1FormulaAndItsAudibleCorrection)
{
    SimulatedSink sink;
    StartEngine engine(sink);
    engine.setFps(kFps);
    engine.prepare();
    sink.advance(400.0);
    const double presentMs = sink.clock;
    sink.advance(4.0);
    const StartReport report = engine.sync(0, presentMs);
    // r1's quantity takes the handover as the moment of sound: the content is ahead by the output latency
    ASSERT_NEAR(report.outLatencyMs, report.avOffsetEstMs, 1e-6);
    ASSERT_NEAR(0.0, report.avOffsetAudibleMs, 1e-6);
    ASSERT_NEAR(4.0, report.resumeLagMs, 1e-9);
    ASSERT_EQ(static_cast<int>(std::floor((4.0 + report.outLatencyMs) * kFps / 1000.0)), report.seekFrame);
}

TEST(PlaybackAudioStartSession, AStopInvalidatesASyncPostedBeforeIt)
{
    // r2 row c: Play, the first present posts a sync, Pause before the audio thread runs it -> no blip
    playback_audio_start::SessionStamp stamp;
    const auto posted = stamp.current();
    ASSERT_TRUE(stamp.isCurrent(posted));
    stamp.invalidate();
    ASSERT_FALSE(stamp.isCurrent(posted));
    ASSERT_TRUE(stamp.isCurrent(stamp.current()));
}

// PLAYBACK-AV-SYNC-CONTINUOUS-1 r2, adversary A1 on 2a06342c: after a sync that played, the device changes and its re-open
// fails in the same session. The failed sync is not playing and did not hand anything over, so its ticket never lands.
TEST(PlaybackAudioStartEngine, R2A1_AFailedReopenAfterAPlayingSyncHandsNothingOver)
{
    struct FailingOpen : public SimulatedSink
    {
        bool failOpen = false;
        bool open( double primeMs ) override
        {
            if( !failOpen ) return SimulatedSink::open( primeMs );
            ++opens;
            return false;
        }
    };
    FailingOpen sink;
    StartEngine engine(sink);
    engine.setFps(25.0);
    engine.prepare();
    sink.advance(1000.0);
    const StartReport first = engine.sync(100, sink.clock);
    ASSERT_TRUE(first.handedOver);
    ASSERT_TRUE(engine.isPlaying());
    sink.advance(500.0);
    sink.unhealthy = "device_changed";
    sink.failOpen = true;
    const StartReport second = engine.sync(500, sink.clock);
    ASSERT_EQ(std::string("failed"), std::string(second.sink));
    ASSERT_FALSE(second.handedOver);
    ASSERT_FALSE(engine.isPlaying());
    // and a stale one hands nothing over either
    SimulatedSink live;
    StartEngine liveEngine(live);
    liveEngine.setFps(25.0);
    const StartReport stale = liveEngine.sync(48, live.clock, []() { return false; });
    ASSERT_EQ(std::string("stale"), std::string(stale.sink));
    ASSERT_FALSE(stale.handedOver);
}

// PLAYBACK-AV-SYNC-CONTINUOUS-1 r2, adversary A3 on 2a06342c: the worker passed the session check and is preempted; the GUI
// thread's stop (Drop Frame off) invalidates the session. The check and the gate open are one step: the stop waits for a
// handover already in progress, and every handover after the stop sees it.
TEST(PlaybackAudioStartSession, R2A3_AStopWaitsForAHandoverInProgressAndWinsEveryOneAfter)
{
    // r4 (advisory pass 9 A5 on 75194f5d, CoS #1010 G4): a latch, not a sleep. The worker stays inside the handover until the
    // caller has STARTED its invalidate (whatever the caller's scheduling), then watches up to 500 ms for that invalidate to
    // return. A lock that holds can never let it return while the worker is inside; one that does not returns at once.
    playback_audio_start::SessionStamp stamp;
    const auto posted = stamp.current();
    // (r4 fix iteration 1, deliberate re-pin for adversary pass 10 A5 on 652ebb4e: a stop waits for a handover in progress
    // only up to kInvalidateWaitMs, so Pause never blocks the GUI on a descheduled audio worker; R4P10A5. A handover that
    // outlasts the wait finishes on the audio thread, and the stop's queued silence follows it there. What stays pinned here:
    // the stop is published before it waits, and no handover checked after it ever opens.)
    std::atomic<bool> inside { false };
    std::atomic<bool> invalidated { false };
    bool sawTheStopAfterIt = false;
    std::thread worker( [&]()
    {
        stamp.runIfCurrent( posted, [&]()
        {
            inside.store( true );
            const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds( 2000 );
            while( !invalidated.load() && std::chrono::steady_clock::now() < until ) std::this_thread::yield();
            sawTheStopAfterIt = !stamp.isCurrent( posted );
        } );
    } );
    const auto insideBy = std::chrono::steady_clock::now() + std::chrono::milliseconds( 5000 );
    while( !inside.load() && std::chrono::steady_clock::now() < insideBy ) std::this_thread::yield();
    ASSERT_TRUE(inside.load());
    stamp.invalidate();
    invalidated.store( true );
    worker.join();
    ASSERT_TRUE(sawTheStopAfterIt);
    bool ran = false;
    ASSERT_FALSE(stamp.runIfCurrent( posted, [&]() { ran = true; } ));
    ASSERT_FALSE(ran);
    ASSERT_TRUE(stamp.runIfCurrent( stamp.current(), [&]() { ran = true; } ));
    ASSERT_TRUE(ran);
}

// PLAYBACK-AV-SYNC-CONTINUOUS-1 r4 fix iteration 1, adversary pass 10 A5 on 652ebb4e: the audio worker entered the commit (the gate
// open) and is descheduled there; Pause on the GUI thread calls the stop's invalidate(). It returns within kInvalidateWaitMs
// (the GUI never blocks on the audio thread), the stop is already published to the worker, and no later handover opens.
TEST(PlaybackAudioStartSession, R4P10A5_AStopWaitsOnlyBoundedlyForAHandoverInProgress)
{
    playback_audio_start::SessionStamp stamp;
    const auto posted = stamp.current();
    std::atomic<bool> inside { false };
    std::atomic<bool> release { false };
    std::thread worker( [&]()
    {
        stamp.runIfCurrent( posted, [&]()
        {
            inside.store( true );
            const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds( 2000 );
            while( !release.load() && std::chrono::steady_clock::now() < until ) std::this_thread::yield();
        } );
    } );
    const auto insideBy = std::chrono::steady_clock::now() + std::chrono::milliseconds( 5000 );
    while( !inside.load() && std::chrono::steady_clock::now() < insideBy ) std::this_thread::yield();
    ASSERT_TRUE(inside.load());
    const auto before = std::chrono::steady_clock::now();
    stamp.invalidate();
    const auto waitedMs = std::chrono::duration_cast<std::chrono::milliseconds>( std::chrono::steady_clock::now() - before ).count();
    const bool workerStillInside = !release.load();
    release.store( true );
    worker.join();
    ASSERT_TRUE(workerStillInside);
    ASSERT_TRUE(waitedMs < 1000);
    ASSERT_FALSE(stamp.isCurrent( posted ));
    bool ran = false;
    ASSERT_FALSE(stamp.runIfCurrent( posted, [&]() { ran = true; } ));
    ASSERT_FALSE(ran);
}

// PLAYBACK-AV-SYNC-CONTINUOUS-1 r4 fix iteration 2, adversary pass 11 A1 on 489c5da4: the smoke end's session barrier (Play off with
// an awaited resync) while the audio worker sits descheduled inside the commit: the barrier waits at most kBarrierWaitMs and says
// it did not pass (the summary then reports the ticket unsettled); the GUI never blocks on the audio thread.
TEST(PlaybackAudioStartSession, R4P11A1_TheBarrierWaitsOnlyBoundedlyForACommitInProgress)
{
    playback_audio_start::SessionStamp stamp;
    const auto posted = stamp.current();
    std::atomic<bool> inside { false };
    std::atomic<bool> release { false };
    std::thread worker( [&]()
    {
        stamp.runIfCurrent( posted, [&]()
        {
            inside.store( true );
            const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds( 2000 );
            while( !release.load() && std::chrono::steady_clock::now() < until ) std::this_thread::yield();
        } );
    } );
    const auto insideBy = std::chrono::steady_clock::now() + std::chrono::milliseconds( 5000 );
    while( !inside.load() && std::chrono::steady_clock::now() < insideBy ) std::this_thread::yield();
    const bool entered = inside.load();
    const auto before = std::chrono::steady_clock::now();
    const bool passed = entered && stamp.barrier();
    const auto waitedMs = std::chrono::duration_cast<std::chrono::milliseconds>( std::chrono::steady_clock::now() - before ).count();
    release.store( true );
    worker.join();
    ASSERT_TRUE(entered);
    ASSERT_TRUE(waitedMs < 1000);
    ASSERT_FALSE(passed);
    ASSERT_TRUE(stamp.barrier());   // nothing in progress: it passes
    ASSERT_TRUE(stamp.isCurrent( posted ));   // a barrier is no stop
}

// PLAYBACK-AV-SYNC-CONTINUOUS-1 r2, adversary A6 on 2a06342c: the report says when the content is audible (the handover
// plus what was queued ahead of it) and where the clip's audio ends, so the drift check never reads old output from
// before a seek, nor a clock the gate clamped to the end of a PCM track shorter than the clip.
TEST(PlaybackAudioStartEngine, R2A6_TheReportCarriesWhenTheContentIsAudibleAndWhereItEnds)
{
    struct ShortPcm : public SimulatedSink
    {
        double contentEndMs() override { return 1000.0; }
    };
    ShortPcm sink;
    StartEngine engine(sink);
    engine.setFps(25.0);
    engine.prepare();
    sink.advance(1000.0);
    const double presentMs = sink.clock;
    sink.advance(3.0);
    const StartReport report = engine.sync(50, presentMs);   // 2000 ms: past the 1 s of PCM
    ASSERT_TRUE(report.handedOver);
    ASSERT_NEAR(sink.clock, report.handoverMs, 1e-9);
    ASSERT_TRUE(report.outLatencyMs > 0.0);
    ASSERT_NEAR(report.handoverMs + report.outLatencyMs, report.audibleFromMs, 1e-9);
    ASSERT_NEAR(1000.0, report.contentEndMs, 1e-9);
}

// PLAYBACK-AV-SYNC-CONTINUOUS-1 r2, adversary pass 4 A6 on 50f4cb3f: the held sink is suspended; its resume leaves the device
// in error. The engine checks the sink again after the resume and re-opens it, never handing the content to a failed sink.
TEST(PlaybackAudioStartEngine, R2P4A6_AResumeThatLeavesTheSinkInErrorReopensBeforeTheHandover)
{
    struct ResumeFails : public SimulatedSink
    {
        bool armed = false;
        void resume() override
        {
            SimulatedSink::resume();
            if( armed ) unhealthy = "error";
        }
        bool open( double primeMs ) override
        {
            unhealthy = nullptr;
            return SimulatedSink::open( primeMs );
        }
    };
    ResumeFails sink;
    StartEngine engine(sink);
    engine.setFps(kFps);   // playedOffsetMs reads the video timeline at kFps
    engine.prepare();
    sink.advance(2000.0);
    engine.holdExpired();
    ASSERT_TRUE(engine.isSuspended());
    sink.armed = true;
    const double presentMs = sink.clock;
    const StartReport report = engine.sync(48, presentMs);
    ASSERT_EQ(std::string("reopen"), std::string(report.mode));
    ASSERT_EQ(std::string("error"), std::string(report.health));
    ASSERT_EQ(std::string("opened"), std::string(report.sink));
    ASSERT_EQ(2, sink.opens);
    ASSERT_TRUE(report.handedOver);
    sink.advance(500.0);
    ASSERT_TRUE(std::fabs(playedOffsetMs(sink, 48, presentMs)) <= 45.0);
}

// PLAYBACK-AV-SYNC-CONTINUOUS-1 r2, adversary pass 5 A4 on 09877b30: the worker reads the clock, then is descheduled for 250 ms
// before the gate opens. The clock is read again after the open and the late open is redone from that time, so the content
// lands on the video timeline and the reported handover is the real open.
TEST(PlaybackAudioStartEngine, R2P5A4_ALateGateOpenIsRedoneFromTheTimeItOpened)
{
    struct LateOpen : public SimulatedSink
    {
        bool armed = false;
        int handOvers = 0;
        void handOver( double contentMs ) override
        {
            ++handOvers;
            if( armed )
            {
                armed = false;
                advance( 250.0 );
            }
            SimulatedSink::handOver( contentMs );
        }
    };
    LateOpen sink;
    StartEngine engine(sink);
    engine.setFps(kFps);
    engine.prepare();
    sink.advance(1000.0);
    const double presentMs = sink.clock;
    sink.armed = true;
    const StartReport report = engine.sync(100, presentMs);
    ASSERT_TRUE(report.handedOver);
    ASSERT_EQ(2, sink.handOvers);
    ASSERT_NEAR(sink.clock, report.handoverMs, 1e-9);
    ASSERT_NEAR(report.handoverMs + report.outLatencyMs, report.audibleFromMs, 1e-9);
    sink.advance(600.0);
    ASSERT_TRUE(std::fabs(playedOffsetMs(sink, 100, presentMs)) <= 45.0);
}

// PLAYBACK-AV-SYNC-CONTINUOUS-1 r2, adversary pass 4 A7 on 50f4cb3f: the worker is descheduled for 200 ms while it reads the
// output latency. The handover time is taken at the gate open (after every sink read), so the content, the reported
// handover and the audible window all describe the real open.
TEST(PlaybackAudioStartEngine, R2P4A7_TheHandoverTimeIsTheGateOpenAfterEverySinkRead)
{
    struct SlowLatencyRead : public SimulatedSink
    {
        bool armed = false;
        double processedMs() override
        {
            if( armed )
            {
                armed = false;
                advance( 200.0 );
            }
            return SimulatedSink::processedMs();
        }
    };
    SlowLatencyRead sink;
    StartEngine engine(sink);
    engine.setFps(kFps);   // playedOffsetMs reads the video timeline at kFps
    engine.prepare();
    sink.advance(1000.0);
    const double presentMs = sink.clock;
    sink.armed = true;
    const StartReport report = engine.sync(100, presentMs);
    ASSERT_TRUE(report.handedOver);
    ASSERT_NEAR(sink.clock, report.handoverMs, 1e-9);
    ASSERT_NEAR(report.handoverMs + report.outLatencyMs, report.audibleFromMs, 1e-9);
    sink.advance(500.0);
    ASSERT_TRUE(std::fabs(playedOffsetMs(sink, 100, presentMs)) <= 45.0);
}

// PLAYBACK-AV-SYNC-CONTINUOUS-1 r3, adversary pass 6 A1 on b881e24b: the worker is descheduled for 80 ms before EVERY gate open,
// so all kMaxHandoverAttempts opens are late. The last one is kept (the gate is open), but the report says how late the content
// is: the audible offset the report carries is what the device plays, and contentLagMs is the late open the drift check
// must subtract from the anchor's clock (a nominal on-timeline report modelled zero drift for content 80 ms late).
TEST(PlaybackAudioStartEngine, R3P6A1_ALateOpenAtTheAttemptCapIsReportedLate)
{
    struct AlwaysLateOpen : public SimulatedSink
    {
        int lateOpens = 0;
        int handOvers = 0;
        void handOver( double contentMs ) override
        {
            ++handOvers;
            if( lateOpens > 0 )
            {
                --lateOpens;
                advance( 80.0 );
            }
            SimulatedSink::handOver( contentMs );
        }
    };
    AlwaysLateOpen sink;
    StartEngine engine(sink);
    engine.setFps(kFps);
    engine.prepare();
    sink.advance(1000.0);
    const double presentMs = sink.clock;
    sink.lateOpens = playback_audio_start::kMaxHandoverAttempts;
    const StartReport report = engine.sync(100, presentMs);
    ASSERT_TRUE(report.handedOver);
    ASSERT_EQ(playback_audio_start::kMaxHandoverAttempts, sink.handOvers);
    sink.advance(600.0);
    const double played = playedOffsetMs(sink, 100, presentMs);
    ASSERT_TRUE(played < -60.0);   // the fixture: the content really is late, beyond a 25 fps threshold
    ASSERT_TRUE(std::fabs(played - report.avOffsetAudibleMs) <= 10.0);
    ASSERT_TRUE(std::fabs(report.contentLagMs - 80.0) <= 1.0);
    // an open inside the slack reports no lag
    SimulatedSink onTime;
    StartEngine onTimeEngine(onTime);
    onTimeEngine.setFps(kFps);
    onTimeEngine.prepare();
    onTime.advance(1000.0);
    ASSERT_NEAR(0.0, onTimeEngine.sync(100, onTime.clock).contentLagMs, 1e-9);
}

// PLAYBACK-AV-SYNC-CONTINUOUS-1 r3, adversary pass 6 A4 on b881e24b: a stop's invalidate() waits for the commit (the session
// lock), so the commit holds nothing but the gate open: every sink read (served, processed: a WASAPI call that can take
// hundreds of ms) and every retry run outside it. A Pause or Drop Frame off on the GUI thread never waits for a device read.
TEST(PlaybackAudioStartEngine, R3P6A4_NoSinkReadRunsInsideTheCommit)
{
    struct CountsReadsInCommit : public SimulatedSink
    {
        const bool *inCommit = nullptr;
        int readsInCommit = 0;
        double processedMs() override
        {
            if( inCommit && *inCommit ) ++readsInCommit;
            return SimulatedSink::processedMs();
        }
        double servedMs() override
        {
            if( inCommit && *inCommit ) ++readsInCommit;
            return SimulatedSink::servedMs();
        }
    };
    CountsReadsInCommit sink;
    StartEngine engine(sink);
    engine.setFps(kFps);
    engine.prepare();
    sink.advance(1000.0);
    bool inCommit = false;
    sink.inCommit = &inCommit;
    int commits = 0;
    const StartReport report = engine.syncCommit(100, sink.clock, [&]( auto &&openGate ) -> bool
    {
        ++commits;
        inCommit = true;
        openGate();
        inCommit = false;
        return true;
    });
    ASSERT_TRUE(report.handedOver);
    ASSERT_TRUE(commits >= 1);
    ASSERT_EQ(0, sink.readsInCommit);
    // a stop that lands during the latency read now precedes the commit: it wins, nothing is handed over
    struct StopDuringRead : public SimulatedSink
    {
        bool *current = nullptr;
        double processedMs() override
        {
            if( current ) *current = false;
            return SimulatedSink::processedMs();
        }
    };
    StopDuringRead stopped;
    StartEngine stoppedEngine(stopped);
    stoppedEngine.setFps(kFps);
    stoppedEngine.prepare();
    stopped.advance(1000.0);
    bool current = true;
    stopped.current = &current;
    const StartReport stale = stoppedEngine.sync(100, stopped.clock, [&]() { return current; });
    ASSERT_EQ(std::string("stale"), std::string(stale.sink));
    ASSERT_FALSE(stale.handedOver);
    ASSERT_FALSE(stoppedEngine.isPlaying());
}

// PLAYBACK-AV-SYNC-CONTINUOUS-1 r3, adversary pass 7 A3 on 86546806: every gate open is ON time, but the worker is descheduled for
// 80 ms right AFTER each open, before the read that times it. The clock reads alone cannot tell that from a late open; the lag
// is measured from what the sink holds instead (the newest content served, and what is queued ahead of it), so the report
// says 0 and no false AudioBehind resync follows.
TEST(PlaybackAudioStartEngine, R3P7A3_APauseAfterAnOnTimeOpenIsNoLag)
{
    struct PauseAfterOpen : public SimulatedSink
    {
        int pauses = 0;
        void handOver( double contentMs ) override
        {
            SimulatedSink::handOver( contentMs );
            if( pauses > 0 )
            {
                --pauses;
                advance( 80.0 );
            }
        }
    };
    PauseAfterOpen sink;
    StartEngine engine(sink);
    engine.setFps(kFps);
    engine.prepare();
    sink.advance(1000.0);
    const double presentMs = sink.clock;
    sink.pauses = playback_audio_start::kMaxHandoverAttempts;
    const StartReport report = engine.sync(100, presentMs);
    ASSERT_TRUE(report.handedOver);
    sink.advance(600.0);
    const double played = playedOffsetMs(sink, 100, presentMs);
    ASSERT_TRUE(std::fabs(played) <= 5.0);                       // the fixture: the content really is on time
    ASSERT_TRUE(std::fabs(report.contentLagMs) <= 2.0);
    ASSERT_TRUE(std::fabs(played - report.avOffsetAudibleMs) <= 5.0);
}

// PLAYBACK-AV-SYNC-CONTINUOUS-1 r3, adversary pass 7 A5 on 86546806: the worker opened a watched resync's gate and is descheduled
// inside the commit before it notes the ticket Landed; the GUI closes the Play summary meanwhile. The summary first passes the
// session barrier, which waits for a commit in progress (it holds only the open and the note), so its settle sees Landed.
TEST(PlaybackAudioStartSession, R3P7A5_TheBarrierWaitsForACommitInProgress)
{
    // r4 (advisory pass 9 A5 on 75194f5d, CoS #1010 G4): a latch, not a sleep. The worker notes only once the caller has
    // STARTED the barrier and either the barrier returned (a barrier that did not wait: noted after it) or 500 ms passed.
    playback_audio_start::SessionStamp stamp;
    const auto posted = stamp.current();
    std::atomic<bool> inside { false };
    std::atomic<bool> barrierStarted { false };
    std::atomic<bool> barrierReturned { false };
    std::atomic<bool> noted { false };
    std::thread worker( [&]()
    {
        stamp.runIfCurrent( posted, [&]()
        {
            inside.store( true );
            while( !barrierStarted.load() ) std::this_thread::yield();
            // (r4 fix iteration 2, deliberate re-pin for pass 11 A1: the barrier waits at most kBarrierWaitMs, R4P11A1; a commit
            // that ends inside that bound is waited for)
            const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds( 20 );
            while( !barrierReturned.load() && std::chrono::steady_clock::now() < until ) std::this_thread::yield();
            noted.store( true );
        } );
    } );
    while( !inside.load() ) std::this_thread::yield();
    barrierStarted.store( true );
    stamp.barrier();
    const bool notedAtBarrier = noted.load();
    barrierReturned.store( true );
    worker.join();
    ASSERT_TRUE(notedAtBarrier);
    ASSERT_TRUE(stamp.isCurrent(posted));   // a barrier is no stop: the session stays current
}

// PLAYBACK-AV-SYNC-CONTINUOUS-1 r3 fix iteration 2, adversary pass 8 A1 on 2235d773: an on-time open, then every lag probe is
// descheduled for 140 ms right after its device reads. A probe whose clock bracket is wider than the slack cannot say when its
// reads were taken (the midpoint invented a 70 ms lag): none is used, and the lag is unknown (NaN: the drift check stands down)
// rather than wrong.
TEST(PlaybackAudioStartEngine, R3P8A1_AProbeWithAWideBracketInventsNoLag)
{
    struct PauseAfterProbeReads : public SimulatedSink
    {
        int reads = 0;
        int pauseFromRead = 1 << 30;
        double processedMs() override
        {
            const double value = SimulatedSink::processedMs();
            if( ++reads >= pauseFromRead ) advance( 140.0 );
            return value;
        }
    };
    PauseAfterProbeReads sink;
    StartEngine engine(sink);
    engine.setFps(kFps);
    engine.prepare();
    sink.advance(1000.0);
    sink.reads = 0;
    sink.pauseFromRead = 2;   // the handover's own read is clean; every probe after it pauses
    const StartReport report = engine.sync(100, sink.clock);
    ASSERT_TRUE(report.handedOver);
    ASSERT_TRUE(std::isnan(report.contentLagMs) || std::fabs(report.contentLagMs) <= 2.0);
    ASSERT_TRUE(!(std::fabs(report.contentLagMs) > 2.0));
}

// PLAYBACK-AV-SYNC-CONTINUOUS-1 r4, adversary pass 9 A1 on 75194f5d: 25 fps from frame 0, a PCM track of 85.3125 ms whose tail
// the gate has served in full; the held sink has no old content. The gate opens on time at 1000 ms (content 46 ms in), then the
// worker is descheduled until 1200 ms before the lag probe; by then the backend took the whole tail (served equals processed).
// The time since the PCM drained is no lag: a drained track is no clock (NaN, the drift check stands down), never a 160 ms lag
// that pulls the ended clock back inside the end bound and asks for an AudioBehind resync after the audio ended.
TEST(PlaybackAudioStartEngine, R4P9A1_ADrainedTrackIsNoLag)
{
    struct DrainedTail : public SimulatedSink
    {
        double endMs = 85.3125;
        double openedContentMs = 0.0;
        bool drained = false;
        double contentEndMs() override { return endMs; }
        void handOver( double contentMs ) override
        {
            openedContentMs = contentMs;
            SimulatedSink::handOver( contentMs );
        }
        double contentServedSinceOpenMs() override
        {
            if( !drained )
            {
                drained = true;
                advance( 200.0 );   // descheduled until 1200 ms: the backend consumed the whole tail meanwhile
            }
            const double left = endMs - openedContentMs;
            return left > 0.0 ? left : 0.0;
        }
        double servedMs() override { return drained ? SimulatedSink::processedMs() : SimulatedSink::servedMs(); }
    };
    DrainedTail sink;
    StartEngine engine(sink);
    engine.setFps(25.0);
    engine.prepare();
    sink.advance(1000.0 - sink.clock);
    const StartReport report = engine.sync(0, sink.clock);
    ASSERT_TRUE(report.handedOver);
    ASSERT_NEAR(85.3125, report.contentEndMs, 1e-9);
    ASSERT_TRUE(sink.drained);   // the fixture: the probe ran after the tail drained
    ASSERT_TRUE(!(std::fabs(report.contentLagMs) > 2.0));
    // the predicate: at the end (within sample rounding) or past it; never for an unknown end or content still to serve
    using playback_audio_start::contentExhausted;
    ASSERT_TRUE(contentExhausted(46.0, 39.3125, 85.3125));
    ASSERT_TRUE(contentExhausted(90.0, 0.0, 85.3125));
    ASSERT_FALSE(contentExhausted(46.0, 30.0, 85.3125));
    ASSERT_FALSE(contentExhausted(46.0, 39.3125, std::numeric_limits<double>::infinity()));
    ASSERT_FALSE(contentExhausted(46.0, std::numeric_limits<double>::quiet_NaN(), 85.3125));
    // a track with content left still measures its lag (an on-time open: none)
    SimulatedSink longTrack;
    StartEngine longEngine(longTrack);
    longEngine.setFps(25.0);
    longEngine.prepare();
    longTrack.advance(1000.0);
    ASSERT_NEAR(0.0, longEngine.sync(0, longTrack.clock).contentLagMs, 1e-9);
}

// PLAYBACK-AV-SYNC-CONTINUOUS-1 r5, adversary pass 12 A2 on 0608c720: the same 85.3125 ms track opened on time at 1000 ms, but the
// lag probe runs 41 ms after the open: the ring is empty (served equals processed) while the tail still sits in the host buffer
// and is audible. That tail is a usable clock until the audible content ends (the end bound, Eligibility::audioEndMs, stands the
// check down after it): the probe falls back to the clock reads around the open (an on-time open: no lag), never NaN, so a drift
// of 71 ms at 1071 ms is still corrected. The pass 9 A1 control (probe 200 ms later) still invents no lag from the drain.
TEST(PlaybackAudioStartEngine, R5P12A2_ATailStillInTheHostBufferIsAClock)
{
    struct HostBufferTail : public SimulatedSink
    {
        double endMs = 85.3125;
        double probeDelayMs = 41.0;
        double openedContentMs = 0.0;
        bool drained = false;
        double contentEndMs() override { return endMs; }
        void handOver( double contentMs ) override
        {
            openedContentMs = contentMs;
            SimulatedSink::handOver( contentMs );
        }
        double contentServedSinceOpenMs() override
        {
            if( !drained )
            {
                drained = true;
                advance( probeDelayMs );   // the device took the whole tail into its host buffer meanwhile
            }
            const double left = endMs - openedContentMs;
            return left > 0.0 ? left : 0.0;
        }
        double servedMs() override { return drained ? SimulatedSink::processedMs() : SimulatedSink::servedMs(); }
    };
    for( const double delayMs : { 41.0, 200.0 } )
    {
        HostBufferTail sink;
        sink.probeDelayMs = delayMs;
        StartEngine engine(sink);
        engine.setFps(25.0);
        engine.prepare();
        sink.advance(1000.0 - sink.clock);
        const StartReport report = engine.sync(0, sink.clock);
        ASSERT_TRUE(report.handedOver);
        ASSERT_TRUE(sink.drained);
        ASSERT_TRUE(std::isfinite(report.contentLagMs));   // the tail in the host buffer is a clock (pass 12 A2)
        ASSERT_TRUE(std::fabs(report.contentLagMs) <= 2.0);   // and the drain invents no lag (pass 9 A1)
    }
}

// PLAYBACK-AV-SYNC-CONTINUOUS-1 r4 fix iteration 1, adversary pass 10 A3 on 652ebb4e: a short track whose remaining content the gate
// served into the ring at the open, all of it still queued when the probe runs (served well past processed). The track is not
// drained: what is queued still plays, and its lag is measured (0 for an on-time open), not NaN.
TEST(PlaybackAudioStartEngine, R4P10A3_AServedTailStillQueuedIsMeasured)
{
    struct ShortTrack : public SimulatedSink
    {
        double contentEndMs() override { return 85.3125; }
    };
    ShortTrack sink;
    StartEngine engine(sink);
    engine.setFps(25.0);
    engine.prepare();
    sink.advance(1000.0 - sink.clock);
    const StartReport report = engine.sync(0, sink.clock);
    ASSERT_TRUE(report.handedOver);
    ASSERT_TRUE(sink.servedMs() > sink.processedMs());   // the fixture: the served tail is still queued
    ASSERT_TRUE(std::isfinite(report.contentLagMs));
    ASSERT_NEAR(0.0, report.contentLagMs, 1e-9);
}

// PLAYBACK-AV-SYNC-CONTINUOUS-1 r4 fix iteration 1, adversary pass 10 A4 on 652ebb4e: EVERY snapshot bracket of the handover is wide
// (the worker is descheduled 90 ms after each served/processed read while the old output drains), so the retry cap is reached.
// The cap never pairs a stale snapshot with a later clock: the content is positioned for the clock at which its snapshot was
// read, and the late open that follows is redone by the post-open check, so the content still lands on the video timeline.
TEST(PlaybackAudioStartEngine, R4P10A4_ASnapshotKeptAtTheCapIsPositionedForItsOwnClock)
{
    struct EveryBracketWide : public SimulatedSink
    {
        int pauses = 0;
        double processedMs() override
        {
            const double value = SimulatedSink::processedMs();
            if( pauses > 0 )
            {
                --pauses;
                advance( 90.0 );
            }
            return value;
        }
    };
    EveryBracketWide sink;
    sink.ringSlots = 300;
    StartEngine engine(sink);
    engine.setFps(kFps);
    engine.prepare();
    sink.advance(1000.0);
    engine.sync(100, sink.clock);
    sink.advance(500.0);
    engine.stop();
    sink.advance(1.0);
    ASSERT_TRUE(sink.servedMs() - sink.processedMs() > 270.0);   // the fixture: the old output outlasts two pauses
    const double presentMs = sink.clock;
    sink.pauses = playback_audio_start::kMaxHandoverAttempts;
    const StartReport report = engine.sync(200, presentMs);
    ASSERT_TRUE(report.handedOver);
    ASSERT_EQ(0, sink.pauses);   // the fixture: every bracket of the first attempt was wide
    sink.advance(600.0);
    ASSERT_TRUE(std::fabs(playedOffsetMs(sink, 200, presentMs)) <= 10.0);
}

// PLAYBACK-AV-SYNC-CONTINUOUS-1 r4, adversary pass 9 A3 on 75194f5d: a resume on the muted held sink with old output still in its
// ring. The worker takes the served/processed snapshot and is descheduled for 100 ms before the clock read that positions the
// content; the closed gate serves nothing meanwhile and the ring drains. The snapshot and the clock are one bracketed read (a
// bracket wider than the slack is read again), so the content is placed against the queue that applies at the open and plays
// on the video timeline, not 100 ms ahead of it.
TEST(PlaybackAudioStartEngine, R4P9A3_TheQueueSnapshotAndTheClockAreOneRead)
{
    struct PauseAfterSnapshot : public SimulatedSink
    {
        bool armed = false;
        double processedMs() override
        {
            const double value = SimulatedSink::processedMs();
            if( armed )
            {
                armed = false;
                advance( 100.0 );   // descheduled after the snapshot, before the clock read
            }
            return value;
        }
    };
    PauseAfterSnapshot sink;
    StartEngine engine(sink);
    engine.setFps(kFps);
    engine.prepare();
    sink.advance(1000.0);
    engine.sync(100, sink.clock);
    sink.advance(500.0);
    engine.stop();                            // the ring keeps the old content (muted on the real sink)
    sink.advance(5.0);
    ASSERT_TRUE(sink.servedMs() - sink.processedMs() > 100.0);   // the fixture: more old output queued than the pause drains
    const double presentMs = sink.clock;
    sink.armed = true;
    const StartReport report = engine.sync(200, presentMs);
    ASSERT_TRUE(report.handedOver);
    sink.advance(600.0);
    ASSERT_TRUE(std::fabs(playedOffsetMs(sink, 200, presentMs)) <= 45.0);
}

// PLAYBACK-AV-SYNC-CONTINUOUS-1 r4, adversary pass 9 A4 on 75194f5d (r11: the timed unmute it pinned moved out with machine (a)):
// a handover rejected as stale, then the queued stop while the engine is not playing: the open sink is still silenced.
TEST(PlaybackAudioStartEngine, R4P9A4_ARejectedHandoverThenAStopStillSilences)
{
    struct CountsSilence : public SimulatedSink
    {
        int silences = 0;
        void silence() override
        {
            ++silences;
            SimulatedSink::silence();
        }
    };
    CountsSilence sink;
    StartEngine engine(sink);
    engine.setFps(kFps);
    engine.prepare();
    sink.advance(1000.0);
    engine.sync(100, sink.clock);
    sink.advance(500.0);
    engine.stop();                            // Pause: not playing
    sink.advance(20.0);
    const StartReport stale = engine.sync(200, sink.clock, []() { return false; });   // Drop Frame off before the commit
    ASSERT_EQ(std::string("stale"), std::string(stale.sink));
    ASSERT_FALSE(engine.isPlaying());
    sink.silences = 0;
    engine.stop();                            // the queued stop of Drop Frame off
    ASSERT_EQ(1, sink.silences);
}

// PLAYBACK-AV-SYNC-CONTINUOUS-1 r7, adversary pass 16 A4 on 80f4a523: 25 fps, frame 100 handed over at 1000 ms on a track whose PCM
// ends 220 ms past that content (4220 ms). Every gate open is ON time, but the worker is descheduled right after each one, so the
// attempt cap keeps an open read late; by the probe the backend has drained the tail (served equals processed). The clock reads
// around the open cannot tell a pause after an on-time open from a late open: the lag is unknown (NaN, the drift check stands down),
// never the invented pause that put the audible start 200 ms late and asked for a seek after the track ended. The same holds for a
// sink that cannot report its served content (sibling, PlaybackAudioStartPolicy.h:404). A bracket inside kHandoverSlackMs still
// gives its clock lag (pass 12 A2: a tail in the host buffer is a clock).
// TIMING_SWEEP: the pause after the open swept 0-300 ms in 1 ms steps, both sink kinds (602 points); the true lag is always 0.
TEST(PlaybackAudioStartEngine, R7P16A4_ADrainedRingInventsNoLagFromAWideOpenBracket)
{
    struct DrainedAfterLateRead : public SimulatedSink
    {
        double endMs = 4220.0;
        double openedContentMs = 0.0;
        double pauseAfterOpenMs = 0.0;
        bool reportsServed = true;
        bool drained = false;
        double contentEndMs() override { return endMs; }
        void handOver( double contentMs ) override
        {
            openedContentMs = contentMs;
            SimulatedSink::handOver( contentMs );
            advance( pauseAfterOpenMs );   // descheduled right AFTER an on-time open
        }
        double contentServedSinceOpenMs() override
        {
            drained = true;   // the backend took the whole tail before the probe
            if( !reportsServed ) return std::numeric_limits<double>::quiet_NaN();
            const double left = endMs - openedContentMs;
            return left > 0.0 ? left : 0.0;
        }
        double servedMs() override { return drained ? SimulatedSink::processedMs() : SimulatedSink::servedMs(); }
    };
    int wideBrackets = 0;
    for( const bool reportsServed : { true, false } )
    {
        for( int pause = 0; pause <= 300; ++pause )
        {
            DrainedAfterLateRead sink;
            sink.reportsServed = reportsServed;
            StartEngine engine(sink);
            engine.setFps(25.0);
            engine.prepare();
            sink.advance(1000.0 - sink.clock);
            sink.pauseAfterOpenMs = static_cast<double>( pause );
            const StartReport report = engine.sync(100, sink.clock);
            ASSERT_TRUE(report.handedOver);
            ASSERT_TRUE(sink.drained);   // the fixture: the probe ran on a drained ring
            // never an invented lag: every open was on time
            if( std::fabs(report.contentLagMs) > playback_audio_start::kHandoverSlackMs + 1e-9 )
            {
                std::printf( "R7P16A4 served=%d pause=%d lag=%f\n", reportsServed ? 1 : 0, pause, report.contentLagMs );
                ASSERT_TRUE(false);
            }
            if( pause <= static_cast<int>( playback_audio_start::kHandoverSlackMs ) )
                ASSERT_TRUE(std::isfinite(report.contentLagMs));   // a narrow bracket is a clock (pass 12 A2)
            else if( !std::isfinite(report.contentLagMs) )
                ++wideBrackets;
        }
    }
    ASSERT_EQ(2 * ( 300 - static_cast<int>( playback_audio_start::kHandoverSlackMs ) ), wideBrackets);
}

// AUDIO-SYNC-ANTI-DOUBLING-1: queued-buffer compensation prevents replaying the same ~170 ms PCM window twice on
// mid-playback resync when processedUSecs() drifted ahead of servedBytes(), never double-counts when both agree, and
// keeps audibleFromMs, contentLagMs, and the A/V clock anchor exact. Also proves maxRingMs() bounds latency if
// processedUSecs() stalls on a broken driver.
TEST(PlaybackAudioStartEngine, AntiDoubling_QueuedBufferCompensationPreventsReplayWithoutDoubleCounting)
{
    struct ActiveRingSink : public SimulatedSink
    {
        double processedBiasMs = 0.0;
        bool freezeProcessed = false;
        double frozenProcessedMs = 0.0;
        double ringCapMs = 170.0;
        bool reportRing = true;
        std::vector<double> playedTimeline;
        double lastOpenedContentMs = -1.0;

        double processedMs() override
        {
            if( freezeProcessed ) return frozenProcessedMs;
            return SimulatedSink::processedMs() + processedBiasMs;
        }
        double queuedRingMs() override
        {
            if( !reportRing || !isGateOpen() ) return 0.0;
            // Direct ring occupancy (equivalent to QAudioSink bufferSize() - bytesFree())
            const double raw = SimulatedSink::servedMs() - SimulatedSink::processedMs();
            if( raw <= 0.0 ) return 0.0;
            return raw < ringCapMs ? raw : ringCapMs;
        }
        double maxRingMs() override { return ringCapMs; }
        void handOver( double contentMs ) override
        {
            lastOpenedContentMs = contentMs;
            SimulatedSink::handOver( contentMs );
        }
        void advanceRecording( double ms )
        {
            for( int i = 0; i < static_cast<int>( ms ); ++i )
            {
                SimulatedSink::advance( 1.0 );
                if( lastAudible >= 0.0 ) playedTimeline.push_back( lastAudible );
            }
        }
        bool isGateOpen() const { return contentServedSinceOpenMsConst() >= 0.0; }
        double contentServedSinceOpenMsConst() const
        {
            return const_cast<ActiveRingSink *>( this )->SimulatedSink::contentServedSinceOpenMs();
        }
    };

    // Case 1: processedUSecs() drifted +500 ms ahead of servedBytes() during a silent hold, so served - processed <= 0,
    // yet QAudioSink still has ~170 ms unread in its ring during active playback. Mid-playback resync must advance
    // contentMs by the queued ring (no doubled/replayed PCM window!) and report accurate audibleFromMs & ~0 lag.
    {
        ActiveRingSink sink;
        StartEngine engine( sink );
        engine.setFps( 25.0 ); // 40 ms/frame
        ASSERT_TRUE( engine.prepare() );
        sink.advance( 1000.0 );
        sink.processedBiasMs = 500.0; // simulates processedUSecs() advancing during hold -> served - processed < 0
        const double startPresentMs = sink.clock;
        ASSERT_TRUE( engine.sync( 100, startPresentMs ).handedOver ); // frame 100 = 4000 ms
        sink.advanceRecording( 400.0 );
        ASSERT_TRUE( sink.servedMs() - sink.processedMs() <= 0.0 ); // precondition: served-processed misses the ring
        ASSERT_TRUE( sink.queuedRingMs() >= 150.0 );                // precondition: ring still holds ~170 ms

        // Mid-playback resync right on the live timeline (frame 110 = 4400 ms at startPresentMs + 400 ms):
        // without queuedRingMs(), contentMs would jump backward ~170 ms and replay ~170 ms of audio a second time!
        const double resyncPresentMs = sink.clock;
        const StartReport rep = engine.sync( 110, resyncPresentMs );
        ASSERT_TRUE( rep.handedOver );
        ASSERT_TRUE( rep.outLatencyMs >= 195.0 && rep.outLatencyMs <= 230.0 ); // ~170 ring + 46 host
        ASSERT_NEAR( rep.handoverMs + rep.outLatencyMs, rep.audibleFromMs, 1e-6 );
        ASSERT_TRUE( std::fabs( rep.contentLagMs ) <= 2.0 ); // A/V clock anchor stays accurate!
        const size_t beforePlay = sink.playedTimeline.size();
        sink.advanceRecording( 400.0 );
        // Verify zero backward jump / zero replayed PCM window across the resync boundary
        for( size_t i = beforePlay; i < sink.playedTimeline.size(); ++i )
        {
            if( i > 0 ) ASSERT_TRUE( sink.playedTimeline[i] >= sink.playedTimeline[i - 1] - 1.0 );
        }
        const double videoMs = 110 * 40.0 + ( sink.lastAudibleAt - resyncPresentMs );
        ASSERT_TRUE( std::fabs( sink.lastAudible - videoMs ) <= 10.0 );
    }

    // Case 2: Both servedMs - processedMs AND queuedRingMs() report ~170 ms -> NO double counting!
    {
        ActiveRingSink sink;
        StartEngine engine( sink );
        engine.setFps( 25.0 );
        ASSERT_TRUE( engine.prepare() );
        sink.advance( 1000.0 );
        const double startPresentMs = sink.clock;
        ASSERT_TRUE( engine.sync( 100, startPresentMs ).handedOver );
        sink.advance( 400.0 );
        ASSERT_TRUE( sink.servedMs() - sink.processedMs() >= 150.0 );
        ASSERT_TRUE( sink.queuedRingMs() >= 150.0 );
        const double resyncPresentMs = sink.clock;
        const StartReport rep = engine.sync( 110, resyncPresentMs );
        ASSERT_TRUE( rep.handedOver );
        // Must be ~216 ms (170 + 46), NEVER ~386 ms (170 + 170 + 46)!
        ASSERT_TRUE( rep.outLatencyMs >= 195.0 && rep.outLatencyMs <= 230.0 );
        ASSERT_TRUE( std::fabs( rep.contentLagMs ) <= 2.0 );
        sink.advance( 400.0 );
        const double videoMs = 110 * 40.0 + ( sink.lastAudibleAt - resyncPresentMs );
        ASSERT_TRUE( std::fabs( sink.lastAudible - videoMs ) <= 10.0 );
    }

    // Case 3: Stalled/frozen processedUSecs() on a broken driver never blows up outputLatencyMs past maxRingMs + hostBuffer
    {
        ActiveRingSink sink;
        StartEngine engine( sink );
        engine.setFps( 25.0 );
        ASSERT_TRUE( engine.prepare() );
        sink.advance( 1000.0 );
        ASSERT_TRUE( engine.sync( 100, sink.clock ).handedOver );
        sink.frozenProcessedMs = sink.processedMs();
        sink.freezeProcessed = true;
        sink.advance( 2000.0 ); // servedMs climbs +2000 ms while processedMs stays frozen!
        ASSERT_TRUE( sink.servedMs() - sink.processedMs() > 1500.0 );
        const StartReport rep = engine.sync( 150, sink.clock );
        ASSERT_TRUE( rep.handedOver );
        ASSERT_TRUE( rep.outLatencyMs <= sink.ringCapMs + engine.hostBufferMs() + 1.0 );
    }
}
