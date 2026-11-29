#include "BatchCpuScheduler.h"

#include <algorithm>

namespace {

constexpr int kWindow = 3;

double average( const QList<double> &values )
{
    if( values.isEmpty() ) return 0.0;
    double sum = 0.0;
    for( double v : values ) sum += v;
    return sum / values.size();
}

void pushCapped( QList<double> *values, double v )
{
    values->append( v );
    while( values->size() > kWindow ) values->removeFirst();
}

} // namespace

BatchCpuScheduler::BatchCpuScheduler( int logicalCores )
    : m_logicalCores( logicalCores < 1 ? 1 : logicalCores )
{
}

int BatchCpuScheduler::effectiveMax() const
{
    return std::max( 1, std::min( maxWorkers, m_logicalCores ) );
}

double BatchCpuScheduler::currentCpuPercent() const
{
    return m_readings.isEmpty() ? -1.0 : average( m_readings );
}

void BatchCpuScheduler::recordSample( double cpuPercent )
{
    if( cpuPercent < 0.0 ) return; /* no reading */
    m_initialized = true;
    pushCapped( &m_readings, cpuPercent );
    pushCapped( &m_fresh, cpuPercent );
}

bool BatchCpuScheduler::shouldSpawn( int activeWorkers, int queuedCount, qint64 nowMs ) const
{
    if( queuedCount <= 0 ) return false;
    if( activeWorkers == 0 ) return true;                 /* 0 -> 1 is never gated, not even by heat */
    if( activeWorkers >= effectiveMax() ) return false;
    if( activeWorkers >= thermalCap() ) return false;     /* heat outranks the immediate floor */
    if( activeWorkers < std::min( std::max( 1, immediateWorkers ), effectiveMax() ) ) return true; /* K-63 */
    if( !m_initialized ) return false;
    if( m_fresh.size() < m_requiredFresh ) return false;  /* K-62: decide on readings taken after the change */
    if( m_lastSpawnMs >= 0 && nowMs - m_lastSpawnMs < spawnCooldownMs ) return false;
    return average( m_fresh ) < targetPercent - 10.0;
}

void BatchCpuScheduler::recordSpawn( qint64 nowMs )
{
    m_lastSpawnMs = nowMs;
    m_fresh.clear();
    m_requiredFresh = std::max( 1, freshSamplesAfterSpawn );
}

void BatchCpuScheduler::notifyWorkerExited()
{
    const int stillNeededForSpawn = std::max( 0, m_requiredFresh - static_cast<int>( m_fresh.size() ) );
    m_fresh.clear();
    m_requiredFresh = std::max( std::max( 1, freshSamplesAfterExit ), stillNeededForSpawn );
}

void BatchCpuScheduler::reset()
{
    m_lastSpawnMs = -1;
}

void BatchCpuScheduler::recordPerformance( double performancePercent, double cpuPercent, int activeWorkers, qint64 nowMs )
{
    const bool busy = performancePercent >= 0.0 && cpuPercent >= busyPercent && activeWorkers > 0;
    /* The peak rises only to a level held for two busy samples in a row, so one boost spike cannot set a
     * bar the CPU never meets again. */
    const double held = busy && m_prevBusyPerformance >= 0.0 ? std::min( performancePercent, m_prevBusyPerformance ) : -1.0;
    m_prevBusyPerformance = busy ? performancePercent : -1.0;
    if( !busy )
    {
        m_lowSamples = 0; /* only a busy CPU says anything about heat */
    }
    else if( held > m_peakPerformance )
    {
        m_peakPerformance = held;
        m_lowSamples = 0;
    }
    else if( m_peakPerformance < 0.0 )
    {
        m_lowSamples = 0; /* no peak learned yet */
    }
    else if( performancePercent < throttleFraction * m_peakPerformance )
    {
        if( ++m_lowSamples >= throttleSamples )
        {
            /* Throttling: one job fewer than now may run (never fewer than one); a finishing job is not
             * replaced. Each further sustained dip lowers it again. */
            m_thermalCap = std::max( 1, std::min( activeWorkers, thermalCap() ) - 1 );
            if( m_throttledSince < 0 ) m_throttledSince = nowMs;
            m_lastThrottleMs = nowMs;
            m_lowSamples = 0;
        }
    }
    else
    {
        m_lowSamples = 0;
    }

    /* Recovery: a quiet spell with no throttling gives one job back. */
    if( m_thermalCap > 0 && m_lastThrottleMs >= 0 && nowMs - m_lastThrottleMs >= recoverMs )
    {
        ++m_thermalCap;
        m_lastThrottleMs = nowMs;
        if( m_thermalCap >= effectiveMax() )
        {
            m_thermalCap = 0;
            m_throttledSince = -1;
            m_lastThrottleMs = -1;
        }
    }
}

int BatchCpuScheduler::thermalCap() const
{
    return m_thermalCap > 0 ? std::min( m_thermalCap, effectiveMax() ) : effectiveMax();
}
