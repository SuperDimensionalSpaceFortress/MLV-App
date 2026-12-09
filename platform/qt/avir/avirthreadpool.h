#ifndef AVIRTHREADPOOL_H
#define AVIRTHREADPOOL_H

#include <deque>
#include <memory>
#include <new>
#include <system_error>

#include "ThreadPool.h"
#include "avir.h"

using thread_pool_base = ThreadPool;
class avir_scale_thread_pool : public avir::CImageResizerThreadPool, public thread_pool_base
{
public:
    explicit avir_scale_thread_pool(size_t workerCount = 0)
        : thread_pool_base(workerCount)
    {
    }

    /* avir::CImageResizer counts the calling thread as workload 0 and enqueues
     * the remaining (getSuggestedWorkloadCount() - 1) workloads onto the pool. */
    virtual int getSuggestedWorkloadCount() const override
    {
        return static_cast<int>(thread_pool_base::size()) + 1;
    }

    virtual void addWorkload(CWorkload *const workload) override
    {
        _workloads.emplace_back(workload);
    }

    virtual void startAllWorkloads() override
    {
        for (auto &workload : _workloads) _tasks.emplace_back(thread_pool_base::enqueue([](auto workload){ workload->process(); }, workload));
    }

    virtual void waitAllWorkloadsToFinish() override
    {
        for (auto &task : _tasks) task.wait();
    }

    virtual void removeAllWorkloads() override
    {
        _tasks.clear();
        _workloads.clear();
    }

private:
    std::deque<std::future<void>> _tasks;
    std::deque<CWorkload*> _workloads;
};

/* Budget-respecting AVIR thread pool holder for playback prep.
 * - requestedThreads <= 1: releases any pool and returns nullptr so AVIR runs
 *   synchronously on the calling prep thread (zero extra worker threads).
 * - requestedThreads >= 2: allocates (requestedThreads - 1) background workers
 *   so 1 calling thread + (requestedThreads - 1) workers == requestedThreads
 *   strictly (getSuggestedWorkloadCount() == requestedThreads).
 * - Resets any existing pool before spawning its replacement, and falls back to
 *   nullptr on thread-creation/allocation exhaustion instead of terminating. */
struct PlaybackPrepAvirPool
{
    std::unique_ptr<avir_scale_thread_pool> pool;

    avir_scale_thread_pool *acquire(int requestedThreads)
    {
        if (requestedThreads <= 1)
        {
            pool.reset();
            return nullptr;
        }
        const size_t desiredWorkers = static_cast<size_t>(requestedThreads - 1);
        if (!pool || pool->size() != desiredWorkers)
        {
            pool.reset();
            try
            {
                pool.reset(new avir_scale_thread_pool(desiredWorkers));
            }
            catch (const std::system_error &)
            {
                pool.reset();
                return nullptr;
            }
            catch (const std::bad_alloc &)
            {
                pool.reset();
                return nullptr;
            }
        }
        return pool.get();
    }
};

#endif // AVIRTHREADPOOL_H
