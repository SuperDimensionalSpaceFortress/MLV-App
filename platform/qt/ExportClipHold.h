#ifndef EXPORT_CLIP_HOLD_H
#define EXPORT_CLIP_HOLD_H

// ASYNC-SINGLEFRAME-1141-1 r13: a single-frame export decodes the open clip on a worker while the export dialog pumps
// the GUI thread. Everything that can change, reset, replace or free that clip meanwhile goes through one of these.
// MainWindow and tests/console/test_export_clip_hold.cpp use the same code.

#include "ClipLifecycleBarrier.h"
#include "LookAssistAnalysisPump.h"

#include <QCoreApplication>
#include <QFile>
#include <QFileOpenEvent>
#include <QObject>
#include <QString>
#include <QTimer>
#include <QVector>

#include <cstdint>
#include <functional>
#include <memory>
#include <utility>
#include <vector>

namespace export_clip_hold {

inline void runHeld( const QVector<std::function<void()>> &held );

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

    // An exception left before release(). What was held runs from the event loop, not inside the unwinding.
    ~DialogHold()
    {
        try
        {
            const auto held = release();
            if( !held.isEmpty() )
                QMetaObject::invokeMethod( QCoreApplication::instance(), [held]() { runHeld( held ); }, Qt::QueuedConnection );
        }
        catch( ... ) {}
    }

    // Call after the worker is done; only the first call releases. Returns the work to run now, in the order it was held.
    QVector<std::function<void()>> release()
    {
        if( m_released ) return {};
        m_released = true;
        m_exportInProgress = m_nested;
        return m_nested ? QVector<std::function<void()>>() : m_pump.releaseExternalHold();
    }

private:
    look_assist_pump::AnalysisPump &m_pump;
    bool &m_exportInProgress;
    const bool m_nested;
    bool m_released = false;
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

// The same for a site that must not meet an open analysis session either, such as a redraw.
inline void runWhenClipIsFree( look_assist_pump::AnalysisPump &pump, const bool &exportInProgress, std::function<void()> work )
{
    if( !exportInProgress && !pump.clipIsHeld() ) work();
    else pump.hold( [&pump, &exportInProgress, work]() { runWhenClipIsFree( pump, exportInProgress, work ); } );
}

// Whether an edit of the decoder's settings has to wait: a frame is drawing, or the worker of a single-frame export may read them.
// Not for a batch: it decodes on the GUI thread, and its jobs set the settings of their own clips.
inline bool decoderEditWaits( const look_assist_pump::AnalysisPump &pump, bool frameStillDrawing )
{
    return frameStillDrawing || pump.externalHold();
}

// The files that the system asks the app to open, one at a time and in the order they arrived. A request waits while an export or
// an analysis has the clip, while an earlier one is still being handled (a session load shows dialogs, and their event loop
// delivers the next request), and behind those that wait already. Only its file name is kept, and a new request made from the
// name is posted when its turn comes: that works in Qt 5 too, where an event cannot be copied.
class OpenRequests
{
public:
    explicit OpenRequests( std::function<void( QEvent * )> post ) : m_post( std::move( post ) ) {}
    OpenRequests( const OpenRequests & ) = delete;
    OpenRequests &operator=( const OpenRequests & ) = delete;

    // Keeps the request. The one that postNext made is still the first of those that wait.
    void wait( const QFileOpenEvent *request )
    {
        if( request == m_posted ) m_posted = nullptr;
        else m_waiting.append( request->file() );
    }

    // Posts the first one that waits, unless one is on its way or being handled: the end of that one posts the next.
    void postNext()
    {
        if( m_handling || m_posted || m_waiting.isEmpty() ) return;
        QFileOpenEvent *const next = new QFileOpenEvent( m_waiting.first() );
        m_post( next );
        m_posted = next;
    }

    // Around the handling of one request. It ends on every way out of the handler, an early return and an exception too.
    class Turn
    {
    public:
        Turn( OpenRequests &requests, const QFileOpenEvent *request ) : m_requests( requests ), m_granted( requests.begin( request ) ) {}
        ~Turn() { if( m_granted ) m_requests.end(); }
        Turn( const Turn & ) = delete;
        Turn &operator=( const Turn & ) = delete;
        bool granted() const { return m_granted; }   // false: the request waits

    private:
        OpenRequests &m_requests;
        const bool m_granted;
    };

private:
    bool begin( const QFileOpenEvent *request )
    {
        const bool wasPosted = request == m_posted;
        if( m_handling || ( !wasPosted && !m_waiting.isEmpty() ) )
        {
            wait( request );
            postNext();
            return false;
        }
        if( wasPosted )
        {
            m_posted = nullptr;
            m_waiting.removeFirst();
        }
        m_handling = true;
        return true;
    }

    void end()
    {
        m_handling = false;
        try { postNext(); }
        catch( ... ) {}   // no memory: the next request that arrives posts it
    }

