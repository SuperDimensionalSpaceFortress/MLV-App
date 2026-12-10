#include "../common/minitest.h"
#include "../../src/batch/WorkerThreadCount.h"
#include "../../platform/qt/avir/avirthreadpool.h"

namespace {

class EnvGuard
{
public:
    explicit EnvGuard(const char *name)
        : m_name(name),
          m_original(qgetenv(name)),
          m_hadOriginal(!m_original.isNull())
    {}

    ~EnvGuard()
    {
        if (m_hadOriginal) {
            qputenv(m_name, m_original);
        } else {
            qunsetenv(m_name);
        }
    }

private:
    const char *m_name;
    QByteArray m_original;
    bool m_hadOriginal;
};

} // namespace

TEST(WorkerThreadCount, HonorsForcedThreadOverride)
{
    EnvGuard forceThreads("MLVAPP_FORCE_THREADS");
    EnvGuard forceSingle("MLVAPP_FORCE_SINGLETHREAD");

    qunsetenv("MLVAPP_FORCE_SINGLETHREAD");
    qputenv("MLVAPP_FORCE_THREADS", QByteArrayLiteral("1"));

    ASSERT_EQ(1, mlvappEffectiveWorkerThreadCount());
}

TEST(WorkerThreadCount, FallsBackToPositiveWorkerCount)
{
    EnvGuard forceThreads("MLVAPP_FORCE_THREADS");
    EnvGuard forceSingle("MLVAPP_FORCE_SINGLETHREAD");

    qunsetenv("MLVAPP_FORCE_THREADS");
    qunsetenv("MLVAPP_FORCE_SINGLETHREAD");

    ASSERT_TRUE(mlvappEffectiveWorkerThreadCount() > 0);
}

TEST(WorkerThreadCount, PlaybackWorkerCountHonorsForcedOverride)
{
    EnvGuard forceThreads("MLVAPP_FORCE_THREADS");
    EnvGuard forceSingle("MLVAPP_FORCE_SINGLETHREAD");
    EnvGuard playbackCap("MLVAPP_PLAYBACK_MAX_THREADS");
    EnvGuard disableCap("MLVAPP_DISABLE_PLAYBACK_THREAD_CAP");

    qunsetenv("MLVAPP_FORCE_SINGLETHREAD");
    qputenv("MLVAPP_FORCE_THREADS", QByteArrayLiteral("8"));
    qputenv("MLVAPP_PLAYBACK_MAX_THREADS", QByteArrayLiteral("4"));
    qunsetenv("MLVAPP_DISABLE_PLAYBACK_THREAD_CAP");

    ASSERT_EQ(8, mlvappEffectivePlaybackWorkerThreadCount());
}

TEST(WorkerThreadCount, PlaybackWorkerCountCapsAutoThreads)
{
    EnvGuard forceThreads("MLVAPP_FORCE_THREADS");
    EnvGuard forceSingle("MLVAPP_FORCE_SINGLETHREAD");
    EnvGuard playbackCap("MLVAPP_PLAYBACK_MAX_THREADS");
    EnvGuard disableCap("MLVAPP_DISABLE_PLAYBACK_THREAD_CAP");

    qunsetenv("MLVAPP_FORCE_THREADS");
    qunsetenv("MLVAPP_FORCE_SINGLETHREAD");
    qputenv("MLVAPP_PLAYBACK_MAX_THREADS", QByteArrayLiteral("1"));
    qunsetenv("MLVAPP_DISABLE_PLAYBACK_THREAD_CAP");

    ASSERT_EQ(1, mlvappEffectivePlaybackWorkerThreadCount());
}

