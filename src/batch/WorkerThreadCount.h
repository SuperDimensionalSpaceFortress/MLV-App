#ifndef MLVAPP_WORKER_THREAD_COUNT_H
#define MLVAPP_WORKER_THREAD_COUNT_H

#include <QByteArray>
#include <QThread>
#include <QtGlobal>

#include "EnvFlags.h"

#ifdef _OPENMP
#include <omp.h>
#endif

inline bool mlvappWorkerThreadOverrideActive()
{
    bool singleThreadOk = false;
    const int singleThread =
        qEnvironmentVariableIntValue("MLVAPP_FORCE_SINGLETHREAD", &singleThreadOk);
    if (singleThreadOk && singleThread > 0) {
        return true;
    }

    bool forcedOk = false;
    const int forced =
        qEnvironmentVariableIntValue("MLVAPP_FORCE_THREADS", &forcedOk);
    return forcedOk && forced > 0;
}

inline bool mlvappEnvFlagEnabled(const char *name)
{
    return mlvappEnvFlagEnabled(qgetenv(name));
}

/* Test and debug override.
 * When MLVAPP_FORCE_THREADS is set to a positive integer, prefer that value
 * over the host's ideal thread count so pipeline outputs can be reproduced
 * deterministically across machines. */
inline int mlvappEffectiveWorkerThreadCount()
{
    bool singleThreadOk = false;
    const int singleThread =
        qEnvironmentVariableIntValue("MLVAPP_FORCE_SINGLETHREAD", &singleThreadOk);
    if (singleThreadOk && singleThread > 0) {
        return 1;
    }

    bool ok = false;
    const int forced = qEnvironmentVariableIntValue("MLVAPP_FORCE_THREADS", &ok);
    if (ok && forced > 0) {
        return forced;
    }

    const int ideal = QThread::idealThreadCount();
    return ideal > 0 ? ideal : 1;
}

inline int mlvappDefaultPlaybackWorkerThreadCapFor(int workerThreads)
{
    if (workerThreads <= 0) {
        return 1;
    }

    return qBound(1, workerThreads, 16);
}

/* GUI playback can become slower when CPU-bound hosts spawn more llrawproc and
 * processing workers than the host can run without contention. Keep explicit
 * test/user thread overrides exact, but let auto playback scale on many-core
 * hosts while staying below the high-contention zone. */
inline int mlvappEffectivePlaybackWorkerThreadCount()
{
    const int workerThreads = mlvappEffectiveWorkerThreadCount();
    if (mlvappWorkerThreadOverrideActive()
        || mlvappEnvFlagEnabled("MLVAPP_DISABLE_PLAYBACK_THREAD_CAP")) {
        return workerThreads;
    }

    bool capOk = false;
    int cap = qEnvironmentVariableIntValue("MLVAPP_PLAYBACK_MAX_THREADS", &capOk);
    if (!capOk || cap <= 0) {
        cap = mlvappDefaultPlaybackWorkerThreadCapFor(workerThreads);
    }

    return qBound(1, workerThreads, cap);
}

/* CPU-S1-FS-SPIKE-TEAM-PARTITION-1: an opt-in, default-OFF asymmetric split of the playback
 * OpenMP teams (bench knob). MLVAPP_PLAYBACK_RECON_OMP_THREADS sizes the recon side (the
 * render thread, the cpu_cores llrawproc reads, and the Phase-3 recon worker) and
 * MLVAPP_PLAYBACK_PREP_OMP_THREADS sizes the playback prep thread's team. A value is read only
 * when it is a positive decimal integer (digits only); anything else is unset. It is clamped to
 * [1, mlvappEffectivePlaybackWorkerThreadCount()] and is INERT while MLVAPP_FORCE_THREADS or
 * MLVAPP_FORCE_SINGLETHREAD is active, so deterministic test runs keep their exact count.
 * Returns the request, 0 when it is unset or inert. */
