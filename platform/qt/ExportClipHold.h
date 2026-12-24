#ifndef EXPORT_CLIP_HOLD_H
#define EXPORT_CLIP_HOLD_H

// ASYNC-SINGLEFRAME-1141-1 r13: a single-frame export decodes the open clip on a worker while the export dialog pumps
// the GUI thread. Everything that can change, reset, replace or free that clip meanwhile goes through one of these.
// MainWindow and tests/console/test_export_clip_hold.cpp use the same code.

#include "ClipLifecycleBarrier.h"
#include "LookAssistAnalysisPump.h"

#include <QVector>

#include <cstdint>
#include <functional>
#include <memory>
#include <utility>

namespace export_clip_hold {

// The export dialog's hold on the pump. An export opened inside another one leaves the outer hold as it is.
class DialogHold
{
public:
    DialogHold( look_assist_pump::AnalysisPump &pump, bool &exportInProgress )
        : m_pump( pump )
        , m_exportInProgress( exportInProgress )
        , m_nested( exportInProgress )
    {
        m_exportInProgress = true;
        if( !m_nested ) m_pump.setExternalHold( true );
    }

    DialogHold( const DialogHold & ) = delete;
    DialogHold &operator=( const DialogHold & ) = delete;

    // Call once, after the worker is done. Returns the work to run now, in the order it was held.
    QVector<std::function<void()>> release()
    {
        m_exportInProgress = m_nested;
        return m_nested ? QVector<std::function<void()>>() : m_pump.releaseExternalHold();
    }

private:
    look_assist_pump::AnalysisPump &m_pump;
    bool &m_exportInProgress;
    const bool m_nested;
};

inline void runHeld( const QVector<std::function<void()>> &held )
{
    for( const std::function<void()> &work : held )
        if( work ) work();
}

// Runs the work now, or holds it while any export (single frame or batch) has the clip. It asks again on the way back.
// Unlike runOrHold, an open analysis session does not hold it: these sites answer a session themselves.
inline void runOrHoldForExport( look_assist_pump::AnalysisPump &pump, const bool &exportInProgress, std::function<void()> work )
{
    if( !exportInProgress )
    {
        work();
        return;
    }
    pump.hold( [&pump, &exportInProgress, work]() { runOrHoldForExport( pump, exportInProgress, work ); } );
}

// Auto Play Next waits for the next clip's Look Assist grade, then starts Play once, and never while an export has the clip.
template <typename Receipt>
void resumeAutoPlayNext( look_assist_pump::AnalysisPump &pump, const bool &exportInProgress, bool &waiting,
                         const Receipt *&pending, const Receipt *receipt, std::function<void()> startPlay )
{
    if( !waiting || !receipt || pending != receipt ) return;
    if( exportInProgress )
    {
        pump.hold( [&pump, &exportInProgress, &waiting, &pending, receipt, startPlay]()
        {
            resumeAutoPlayNext( pump, exportInProgress, waiting, pending, receipt, startPlay );
        } );
        return;
    }
    waiting = false;
    pending = nullptr;
    startPlay();
}

// A sampler completion that waits for the pump. The result is kept by value, so it outlives the sampler's callback, and it
// lands only if no newer sampling (or a cancel, which every clip change does) has begun by then.
template <typename Sampler, typename Landing>
std::function<void( const typename Sampler::Result & )> heldSamplerLanding( look_assist_pump::AnalysisPump &pump,
                                                                            const Sampler &sampler, Landing landing )
{
    return [&pump, &sampler, landing]( const typename Sampler::Result &result )
    {
        pump.runOrHold( [&sampler, landing, result]()
        {
            if( result.generation == sampler.generation() ) landing( result );
        } );
    };
}

constexpr int kBaselineRetryMs = 3000;

// Look Assist waits for a settled baseline frame. If none came after kBaselineRetryMs, `retry` asks for one more render (it
// returns false when nothing is left to wait for); kBaselineRetryMs later `abandon` gives the grade up. An export draws no
// preview: a retry that comes due during one runs after it, and a give-up whose wait met one, wherever in the wait it
// began or ended, waits kBaselineRetryMs again after it.
inline void armBaselineRetry( look_assist_pump::AnalysisPump &pump,
                              const std::function<void( int, std::function<void()> )> &schedule,
                              std::function<bool()> retry, std::function<void()> abandon )
{
    struct GiveUp
    {
        look_assist_pump::AnalysisPump &pump;
        std::function<void( int, std::function<void()> )> schedule;
        std::function<void()> abandon;

        void arm() const
        {
            const GiveUp self = *this;
            const unsigned long long exportsEnded = pump.externalHoldsEnded();
            schedule( kBaselineRetryMs, [self, exportsEnded]()
            {
                if( self.pump.externalHold() ) self.pump.hold( [self]() { self.arm(); } );
                else if( self.pump.externalHoldsEnded() != exportsEnded ) self.arm();
                else self.pump.runOrHold( self.abandon );
            } );
        }
    };
    const GiveUp giveUp{ pump, schedule, std::move( abandon ) };
    schedule( kBaselineRetryMs, [&pump, retry, giveUp]()
    {
        pump.runOrHold( [retry, giveUp]() { if( retry() ) giveUp.arm(); } );
    } );
}

// The export job with its own borrow of the clip, as every other background reader takes. The worker gives it back when the
// job ends, also when it throws; a job that never starts gives it back when it is destroyed. A GUI thread that waits for
// the borrow cannot deadlock: the job never waits for the GUI thread, and the completion poll only runs after it.
// Returns an empty function when the clip of that generation is no longer the open one.
template <typename Result>
std::function<Result()> withClipBorrow( ClipLifecycleBarrier &barrier, uint64_t generation, std::function<Result()> work )
{
    const auto borrower = std::make_shared<ClipLifecycleBarrier::Borrower>( barrier.tryBorrow( generation ) );
    if( !*borrower || !work ) return {};
    return [borrower, work]() -> Result
    {
        struct ReleaseAtEnd
        {
            ClipLifecycleBarrier::Borrower &borrower;
            ~ReleaseAtEnd() { borrower.release(); }
        } releaseAtEnd{ *borrower };
        return work();
    };
}

} // namespace export_clip_hold

#endif // EXPORT_CLIP_HOLD_H