TEST(WorkerThreadCount, PlaybackWorkerCountCanDisableCap)
{
    EnvGuard forceThreads("MLVAPP_FORCE_THREADS");
    EnvGuard forceSingle("MLVAPP_FORCE_SINGLETHREAD");
    EnvGuard playbackCap("MLVAPP_PLAYBACK_MAX_THREADS");
    EnvGuard disableCap("MLVAPP_DISABLE_PLAYBACK_THREAD_CAP");

    qunsetenv("MLVAPP_FORCE_THREADS");
    qunsetenv("MLVAPP_FORCE_SINGLETHREAD");
    qputenv("MLVAPP_PLAYBACK_MAX_THREADS", QByteArrayLiteral("1"));
    qputenv("MLVAPP_DISABLE_PLAYBACK_THREAD_CAP", QByteArrayLiteral("1"));

    ASSERT_EQ(mlvappEffectiveWorkerThreadCount(),
              mlvappEffectivePlaybackWorkerThreadCount());
}

TEST(WorkerThreadCount, DefaultPlaybackCapScalesToSixteenThreads)
{
    ASSERT_EQ(1, mlvappDefaultPlaybackWorkerThreadCapFor(1));
    ASSERT_EQ(6, mlvappDefaultPlaybackWorkerThreadCapFor(6));
    ASSERT_EQ(8, mlvappDefaultPlaybackWorkerThreadCapFor(8));
    ASSERT_EQ(16, mlvappDefaultPlaybackWorkerThreadCapFor(16));
    ASSERT_EQ(16, mlvappDefaultPlaybackWorkerThreadCapFor(32));
}

TEST(WorkerThreadCount, PlaybackOpenMpTargetCapsOversubscribedTeams)
{
    ASSERT_EQ(6, mlvappPlaybackOpenMpThreadTargetFor(6, 16));
}

TEST(WorkerThreadCount, PlaybackOpenMpTargetRespectsLowerUserLimit)
{
    ASSERT_EQ(4, mlvappPlaybackOpenMpThreadTargetFor(6, 4));
}

TEST(WorkerThreadCount, PlaybackOpenMpTargetFallsBackToCurrentForInvalidWorkerCount)
{
    ASSERT_EQ(3, mlvappPlaybackOpenMpThreadTargetFor(0, 3));
}

// CPU-S1-FS-SPIKE-TEAM-PARTITION-1: the recon / prep team knobs.
TEST(WorkerThreadCount, PlaybackTeamValueAcceptsOnlyPositiveDecimalIntegers)
{
    ASSERT_EQ(0, mlvappPlaybackTeamRequestFromValue(QByteArray()));
    ASSERT_EQ(0, mlvappPlaybackTeamRequestFromValue(QByteArrayLiteral("0")));
    ASSERT_EQ(0, mlvappPlaybackTeamRequestFromValue(QByteArrayLiteral("000")));
    ASSERT_EQ(0, mlvappPlaybackTeamRequestFromValue(QByteArrayLiteral("-4")));
    ASSERT_EQ(0, mlvappPlaybackTeamRequestFromValue(QByteArrayLiteral("+4")));
    ASSERT_EQ(0, mlvappPlaybackTeamRequestFromValue(QByteArrayLiteral(" 4")));
    ASSERT_EQ(0, mlvappPlaybackTeamRequestFromValue(QByteArrayLiteral("4 ")));
    ASSERT_EQ(0, mlvappPlaybackTeamRequestFromValue(QByteArrayLiteral("4x")));
    ASSERT_EQ(0, mlvappPlaybackTeamRequestFromValue(QByteArrayLiteral("0x8")));
    ASSERT_EQ(0, mlvappPlaybackTeamRequestFromValue(QByteArrayLiteral("1.5")));
    ASSERT_EQ(0, mlvappPlaybackTeamRequestFromValue(QByteArrayLiteral("junk")));
    ASSERT_EQ(1, mlvappPlaybackTeamRequestFromValue(QByteArrayLiteral("1")));
    ASSERT_EQ(12, mlvappPlaybackTeamRequestFromValue(QByteArrayLiteral("12")));
    ASSERT_EQ(6, mlvappPlaybackTeamRequestFromValue(QByteArrayLiteral("006")));
    ASSERT_EQ(1000000, mlvappPlaybackTeamRequestFromValue(QByteArrayLiteral("99999999999999999999")));
}

