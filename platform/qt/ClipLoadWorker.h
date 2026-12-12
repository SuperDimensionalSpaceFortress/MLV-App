/*!
 * \file ClipLoadWorker.h
 * \brief GUI-CLIP-LOAD-IO-OFF-THREAD-1: a GUI clip load's disk reads (the clip open, the raw-levels clip key and the
 * validator's sampled frames) run on a worker thread that owns the new clip object ALONE until it publishes it.
 *
 * The GUI thread waits on a bounded QEventLoop that ignores user input (the latch-then-quit order of SyncDownloadWaiter.h)
 * and never blocks in a native read. The job's state moves Running -> Published (the worker, once) or Running -> Abandoned
 * (the waiter at its deadline, once), and Published -> Claimed (the waiter). Exactly one side owns the object at any time:
 * a worker whose publish loses to the abandon frees its own object on its own thread, so a stalled read is never abandoned
 * on an object the GUI shares (the predecessor's use-after-free: design-RAW-LEVELS-ASYNC-READ-BUDGET-1).
 *
 * The raw-levels prefetch resolves a COPY of the receipt the caller applies next against the private object, recording the
 * keys and frames it read. The GUI then runs the real resolver on the real receipt with a Replay: the recorded frames and
 * keys, and today's live reader / clipKey from the first frame the recording lacks (a miss). QtCore only, header only;
 * the opener / free / reader are seams (ClipLoadOpen.h holds the production opener), so console_tests can drive it.
 */

#ifndef CLIPLOADWORKER_H
#define CLIPLOADWORKER_H

#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QEventLoop>
#include <QMetaObject>
#include <QObject>
#include <QPointer>
#include <QString>
#include <QTimer>
#include <QtGlobal>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "DetachedThread.h"
#include "ReceiptSettings.h"
#include "../../src/batch/RawLevelsValidator.h"
#include "../../src/batch/ReceiptSafety.h"