inline int mlvappPlaybackTeamRequestFromValue(const QByteArray &raw)
{
    if (raw.isEmpty()) {
        return 0;
    }
    qint64 value = 0;
    for (const char c : raw) {
        if (c < '0' || c > '9') {
            return 0;
        }
        if (value < 1000000) {
            value = value * 10 + (c - '0');
        }
    }
    return value > 0 ? static_cast<int>(qMin<qint64>(value, 1000000)) : 0;
}

/* Adversary pass 2 A2 on 95d5498e: MLVAPP_FORCE_SINGLETHREAD is ACTIVE by ForceSingleThread.cpp's envTruthy rule (trimmed; anything but
 * empty, "0", "false", "off" or "no", case-insensitive), so "true" activates single-thread mode while the integer read in
 * mlvappWorkerThreadOverrideActive() says no override. The team knobs are inert under either reading. (mlvappWorkerThreadOverrideActive
 * itself is unchanged: its callers predate this card.) */
inline bool mlvappForceSingleThreadEnvTruthy(const QByteArray &raw)
{
    const QByteArray value = raw.trimmed();
    if (value.isEmpty() || value == "0") {
        return false;
    }
    return value.compare("false", Qt::CaseInsensitive) != 0 && value.compare("off", Qt::CaseInsensitive) != 0
        && value.compare("no", Qt::CaseInsensitive) != 0;
}

inline bool mlvappPlaybackTeamOverrideActive()
{
    return mlvappWorkerThreadOverrideActive() || mlvappForceSingleThreadEnvTruthy(qgetenv("MLVAPP_FORCE_SINGLETHREAD"));
}

inline int mlvappPlaybackTeamRequest(const char *name)
{
    if (mlvappPlaybackTeamOverrideActive()) {
        return 0;
    }
    const int requested = mlvappPlaybackTeamRequestFromValue(qgetenv(name));
    return requested > 0 ? qBound(1, requested, mlvappEffectivePlaybackWorkerThreadCount()) : 0;
}

inline int mlvappPlaybackReconTeamRequest()
{
    return mlvappPlaybackTeamRequest("MLVAPP_PLAYBACK_RECON_OMP_THREADS");
}

inline int mlvappPlaybackPrepTeamRequest()
{
    return mlvappPlaybackTeamRequest("MLVAPP_PLAYBACK_PREP_OMP_THREADS");
}

/* Wave F4a: default non-oversubscribed split of the concurrent playback OpenMP
 * teams (ReconWorker + PlaybackPrepThread) when no explicit team knob or
 * test/debug thread override is active. Leaves headroom for the GUI thread and
 * prefetch decoders so recon_omp + prep_omp <= logicalCpus. */
inline void mlvappDefaultPlaybackTeamPartition(int logicalCpus,
                                               int playbackCap,
                                               int *reconOut,
                                               int *prepOut)
{
    const int cap = qMax(1, playbackCap);
    const int cpus = logicalCpus > 0 ? logicalCpus : cap;
    int recon = cap;
    int prep = cap;
    if (cpus >= 4) {
        const int reserve = (cpus >= 8) ? 2 : 1;
        const int budget = qMax(2, cpus - reserve);
        recon = qBound(1, (budget * 2 + 1) / 3, cap);
        prep = qBound(1, budget - recon, cap);
    } else if (cpus >= 2) {
        recon = qBound(1, cpus - 1, cap);
        prep = qBound(1, cpus - recon, cap);
    }
    if (reconOut) {
        *reconOut = recon;
    }
    if (prepOut) {
        *prepOut = prep;
    }
}

/* Resolve both recon and prep teams against a shared logicalCpus budget.
 * - When both sides are explicitly requested, exact clamped requests are honoured.
 * - When only one side is explicitly requested (and logicalCpus >= 2), cap that
 *   side at logicalCpus - 1 and bound the unset peer to min(defaultPeer,
 *   logicalCpus - explicitSide) so recon + prep <= logicalCpus always holds. */