TEST(WorkerThreadCount, PlaybackTeamKnobsUnsetAreExactlyThePlaybackCount)
{
    EnvGuard forceThreads("MLVAPP_FORCE_THREADS");
    EnvGuard forceSingle("MLVAPP_FORCE_SINGLETHREAD");
    EnvGuard disableCap("MLVAPP_DISABLE_PLAYBACK_THREAD_CAP");
    EnvGuard recon("MLVAPP_PLAYBACK_RECON_OMP_THREADS");
    EnvGuard prep("MLVAPP_PLAYBACK_PREP_OMP_THREADS");
    qunsetenv("MLVAPP_FORCE_THREADS");
    qunsetenv("MLVAPP_FORCE_SINGLETHREAD");
    qunsetenv("MLVAPP_DISABLE_PLAYBACK_THREAD_CAP");

    /* Verify deterministic auto partition table (recon + prep <= logicalCpus). */
    const struct { int cpus; int cap; int expectedRecon; int expectedPrep; } table[] = {
        {  1,  1,  1, 1 },
        {  2,  2,  1, 1 },
        {  4,  4,  2, 1 },
        {  8,  8,  4, 2 },
        { 12, 12,  7, 3 },
        { 16, 16,  9, 5 },
        { 20, 16, 12, 6 },
        { 32, 16, 16, 14 },
    };
    for (const auto & row : table) {
        int r = 0, p = 0;
        mlvappDefaultPlaybackTeamPartition(row.cpus, row.cap, &r, &p);
        ASSERT_EQ(row.expectedRecon, r);
        ASSERT_EQ(row.expectedPrep, p);
        ASSERT_TRUE(r <= row.cap && p <= row.cap);
        if (row.cpus >= 2) {
            ASSERT_TRUE(r + p <= row.cpus);
        }
    }

    int expectedAutoRecon = 0;
    int expectedAutoPrep = 0;
    const int playbackCap = mlvappEffectivePlaybackWorkerThreadCount();
    mlvappDefaultPlaybackTeamPartition(QThread::idealThreadCount(), playbackCap, &expectedAutoRecon, &expectedAutoPrep);
    for (const char *value : { static_cast<const char *>(nullptr), "", "0", "junk", "-3" }) {
        if (value) {
            qputenv("MLVAPP_PLAYBACK_RECON_OMP_THREADS", QByteArray(value));
            qputenv("MLVAPP_PLAYBACK_PREP_OMP_THREADS", QByteArray(value));
        } else {
            qunsetenv("MLVAPP_PLAYBACK_RECON_OMP_THREADS");
            qunsetenv("MLVAPP_PLAYBACK_PREP_OMP_THREADS");
        }
        ASSERT_EQ(0, mlvappPlaybackReconTeamRequest());
        ASSERT_EQ(0, mlvappPlaybackPrepTeamRequest());
        ASSERT_EQ(expectedAutoRecon, mlvappPlaybackReconWorkerThreadCount());
        ASSERT_EQ(expectedAutoPrep, mlvappPlaybackPrepWorkerThreadCount());
    }

    /* Escape hatch: disabling the playback thread cap returns the full playback count. */
    qunsetenv("MLVAPP_PLAYBACK_RECON_OMP_THREADS");
    qunsetenv("MLVAPP_PLAYBACK_PREP_OMP_THREADS");
    qputenv("MLVAPP_DISABLE_PLAYBACK_THREAD_CAP", QByteArrayLiteral("1"));
    ASSERT_EQ(mlvappEffectivePlaybackWorkerThreadCount(), mlvappPlaybackReconWorkerThreadCount());
    ASSERT_EQ(mlvappEffectivePlaybackWorkerThreadCount(), mlvappPlaybackPrepWorkerThreadCount());
}