    std::function<void( QEvent * )> m_post;
    QVector<QString> m_waiting;
    const QFileOpenEvent *m_posted = nullptr;   // made from m_waiting.first() and not delivered yet
    bool m_handling = false;
};

// The jobs of an aborted batch. The queue owned them, but the job that runs may still read its own, so the abort only takes
// them out and the next step of the batch destroys them.
template <typename Job>
class AbandonedJobs
{
public:
    void take( QVector<Job *> &queue )
    {
        const QVector<Job *> &jobs = queue;   // no std::as_const: a Qt 5 kit builds this as C++14 or C++11
        for( Job *job : jobs ) m_jobs.emplace_back( job );
        queue.clear();
    }
    void destroy() { m_jobs.clear(); }

private:
    std::vector<std::unique_ptr<Job>> m_jobs;
};

// What the end of a batch export does. The post-export script works on the exported clips, so it runs only when every job may
// have written its own. An abort says so first, whatever failed before it. MainWindow translates the notice.
struct BatchEnding
{
    bool runPostExportScript;
    const char *notice;
};
inline BatchEnding batchEnding( bool aborted, bool jobFailed )
{
    if( aborted ) return { false, QT_TRANSLATE_NOOP( "MainWindow", "Export aborted." ) };
    if( jobFailed ) return { false, QT_TRANSLATE_NOOP( "MainWindow", "Export finished, but not every clip was exported." ) };
    return { true, QT_TRANSLATE_NOOP( "MainWindow", "Export is ready." ) };
}

// Whether `write` made this file: it was not there before and is there now. For a writer that does not say if it opened it.
inline bool createsFile( const QString &path, const std::function<void()> &write )
{
    const bool wasThere = QFile::exists( path );
    write();
    return !wasThere && QFile::exists( path );
}

// Auto Play Next waits for the next clip's Look Assist grade, then `resume` settles its ticket, and never while an export has
// the clip. `resume` ends the wait when it settles; a held call that finds the wait ended does nothing.
template <typename Receipt>
void resumeAutoPlayNext( look_assist_pump::AnalysisPump &pump, const bool &exportInProgress, const bool &waiting,
                         const Receipt *const &pending, const Receipt *receipt, std::function<void()> resume )
{
    if( !waiting || !receipt || pending != receipt ) return;
    if( exportInProgress )
    {
        pump.hold( [&pump, &exportInProgress, &waiting, &pending, receipt, resume]()
        {
            resumeAutoPlayNext( pump, exportInProgress, waiting, pending, receipt, resume );
        } );
        return;
    }
    resume();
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

// The same with a report of every delivered result, at once: a result that never lands is still on record.
template <typename Sampler, typename Arrived, typename Landing>
std::function<void( const typename Sampler::Result & )> heldSamplerLanding( look_assist_pump::AnalysisPump &pump,
                                                                            const Sampler &sampler, Arrived arrived, Landing landing )
{
    const auto held = heldSamplerLanding( pump, sampler, landing );
    return [arrived, held]( const typename Sampler::Result &result )
    {
        arrived( result );
        held( result );
    };
}

constexpr int kBaselineRetryMs = 3000;

// What a baseline wait does when an export (single frame or batch) was open during it. No wait ends while one is open.
enum class AfterExport
{
    RunWhenDue,   // a retry, or a wait that a deadline bounds: at its time, or right after an export that is open by then
    WaitAgain     // a give-up: an export draws no preview, so the frame gets the whole wait again after it
};

// One wait of Look Assist for a settled baseline frame. `due` then asks for one more render and waits again, or gives the
// grade up. A wait that an analysis session held asks all of this again when it comes back.
inline void armBaselineWait( look_assist_pump::AnalysisPump &pump, const bool &exportInProgress,
                             const std::function<void( int, std::function<void()> )> &schedule, int waitMs, AfterExport afterExport,
                             std::function<void()> due )
{
    struct Wait
    {
        look_assist_pump::AnalysisPump &pump;
        const bool &exportInProgress;
        std::function<void( int, std::function<void()> )> schedule;
        int waitMs;
        AfterExport afterExport;
        std::function<void()> due;

        void arm() const
        {
            const Wait self = *this;
            const unsigned long long exportsEnded = pump.externalHoldsEnded();
            schedule( waitMs, [self, exportsEnded]() { self.elapsed( exportsEnded ); } );
        }

        void elapsed( unsigned long long exportsEnded ) const
        {
            const Wait self = *this;
            const bool waitAgain = afterExport == AfterExport::WaitAgain;
            if( waitAgain && exportInProgress ) pump.hold( [self]() { self.arm(); } );
            else if( waitAgain && pump.externalHoldsEnded() != exportsEnded ) self.arm();
            else if( exportInProgress || pump.sessionOpen() ) pump.hold( [self, exportsEnded]() { self.elapsed( exportsEnded ); } );
            else due();
        }
    };
    Wait{ pump, exportInProgress, schedule, waitMs, afterExport, std::move( due ) }.arm();
}

// The schedule MainWindow gives armBaselineWait. Qt's default coarse timer may fire up to 5% early, 150 ms of the 3 s, and
// a give-up that early drops a frame that was in time. A precise timer never fires early.
inline std::function<void( int, std::function<void()> )> preciseSingleShot( QObject *context )
{
    return [context]( int ms, std::function<void()> work )
    {
        QTimer *const timer = new QTimer( context );
        timer->setTimerType( Qt::PreciseTimer );
        timer->setSingleShot( true );
        QObject::connect( timer, &QTimer::timeout, context, [timer, work]()
        {
            timer->deleteLater();
            work();
        } );
        timer->start( ms );
    };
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