namespace clipload
{

// The wait for one clip open (and its prefetch) before the open counts as stalled; MLVAPP_CLIP_LOAD_DEADLINE_MS overrides.
constexpr int kClipLoadStallDeadlineMs = 20000;
// Abandoned workers still blocked in a read; past this many a new load is refused as stalled without starting a worker.
constexpr int kMaxAbandonedRunning = 4;
// The status text appears only for a load that takes longer than this.
constexpr int kClipLoadStatusDelayMs = 250;

inline int clipLoadDeadlineMs()
{
    bool ok = false;
    const int ms = qEnvironmentVariableIntValue( "MLVAPP_CLIP_LOAD_DEADLINE_MS", &ok );
    return ok && ms > 0 ? ms : kClipLoadStallDeadlineMs;
}

// What the worker's resolve read: the clip keys in call order, and every sampled frame (or its refusal).
struct Prefetch
{
    std::vector<QString> keys;
    std::map<uint32_t, std::vector<uint16_t>> frames;
    std::vector<uint32_t> unreadable;
    std::map<uint32_t, double> readMs;   // r1 (A7): what each read cost on the worker, charged again on replay
    QString fingerprint;                 // r1 (A8): statFingerprint after the recording
    size_t frameElems = 0;
};

// r1 (adversary 0debdc36 A8): the size and modification time of the clip file and every chunk (the metadata half of
// rawlevels::clipKey, without its payload reads). A recording whose files changed since it was made is not replayed.
inline QString statFingerprint( mlvObject_t *mlvObject )
{
    if( !mlvObject || !mlvObject->path ) return QString();
    const QString base = QString::fromLocal8Bit( mlvObject->path );
    auto one = []( const QString &file ) -> QString
    {
        const QFileInfo info( file );
        return info.exists() ? QStringLiteral( "%1:%2" ).arg( info.size() ).arg( info.lastModified().toMSecsSinceEpoch() )
                             : QStringLiteral( "-" );
    };
    QString print = one( base );
    for( int i = 1; i < mlvObject->filenum && base.size() >= 2; ++i )
        print += QLatin1Char( '|' ) + one( base.left( base.size() - 2 ) + QStringLiteral( "%1" ).arg( i - 1, 2, 10, QLatin1Char( '0' ) ) );
    return print;
}

// Runs ON THE WORKER, against its private object: the sanitizer and the resolver setSliders runs, on a copy of the receipt,
// recording what they read. The copy is discarded; only the recording is published.
inline std::shared_ptr<Prefetch> prefetchRawLevels( ReceiptSettings receipt, const rawlevels::Policy &policy,
                                                    mlvObject_t *mlvObject, const rawlevels::FrameReader &live )
{
    auto prefetch = std::make_shared<Prefetch>();
    if( !mlvObject ) return prefetch;
    const size_t elems = mlvObject->RAWI.xRes > 0 && mlvObject->RAWI.yRes > 0
                       ? static_cast<size_t>( mlvObject->RAWI.xRes ) * static_cast<size_t>( mlvObject->RAWI.yRes ) : 0;
    prefetch->frameElems = elems;
    Prefetch *p = prefetch.get();
    const rawlevels::FrameReader recording = [p, elems, &live]( uint32_t frame, uint16_t *buf ) -> bool
    {
        QElapsedTimer cost;
        cost.start();
        const bool ok = live ? live( frame, buf ) : false;
        p->readMs[frame] = static_cast<double>( cost.nsecsElapsed() ) / 1.0e6;
        if( !ok ) p->unreadable.push_back( frame );
        else if( buf && elems ) p->frames[frame].assign( buf, buf + elems );
        return ok;
    };
    const rawlevels::KeyProvider keys = [p, mlvObject]() -> QString
    {
        const QString key = rawlevels::clipKey( mlvObject );
        p->keys.push_back( key );
        return key;
    };
    /* The resolver judges the clip's header pair through getMlvOriginalBlack/WhiteLevel, the copy setMlvProcessing makes
     * (video_mlv.c: "Make copy of original black and white levels"). The private object has no processing attached yet
     * (the frame read does not need one: getMlvRawFrameUint16Direct uses only the object's own handles), so the same copy
     * is made here; the GUI's setMlvProcessing writes the same two values again when it installs the object. */
    if( !mlvObject->processing )
    {
        mlvObject->original_black_level = getMlvBlackLevel( mlvObject );
        mlvObject->original_white_level = getMlvWhiteLevel( mlvObject );
    }
    receiptSanitizeClipLocalDualIsoState( &receipt, mlvObject );
    rawlevels::resolveReceiptRawLevels( &receipt, mlvObject, policy, recording, rawlevels::Clock(), keys );
    prefetch->fingerprint = statFingerprint( mlvObject );
    return prefetch;
}

// The GUI half: serves the recorded frames and keys in order. The first frame the recording lacks is a miss; from then on
// every frame is read live and every key is computed live, so a miss resolves exactly as today (keyAfter follows the live
// reads). expectedElems (0 = unchecked) guards against a recording of a different geometry: it then misses at once.
class Replay
{
public:
    Replay( std::shared_ptr<const Prefetch> data, rawlevels::FrameReader live, std::function<QString()> liveKey,
            size_t expectedElems = 0 )
        : m_data( std::move( data ) ), m_live( std::move( live ) ), m_liveKey( std::move( liveKey ) )
    {
        if( m_data && expectedElems && m_data->frameElems != expectedElems ) m_data.reset();
        if( !m_data ) m_missed = true;
        m_clock.start();
    }

    // r1 (adversary 0debdc36 A7): the resolver's clock for a replayed resolve. A replayed frame costs what its read cost on
    // the worker, so the 2000 ms measurement budget judges the same reads it judged there (an overrun abstains again).
    rawlevels::Clock clock()
    {
        return [this]() -> double { return static_cast<double>( m_clock.nsecsElapsed() ) / 1.0e6 + m_chargedMs; };
    }

    rawlevels::FrameReader reader()
    {
        return [this]( uint32_t frame, uint16_t *buf ) -> bool
        {
            if( !m_missed && buf )
            {
                const auto cost = m_data->readMs.find( frame );
                if( cost != m_data->readMs.end() ) m_chargedMs += cost->second;
                const auto hit = m_data->frames.find( frame );
                if( hit != m_data->frames.end() )
                {
                    std::copy( hit->second.begin(), hit->second.end(), buf );
                    ++m_replayed;
                    return true;
                }
                if( std::find( m_data->unreadable.begin(), m_data->unreadable.end(), frame ) != m_data->unreadable.end() )
                {
                    ++m_replayed;
                    return false;
                }
            }
            m_missed = true;
            ++m_liveReads;
            return m_live ? m_live( frame, buf ) : false;
        };
    }