TEST(WorkerThreadCount, PlaybackTeamKnobsClampToThePlaybackCount)
{
    EnvGuard forceThreads("MLVAPP_FORCE_THREADS");
    EnvGuard forceSingle("MLVAPP_FORCE_SINGLETHREAD");
    EnvGuard playbackCap("MLVAPP_PLAYBACK_MAX_THREADS");
    EnvGuard recon("MLVAPP_PLAYBACK_RECON_OMP_THREADS");
    EnvGuard prep("MLVAPP_PLAYBACK_PREP_OMP_THREADS");
    qunsetenv("MLVAPP_FORCE_THREADS");
    qunsetenv("MLVAPP_FORCE_SINGLETHREAD");
    qunsetenv("MLVAPP_PLAYBACK_MAX_THREADS");
    const int cap = mlvappEffectivePlaybackWorkerThreadCount();
    qputenv("MLVAPP_PLAYBACK_RECON_OMP_THREADS", QByteArrayLiteral("1"));
    qputenv("MLVAPP_PLAYBACK_PREP_OMP_THREADS", QByteArrayLiteral("999"));
    ASSERT_EQ(1, mlvappPlaybackReconWorkerThreadCount());
    ASSERT_EQ(1, mlvappPlaybackReconTeamRequest());
    ASSERT_EQ(cap, mlvappPlaybackPrepWorkerThreadCount());
    ASSERT_EQ(cap, mlvappPlaybackPrepTeamRequest());
    qputenv("MLVAPP_PLAYBACK_RECON_OMP_THREADS", QByteArrayLiteral("12"));
    qputenv("MLVAPP_PLAYBACK_PREP_OMP_THREADS", QByteArrayLiteral("6"));
    // Locals: qMin returns a reference, which must not outlive its temporaries inside ASSERT_EQ.
    const int expectedRecon = cap < 12 ? cap : 12;
    const int expectedPrep = cap < 6 ? cap : 6;
    ASSERT_EQ(expectedRecon, mlvappPlaybackReconWorkerThreadCount());
    ASSERT_EQ(expectedPrep, mlvappPlaybackPrepWorkerThreadCount());
    // The general playback count itself is untouched by the knobs.
    ASSERT_EQ(cap, mlvappEffectivePlaybackWorkerThreadCount());
}

TEST(WorkerThreadCount, PlaybackTeamKnobsAreInertUnderAThreadOverride)
{
    EnvGuard forceThreads("MLVAPP_FORCE_THREADS");
    EnvGuard forceSingle("MLVAPP_FORCE_SINGLETHREAD");
    EnvGuard recon("MLVAPP_PLAYBACK_RECON_OMP_THREADS");
    EnvGuard prep("MLVAPP_PLAYBACK_PREP_OMP_THREADS");
    qputenv("MLVAPP_PLAYBACK_RECON_OMP_THREADS", QByteArrayLiteral("2"));
    qputenv("MLVAPP_PLAYBACK_PREP_OMP_THREADS", QByteArrayLiteral("3"));
    qunsetenv("MLVAPP_FORCE_SINGLETHREAD");
    qputenv("MLVAPP_FORCE_THREADS", QByteArrayLiteral("8"));
    ASSERT_EQ(0, mlvappPlaybackReconTeamRequest());
    ASSERT_EQ(0, mlvappPlaybackPrepTeamRequest());
    ASSERT_EQ(8, mlvappPlaybackReconWorkerThreadCount());
    ASSERT_EQ(8, mlvappPlaybackPrepWorkerThreadCount());
    qunsetenv("MLVAPP_FORCE_THREADS");
    qputenv("MLVAPP_FORCE_SINGLETHREAD", QByteArrayLiteral("1"));
    ASSERT_EQ(0, mlvappPlaybackReconTeamRequest());
    ASSERT_EQ(0, mlvappPlaybackPrepTeamRequest());
    ASSERT_EQ(1, mlvappPlaybackReconWorkerThreadCount());
    ASSERT_EQ(1, mlvappPlaybackPrepWorkerThreadCount());
}