inline void mlvappResolvePlaybackTeamPartition(int logicalCpus,
                                               int playbackCap,
                                               int reconRequest,
                                               int prepRequest,
                                               int *reconOut,
                                               int *prepOut)
{
    const int cap = qMax(1, playbackCap);
    const int cpus = logicalCpus > 0 ? logicalCpus : cap;
    int defaultRecon = cap;
    int defaultPrep = cap;
    mlvappDefaultPlaybackTeamPartition(cpus, cap, &defaultRecon, &defaultPrep);

    int recon = defaultRecon;
    int prep = defaultPrep;
    if (reconRequest > 0 && prepRequest > 0) {
        recon = qBound(1, reconRequest, cap);
        prep = qBound(1, prepRequest, cap);
    } else if (reconRequest > 0) {
        const int maxOneSided = (cpus >= 2) ? qMin(cap, cpus - 1) : 1;
        recon = qBound(1, reconRequest, maxOneSided);
        const int remaining = qMax(1, cpus - recon);
        prep = qBound(1, qMin(defaultPrep, remaining), cap);
    } else if (prepRequest > 0) {
        const int maxOneSided = (cpus >= 2) ? qMin(cap, cpus - 1) : 1;
        prep = qBound(1, prepRequest, maxOneSided);
        const int remaining = qMax(1, cpus - prep);
        recon = qBound(1, qMin(defaultRecon, remaining), cap);
    }

    if (reconOut) {
        *reconOut = recon;
    }
    if (prepOut) {
        *prepOut = prep;
    }
}

/* The recon / prep team size: exact override under MLVAPP_FORCE_THREADS /
 * MLVAPP_FORCE_SINGLETHREAD; full playback count when neither knob is set and
 * MLVAPP_DISABLE_PLAYBACK_THREAD_CAP is enabled; otherwise resolved through
 * mlvappResolvePlaybackTeamPartition against logicalCpus. */
inline int mlvappPlaybackReconWorkerThreadCount()
{
    const int cap = mlvappEffectivePlaybackWorkerThreadCount();
    if (mlvappPlaybackTeamOverrideActive()) {
        return cap;
    }
    const int reconReq = mlvappPlaybackReconTeamRequest();
    const int prepReq = mlvappPlaybackPrepTeamRequest();
    if (reconReq == 0 && prepReq == 0
        && mlvappEnvFlagEnabled("MLVAPP_DISABLE_PLAYBACK_THREAD_CAP")) {
        return cap;
    }
    int recon = cap;
    mlvappResolvePlaybackTeamPartition(QThread::idealThreadCount(),
                                       cap,
                                       reconReq,
                                       prepReq,
                                       &recon,
                                       nullptr);
    return recon;
}

inline int mlvappPlaybackPrepWorkerThreadCount()
{
    const int cap = mlvappEffectivePlaybackWorkerThreadCount();
    if (mlvappPlaybackTeamOverrideActive()) {
        return cap;
    }
    const int reconReq = mlvappPlaybackReconTeamRequest();
    const int prepReq = mlvappPlaybackPrepTeamRequest();
    if (reconReq == 0 && prepReq == 0
        && mlvappEnvFlagEnabled("MLVAPP_DISABLE_PLAYBACK_THREAD_CAP")) {
        return cap;
    }
    int prep = cap;
    mlvappResolvePlaybackTeamPartition(QThread::idealThreadCount(),
                                       cap,
                                       reconReq,
                                       prepReq,
                                       nullptr,
                                       &prep);
    return prep;
}

inline int mlvappPlaybackOpenMpThreadTargetFor(int workerThreads, int currentOpenMpMaxThreads)
{
    if (workerThreads <= 0) {
        return currentOpenMpMaxThreads > 0 ? currentOpenMpMaxThreads : 1;
    }

    if (currentOpenMpMaxThreads > 0 && currentOpenMpMaxThreads < workerThreads) {
        return currentOpenMpMaxThreads;
    }

    return workerThreads;
}

inline int mlvappApplyPlaybackOpenMpThreadCount(int workerThreads)
{
#ifdef _OPENMP
    const int currentOpenMpMaxThreads = omp_get_max_threads();
    const int target =
        mlvappPlaybackOpenMpThreadTargetFor(workerThreads, currentOpenMpMaxThreads);
    if (target > 0 && target != currentOpenMpMaxThreads) {
        omp_set_num_threads(target);
    }
    return target;
#else
    Q_UNUSED(workerThreads);
    return 1;
#endif
}

#endif
