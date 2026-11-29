/* IN-APP-BATCH-ORCHESTRATOR-PARITY-1: the batch queue's CPU-scaled worker count.
 *
 * The cases are the MLV Batch Orchestrator's own CpuScalingEngineTests (K-62 fresh-sample gate, K-63
 * immediate floor), replayed against the port with a fixed core count and a fake millisecond clock. */

#include "../common/minitest.h"

#include "../../platform/qt/BatchCpuScheduler.h"

namespace {

/* As the orchestrator's NewFakeEngine: target 50 (spawn below 40), 4 workers, immediate floor 1 so the
 * fresh-sample gate is measured on its own. */
BatchCpuScheduler fakeEngine()
{
    BatchCpuScheduler s( 16 );
    s.targetPercent = 50;
    s.maxWorkers = 4;
    s.immediateWorkers = 1;
    return s;
}

} // namespace

TEST(BatchCpuScheduler, DefaultsMatchTheOrchestratorExceptTheHigherTarget)
{
    BatchCpuScheduler s( 16 );
    ASSERT_EQ(90, s.targetPercent); /* owner: use the CPU to the full (the orchestrator's default is 50) */
    ASSERT_EQ(4, s.maxWorkers);
    ASSERT_EQ(2, s.immediateWorkers);
    ASSERT_EQ(5000, s.spawnCooldownMs);
    ASSERT_EQ(2, s.freshSamplesAfterSpawn);
    ASSERT_EQ(1, s.freshSamplesAfterExit);
}

TEST(BatchCpuScheduler, NoWorkNeverSpawnsAndIdleAlwaysSpawns)
{
    BatchCpuScheduler s( 16 );
    ASSERT_TRUE(!s.shouldSpawn(0, 0, 0));
    ASSERT_TRUE(s.shouldSpawn(0, 5, 0));
    s.spawnCooldownMs = 600000;
    s.recordSpawn(0);
    ASSERT_TRUE(s.shouldSpawn(0, 5, 1)); /* 0 -> 1 bypasses the cooldown */
}

TEST(BatchCpuScheduler, EffectiveMaxIsTheSmallerOfWorkersAndCores)
{
    BatchCpuScheduler s( 6 );
    s.maxWorkers = 1000;
    ASSERT_EQ(6, s.effectiveMax());
    s.maxWorkers = 2;
    ASSERT_EQ(2, s.effectiveMax());
    ASSERT_TRUE(!s.shouldSpawn(2, 5, 0));
}

TEST(BatchCpuScheduler, AfterSpawnTwoFreshSamplesAndTheFloorAreNeeded)
{
    BatchCpuScheduler s = fakeEngine();
    qint64 now = 0;
    s.recordSample(10);
    s.recordSpawn(now);
    ASSERT_TRUE(!s.shouldSpawn(1, 5, now));
    now += 5000;
    s.recordSample(10);
    ASSERT_TRUE(!s.shouldSpawn(1, 5, now));
    s.recordSample(10);
    ASSERT_TRUE(s.shouldSpawn(1, 5, now));
}

TEST(BatchCpuScheduler, TheFloorAppliesWhenSamplesArriveFast)
{
    BatchCpuScheduler s = fakeEngine();
    qint64 now = 0;
    s.recordSpawn(now);
    s.recordSample(10);
    s.recordSample(10);
    now += 4000;
    ASSERT_TRUE(!s.shouldSpawn(1, 5, now));
    now += 1000;
    ASSERT_TRUE(s.shouldSpawn(1, 5, now));
}

TEST(BatchCpuScheduler, StaleLowReadingsFromBeforeASpawnNeverDecide)
{
    BatchCpuScheduler s = fakeEngine();
    qint64 now = 0;
    s.recordSample(5);
    s.recordSample(5);
    s.recordSample(5);
    s.recordSpawn(now);
    now += 10000;
    s.recordSample(70);
    s.recordSample(70);
    ASSERT_TRUE(s.currentCpuPercent() < 50.0); /* the display still mixes in the 5% */
    ASSERT_TRUE(!s.shouldSpawn(2, 5, now));
}

TEST(BatchCpuScheduler, OneLowReadingStartsAtMostOneMoreWorker)
{
    BatchCpuScheduler s = fakeEngine();
    s.recordSample(5);
    int active = 1;
    for( int guard = 0; guard < 10 && s.shouldSpawn(active, 10, 0); ++guard )
    {
        ++active;
        s.recordSpawn(0);
    }
    ASSERT_EQ(2, active);
}

TEST(BatchCpuScheduler, AnExitDropsTheStaleWindowAndNeedsOneFreshSample)
{
    BatchCpuScheduler s = fakeEngine();
    qint64 now = 0;
    s.recordSpawn(now);
    now += 10000;
    s.recordSample(80);
    s.recordSample(80);
    ASSERT_TRUE(!s.shouldSpawn(2, 5, now));
    s.notifyWorkerExited();
    ASSERT_TRUE(!s.shouldSpawn(1, 5, now));
    s.recordSample(20);
    ASSERT_TRUE(s.shouldSpawn(1, 5, now));
}

TEST(BatchCpuScheduler, AnExitKeepsAnUnmetPostSpawnRequirement)
{
    BatchCpuScheduler s = fakeEngine();
    qint64 now = 0;
    s.recordSpawn(now);
    now += 10000;
    s.notifyWorkerExited();
    s.recordSample(10);
    ASSERT_TRUE(!s.shouldSpawn(2, 5, now));
    s.recordSample(10);
    ASSERT_TRUE(s.shouldSpawn(2, 5, now));
}