// Adversary pass 2 A2 on 95d5498e: MLVAPP_FORCE_SINGLETHREAD=true activates single-thread mode (ForceSingleThread.cpp envTruthy) though it is
// no integer, so the knobs must be inert under it too, and an unset knob still changes nothing.
TEST(WorkerThreadCount, PlaybackTeamKnobsAreInertUnderAnyTruthySingleThreadValue)
{
    EnvGuard forceThreads("MLVAPP_FORCE_THREADS");
    EnvGuard forceSingle("MLVAPP_FORCE_SINGLETHREAD");
    EnvGuard recon("MLVAPP_PLAYBACK_RECON_OMP_THREADS");
    EnvGuard prep("MLVAPP_PLAYBACK_PREP_OMP_THREADS");
    qunsetenv("MLVAPP_FORCE_THREADS");
    qunsetenv("MLVAPP_FORCE_SINGLETHREAD");
    qunsetenv("MLVAPP_PLAYBACK_RECON_OMP_THREADS");
    qunsetenv("MLVAPP_PLAYBACK_PREP_OMP_THREADS");
    const int unsetCount = mlvappEffectivePlaybackWorkerThreadCount();
    qputenv("MLVAPP_PLAYBACK_RECON_OMP_THREADS", QByteArrayLiteral("1"));
    qputenv("MLVAPP_PLAYBACK_PREP_OMP_THREADS", QByteArrayLiteral("1"));
    for (const QByteArray &truthy : {QByteArrayLiteral("true"), QByteArrayLiteral("TRUE"), QByteArrayLiteral("yes"), QByteArrayLiteral("on"),
                                     QByteArrayLiteral(" 1 "), QByteArrayLiteral("00"), QByteArrayLiteral("-0"), QByteArrayLiteral("x")}) {
        qputenv("MLVAPP_FORCE_SINGLETHREAD", truthy);
        ASSERT_TRUE(mlvappForceSingleThreadEnvTruthy(truthy));
        ASSERT_TRUE(mlvappPlaybackTeamOverrideActive());
        ASSERT_EQ(0, mlvappPlaybackReconTeamRequest());
        ASSERT_EQ(0, mlvappPlaybackPrepTeamRequest());
        const int playbackCount = mlvappEffectivePlaybackWorkerThreadCount();
        ASSERT_EQ(playbackCount, mlvappPlaybackReconWorkerThreadCount());
        ASSERT_EQ(playbackCount, mlvappPlaybackPrepWorkerThreadCount());
    }
    for (const QByteArray &inert : {QByteArray(), QByteArrayLiteral("0"), QByteArrayLiteral(" 0 "), QByteArrayLiteral("false"), QByteArrayLiteral("FALSE"),
                                    QByteArrayLiteral("off"), QByteArrayLiteral("No")}) {
        ASSERT_TRUE(!mlvappForceSingleThreadEnvTruthy(inert));
    }
    qputenv("MLVAPP_FORCE_SINGLETHREAD", QByteArrayLiteral("off"));
    ASSERT_TRUE(!mlvappPlaybackTeamOverrideActive());
    ASSERT_EQ(1, mlvappPlaybackReconTeamRequest());
    ASSERT_EQ(1, mlvappPlaybackPrepTeamRequest());
    qunsetenv("MLVAPP_FORCE_SINGLETHREAD");
    ASSERT_EQ(1, mlvappPlaybackReconTeamRequest());
    ASSERT_TRUE(unsetCount >= 1);
}