    rawlevels::KeyProvider keyProvider()
    {
        return [this]() -> QString
        {
            if( !m_missed && m_keyIndex < m_data->keys.size() ) return m_data->keys[m_keyIndex++];
            ++m_keyIndex;
            ++m_liveKeys;
            return m_liveKey ? m_liveKey() : QString();
        };
    }

    bool missed() const { return m_missed; }
    bool hadPrefetch() const { return static_cast<bool>( m_data ); }
    int replayedFrames() const { return m_replayed; }
    int liveReads() const { return m_liveReads; }
    int liveKeys() const { return m_liveKeys; }

private:
    std::shared_ptr<const Prefetch> m_data;
    rawlevels::FrameReader m_live;
    std::function<QString()> m_liveKey;
    bool m_missed = false;
    QElapsedTimer m_clock;
    double m_chargedMs = 0.0;
    size_t m_keyIndex = 0;
    int m_replayed = 0;
    int m_liveReads = 0;
    int m_liveKeys = 0;
};

struct Job
{
    unsigned long long generation = 0;
    QString path;
    int openMode = 0;
    bool hasReceipt = false;      // prefetch the raw-levels reads of this receipt copy
    ReceiptSettings receipt;
    rawlevels::Policy policy;
};

enum class Outcome
{
    Adopted,      // the caller owns result.object (also when result.err is set: free it as before)
    Stalled,      // no result by the deadline (or too many abandoned workers): nothing reaches the caller
    Superseded,   // published, but stillCurrent() was false: freed here, nothing reaches the caller
    InFlight      // another load is waiting: refused before any side effect
};

inline const char *outcomeName( Outcome outcome )
{
    switch( outcome )
    {
    case Outcome::Adopted: return "adopted";
    case Outcome::Stalled: return "stalled";
    case Outcome::Superseded: return "superseded";
    case Outcome::InFlight: return "in_flight";
    }
    return "unknown";
}

struct Result
{
    Outcome outcome = Outcome::Stalled;
    mlvObject_t *object = nullptr;
    int err = 0;
    QString errMsg;
    std::shared_ptr<const Prefetch> prefetch;
    qint64 elapsedMs = 0;
};

class ClipLoader
{
public:
    using Opener = std::function<mlvObject_t *( const QString &path, int openMode, int *err, char *errMsg )>;
    using Freer = std::function<void( mlvObject_t * )>;
    using ReaderFactory = std::function<rawlevels::FrameReader( mlvObject_t * )>;

    ClipLoader( Opener opener, Freer freer, ReaderFactory readerFactory = ReaderFactory() )
        : m_opener( std::move( opener ) ),
          m_freer( std::move( freer ) ),
          m_readerFactory( readerFactory ? std::move( readerFactory ) : ReaderFactory( &rawlevels::defaultReader ) ),
          m_abandoned( std::make_shared<Abandoned>() )
    {
    }

    void setMaxAbandonedRunning( int cap ) { m_maxAbandoned = cap; }
    int abandonedRunning() const { return m_abandoned->count.load( std::memory_order_acquire ); }
    bool inFlight() const { return m_inFlight; }
    // Test counter: wake-up posts delivered to the GUI thread (an abandoned job never posts one).
    static int deliveredWakeups() { return wakeups().load( std::memory_order_acquire ); }

