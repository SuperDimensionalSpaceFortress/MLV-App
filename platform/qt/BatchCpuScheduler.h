#ifndef BATCHCPUSCHEDULER_H
#define BATCHCPUSCHEDULER_H

/* IN-APP-BATCH-ORCHESTRATOR-PARITY-1: how many batch jobs run at once, scaled to CPU load and heat.
 *
 * Owner goal (2026-11-29): use as much CPU as possible, keep the machine responsive, and never let the
 * CPU throttle from heat.
 *
 * Load: a port of the MLV Batch Orchestrator's CpuScalingEngine (Services/CpuScalingEngine.cs, K-62 and
 * K-63), rule for rule:
 *   - 0 -> 1 always: with work queued and nothing running, a job starts whatever the CPU reads.
 *   - up to immediateWorkers (2) start without a CPU check (K-63: short clips otherwise never overlap).
 *   - beyond that, a job starts only while the CPU, averaged over samples taken SINCE the last start or
 *     exit, is below target - 10 points, after at least freshSamplesAfterSpawn (2) samples since a start
 *     and freshSamplesAfterExit (1) since an exit, plus a spawnCooldownMs floor (5 s) after a start (K-62).
 *   - never more than min(maxWorkers, logical cores); a running job is never killed to shed load.
 *   Only the default target differs: 90 % instead of the orchestrator's 50 %, because the owner wants the
 *   CPU used to the full. Responsiveness comes from the children running below normal priority
 *   (BatchWorkerPool), not from leaving the CPU idle.
 *
 * Heat: Windows gives no CPU temperature without admin rights or vendor drivers, but it does give the
 * CPU's actual performance relative to nominal ("% Processor Performance", what Task Manager shows as
 * Speed). Under sustained load, a CPU that is throttling for heat (or running out of boost headroom)
 * shows it as performance falling well below what the same load reached while cool. The thermal guard:
 *   - learns the peak performance held for two busy samples in a row (CPU >= busyPercent), so a single
 *     boost spike cannot set the bar;
 *   - calls it throttling when performance stays below throttleFraction (85 %) of that peak for
 *     throttleSamples (3) consecutive busy samples (15 s at the 5 s tick);
 *   - then lowers a worker cap by one below the jobs running (never below 1), so no new job starts and a
 *     finishing job is not replaced; it never kills a running job;
 *   - and raises the cap by one again after recoverMs (2 min) with no throttling.
 *
 * Pure: the caller feeds samples and the clock (milliseconds), so the console suite replays the
 * orchestrator's own tests and the heat rules without a timer. BatchCpuSampler reads the real counters. */

#include <QList>
#include <QtGlobal>

class BatchCpuScheduler
{
public:
    explicit BatchCpuScheduler( int logicalCores );

    int targetPercent = 90;
    int maxWorkers = 4;
    int immediateWorkers = 2;
    int spawnCooldownMs = 5000;
    int freshSamplesAfterSpawn = 2;
    int freshSamplesAfterExit = 1;

    double busyPercent = 80.0;
    double throttleFraction = 0.85;
    int throttleSamples = 3;
    int recoverMs = 120000;

    int effectiveMax() const;
    /* The smoothed CPU (last 3 samples) for display; -1 before the first sample. */
    double currentCpuPercent() const;

    void recordSample( double cpuPercent );
    bool shouldSpawn( int activeWorkers, int queuedCount, qint64 nowMs ) const;
    void recordSpawn( qint64 nowMs );
    void notifyWorkerExited();
    /* A new run: the first start is immediate again. */
    void reset();

    /* Heat: one performance sample (percent of nominal, may exceed 100 with boost; < 0 = no reading)
     * with the CPU utilization taken at the same tick and the jobs running. */
    void recordPerformance( double performancePercent, double cpuPercent, int activeWorkers, qint64 nowMs );
    /* The heat cap on running jobs (effectiveMax() while not throttling). */
    int thermalCap() const;
    bool throttling() const { return m_throttledSince >= 0; }
    double peakPerformance() const { return m_peakPerformance; }

private:
    int m_logicalCores;
    QList<double> m_readings;      /* display smoothing, last 3 */
    QList<double> m_fresh;         /* decision window since the last start or exit, last 3 */
    bool m_initialized = false;
    qint64 m_lastSpawnMs = -1;
    int m_requiredFresh = 1;

    double m_peakPerformance = -1.0;
    double m_prevBusyPerformance = -1.0;
    int m_lowSamples = 0;
    int m_thermalCap = 0;          /* 0 = no cap */
    qint64 m_throttledSince = -1;
    qint64 m_lastThrottleMs = -1;
};

#endif // BATCHCPUSCHEDULER_H