TEST(WorkerThreadCount, OneSidedPlaybackTeamOverrideRespectsLogicalCpuBudget)
{
    /* Verify pure shared-budget resolution on 4, 8, 16, and 20 logical CPUs.
     * On cpus >= 2, any one-sided override ALWAYS satisfies recon + prep <= cpus
     * (including when request == cpus or cap == cpus). */
    const struct {
        int cpus;
        int cap;
        int reconReq;
        int prepReq;
        int expectedRecon;
        int expectedPrep;
    } cases[] = {
        /* One-sided recon overrides: capped to cpus - 1, prep bounded to cpus - recon. */
        {  4,  4,  4, 0,  3, 1 },
        {  4,  4,  2, 0,  2, 1 },
        {  8,  8,  8, 0,  7, 1 },
        {  8,  8,  7, 0,  7, 1 },
        {  8,  8,  6, 0,  6, 2 },
        { 16, 16, 14, 0, 14, 2 },
        { 16, 16, 16, 0, 15, 1 },
        { 20, 16, 16, 0, 16, 4 },
        { 20, 20, 20, 0, 19, 1 },
        { 20, 16, 12, 0, 12, 6 },
        /* One-sided prep overrides: capped to cpus - 1, recon bounded to cpus - prep. */
        {  4,  4, 0,  4,  1, 3 },
        {  4,  4, 0,  3,  1, 3 },
        {  8,  8, 0,  6,  2, 6 },
        {  8,  8, 0,  8,  1, 7 },
        { 16, 16, 0, 12,  4, 12 },
        { 16, 16, 0, 16,  1, 15 },
        { 20, 16, 0, 16,  4, 16 },
        { 20, 20, 0, 20,  1, 19 },
        { 20, 16, 0, 10, 10, 10 },
        /* Both sides set explicitly: exact clamped requests honoured. */
        { 20, 16, 12, 6, 12, 6 },
        { 20, 16, 16, 16, 16, 16 },
        { 20, 20, 20, 20, 20, 20 },
    };
    for (const auto & c : cases) {
        int recon = 0, prep = 0;
        mlvappResolvePlaybackTeamPartition(c.cpus, c.cap, c.reconReq, c.prepReq, &recon, &prep);
        ASSERT_EQ(c.expectedRecon, recon);
        ASSERT_EQ(c.expectedPrep, prep);
        ASSERT_TRUE(recon >= 1 && recon <= c.cap);
        ASSERT_TRUE(prep >= 1 && prep <= c.cap);
        if (c.cpus >= 2 && (c.reconReq == 0) != (c.prepReq == 0)) {
            ASSERT_TRUE(recon + prep <= c.cpus);
        }
    }

    /* Live env checks on host CPU count (both default cap and cap-disabled):
     * any one-sided override ALWAYS obeys recon + prep <= logicalCpus on cpus >= 2. */
    EnvGuard forceThreads("MLVAPP_FORCE_THREADS");
    EnvGuard forceSingle("MLVAPP_FORCE_SINGLETHREAD");
    EnvGuard disableCap("MLVAPP_DISABLE_PLAYBACK_THREAD_CAP");
    EnvGuard playbackCap("MLVAPP_PLAYBACK_MAX_THREADS");
    EnvGuard reconEnv("MLVAPP_PLAYBACK_RECON_OMP_THREADS");
    EnvGuard prepEnv("MLVAPP_PLAYBACK_PREP_OMP_THREADS");
    qunsetenv("MLVAPP_FORCE_THREADS");
    qunsetenv("MLVAPP_FORCE_SINGLETHREAD");
    qunsetenv("MLVAPP_PLAYBACK_MAX_THREADS");

    const int cpus = QThread::idealThreadCount();
    for (const char * disableCapVal : { static_cast<const char *>(nullptr), "1" }) {
        if (disableCapVal) qputenv("MLVAPP_DISABLE_PLAYBACK_THREAD_CAP", QByteArray(disableCapVal));
        else qunsetenv("MLVAPP_DISABLE_PLAYBACK_THREAD_CAP");

        const int cap = mlvappEffectivePlaybackWorkerThreadCount();

        qputenv("MLVAPP_PLAYBACK_RECON_OMP_THREADS", QByteArray::number(cap));
        qunsetenv("MLVAPP_PLAYBACK_PREP_OMP_THREADS");
        int expectedRecon = 0, expectedPrep = 0;
        mlvappResolvePlaybackTeamPartition(cpus, cap, cap, 0, &expectedRecon, &expectedPrep);
        const int liveRecon1 = mlvappPlaybackReconWorkerThreadCount();
        const int livePrep1 = mlvappPlaybackPrepWorkerThreadCount();
        ASSERT_EQ(expectedRecon, liveRecon1);
        ASSERT_EQ(expectedPrep, livePrep1);
        if (cpus >= 2) {
            ASSERT_TRUE(liveRecon1 + livePrep1 <= cpus);
        }

        qunsetenv("MLVAPP_PLAYBACK_RECON_OMP_THREADS");
        qputenv("MLVAPP_PLAYBACK_PREP_OMP_THREADS", QByteArray::number(cap));
        mlvappResolvePlaybackTeamPartition(cpus, cap, 0, cap, &expectedRecon, &expectedPrep);
        const int liveRecon2 = mlvappPlaybackReconWorkerThreadCount();
        const int livePrep2 = mlvappPlaybackPrepWorkerThreadCount();
        ASSERT_EQ(expectedRecon, liveRecon2);
        ASSERT_EQ(expectedPrep, livePrep2);
        if (cpus >= 2) {
            ASSERT_TRUE(liveRecon2 + livePrep2 <= cpus);
        }
    }
}