    // Call on the GUI thread (the QCoreApplication's thread): the wake-up is posted to the application object.
    // stillCurrent runs after the claim, onSlow once after slowMs, both on this thread.
    Result load( const Job &job, int deadlineMs, const std::function<bool()> &stillCurrent = std::function<bool()>(),
                 const std::function<void()> &onSlow = std::function<void()>(), int slowMs = kClipLoadStatusDelayMs )
    {
        Result result;
        QElapsedTimer elapsed;
        elapsed.start();
        if( m_inFlight )
        {
            result.outcome = Outcome::InFlight;
            return result;
        }
        // Past the cap, or while an abandoned open of the SAME file is still running (in MAPP mode it would write the
        // clip's index next to a second open writing it; and a retry of a file still stuck would only stall again).
        if( m_abandoned->count.load( std::memory_order_acquire ) >= m_maxAbandoned || m_abandoned->holds( job.path ) )
        {
            result.outcome = Outcome::Stalled;
            return result;
        }
        m_inFlight = true;
        struct InFlightReset
        {
            bool &flag;
            ~InFlightReset() { flag = false; }
        } inFlightReset{ m_inFlight };

        const std::shared_ptr<Shared> shared = std::make_shared<Shared>();
        shared->freer = m_freer;   // the worker may outlive this loader
        const Opener opener = m_opener;
        const ReaderFactory readerFactory = m_readerFactory;
        const std::shared_ptr<Abandoned> abandoned = m_abandoned;
        QObject *const receiver = QCoreApplication::instance();
        std::thread *worker = nullptr;
        try
        {
            worker = new std::thread( [shared, job, opener, readerFactory, abandoned, receiver]()
            {
                runWorker( shared, job, opener, readerFactory, abandoned, receiver );
            } );
        }
        catch( const std::system_error & ) { worker = nullptr; }
        catch( const std::bad_alloc & ) { worker = nullptr; }
        if( !worker )
        {
            result.outcome = Outcome::Stalled;   // no worker: nothing opened, the retained clip stays
            result.elapsedMs = elapsed.elapsed();
            return result;
        }
        detachOrKeep( worker );

        // r1 (adversary 0debdc36 A3): the deadline LATCHES. The abandon happens in the timer's own handler, at the deadline,
        // also while a nested modal loop (a dialog an event or timer opened inside this wait) keeps exec() from returning;
        // a worker that publishes after it loses the exchange and frees its own result.
        const auto abandonNow = [&shared, &abandoned, &job]()
        {
            if( shared->state.load( std::memory_order_acquire ) != kRunning ) return;
            // registered BEFORE the exchange, so a worker that sees Abandoned always finds its entry to remove
            abandoned->add( job.path );
            int expected = kRunning;
            if( !shared->state.compare_exchange_strong( expected, kAbandoned, std::memory_order_acq_rel ) )
                abandoned->remove( job.path );   // published before the deadline: it is ours
        };
        bool deadlinePassed = false;
        {
            QEventLoop loop;
            shared->loop = &loop;
            QTimer deadline;
            deadline.setSingleShot( true );
            deadline.setTimerType( Qt::PreciseTimer );
            QObject::connect( &deadline, &QTimer::timeout, &loop, [&deadlinePassed, &abandonNow, &loop]()
            {
                deadlinePassed = true;
                abandonNow();
                loop.quit();
            } );
            QTimer slow;
            slow.setSingleShot( true );
            if( onSlow ) QObject::connect( &slow, &QTimer::timeout, &loop, [&onSlow]() { onSlow(); } );
            deadline.start( std::max( 0, deadlineMs ) );
            if( onSlow ) slow.start( std::max( 0, slowMs ) );
            // latch then quit: a result published before exec() is seen by this condition, one published during it posts a quit
            while( shared->state.load( std::memory_order_acquire ) == kRunning && !deadlinePassed )
                loop.exec( QEventLoop::ExcludeUserInputEvents );
            shared->loop = nullptr;
            deadline.stop();
            slow.stop();
        }
        if( shared->state.load( std::memory_order_acquire ) == kRunning ) abandonNow();   // the loop ended without a result

        const int state = shared->state.load( std::memory_order_acquire );
        if( state == kAbandoned )
        {
            result.outcome = Outcome::Stalled;
            result.elapsedMs = elapsed.elapsed();
            return result;
        }
        // state == kPublished, and only this thread moves it on
        shared->state.store( kClaimed, std::memory_order_release );
        result.object = shared->object;
        result.err = shared->err;
        result.errMsg = shared->errMsg;
        result.prefetch = shared->prefetch;
        shared->object = nullptr;
        shared->prefetch.reset();
        result.elapsedMs = elapsed.elapsed();
        if( stillCurrent && !stillCurrent() )
        {
            if( result.object && m_freer ) m_freer( result.object );
            result.object = nullptr;
            result.prefetch.reset();
            result.outcome = Outcome::Superseded;
            return result;
        }
        result.outcome = Outcome::Adopted;
        return result;
    }

private:
    enum : int
    {
        kRunning = 0,
        kPublished = 1,
        kClaimed = 2,
        kAbandoned = 3
    };

    struct Shared
    {
        std::atomic<int> state{ kRunning };
        // written by the worker BEFORE its Running -> Published exchange, read by the waiter only after it saw Published
        mlvObject_t *object = nullptr;
        int err = 0;
        QString errMsg;
        std::shared_ptr<const Prefetch> prefetch;
        Freer freer;
        QPointer<QEventLoop> loop;   // GUI thread only
    };

