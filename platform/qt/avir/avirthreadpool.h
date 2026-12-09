#ifndef AVIRTHREADPOOL_H
#define AVIRTHREADPOOL_H

#include <deque>
#include <memory>

#include "ThreadPool.h"
#include "avir.h"

using thread_pool_base = ThreadPool;
class avir_scale_thread_pool : public avir::CImageResizerThreadPool, public thread_pool_base
{
public:
    explicit avir_scale_thread_pool(size_t threadCount = 0)
        : thread_pool_base(threadCount)
    {
    }

    virtual int getSuggestedWorkloadCount() const override
    {
        return static_cast<int>(thread_pool_base::size());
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
 * - requestedThreads > 1: lazily allocates (or resizes) an avir_scale_thread_pool
 *   with exact worker count = requestedThreads so recon + prep <= logicalCpus. */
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
        const size_t desired = static_cast<size_t>(requestedThreads);
        if (!pool || pool->size() != desired)
        {
            pool.reset(new avir_scale_thread_pool(desired));
        }
        return pool.get();
    }
};

#endif // AVIRTHREADPOOL_H
