#ifndef BATCHCPUSAMPLER_H
#define BATCHCPUSAMPLER_H

/* IN-APP-BATCH-ORCHESTRATOR-PARITY-1: the real CPU readings BatchCpuScheduler decides on.
 *
 * Utilization is total system CPU between two calls (Windows GetSystemTimes; /proc/stat elsewhere).
 * Performance is "Processor Information(_Total)\% Processor Performance" (Windows PDH, English counter
 * name so it works on any UI language): actual speed as a percent of nominal, above 100 with boost. It
 * needs no admin rights. Either reads -1 when the platform offers nothing; the scheduler then keeps the
 * orchestrator's rules and simply has no heat signal. */

#include <QtGlobal>

class BatchCpuSampler
{
public:
    BatchCpuSampler();
    ~BatchCpuSampler();
    BatchCpuSampler( const BatchCpuSampler & ) = delete;
    BatchCpuSampler &operator=( const BatchCpuSampler & ) = delete;

    /* Utilization in percent since the previous call; -1 on the first call or with no reading. */
    double utilization();
    /* Processor performance in percent of nominal; -1 when unavailable. */
    double performance();

private:
    quint64 m_idle = 0;
    quint64 m_total = 0;
    bool m_primed = false;
    void *m_query = nullptr;
    void *m_counter = nullptr;
};

#endif // BATCHCPUSAMPLER_H