    // Abandoned workers still running (blocked in a read, or finishing late), and the files they are opening.
    struct Abandoned
    {
        std::atomic<int> count{ 0 };
        std::mutex mutex;
        std::vector<QString> paths;
        // r1 (adversary 0debdc36 A6): spellings of one file (separators, "." / ".." segments) compare equal; this is
        // lexical only (no filesystem call on the GUI thread), so a symlink or an 8.3 alias is not unified.
        static QString pathKey( const QString &path )
        {
            return QDir::cleanPath( QDir::fromNativeSeparators( path ) );
        }
        static bool samePath( const QString &a, const QString &b )
        {
#ifdef Q_OS_WIN
            return pathKey( a ).compare( pathKey( b ), Qt::CaseInsensitive ) == 0;
#else
            return pathKey( a ) == pathKey( b );
#endif
        }
        void add( const QString &path )
        {
            std::lock_guard<std::mutex> lock( mutex );
            paths.push_back( path );
            count.fetch_add( 1, std::memory_order_acq_rel );
        }
        void remove( const QString &path )
        {
            std::lock_guard<std::mutex> lock( mutex );
            for( auto it = paths.begin(); it != paths.end(); ++it )
            {
                if( !samePath( *it, path ) ) continue;
                paths.erase( it );
                break;
            }
            count.fetch_sub( 1, std::memory_order_acq_rel );
        }
        bool holds( const QString &path )
        {
            std::lock_guard<std::mutex> lock( mutex );
            for( const QString &p : paths )
                if( samePath( p, path ) ) return true;
            return false;
        }
    };

    static std::atomic<int> &wakeups()
    {
        static std::atomic<int> count{ 0 };
        return count;
    }

    static void runWorker( const std::shared_ptr<Shared> &shared, const Job &job, const Opener &opener,
                           const ReaderFactory &readerFactory, const std::shared_ptr<Abandoned> &abandoned,
                           QObject *receiver )
    {
        int err = 0;
        char msg[256] = { 0 };
        // r1 (adversary 0debdc36 A5): a worker first scheduled after its waiter gave up never starts the loader, so a
        // refused open writes no MAPP index. (An open already inside the native loader cannot be interrupted without
        // touching video_mlv.c; successor GUI-CLIP-LOAD-CANCEL-1.)
        if( shared->state.load( std::memory_order_acquire ) != kRunning )
        {
            abandoned->remove( job.path );
            return;
        }
        mlvObject_t *obj = opener ? opener( job.path, job.openMode, &err, msg ) : nullptr;
        msg[sizeof( msg ) - 1] = 0;
        std::shared_ptr<const Prefetch> prefetch;
        if( obj && !err && job.hasReceipt && shared->state.load( std::memory_order_acquire ) == kRunning )
        {
            try
            {
                prefetch = prefetchRawLevels( job.receipt, job.policy, obj,
                                              readerFactory ? readerFactory( obj ) : rawlevels::defaultReader( obj ) );
            }
            catch( ... )
            {
                prefetch.reset();   // no recording: the GUI resolve reads live, as today
            }
        }
        shared->object = obj;
        shared->err = err;
        shared->errMsg = QString::fromLocal8Bit( msg );
        shared->prefetch = prefetch;
        int expected = kRunning;
        if( shared->state.compare_exchange_strong( expected, kPublished, std::memory_order_acq_rel ) )
        {
            if( receiver )
                QMetaObject::invokeMethod( receiver, [shared]()
                {
                    wakeups().fetch_add( 1, std::memory_order_acq_rel );
                    if( shared->loop ) shared->loop->quit();
                }, Qt::QueuedConnection );
            return;
        }
        // Abandoned at the deadline: nobody reads this result, so it is freed here, on this thread, exactly once.
        shared->object = nullptr;
        shared->prefetch.reset();
        prefetch.reset();
        if( obj && shared->freer ) shared->freer( obj );
        abandoned->remove( job.path );   // after the free: a retry of this file can start only once nothing holds it
    }

    Opener m_opener;
    Freer m_freer;
    ReaderFactory m_readerFactory;
    std::shared_ptr<Abandoned> m_abandoned;
    int m_maxAbandoned = kMaxAbandonedRunning;
    bool m_inFlight = false;
};

} // namespace clipload

#endif // CLIPLOADWORKER_H