TEST(BatchCpuScheduler, ShortClipsRampToFourWorkersWithinThirtySeconds)
{
    BatchCpuScheduler s = fakeEngine();
    qint64 now = 0;
    int active = 0;
    qint64 fourthAt = -1;
    for( int tick = 0; tick < 60 && active < 4; ++tick )
    {
        while( s.shouldSpawn(active, 100, now) )
        {
            ++active;
            s.recordSpawn(now);
            if( active == 4 ) fourthAt = now;
        }
        now += 5000;
        s.recordSample(10.0 + 5.0 * active);
    }
    ASSERT_EQ(4, active);
    ASSERT_TRUE(fourthAt >= 0 && fourthAt <= 30000);
}

TEST(BatchCpuScheduler, ImmediateFloorStartsTheSecondJobWithoutTheCpuGate)
{
    BatchCpuScheduler s( 16 );
    s.recordSpawn(0);
    ASSERT_TRUE(s.shouldSpawn(1, 5, 0));
    s.recordSpawn(0);
    ASSERT_TRUE(!s.shouldSpawn(2, 5, 0));

    BatchCpuScheduler one( 16 );
    one.maxWorkers = 1;
    ASSERT_TRUE(!one.shouldSpawn(1, 5, 0));

    BatchCpuScheduler busy( 16 );
    busy.recordSample(95);
    busy.recordSample(95);
    ASSERT_TRUE(busy.shouldSpawn(1, 5, 30000));
    ASSERT_TRUE(!busy.shouldSpawn(2, 5, 30000));
}

/* Heat. 5 s ticks; a busy CPU (95 %) whose performance is 120 % while cool. */
namespace {

void feed( BatchCpuScheduler *s, double perf, int ticks, int active, qint64 *now )
{
    for( int i = 0; i < ticks; ++i )
    {
        s->recordPerformance( perf, 95.0, active, *now );
        *now += 5000;
    }
}

} // namespace

TEST(BatchCpuScheduler, SustainedClockDropUnderLoadCapsTheJobsAndNeverBelowOne)
{
    BatchCpuScheduler s( 16 );
    qint64 now = 0;
    feed( &s, 120.0, 3, 4, &now );
    ASSERT_TRUE(!s.throttling());
    ASSERT_EQ(4, s.thermalCap());
    feed( &s, 95.0, 2, 4, &now );   /* below 85 % of 120 = 102, but only twice */
    ASSERT_TRUE(!s.throttling());
    feed( &s, 95.0, 1, 4, &now );   /* third in a row */
    ASSERT_TRUE(s.throttling());
    ASSERT_EQ(3, s.thermalCap());
    ASSERT_TRUE(!s.shouldSpawn(3, 5, now));
    ASSERT_TRUE(s.shouldSpawn(0, 5, now)); /* 0 -> 1 is never blocked */
    feed( &s, 95.0, 3, 3, &now );
    ASSERT_EQ(2, s.thermalCap());
    feed( &s, 95.0, 3, 2, &now );
    feed( &s, 95.0, 3, 1, &now );
    feed( &s, 95.0, 3, 1, &now );
    ASSERT_EQ(1, s.thermalCap());
    ASSERT_TRUE(!s.shouldSpawn(1, 5, now)); /* the immediate floor does not outrank heat */
}

TEST(BatchCpuScheduler, OneBoostSpikeDoesNotSetThePeak)
{
    BatchCpuScheduler s( 16 );
    qint64 now = 0;
    feed( &s, 110.0, 3, 2, &now );
    feed( &s, 160.0, 1, 2, &now );  /* one spike */
    feed( &s, 108.0, 6, 2, &now );  /* within 85 % of the held 110 */
    ASSERT_TRUE(!s.throttling());
    ASSERT_TRUE(s.peakPerformance() < 111.0);
}

TEST(BatchCpuScheduler, AnIdleOrUnreadableCpuSaysNothingAboutHeat)
{
    BatchCpuScheduler s( 16 );
    qint64 now = 0;
    feed( &s, 120.0, 3, 2, &now );
    for( int i = 0; i < 10; ++i ) { s.recordPerformance( 60.0, 20.0, 2, now ); now += 5000; } /* not busy */
    for( int i = 0; i < 10; ++i ) { s.recordPerformance( -1.0, 95.0, 2, now ); now += 5000; } /* no counter */
    for( int i = 0; i < 10; ++i ) { s.recordPerformance( 60.0, 95.0, 0, now ); now += 5000; } /* no jobs */
    ASSERT_TRUE(!s.throttling());
    ASSERT_EQ(4, s.thermalCap());
}

TEST(BatchCpuScheduler, TwoQuietMinutesGiveOneJobBackUntilUncapped)
{
    BatchCpuScheduler s( 16 );
    qint64 now = 0;
    feed( &s, 120.0, 3, 4, &now );
    feed( &s, 95.0, 3, 4, &now );
    ASSERT_EQ(3, s.thermalCap());
    feed( &s, 115.0, 23, 3, &now );  /* 115 s cool: not yet */
    ASSERT_EQ(3, s.thermalCap());
    feed( &s, 115.0, 1, 3, &now );   /* 2 min since the throttle */
    ASSERT_EQ(4, s.thermalCap());
    ASSERT_TRUE(!s.throttling());
}

TEST(BatchCpuScheduler, NoCpuReadingHoldsAtTheFloor)
{
    BatchCpuScheduler s( 16 );
    s.recordSample(-1); /* the sampler's "no reading" */
    ASSERT_TRUE(s.shouldSpawn(0, 1, 0));
    ASSERT_TRUE(s.shouldSpawn(1, 1, 0));
    ASSERT_TRUE(!s.shouldSpawn(2, 1, 0));
}