TEST(WorkerThreadCount, PlaybackPrepAvirPoolMatchesPrepThreadBudget)
{
    PlaybackPrepAvirPool holder;
    /* Single-threaded budget (<= 1): no worker threads spawned (AVIR runs inline). */
    ASSERT_TRUE(holder.acquire(0) == nullptr);
    ASSERT_TRUE(holder.acquire(1) == nullptr);
    ASSERT_TRUE(!holder.pool);

    /* Multi-threaded budget (N >= 2): AVIR counts the calling thread as workload 0,
     * so pool spawns strictly N - 1 background workers and reports N workloads total. */
    avir_scale_thread_pool * pool3 = holder.acquire(3);
    ASSERT_TRUE(pool3 != nullptr);
    ASSERT_EQ(2u, pool3->size());
    ASSERT_EQ(3, pool3->getSuggestedWorkloadCount());
    ASSERT_TRUE(holder.acquire(3) == pool3);

    /* Budget change replaces with exact (N - 1) workers; dropping to 1 releases it. */
    avir_scale_thread_pool * pool2 = holder.acquire(2);
    ASSERT_TRUE(pool2 != nullptr);
    ASSERT_EQ(1u, pool2->size());
    ASSERT_EQ(2, pool2->getSuggestedWorkloadCount());
    ASSERT_TRUE(holder.acquire(1) == nullptr);
    ASSERT_TRUE(!holder.pool);

    /* Live prep budget integration with mlvappPlaybackPrepWorkerThreadCount(). */
    EnvGuard forceThreads("MLVAPP_FORCE_THREADS");
    EnvGuard forceSingle("MLVAPP_FORCE_SINGLETHREAD");
    EnvGuard disableCap("MLVAPP_DISABLE_PLAYBACK_THREAD_CAP");
    EnvGuard playbackCap("MLVAPP_PLAYBACK_MAX_THREADS");
    EnvGuard reconEnv("MLVAPP_PLAYBACK_RECON_OMP_THREADS");
    EnvGuard prepEnv("MLVAPP_PLAYBACK_PREP_OMP_THREADS");
    qunsetenv("MLVAPP_FORCE_THREADS");
    qunsetenv("MLVAPP_FORCE_SINGLETHREAD");
    qunsetenv("MLVAPP_DISABLE_PLAYBACK_THREAD_CAP");
    qunsetenv("MLVAPP_PLAYBACK_MAX_THREADS");
    qunsetenv("MLVAPP_PLAYBACK_RECON_OMP_THREADS");

    qputenv("MLVAPP_PLAYBACK_PREP_OMP_THREADS", "1");
    ASSERT_EQ(1, mlvappPlaybackPrepWorkerThreadCount());
    ASSERT_TRUE(holder.acquire(mlvappPlaybackPrepWorkerThreadCount()) == nullptr);

    const int cpus = QThread::idealThreadCount();
    if (cpus >= 4) {
        qputenv("MLVAPP_PLAYBACK_PREP_OMP_THREADS", "3");
        const int prepBudget = mlvappPlaybackPrepWorkerThreadCount();
        const int reconBudget = mlvappPlaybackReconWorkerThreadCount();
        ASSERT_EQ(3, prepBudget);
        ASSERT_TRUE(reconBudget + prepBudget <= cpus);
        avir_scale_thread_pool * livePool = holder.acquire(prepBudget);
        ASSERT_TRUE(livePool != nullptr);
        ASSERT_EQ(static_cast<size_t>(prepBudget - 1), livePool->size());
        ASSERT_EQ(prepBudget, livePool->getSuggestedWorkloadCount());
    }
}
