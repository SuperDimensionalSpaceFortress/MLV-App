/*!
 * \file ClipLoadWorker.h
 * \brief GUI-CLIP-LOAD-IO-OFF-THREAD-1: a GUI clip load's disk reads (the clip open, the raw-levels clip key and the
 * validator's sampled frames) run on a worker thread that owns the new clip object ALONE until it publishes it.
 *
 * The GUI thread waits in a bounded poll that dispatches no event (r18 D3: it only reads the job's state and sleeps) and
 * never blocks in a native read. The job's state moves Running -> Published (the worker, once) or Running -> Abandoned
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
#ifdef Q_OS_WIN
#include <QtCore/qt_windows.h>   // r8 (A2): GetFinalPathNameByHandleW resolves junctions (finalPathOf)
#else
#include <sys/stat.h>            // r16 (P8-A2): stat's dev:ino is the index file's physical identity
#endif
#include <QFile>
#include <QStringList>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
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

#include "ClipLoadStartGate.h"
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
// r11 (adversary b4b0f82c A2): how long a waiter that saw Published only at or past the deadline waits for the worker's
// stamp (taken right after its exchange, no I/O in between) before it treats the publication as late.
constexpr int kStampGraceMs = 50;

// r12 (adversary 351d96d2 A1/A2): the code the wait's own wakes (the worker's post and the deadline timer) end its exec
// with. Any other return is the application's: QCoreApplication::exit( code ) ends every running loop with its code (0
// included), and exec returns -1 at once while the application is quitting. So the wait tells a quit from its own wakes by
// its own exec, and no event loop runs after it decided (the r8 probe ran one, which dispatched arbitrary queued events).
// r18 (D3): the wait runs no event loop at all; the worker's wake post (postWake) still exits a loop it finds, and finds none.
constexpr int kWaitWakeExitCode = 0x434C5741;

inline int clipLoadDeadlineMs()
{
    bool ok = false;
    const int ms = qEnvironmentVariableIntValue( "MLVAPP_CLIP_LOAD_DEADLINE_MS", &ok );
    return ok && ms > 0 ? ms : kClipLoadStallDeadlineMs;
}

// r3 (adversary 7b5bdc50 A2): the one monotonic clock of a load, in milliseconds. The deadline is an absolute point on it,
// taken before the worker starts, and both sides judge the deadline by it, never by when a GUI timer happened to run.
// ClipLoader::setClock replaces it in tests (a fake clock), so every timing row is deterministic.
using MonoClock = std::function<qint64()>;
inline qint64 steadyNowMs()
{
    return static_cast<qint64>( std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch() ).count() );
}

// What the worker's resolve read: the clip keys in call order, and every sampled frame (or its refusal).
struct Prefetch
{
    std::vector<QString> keys;
    std::map<uint32_t, std::vector<uint16_t>> frames;
    std::vector<uint32_t> unreadable;
    std::map<uint32_t, double> readMs;   // r1 (A7): what each read cost on the worker (diagnostic)
    // r3 (adversary 7b5bdc50 A6): every value the worker's resolver read from its clock, in call order. The replay hands
    // the resolver the same values in the same order, so each budget decision (inside a read or outside one) is the one
    // the worker made: a worker that abstained for the 2000 ms budget abstains again on replay.
    std::vector<double> clockReads;
    QString fingerprint;                 // r1 (A8): statFingerprint, equal before and after the recording (r3 A4)
    size_t frameElems = 0;
    // r6 (adversary 22a419ce A6): the worker's resolve asked for no key and no frame, so no stat was taken (fingerprint
    // empty). The GUI replays it without a stat: any read its own resolve asks for misses and runs live, as fork/master.
    bool ioFree = false;
};

// r1 (adversary 0debdc36 A8): the size and modification time of the clip file and every chunk (the metadata half of
// rawlevels::clipKey, without its payload reads). A recording whose files changed since it was made is not replayed.
// r3 (adversary 7b5bdc50 A5): from copies of the path and chunk count, so it can run on a thread that owns nothing else.
// r6 (adversary 22a419ce A6): test counter, the stats taken (one per statFingerprintOf call on a non-empty path).
inline std::atomic<int> &statFingerprintCallsForTesting()
{
    static std::atomic<int> calls{ 0 };
    return calls;
}
// r16 (adversary P8-A1 / P7-A7): an existing file's metadata change time, which every payload write moves and which no
// time-preserving copy or touch can set back (the modification time can be). "?" when it cannot be read. On Windows two
// queries (the handle, then its basic info); cancelled is asked between them, so a late open starts no second query, and
// *cut says so (the caller then drops its whole print).
inline QString changeTimeOf( const QString &file, const std::function<bool()> &cancelled, bool *cut )
{
#ifdef Q_OS_WIN
    const QString native = QDir::toNativeSeparators( QFileInfo( file ).absoluteFilePath() );
    const HANDLE h = CreateFileW( reinterpret_cast<const wchar_t *>( native.utf16() ), FILE_READ_ATTRIBUTES,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                  FILE_FLAG_BACKUP_SEMANTICS, nullptr );
    if( h == INVALID_HANDLE_VALUE ) return QStringLiteral( "?" );
    if( cancelled && cancelled() )
    {
        CloseHandle( h );
        *cut = true;
        return QString();
    }
    FILE_BASIC_INFO basic{};
    const BOOL ok = GetFileInformationByHandleEx( h, FileBasicInfo, &basic, sizeof( basic ) );
    CloseHandle( h );
    return ok ? QString::number( static_cast<qint64>( basic.ChangeTime.QuadPart ) ) : QStringLiteral( "?" );
#else
    Q_UNUSED( cancelled );
    Q_UNUSED( cut );
    const QDateTime changed = QFileInfo( file ).metadataChangeTime();
    return changed.isValid() ? QString::number( changed.toMSecsSinceEpoch() ) : QStringLiteral( "?" );
#endif
}

// r6 (adversary 22a419ce A11): cancelled (empty = never) is asked before every file's query, so a stat of a split clip
// started for a load that then passed its deadline starts no further chunk query (the caller drops the partial result).
// r16 (adversary P8-A1): each existing file's entry also carries its change time (changeTimeOf), so a rewrite that keeps
// the size and sets the modification time back still changes the print; cancelled is asked before that second query too.
inline QString statFingerprintOf( const QString &base, int filenum, const std::function<bool()> &cancelled = std::function<bool()>() )
{
    if( base.isEmpty() ) return QString();
    statFingerprintCallsForTesting().fetch_add( 1, std::memory_order_acq_rel );
    bool cut = false;
    auto one = [&cancelled, &cut]( const QString &file ) -> QString
    {
        const QFileInfo info( file );
        if( !info.exists() ) return QStringLiteral( "-" );
        const QString entry = QStringLiteral( "%1:%2" ).arg( info.size() ).arg( info.lastModified().toMSecsSinceEpoch() );
        if( cancelled && cancelled() )
        {
            cut = true;
            return QString();
        }
        const QString changed = changeTimeOf( file, cancelled, &cut );
        return cut ? QString() : entry + QLatin1Char( ':' ) + changed;
    };
    if( cancelled && cancelled() ) return QString();
    QString print = one( base );
    if( cut ) return QString();
    for( int i = 1; i < filenum && base.size() >= 2; ++i )
    {
        if( cancelled && cancelled() ) return QString();
        print += QLatin1Char( '|' ) + one( base.left( base.size() - 2 ) + QStringLiteral( "%1" ).arg( i - 1, 2, 10, QLatin1Char( '0' ) ) );
        if( cut ) return QString();
    }
    return print;
}

inline QString statFingerprint( mlvObject_t *mlvObject, const std::function<bool()> &cancelled = std::function<bool()>() )
{
    if( !mlvObject || !mlvObject->path ) return QString();
    return statFingerprintOf( QString::fromLocal8Bit( mlvObject->path ), mlvObject->filenum, cancelled );
}

// r3 (adversary 7b5bdc50 A5): the GUI's staleness check. The pathname metadata queries run on a detached thread that owns
// only copies of the path; the GUI waits for it at most waitMs (no event pump, no clip object shared). Past that, while
// kMaxStatThreads earlier checks are still stuck, or when no thread can start, the result is empty and *outcome says which:
// the caller never replays an unverified recording, and (r5) never falls back to reading the clip on the GUI thread either.
// r5 (fable H2): the wait is steady_poll::waitSteadyPolled on a deadline fixed before the thread starts, so a wall clock
// stepped during the wait cannot stretch it (condition_variable::wait_for can become a wall-clock wait under MinGW), and an
// answer counts only when it was published by the deadline (r5b: judged by a steady_poll::PublishStamp the stat thread takes
// right after publishing, so a waiter that oversleeps still takes a timely answer). A wait of 0 ms or less starts nothing.
// StatSeams are test seams; the app uses the defaults.
using StatFn = std::function<QString( const QString &base, int filenum )>;
// r10 (adversary d6f72f9e A5): a stat that is handed the wait's cancel predicate (true from the deadline on, or once the
// waiter gave up), asked before every file's query, as statFingerprintOf does.
using StatCancellableFn = std::function<QString( const QString &base, int filenum, const std::function<bool()> &cancelled )>;
// Starts work on its own thread; throws (std::system_error, std::bad_alloc) only when the work never started.
using StartFn = std::function<void( const std::function<void()> &work )>;
constexpr int kStatFingerprintWaitMs = 250;
constexpr int kMaxStatThreads = 4;
enum class StatOutcome
{
    Answered,   // the stat answered by the deadline: the result is the files' fingerprint
    TimedOut,   // it did not answer by the deadline
    Capped,     // kMaxStatThreads earlier stats are still stuck: no thread started
    NoThread    // the stat thread could not start
};
// The raw_levels.validate offthread= reason of an unanswered stat (DC-06: never the same word as a changed file).
inline QString statOutcomeReason( StatOutcome outcome )
{
    switch( outcome )
    {
        case StatOutcome::TimedOut: return QStringLiteral( "stat-timeout" );
        case StatOutcome::Capped: return QStringLiteral( "stat-cap" );
        case StatOutcome::NoThread: return QStringLiteral( "stat-thread-fail" );
        case StatOutcome::Answered: break;
    }
    return QString();
}
inline std::atomic<int> &statThreadsRunning()
{
    static std::atomic<int> running{ 0 };
    return running;
}
// A detach that throws keeps the thread's handle for the life of the process instead of destroying it joinable
// (DetachedThread.h), so it never calls std::terminate.
inline void startDetachedStat( const std::function<void()> &work )
{
    detachOrKeep( new std::thread( work ) );
}
struct StatSeams
{
    StatFn stat;                                       // statFingerprintOf when empty (and statCancellable is empty)
    StatCancellableFn statCancellable;                 // r10 (A5): preferred over stat; handed the cancel predicate
    StartFn start;                                    // startDetachedStat when empty
    steady_poll::NowFn now = steady_poll::steadyNow;
    steady_poll::SleepFn sleep = steady_poll::relativeSleep;
};
inline QString statFingerprintChecked( const QString &base, int filenum, int waitMs, StatOutcome *outcome,
                                       const StatSeams &seams = StatSeams() )
{
    // r5b (adversary 22a419ce A11): a wait that has already expired starts no stat thread and takes no slot.
    if( waitMs <= 0 )
    {
        if( outcome ) *outcome = StatOutcome::TimedOut;
        return QString();
    }
    StatOutcome result = StatOutcome::Answered;
    struct State
    {
        std::atomic<bool> done{ false };
        QString print;   // written before done's release store; read only after done (or stamp) was seen by an acquire load
        steady_poll::PublishStamp stamp;   // r5b (adversary 22a419ce A4): stamped right after done's release store
        std::atomic<bool> abandoned{ false };   // r10 (A5): the waiter stopped waiting (timed out)
        std::atomic<bool> cancelSeen{ false };  // r10 (A5): the stat saw its cancel predicate true (its print is partial)
    };
    const auto state = std::make_shared<State>();
    const StatCancellableFn fn = seams.statCancellable ? seams.statCancellable
                               : seams.stat ? StatCancellableFn( [stat = seams.stat]( const QString &b, int n, const std::function<bool()> & )
                                                                 { return stat( b, n ); } )
                                            : StatCancellableFn( []( const QString &b, int n, const std::function<bool()> &c )
                                                                 { return statFingerprintOf( b, n, c ); } );
    const steady_poll::NowFn now = seams.now ? seams.now : steady_poll::steadyNow;
    const steady_poll::SleepFn sleep = seams.sleep ? seams.sleep : steady_poll::relativeSleep;
    const std::chrono::steady_clock::time_point deadline = now() + std::chrono::milliseconds( std::max( 0, waitMs ) );
    // r10 (adversary d6f72f9e A5): true once the deadline has passed (also for a stat thread first scheduled after it) or
    // the waiter gave up, so a stat past its deadline starts no further chunk query and frees its slot sooner. Strictly
    // after: an answer published AT the deadline is timely (waitSteadyPolled and PublishStamp::publishedBy take t <=
    // deadline), so a query that starts at the deadline may still answer in time. A stat that saw it true never publishes:
    // its partial (or empty) print is never taken as the files' fingerprint.
    const std::function<bool()> cancelled = [state, now, deadline]() -> bool
    {
        if( state->abandoned.load( std::memory_order_acquire ) || now() > deadline )
        {
            state->cancelSeen.store( true, std::memory_order_release );
            return true;
        }
        return false;
    };
    QString print;
    if( statThreadsRunning().fetch_add( 1, std::memory_order_acq_rel ) >= kMaxStatThreads )
    {
        statThreadsRunning().fetch_sub( 1, std::memory_order_acq_rel );
        result = StatOutcome::Capped;   // earlier checks are still stuck: unverified, no thread
    }
    else
    {
        bool started = true;
        try
        {
            const std::function<void()> work = [state, fn, base, filenum, now, cancelled]()
            {
                // r17 (adversary pass 10 A9 sibling): a query that throws never escapes this thread (std::terminate). It is
                // never published (the waiter reads it as unverified at its deadline) and its slot is returned.
                QString print;
                try
                {
                    print = fn( base, filenum, cancelled );
                }
                catch( ... )
                {
                    statThreadsRunning().fetch_sub( 1, std::memory_order_acq_rel );
                    return;
                }
                if( state->cancelSeen.load( std::memory_order_acquire ) )
                {
                    statThreadsRunning().fetch_sub( 1, std::memory_order_acq_rel );   // r10 (A5): never published
                    return;
                }
                state->print = std::move( print );
                state->done.store( true, std::memory_order_release );
                state->stamp.stampAfterPublishing( now );
                statThreadsRunning().fetch_sub( 1, std::memory_order_acq_rel );
            };
            if( seams.start ) seams.start( work );
            else startDetachedStat( work );
        }
        catch( ... )
        {
            statThreadsRunning().fetch_sub( 1, std::memory_order_acq_rel );
            started = false;
            result = StatOutcome::NoThread;   // unverified, and never a blocking stat on this thread
        }
        if( started )
        {
            if( steady_poll::waitSteadyPolled( [&state]() { return state->done.load( std::memory_order_acquire ); }, deadline,
                                               steady_poll::kSliceMs, now, sleep ) )
                print = state->print;
            // r5b (adversary 22a419ce A4): the poll judges when it SAW the answer; a waiter that overslept past the deadline
            // still takes an answer whose stamp (taken after its publication) is at or before the deadline.
            else if( state->stamp.publishedBy( deadline ) )
                print = state->print;
            else
            {
                state->abandoned.store( true, std::memory_order_release );   // r10 (A5): the stat starts no further query
                result = StatOutcome::TimedOut;
            }
        }
    }
    if( outcome ) *outcome = result;
    return print;
}

// Runs ON THE WORKER, against its private object: the sanitizer and the resolver setSliders runs, on a copy of the receipt,
// recording what they read. The copy is discarded; only the recording is published.
// r3 (adversary 7b5bdc50): cancelled (empty = never) is asked before every frame read, key and stat, so an abandoned job
// (or one past its deadline) starts no further prefetch I/O (A3); the recording is then dropped (nullptr). It is dropped
// too when the files' size / mtime differ between before the first read and after the last one, or when the keys the
// resolver compared differ (A4): the GUI then resolves live, as fork/master does. clock is the load's clock (A6).
// r18 (D1): key (empty = rawlevels::clipKey( mlvObject, cancelled )) is a test seam only; the app passes nothing.
inline std::shared_ptr<Prefetch> prefetchRawLevels( ReceiptSettings receipt, const rawlevels::Policy &policy,
                                                    mlvObject_t *mlvObject, const rawlevels::FrameReader &live,
                                                    const std::function<bool()> &cancelled = std::function<bool()>(),
                                                    const MonoClock &clock = MonoClock(),
                                                    const std::function<QString()> &key = std::function<QString()>() )
{
    auto prefetch = std::make_shared<Prefetch>();
    if( !mlvObject ) return prefetch;
    const auto stop = [&cancelled]() -> bool { return cancelled && cancelled(); };
    const MonoClock now = clock ? clock : MonoClock( &steadyNowMs );
    const size_t elems = mlvObject->RAWI.xRes > 0 && mlvObject->RAWI.yRes > 0
                       ? static_cast<size_t>( mlvObject->RAWI.xRes ) * static_cast<size_t>( mlvObject->RAWI.yRes ) : 0;
    prefetch->frameElems = elems;
    Prefetch *p = prefetch.get();
    // r6 (adversary 22a419ce A6): the "before" fingerprint is taken when the resolver first asks for a key or a frame, not
    // up front: a resolve that reads nothing (validation off, not applicable, Raw Fix off) takes no stat at all, so a
    // stalled pathname query can never abandon an open that needed no raw-levels I/O.
    // r18 (D1 = adversary pass-10 A4): admissionStart is where MainWindow::resolveRawLevelsForReceipt restarts its
    // frame-admission budget (beforeResolve: after the stat, before the resolver's first key or frame read).
    QString before;
    bool touched = false;
    qint64 admissionStart = 0;
    const std::function<bool()> touch = [&before, &touched, &admissionStart, mlvObject, &stop, &now]() -> bool
    {
        if( !touched )
        {
            touched = true;
            before = statFingerprint( mlvObject, stop );
            admissionStart = now();
        }
        return !stop();
    };
    const rawlevels::FrameReader recording = [p, elems, &live, &stop, &now, &touch, &admissionStart]( uint32_t frame,
                                                                                                    uint16_t *buf ) -> bool
    {
        if( stop() || !touch() ) return false;   // abandoned: no read starts (the recording is dropped below)
        // r18 (D1): the GUI's admission rule. Once rawlevels::kBudgetMs have elapsed since admissionStart its reader starts
        // no read and returns false; the recording refuses the same frame, so the replay hands the resolver the same false.
        if( static_cast<double>( now() - admissionStart ) >= rawlevels::kBudgetMs )
        {
            p->unreadable.push_back( frame );
            return false;
        }
        const qint64 started = now();
        const bool ok = live ? live( frame, buf ) : false;
        p->readMs[frame] = static_cast<double>( now() - started );
        if( !ok ) p->unreadable.push_back( frame );
        else if( buf && elems )
        {
            // r6 (adversary 22a419ce A8): the copy is made BEFORE the map entry exists, so an allocation failure leaves no
            // entry (a miss on replay), never an empty one that would replay as a hit
            std::vector<uint16_t> copy( buf, buf + elems );
            p->frames[frame] = std::move( copy );
        }
        return ok;
    };
    const rawlevels::KeyProvider keys = [p, mlvObject, &stop, &touch, &key]() -> QString
    {
        if( stop() || !touch() ) return QString();   // abandoned: no key read starts
        // r6 (adversary 22a419ce A11): the key's chunk queries and sampled payload reads stop at the deadline too
        const QString value = key ? key() : rawlevels::clipKey( mlvObject, stop );
        p->keys.push_back( value );
        return value;
    };
    const qint64 origin = now();
    const rawlevels::Clock recordingClock = [p, &now, origin]() -> double
    {
        const double value = static_cast<double>( now() - origin );
        p->clockReads.push_back( value );
        return value;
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
    if( stop() ) return nullptr;
    rawlevels::resolveReceiptRawLevels( &receipt, mlvObject, policy, recording, recordingClock, keys );
    if( stop() ) return nullptr;
    if( !touched )
    {
        prefetch->ioFree = true;   // r6 (A6): no key, no frame, no stat; the GUI replays it without a stat either
        return prefetch;
    }
    const QString after = statFingerprint( mlvObject, stop );   // r3 (A4): before (at the first read) and after the last
    if( stop() || before != after ) return nullptr;   // the files changed during the recording
    if( p->keys.size() >= 2 && p->keys.front() != p->keys.back() ) return nullptr;
    prefetch->fingerprint = after;
    return prefetch;
}

// The GUI half: serves the recorded frames and keys in order. The first frame the recording lacks is a miss; from then on
// every frame is read live and every key is computed live, so a miss resolves exactly as today (keyAfter follows the live
// reads). expectedElems (0 = unchecked) guards against a recording of a different geometry: it then misses at once.
// r6 (adversary 22a419ce A9): the replay's live clock in milliseconds (a test seam; steady_clock in the app).
using LiveClockMs = std::function<double()>;
inline double steadyNowMsF()
{
    return std::chrono::duration<double, std::milli>( std::chrono::steady_clock::now().time_since_epoch() ).count();
}

class Replay
{
public:
    Replay( std::shared_ptr<const Prefetch> data, rawlevels::FrameReader live, std::function<QString()> liveKey,
            size_t expectedElems = 0, LiveClockMs liveClock = LiveClockMs() )
        : m_data( std::move( data ) ), m_live( std::move( live ) ), m_liveKey( std::move( liveKey ) ),
          m_liveNow( liveClock ? std::move( liveClock ) : LiveClockMs( &steadyNowMsF ) )
    {
        if( m_data && expectedElems && m_data->frameElems != expectedElems ) m_data.reset();
        if( !m_data ) m_missed = true;
    }

    // r1 (adversary 0debdc36 A7) / r3 (adversary 7b5bdc50 A6): the resolver's clock for a replayed resolve. Until the
    // first miss it returns the values the worker's resolver read, in order, so the 2000 ms budget makes the decisions it
    // made there (time inside and outside the reads alike). After a miss, or once the recorded values run out, it goes on
    // from the last recorded value at this thread's real pace.
    rawlevels::Clock clock()
    {
        return [this]() -> double
        {
            if( !m_missed && m_data && m_clockIndex < m_data->clockReads.size() )
            {
                m_lastClock = m_data->clockReads[m_clockIndex++];
                return m_lastClock;
            }
            startLiveClock();
            return m_lastClock + ( m_liveNow() - m_liveStart );
        };
    }

    rawlevels::FrameReader reader()
    {
        return [this]( uint32_t frame, uint16_t *buf ) -> bool
        {
            if( !m_missed && buf )
            {
                const auto hit = m_data->frames.find( frame );
                // r6 (adversary 22a419ce A8): a hit supplies every pixel; an entry of another size is a miss
                if( hit != m_data->frames.end() && !hit->second.empty() && hit->second.size() == m_data->frameElems )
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
            // r6 (adversary 22a419ce A9): the live clock runs from BEFORE the first live read, so the read that missed is
            // charged against the 2000 ms budget (it started only at the next clock call before)
            startLiveClock();
            ++m_liveReads;
            return m_live ? m_live( frame, buf ) : false;
        };
    }

    rawlevels::KeyProvider keyProvider()
    {
        return [this]() -> QString
        {
            if( !m_missed && m_keyIndex < m_data->keys.size() ) return m_data->keys[m_keyIndex++];
            m_missed = true;      // r6 (A9 sibling): a live key is live I/O too, charged from before it starts
            startLiveClock();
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
    void startLiveClock()
    {
        if( m_liveClockStarted ) return;
        m_liveStart = m_liveNow();
        m_liveClockStarted = true;
    }

    std::shared_ptr<const Prefetch> m_data;
    rawlevels::FrameReader m_live;
    std::function<QString()> m_liveKey;
    LiveClockMs m_liveNow;
    double m_liveStart = 0.0;
    bool m_missed = false;
    bool m_liveClockStarted = false;
    double m_lastClock = 0.0;
    size_t m_clockIndex = 0;
    size_t m_keyIndex = 0;
    int m_replayed = 0;
    int m_liveReads = 0;
    int m_liveKeys = 0;
};

// What the GUI's resolve did, and the raw_levels.validate offthread= field: hit / miss (replayed, from a miss on live),
// none (no recording), changed (the files changed since the recording: resolved live), or the unanswered stat's reason.
struct RecordedResolve
{
    rawlevels::Resolution resolution;
    QString offthread;
};

// r5 (opus key3 r4 B1, fable H3): the GUI half of a clip load's raw-levels resolve, as resolveRawLevelsForReceipt runs it.
// A recording is replayed only when the bounded stat answered with its fingerprint. A stat that did NOT answer (timed out,
// the cap, no thread) proves the share is not answering pathname queries, and clipKey and every frame read would ask the
// same share on this thread: the resolver then runs with Policy::deferClipIo, which reads nothing and keeps the receipt's
// saved levels, stamp and queued Auto-fix for the next open. A real change (the stat answered with another fingerprint),
// a Replay miss, and a load with no recording resolve live, as fork/master does. liveKey is clipKey on the loaded clip.
// r10 (adversary d6f72f9e A11): beforeResolve (empty = none) runs once, after the staleness stat settled and before the
// resolver reads any key or frame, on every route: the GUI restarts its frame-admission budget there, so the stat's wait
// is never charged against the live resolve's 2000 ms budget (fork/master has no stat before its resolve).
// r18 (D2 = adversary pass-10 A5 / pass-12 A6, accepted): the staleness stat is a heuristic, not a lock. Neither fork/master
// nor this path excludes writers, so a rewrite between the published fingerprint and the replay (or one inside a POSIX
// whole-millisecond change time) can go unseen. That window cannot cause a wrong frame, a crash or a lost edit:
// (1) rendering always reads the live file; only the levels measurement can describe pre-edit bytes, and fork/master gives
//     the same outcome for a rewrite that lands after its keyAfter read;
// (2) Replay serves fixed-size copies and frameElems checks the geometry, so nothing can crash;
// (3) the replay applies the same policy as the live route, so a user-owned level is never overridden (a queued Auto-fix is
//     applied because the user asked for it);
// (4) the stamp written on replay names the RECORDED key, the key of the bytes that were measured, so the next validated
//     open computes a different live key and measures again (pinned by R18_D2_AReplayedStampNamesTheRecordedKey).
// A nanosecond-precise POSIX change time is HARDENING (GUI-CLIP-LOAD-IO-OFF-THREAD-HARDENING-1).
inline RecordedResolve resolveWithRecording( ReceiptSettings *receipt, mlvObject_t *clip, rawlevels::Policy policy,
                                             std::shared_ptr<const Prefetch> prefetch, const rawlevels::FrameReader &liveReader,
                                             const std::function<QString()> &liveKey, int statWaitMs = kStatFingerprintWaitMs,
                                             const StatSeams &seams = StatSeams(),
                                             const std::function<void()> &beforeResolve = std::function<void()>() )
{
    RecordedResolve out;
    if( !clip ) prefetch.reset();
    // r6 (adversary 22a419ce A6): a recording that read nothing needs no staleness stat (there is nothing to replay)
    if( prefetch && !prefetch->ioFree )
    {
        StatOutcome outcome = StatOutcome::Answered;
        const QString live = clip->path ? statFingerprintChecked( QString::fromLocal8Bit( clip->path ), clip->filenum, statWaitMs,
                                                                  &outcome, seams )
                                        : QString();
        if( outcome != StatOutcome::Answered )
        {
            policy.deferClipIo = true;
            out.offthread = statOutcomeReason( outcome );
        }
        else if( live != prefetch->fingerprint ) out.offthread = QStringLiteral( "changed" );
        if( !out.offthread.isEmpty() ) prefetch.reset();
    }
    const size_t frameElems = clip && clip->RAWI.xRes > 0 && clip->RAWI.yRes > 0
                            ? static_cast<size_t>( clip->RAWI.xRes ) * static_cast<size_t>( clip->RAWI.yRes ) : 0;
    const std::function<QString()> key = liveKey ? liveKey : std::function<QString()>( [clip]() { return rawlevels::clipKey( clip ); } );
    Replay replay( prefetch, liveReader, key, frameElems );
    if( beforeResolve ) beforeResolve();   // r10 (A11): after the stat, before the first key or frame read
    out.resolution =rawlevels::resolveReceiptRawLevels( receipt, clip, policy, replay.reader(),
                                                         prefetch ? replay.clock() : rawlevels::Clock(), replay.keyProvider() );
    if( out.offthread.isEmpty() )
        out.offthread = !prefetch ? QStringLiteral( "none" ) : replay.missed() ? QStringLiteral( "miss" ) : QStringLiteral( "hit" );
    return out;
}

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

// r3 (advisory A11): why a load is Stalled, so the report says what happened to the requested file.
enum class StallReason
{
    None,
    Deadline,   // its worker missed the deadline (abandoned, or it gave up itself past the deadline)
    Busy,       // refused without contacting the file: the abandoned cap, or an abandoned open of the same file or sidecar
    NoThread    // no worker thread could be started
    // r18 (D3): Quitting is gone. The wait runs no event loop, so it never sees a quit; a quit stays pending for the caller.
};

inline const char *stallReasonName( StallReason reason )
{
    switch( reason )
    {
    case StallReason::None: return "none";
    case StallReason::Deadline: return "deadline";
    case StallReason::Busy: return "busy";
    case StallReason::NoThread: return "no_thread";
    }
    return "unknown";
}

// r4 (advisory A11): the report for a Stalled load, by its reason. Busy and NoThread never contacted the file, so they do
// not say it failed to respond.
inline QString stallMessage( const QString &name, StallReason reason, int deadlineMs )
{
    switch( reason )
    {
    case StallReason::Busy:
        return QCoreApplication::translate( "MainWindow", "%1 was not opened: an earlier open of this file (or of a file "
                                            "sharing its index) is still waiting on the disk, or too many opens are. The "
                                            "clip that was open stays loaded." ).arg( name );
    case StallReason::NoThread:
        return QCoreApplication::translate( "MainWindow", "%1 was not opened: no worker thread could be started. The clip "
                                            "that was open stays loaded." ).arg( name );
    case StallReason::None:
    case StallReason::Deadline:
        break;
    }
    return QCoreApplication::translate( "MainWindow", "%1 did not open: its file did not respond within %2 s. The clip that "
                                        "was open stays loaded." ).arg( name ).arg( deadlineMs / 1000.0 );
}

// r3 (adversary 7b5bdc50 A7): two opens that would write the same index sidecar must not overlap. The native loader names
// the sidecar after the clip with its extension replaced, so a second file with the same stem in the same folder writes
// the same sidecar. The key is the folder plus the stem: separators and "." / ".." segments normalized, and compared
// without case on Windows and macOS. Lexical, so the GUI thread can use it without a filesystem call.
// r6 (adversary 22a419ce A2): the key IS the index file's name as save_mapp / load_mapp form it (video_mlv.c: strrchr on
// the whole path for its LAST '.', replaced by ".MAPP"), then normalized: a file named ".mlv" and one named ".mcraw" in one
// folder share ".MAPP", and so do two dotless files in one dotted folder. A path with no dot keeps its whole spelling.
inline QString sidecarStemKey( const QString &path )
{
    const QString native = QDir::fromNativeSeparators( path );
    const int dot = native.lastIndexOf( QLatin1Char( '.' ) );
    QString key = QDir::cleanPath( dot >= 0 ? native.left( dot ) + QStringLiteral( ".MAPP" ) : native );
#if defined( Q_OS_WIN ) || defined( Q_OS_MACOS )
    key = key.toCaseFolded();
#endif
    return key;
}

// r7b (r6 fix of adversary 22a419ce A2, incomplete): the lexical identity of the file itself: separators and "." / ".."
// segments normalized, compared without case on Windows and macOS. The index name alone lost it ("dir/./A" names the index
// "dir/.MAPP", "dir/A" keeps its spelling), and two spellings of one file must still compare equal (r1 adversary 0debdc36 A6).
inline QString fileSpellingKey( const QString &path )
{
    QString key = QDir::cleanPath( QDir::fromNativeSeparators( path ) );
#if defined( Q_OS_WIN ) || defined( Q_OS_MACOS )
    key = key.toCaseFolded();
#endif
    return key;
}

// r17 (adversary pass 10 A2): a relative spelling names the file in the working directory (QFile resolves it there), so
// it is made absolute against that directory before two spellings are compared. Process state, no filesystem call.
inline QString absoluteSpelling( const QString &path )
{
    const QString native = QDir::fromNativeSeparators( path );
    return QDir::isRelativePath( native ) ? QDir::current().absoluteFilePath( native ) : native;
}

// r7b: two paths are one file, or two files that write one index sidecar. Lexical, no filesystem call.
// r17 (A2): each spelling is absolute first (a session row naming "Take" and a stalled "<cwd>/Take" are one file)
inline bool sameFileOrSidecar( const QString &a, const QString &b )
{
    const QString x = absoluteSpelling( a );
    const QString y = absoluteSpelling( b );
    return fileSpellingKey( x ) == fileSpellingKey( y ) || sidecarStemKey( x ) == sidecarStemKey( y );
}

// r4 (adversary 7b5bdc50 A8): the files whose open stalled since the clip-open generation they were noted under (the GUI
// bumps it on every successful open). An automatic retry (a deferred reopen, an open process showing its last row) asks
// holds() first and never reopens such a file; the user can still select it. Lexical (sameFileOrSidecar), no filesystem call.
struct StalledFiles
{
    unsigned long long generation = 0;
    std::vector<QString> paths;
    void note( const QString &path, unsigned long long currentGeneration )
    {
        if( generation != currentGeneration ) paths.clear();
        generation = currentGeneration;
        if( !holds( path, currentGeneration ) ) paths.push_back( path );
    }
    bool holds( const QString &path, unsigned long long currentGeneration ) const
    {
        if( generation != currentGeneration ) return false;
        return std::any_of( paths.begin(), paths.end(), [&path]( const QString &p ) { return sameFileOrSidecar( p, path ); } );
    }
};

// r8 (adversary d6f72f9e A2): the final path of an existing file or folder, every link, junction and short name resolved;
// empty when it cannot be opened. QFileInfo::canonicalFilePath resolves symbolic links but NOT junctions on Windows (R8_A2
// measured it: "Alias/Take.dat" stayed "alias/take.mapp" with Alias a junction to Real), so Windows asks the handle.
// Worker only (it opens the path).
inline QString finalPathOf( const QString &path )
{
#ifdef Q_OS_WIN
    const QString native = QDir::toNativeSeparators( QFileInfo( path ).absoluteFilePath() );
    // r17 (adversary pass 10 A9): allocated BEFORE the handle is opened, so an allocation failure never holds a handle
    // (the worker refuses the open on it: runWorker)
    std::vector<wchar_t> buf( 32768 );
    const HANDLE h = CreateFileW( reinterpret_cast<const wchar_t *>( native.utf16() ), 0,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                  FILE_FLAG_BACKUP_SEMANTICS, nullptr );
    if( h == INVALID_HANDLE_VALUE ) return QString();
    // r16 (adversary P8-A3): an open that returned after the deadline or the abandon starts no second query
    if( !clipOpenMayStart() )
    {
        CloseHandle( h );
        return QString();
    }
    const DWORD n = GetFinalPathNameByHandleW( h, buf.data(), static_cast<DWORD>( buf.size() ),
                                               FILE_NAME_NORMALIZED | VOLUME_NAME_DOS );
    CloseHandle( h );
    if( n == 0 || n >= buf.size() ) return QString();
    QString s = QString::fromWCharArray( buf.data(), static_cast<int>( n ) );
    if( s.startsWith( QStringLiteral( "\\\\?\\UNC\\" ) ) ) s = QStringLiteral( "\\\\" ) + s.mid( 8 );
    else if( s.startsWith( QStringLiteral( "\\\\?\\" ) ) ) s = s.mid( 4 );
    return QDir::fromNativeSeparators( s );
#else
    return QFileInfo( path ).canonicalFilePath();
#endif
}

// The same key from the file's canonical path (links, junctions and short names resolved). It touches the filesystem, so
// it runs ON THE WORKER only, before the worker may enter the loader.
inline QString canonicalSidecarKey( const QString &path )
{
    const QFileInfo info( path );
    QString canonical = finalPathOf( path );   // r8 (A2): junctions too
    // r12 (adversary 351d96d2 A3): a query that returned after the deadline or the abandon starts no second one (the
    // worker gives the job up right after; the lexical fallback below is no filesystem call)
    if( canonical.isEmpty() && clipOpenMayStart() ) canonical = info.canonicalFilePath();
    if( canonical.isEmpty() ) canonical = info.absoluteFilePath();
    return sidecarStemKey( canonical );
}

// r8 (adversary d6f72f9e A2): the index file the native loader actually writes. It names the index from the REQUESTED
// spelling (strrchr '.' replaced by ".MAPP", video_mlv.c) in the requested folder, so a file link resolves to another
// canonical file while its index stays beside the link. The key is that index path with its FOLDER resolved (junctions,
// links, short names) and its file name kept, normalized like fileSpellingKey. Worker only (a filesystem call).
// r18 (D4 = adversary pass-12 A1): a folder with its junctions, links and short names resolved: finalPathOf; if that is
// empty and the start gate still allows a query, canonicalFilePath; otherwise the lexical folder. The key of a file in it
// keeps the file's own name (the file itself may be absent). Worker only (filesystem calls).
inline QString resolvedFolderOf( const QString &folder )
{
    QString resolved = finalPathOf( folder );
    // r12 (A3): as in canonicalSidecarKey, no second query after a late first one
    if( resolved.isEmpty() && clipOpenMayStart() ) resolved = QFileInfo( folder ).canonicalFilePath();
    if( resolved.isEmpty() ) resolved = folder;
    return resolved;
}

inline QString canonicalIndexKey( const QString &path )
{
    const QString native = QDir::fromNativeSeparators( path );
    const int dot = native.lastIndexOf( QLatin1Char( '.' ) );
    const QFileInfo index( dot >= 0 ? native.left( dot ) + QStringLiteral( ".MAPP" ) : native );
    return fileSpellingKey( resolvedFolderOf( index.absolutePath() ) + QLatin1Char( '/' ) + index.fileName() );
}

// r16 (adversary P8-A2): the PHYSICAL identity of the index file the loader writes (the requested spelling's index, as
// canonicalIndexKey names it). Two index names can be one file (a hard link, or symbolic links to one shared index), and
// the spelling keys keep them apart. Up to two keys: the symbolic link's target in the spelling keys' own form (a
// dangling link included, so it collides with the clip whose index it names), and "id:" the volume and file index of the
// file it opens to (stat dev:ino off Windows), when it exists. The start gate is asked between each two queries. Empty
// for an index that does not exist and is no link. Worker only (filesystem calls).
// r17 (adversary pass 10 A1): the link chain is followed to its END (a link to a link to one absent shared index): the
// key is the last target, so two chains ending at one file share it even before that file exists. The start gate is asked
// before each further query; at most kMaxLinkHops links are followed (a loop stops there, keyed by where it stopped).
constexpr int kMaxLinkHops = 40;
inline QStringList physicalIndexKeys( const QString &path )
{
    QStringList keys;
    const QString native = QDir::fromNativeSeparators( path );
    const int dot = native.lastIndexOf( QLatin1Char( '.' ) );
    const QFileInfo index( dot >= 0 ? native.left( dot ) + QStringLiteral( ".MAPP" ) : native );
    const QString indexPath = index.absoluteFilePath();
    if( index.isSymbolicLink() )
    {
        if( !clipOpenMayStart() ) return keys;
        QString target = index.symLinkTarget();
        for( int hop = 1; hop < kMaxLinkHops && !target.isEmpty(); ++hop )
        {
            if( !clipOpenMayStart() ) return keys;
            const QFileInfo next( target );
            if( !next.isSymbolicLink() ) break;
            if( !clipOpenMayStart() ) return keys;
            const QString further = next.symLinkTarget();
            if( further.isEmpty() ) break;
            target = further;
        }
        // r18 (D4 = adversary pass-12 A1): the chain's last target is keyed with its FOLDER resolved and its name kept (as
        // canonicalIndexKey keys an index), so A.MAPP -> Alias/shared.MAPP and B.MAPP -> Real/shared.MAPP, Alias a
        // directory alias of Real, share a key while shared.MAPP is still absent. The folder query is gated like each hop.
        if( !target.isEmpty() )
        {
            if( !clipOpenMayStart() ) return keys;
            const QFileInfo last( target );
            keys << fileSpellingKey( resolvedFolderOf( last.absolutePath() ) + QLatin1Char( '/' ) + last.fileName() );
        }
    }
    if( !clipOpenMayStart() ) return keys;
#ifdef Q_OS_WIN
    const QString nativeIndex = QDir::toNativeSeparators( indexPath );
    const HANDLE h = CreateFileW( reinterpret_cast<const wchar_t *>( nativeIndex.utf16() ), 0,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                  FILE_FLAG_BACKUP_SEMANTICS, nullptr );
    if( h == INVALID_HANDLE_VALUE ) return keys;
    if( !clipOpenMayStart() )
    {
        CloseHandle( h );
        return keys;
    }
    BY_HANDLE_FILE_INFORMATION info{};
    const BOOL ok = GetFileInformationByHandle( h, &info );
    CloseHandle( h );
    if( ok )
        keys << QStringLiteral( "id:%1:%2:%3" ).arg( info.dwVolumeSerialNumber ).arg( info.nFileIndexHigh ).arg( info.nFileIndexLow );
#else
    struct stat st;
    if( ::stat( QFile::encodeName( indexPath ).constData(), &st ) == 0 )
        keys << QStringLiteral( "id:%1:%2" ).arg( static_cast<qulonglong>( st.st_dev ) ).arg( static_cast<qulonglong>( st.st_ino ) );
#endif
    return keys;
}

// r6 (adversary 22a419ce A10): a worker may outlive the application object (the waiter claims a publication without its
// wake, then main unwinds). Every wake is posted through this gate, under its mutex, and only to the application that is
// still registered: the gate closes from a Qt post routine, which ~QCoreApplication runs first, before the object goes, so
// a worker that resumes after that posts nothing. The gate is never destroyed (a detached worker may run past exit).
struct WakeGate
{
    std::mutex mutex;
    QObject *receiver = nullptr;
    QObject *registeredFor = nullptr;
};
inline WakeGate &wakeGate()
{
    static WakeGate *const gate = new WakeGate;
    return *gate;
}
inline void closeWakeGate()
{
    WakeGate &gate = wakeGate();
    std::lock_guard<std::mutex> lock( gate.mutex );
    gate.receiver = nullptr;
    gate.registeredFor = nullptr;
}
// GUI thread: opens the gate to the current application (registering its close once per application) and returns it.
inline QObject *openWakeGate()
{
    QObject *const app = QCoreApplication::instance();
    WakeGate &gate = wakeGate();
    bool registerClose = false;
    {
        std::lock_guard<std::mutex> lock( gate.mutex );
        if( app && gate.registeredFor != app )
        {
            gate.registeredFor = app;
            registerClose = true;
        }
        gate.receiver = app;
    }
    if( registerClose ) qAddPostRoutine( &closeWakeGate );
    return app;
}
// Any thread: runs fn on receiver's thread when the gate is still open to receiver; false (nothing posted) otherwise.
inline bool postThroughWakeGate( QObject *receiver, const std::function<void()> &fn )
{
    if( !receiver ) return false;
    WakeGate &gate = wakeGate();
    std::lock_guard<std::mutex> lock( gate.mutex );
    if( gate.receiver != receiver ) return false;
    return QMetaObject::invokeMethod( receiver, fn, Qt::QueuedConnection );
}

struct Result
{
    Outcome outcome = Outcome::Stalled;
    StallReason stallReason = StallReason::None;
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
    using SidecarKeyFn = std::function<QString( const QString &path )>;
    using IndexIdentityFn = std::function<QStringList( const QString &path )>;   // r16 (P8-A2)

    ClipLoader( Opener opener, Freer freer, ReaderFactory readerFactory = ReaderFactory() )
        : m_opener( std::move( opener ) ),
          m_freer( std::move( freer ) ),
          m_readerFactory( readerFactory ? std::move( readerFactory ) : ReaderFactory( &rawlevels::defaultReader ) ),
          m_clock( &steadyNowMs ),
          m_sidecarKey( &canonicalSidecarKey ),
          m_indexKey( &canonicalIndexKey ),
          m_indexIdentity( &physicalIndexKeys ),
          m_abandoned( std::make_shared<Abandoned>() )
    {
    }

    void setMaxAbandonedRunning( int cap ) { m_maxAbandoned = cap; }
    // Test seams: the load's monotonic clock (ms), the worker's canonical sidecar key and its written-index key.
    void setClock( MonoClock clock ) { m_clock = clock ? std::move( clock ) : MonoClock( &steadyNowMs ); }
    void setSidecarKey( SidecarKeyFn fn ) { m_sidecarKey = fn ? std::move( fn ) : SidecarKeyFn( &canonicalSidecarKey ); }
    void setIndexKey( SidecarKeyFn fn ) { m_indexKey = fn ? std::move( fn ) : SidecarKeyFn( &canonicalIndexKey ); }
    // r16 (adversary P8-A2): the worker's physical identity keys of the index it writes (a test seam)
    void setIndexIdentity( IndexIdentityFn fn ) { m_indexIdentity = fn ? std::move( fn ) : IndexIdentityFn( &physicalIndexKeys ); }
    // r11 (adversary b4b0f82c A2): the steady clock of the bounded wait for a late worker's stamp (a test seam)
    void setStampWaitClock( steady_poll::NowFn now, steady_poll::SleepFn sleep )
    {
        m_stampNow = now ? now : steady_poll::steadyNow;
        m_stampSleep = sleep ? sleep : steady_poll::relativeSleep;
    }
    int abandonedRunning() const { return m_abandoned->count.load( std::memory_order_acquire ); }
    // r8 (adversary d6f72f9e A9): GUI thread. An object this loader handed out (or one it will not hand out) that nobody
    // adopts is freed on another thread: freeing a full open waits for its cache workers, which can be stalled in a share
    // read. It counts among the abandoned workers (the cap, and holds() for its path) until its free ends. Only when no
    // thread can be started is it freed here, as before.
    void retire( mlvObject_t *object, const QString &path ) { retireObject( m_abandoned, m_freer, object, path ); }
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
        // Past the cap, or while an abandoned open of the same file or of a file sharing its sidecar is still running (in
        // MAPP mode both would write one index; and a retry of a file still stuck would only stall again). Lexical here;
        // the worker repeats the check on the canonical path before it may enter the loader (r3 A7).
        if( m_abandoned->count.load( std::memory_order_acquire ) >= m_maxAbandoned || m_abandoned->holds( job.path ) )
        {
            result.outcome = Outcome::Stalled;
            result.stallReason = StallReason::Busy;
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
        const SidecarKeyFn sidecarKey = m_sidecarKey;
        const SidecarKeyFn indexKey = m_indexKey;
        const IndexIdentityFn indexIdentity = m_indexIdentity;
        const MonoClock clock = m_clock;
        const std::shared_ptr<Abandoned> abandoned = m_abandoned;
        QObject *const receiver = openWakeGate();   // r6 (A10): every wake of this load goes through the gate
        // r3 (adversary 7b5bdc50 A2): the absolute deadline, fixed BEFORE the worker starts, so time the worker spends
        // before the GUI timer is armed counts against it.
        const qint64 deadlineAt = clock() + std::max( 0, deadlineMs );
        std::thread *worker = nullptr;
        try
        {
            worker = new std::thread( [shared, job, opener, readerFactory, sidecarKey, indexKey, indexIdentity, abandoned,
                                       receiver, clock, deadlineAt]()
            {
                // r17 (adversary pass 10 A9): nothing escapes a detached thread entry (std::terminate). runWorker handles
                // its own throw sites (a refused open); this catch is the last resort, and the waiter's deadline bounds it.
                try
                {
                    runWorker( shared, job, opener, readerFactory, sidecarKey, indexKey, indexIdentity, abandoned, receiver,
                               clock, deadlineAt );
                }
                catch( ... )
                {
                }
            } );
        }
        catch( const std::system_error & ) { worker = nullptr; }
        catch( const std::bad_alloc & ) { worker = nullptr; }
        if( !worker )
        {
            result.outcome = Outcome::Stalled;   // no worker: nothing opened, the retained clip stays
            result.stallReason = StallReason::NoThread;
            result.elapsedMs = elapsed.elapsed();
            return result;
        }
        detachOrKeep( worker );

        // r1 (adversary 0debdc36 A3): the deadline LATCHES: the wait abandons the job when it leaves without a result, and a
        // worker that publishes after that loses the exchange and frees its own result.
        // r3 (adversary 7b5bdc50 A2): this thread is not the judge. The worker itself gives up once the clock reaches the
        // deadline (before it enters the loader and before it publishes), so a result is adopted only when it was
        // published before the deadline, however late this thread reads the state.
        const auto abandonNow = [&shared, &abandoned, &job]()
        {
            if( shared->state.load( std::memory_order_acquire ) != kRunning ) return;
            // registered BEFORE the exchange, so a worker that sees Abandoned always finds its entry to remove
            abandoned->add( job.path );
            int expected = kRunning;
            if( !shared->state.compare_exchange_strong( expected, kAbandoned, std::memory_order_acq_rel ) )
                abandoned->remove( job.path );   // published before the deadline: it is ours
        };
        // r18 (D3 = adversary pass-10 A6 / pass-12 A3): the wait dispatches NOTHING. It blocks this thread in a bounded poll
        // that only reads the worker's state and sleeps (steady_poll, as the stat wait, PlaybackBackend and GpuCardIdentity
        // do on this thread), so no timer, posted event, sent message or drop runs inside it: no modal can be entered and
        // no nested open or session load can replace the model under a live row (pass-12 A10: the drop route), and a quit
        // the caller pumped stays pending for the caller's own loop (pass-12 A2), as fork/master's synchronous open left it.
        // The cost: the window does not repaint during the wait, which the deadline bounds (fork/master blocked for as long
        // as the native open took). Each pass reads the state first; the wait leaves once the state is not Running, once
        // the load clock reaches deadlineAt, or once the steady clock reaches the real-time bound fixed before the poll
        // (what is left of the deadline, at most deadlineMs). onSlow runs once, on the first pass at or after slowMs.
        {
            const std::chrono::milliseconds bound( std::max<qint64>( 0, std::min<qint64>( deadlineAt - clock(), deadlineMs ) ) );
            const std::chrono::steady_clock::time_point waitStart = m_stampNow();
            const std::chrono::steady_clock::time_point waitEnd = waitStart + bound;
            const std::chrono::steady_clock::time_point slowAt = waitStart + std::chrono::milliseconds( std::max( 0, slowMs ) );
            const steady_poll::Duration slice = std::chrono::milliseconds( steady_poll::kSliceMs );
            bool slowShown = false;
            for( ;; )
            {
                if( shared->state.load( std::memory_order_acquire ) != kRunning ) break;
                if( clock() >= deadlineAt ) break;   // r3 (A2): the load clock ends the wait
                const std::chrono::steady_clock::time_point t = m_stampNow();
                if( t >= waitEnd ) break;
                if( onSlow && !slowShown && t >= slowAt )
                {
                    slowShown = true;
                    onSlow();
                }
                const steady_poll::Duration left = waitEnd - t;
                m_stampSleep( left < slice ? left : slice );
            }
        }
        if( shared->state.load( std::memory_order_acquire ) == kRunning ) abandonNow();   // the wait ended without a result

        const int state = shared->state.load( std::memory_order_acquire );
        if( state == kAbandoned )
        {
            result.outcome = Outcome::Stalled;
            result.stallReason = StallReason::Deadline;
            // r17 (A9): a worker whose preparation failed gave itself up: no resource, not a stalled file
            if( shared->prepFailed.load( std::memory_order_acquire ) ) result.stallReason = StallReason::NoThread;
            result.elapsedMs = elapsed.elapsed();
            return result;
        }
        // state == kPublished, and only this thread moves it on
        shared->state.store( kClaimed, std::memory_order_release );
        // r6 (adversary 22a419ce A3): the worker's last clock read before its exchange can be early while the exchange
        // itself is late. The worker stamps the clock right AFTER the exchange; a stamp at or past the deadline proves
        // nothing about the exchange, so the publication is not adopted.
        // r8 (adversary d6f72f9e A4/A9): a late read of this thread's clock never REFUSES a publication (that read can be
        // later than a timely exchange). A late object is retired (freed OFF this thread and counted until its free ends),
        // never freed here: the free waits for cache workers that can be stalled in a read.
        // r11 (adversary b4b0f82c A2): and the wait for the stamp is bounded. This thread read Published above, so a clock
        // read taken now that is still before the deadline proves the exchange came before the deadline: adopted without the
        // stamp. Otherwise the stamp is waited for at most kStampGraceMs (steady time; the gap is a scheduling gap only, no
        // I/O). A stamp that is late, or that is still missing then (the worker descheduled after its exchange), proves
        // nothing: the publication is not adopted, exactly like a late stamp, and the waiter never yields without bound.
        const bool provenByWaiter = clock() < deadlineAt;
        bool late = false;
        if( !provenByWaiter )
        {
            // r17 (adversary pass 10 A8): the decision is the poll's own: a stamp that was not there by the grace cutoff is
            // missing, even when it lands before the line below (it is never re-read after the poll returned false)
            const bool stampSeen = steady_poll::waitSteadyPolled(
                [&shared]() { return shared->stamped.load( std::memory_order_acquire ); },
                m_stampNow() + std::chrono::milliseconds( kStampGraceMs ), 1, m_stampNow, m_stampSleep );
            // publishedAt is read only after the poll's acquire load of stamped saw it true
            late = !stampSeen || shared->publishedAt >= deadlineAt;
        }
        if( late )
        {
            if( !shared->busy && shared->object ) retire( shared->object, job.path );
            shared->object = nullptr;
            shared->prefetch.reset();
            result.outcome = Outcome::Stalled;
            result.stallReason = StallReason::Deadline;
            result.elapsedMs = elapsed.elapsed();
            return result;
        }
        if( shared->busy )
        {
            // r3 (A7): the worker found the file's canonical sidecar held by an abandoned open and never entered the loader
            result.outcome = Outcome::Stalled;
            result.stallReason = StallReason::Busy;
            result.elapsedMs = elapsed.elapsed();
            return result;
        }
        result.object = shared->object;
        result.err = shared->err;
        result.errMsg = shared->errMsg;
        result.prefetch = shared->prefetch;
        shared->object = nullptr;
        shared->prefetch.reset();
        result.elapsedMs = elapsed.elapsed();
        if( stillCurrent && !stillCurrent() )
        {
            if( result.object ) retire( result.object, job.path );   // r8 (A9): never freed on this thread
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
        // r17 (adversary pass 10 A9): the worker's preparation failed (an exception, e.g. std::bad_alloc). Written before
        // the worker's Running -> Abandoned exchange, read by the waiter after it saw Abandoned: reported NoThread. Atomic:
        // the waiter may have abandoned first and read it while the worker writes it.
        std::atomic<bool> prepFailed{ false };
        // written by the worker BEFORE its Running -> Published exchange, read by the waiter only after it saw Published
        mlvObject_t *object = nullptr;
        int err = 0;
        QString errMsg;
        std::shared_ptr<const Prefetch> prefetch;
        bool busy = false;           // r3 (A7): published without opening, the canonical sidecar was held
        // r6 (A3): the load clock read right after the worker's Running -> Published exchange (publishedAt is written
        // before stamped's release store and read only after its acquire load)
        qint64 publishedAt = 0;
        std::atomic<bool> stamped{ false };
        Freer freer;
        QPointer<QEventLoop> loop;   // GUI thread only
    };

    // Abandoned workers still running (blocked in a read, or finishing late), and the files they are opening.
    struct Abandoned
    {
        std::atomic<int> count{ 0 };
        std::mutex mutex;
        std::vector<QString> paths;
        // r3 (adversary 7b5bdc50 A7): the canonical sidecar keys of every worker that may still be in the loader (the one
        // in flight and each abandoned one), claimed on the worker before it may enter the loader, released after.
        std::vector<QString> claimed;
        // r1 (adversary 0debdc36 A6): spellings of one file (separators, "." / ".." segments) compare equal.
        // r3 (A7): so do files that share a sidecar (same folder and stem). Lexical only (no filesystem call on the GUI
        // thread); links, junctions and short names are unified by the worker's canonical claim.
        static bool samePath( const QString &a, const QString &b )
        {
            return sameFileOrSidecar( a, b );   // r7b: one file, or one index sidecar
        }
        bool claim( const QString &key )
        {
            std::lock_guard<std::mutex> lock( mutex );
            if( std::find( claimed.begin(), claimed.end(), key ) != claimed.end() ) return false;
            claimed.push_back( key );
            return true;
        }
        // r8 (adversary d6f72f9e A2): every key of one open (its canonical file's index and the index it really writes; r16
        // P8-A2: and that index's physical identity keys), claimed together under one lock: any one held refuses the open,
        // and nothing is claimed then. The caller passes distinct keys (runWorker).
        bool claimAll( const QStringList &keys )
        {
            std::lock_guard<std::mutex> lock( mutex );
            for( const QString &key : keys )
                if( std::find( claimed.begin(), claimed.end(), key ) != claimed.end() ) return false;
            claimed.reserve( claimed.size() + static_cast<size_t>( keys.size() ) );   // r17 (A9): a throw claims nothing
            for( const QString &key : keys ) claimed.push_back( key );
            return true;
        }
        void unclaimAll( const QStringList &keys )
        {
            for( const QString &key : keys ) unclaim( key );
        }
        void unclaim( const QString &key )
        {
            std::lock_guard<std::mutex> lock( mutex );
            const auto it = std::find( claimed.begin(), claimed.end(), key );
            if( it != claimed.end() ) claimed.erase( it );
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

    static void postWake( const std::shared_ptr<Shared> &shared, QObject *receiver )
    {
        // r6 (adversary 22a419ce A10): never through a raw pointer to an application that may be gone
        // r17 (adversary pass 10 A9): a post that throws (no memory) is lost, never escapes: the waiter's deadline timer
        // still ends its wait, and the state it reads then was decided before this post
        try
        {
            postThroughWakeGate( receiver, [shared]()
            {
                wakeups().fetch_add( 1, std::memory_order_acq_rel );
                if( shared->loop ) shared->loop->exit( kWaitWakeExitCode );   // r12 (A1): the wait's own wake code
            } );
        }
        catch( ... )
        {
        }
    }

    static void stampPublished( const std::shared_ptr<Shared> &shared, const MonoClock &clock )
    {
        shared->publishedAt = clock();
        shared->stamped.store( true, std::memory_order_release );
    }

    // r8 (A9): registered as abandoned BEFORE the thread starts, removed after the free, so the cap and holds() see it.
    static void retireObject( const std::shared_ptr<Abandoned> &abandoned, const Freer &freer, mlvObject_t *object,
                              const QString &path )
    {
        if( !object || !freer ) return;
        abandoned->add( path );
        std::thread *t = nullptr;
        try
        {
            t = new std::thread( [abandoned, freer, object, path]()
            {
                freer( object );
                abandoned->remove( path );
            } );
        }
        catch( const std::system_error & ) { t = nullptr; }
        catch( const std::bad_alloc & ) { t = nullptr; }
        if( !t )
        {
            freer( object );   // no thread: freed here, as before r8
            abandoned->remove( path );
            return;
        }
        detachOrKeep( t );
    }

    static void runWorker( const std::shared_ptr<Shared> &shared, const Job &job, const Opener &opener,
                           const ReaderFactory &readerFactory, const SidecarKeyFn &sidecarKey,
                           const SidecarKeyFn &indexKey, const IndexIdentityFn &indexIdentity,
                           const std::shared_ptr<Abandoned> &abandoned, QObject *receiver, const MonoClock &clock,
                           qint64 deadlineAt )
    {
        int err = 0;
        char msg[256] = { 0 };
        const auto running = [&shared]() { return shared->state.load( std::memory_order_acquire ) == kRunning; };
        const auto pastDeadline = [&clock, deadlineAt]() { return clock() >= deadlineAt; };
        // r3 (A2): this worker gives itself up (Running -> Abandoned) and wakes the waiter, which reports Stalled. False:
        // the waiter abandoned the job first, and registered the path this worker must remove when it is done.
        // r6 (adversary 22a419ce A12): a worker that gives itself up is registered in the abandoned set (and so counted in
        // the cap) BEFORE its exchange, exactly like the waiter's abandon, so every abandoned worker is counted until its
        // cleanup ends. Either way exactly one registration exists afterwards, and the worker removes it when it is done.
        const auto giveUp = [&shared, &abandoned, &job, receiver]() -> bool
        {
            abandoned->add( job.path );
            int expected = kRunning;
            if( !shared->state.compare_exchange_strong( expected, kAbandoned, std::memory_order_acq_rel ) )
            {
                abandoned->remove( job.path );   // the waiter abandoned first: its own registration stands
                return false;
            }
            postWake( shared, receiver );
            return true;
        };
        // r6 (adversary 22a419ce A11): a job abandoned, or past its deadline, before this worker's first step starts no
        // pathname query at all (the canonical sidecar key below is one).
        if( !running() )
        {
            abandoned->remove( job.path );
            return;
        }
        if( pastDeadline() )
        {
            giveUp();
            abandoned->remove( job.path );
            return;
        }
        // r12 (adversary 351d96d2 A3): every filesystem query before the native loader (the two canonical lookups below and
        // the dispatch's folder query, ClipLoadOpen.h) asks this gate once it returns, so a query that returned after the
        // abandon or the deadline starts nothing more. Cleared on every return of this function.
        clipOpenStartGate() = [&running, &pastDeadline]() { return running() && !pastDeadline(); };
        struct StartGateReset
        {
            ~StartGateReset() { clipOpenStartGate() = nullptr; }
        } startGateReset;
        // r3 (adversary 7b5bdc50 A7): claim the file's canonical sidecar (a filesystem call, on this thread) before the
        // loader. Held by an abandoned open (another spelling, a link or junction, or a second file with the same stem):
        // the loader is never entered and the waiter reports the file busy.
        // r8 (adversary d6f72f9e A2): and the index the loader really writes (the requested spelling's index, its folder
        // resolved): a file link resolves elsewhere while its index stays beside the link, so the two keys can differ, and
        // a junction makes two folders' indexes one file. Both are claimed together; either one held refuses the open.
        // r17 (adversary pass 10 A9): an exception in this preparation (no memory for a path, a key list or the claim)
        // refuses the open: nothing is claimed (claimAll reserves before it adds), the loader is never entered, and the
        // worker gives itself up like a late query (reported NoThread) instead of letting it escape the thread.
        QStringList keys;
        bool claimedAll = false;
        try
        {
            const QString key = sidecarKey ? sidecarKey( job.path ) : canonicalSidecarKey( job.path );
            // r12 (A3): the first query returned after the abandon or the deadline: the second one never starts
            if( !running() )
            {
                abandoned->remove( job.path );
                return;
            }
            if( pastDeadline() )
            {
                giveUp();
                abandoned->remove( job.path );
                return;
            }
            const QString written = indexKey ? indexKey( job.path ) : canonicalIndexKey( job.path );
            // r16 (adversary P8-A2): as between the first two keys, a late index query starts no identity query
            if( !running() )
            {
                abandoned->remove( job.path );
                return;
            }
            if( pastDeadline() )
            {
                giveUp();
                abandoned->remove( job.path );
                return;
            }
            // r16 (adversary P8-A2): the index's physical identity too, so two index names of one file (a hard link, links
            // to one shared index) never overlap; every non-empty, distinct key is claimed together
            keys << key;
            if( written != key ) keys << written;
            for( const QString &id : indexIdentity ? indexIdentity( job.path ) : physicalIndexKeys( job.path ) )
                if( !id.isEmpty() && !keys.contains( id ) ) keys << id;
            claimedAll = abandoned->claimAll( keys );
        }
        catch( ... )
        {
            shared->prepFailed.store( true, std::memory_order_release );
            giveUp();
            abandoned->remove( job.path );
            return;
        }
        if( !claimedAll )
        {
            // r6 (A3 sibling): a canonical query that returned past the deadline reports the deadline, not Busy
            if( pastDeadline() )
            {
                giveUp();
                abandoned->remove( job.path );
                return;
            }
            shared->busy = true;
            int expected = kRunning;
            if( shared->state.compare_exchange_strong( expected, kPublished, std::memory_order_acq_rel ) )
            {
                stampPublished( shared, clock );
                postWake( shared, receiver );
            }
            else abandoned->remove( job.path );
            return;
        }
        // r1 (adversary 0debdc36 A5) / r3 (adversary 7b5bdc50 A3): a worker whose job was abandoned, or whose deadline
        // passed, before this point never starts the loader, so a refused open writes no MAPP index. This check is the
        // start of the native call: an abandon after it is the one stated exception, an open already inside the native
        // loader, which cannot be interrupted without touching video_mlv.c (successor GUI-CLIP-LOAD-CANCEL-1).
        if( !running() )
        {
            abandoned->unclaimAll( keys );
            abandoned->remove( job.path );
            return;
        }
        if( pastDeadline() )
        {
            giveUp();
            abandoned->unclaimAll( keys );
            abandoned->remove( job.path );
            return;
        }
        mlvObject_t *obj = opener ? opener( job.path, job.openMode, &err, msg ) : nullptr;
        msg[sizeof( msg ) - 1] = 0;
        std::shared_ptr<const Prefetch> prefetch;
        if( obj && !err && job.hasReceipt && running() && !pastDeadline() )
        {
            try
            {
                prefetch = prefetchRawLevels( job.receipt, job.policy, obj,
                                              readerFactory ? readerFactory( obj ) : rawlevels::defaultReader( obj ),
                                              [&running, &pastDeadline]() { return !running() || pastDeadline(); }, clock );
            }
            catch( ... )
            {
                prefetch.reset();   // no recording: the GUI resolve reads live, as today
            }
        }
        shared->object = obj;
        shared->err = err;
        // r17 (A9 sibling): the object is held here, so a failed message copy never escapes (the message is dropped)
        try
        {
            shared->errMsg = QString::fromLocal8Bit( msg );
        }
        catch( ... )
        {
            shared->errMsg.clear();
        }
        shared->prefetch = prefetch;
        // r3 (A2): published only before the deadline. The clock is read here, immediately before the exchange; a result
        // that is ready at or after the deadline is never adopted, however late the waiter runs its timer.
        if( !pastDeadline() )
        {
            int expected = kRunning;
            if( shared->state.compare_exchange_strong( expected, kPublished, std::memory_order_acq_rel ) )
            {
                stampPublished( shared, clock );   // r6 (A3): the waiter adopts only a stamp before the deadline
                abandoned->unclaimAll( keys );   // the loader has returned: the object is the waiter's, its sidecar written
                postWake( shared, receiver );
                return;
            }
        }
        // Abandoned (by the waiter, or by this worker past its deadline): nobody reads this result, so it is freed here,
        // on this thread, exactly once.
        shared->object = nullptr;
        shared->prefetch.reset();
        prefetch.reset();
        giveUp();
        if( obj && shared->freer ) shared->freer( obj );
        abandoned->unclaimAll( keys );
        abandoned->remove( job.path );   // after the free: a retry of this file starts only once nothing holds it
    }

    Opener m_opener;
    Freer m_freer;
    ReaderFactory m_readerFactory;
    MonoClock m_clock;
    SidecarKeyFn m_sidecarKey;
    SidecarKeyFn m_indexKey;
    IndexIdentityFn m_indexIdentity;   // r16 (P8-A2)
    steady_poll::NowFn m_stampNow = steady_poll::steadyNow;        // r11 (A2)
    steady_poll::SleepFn m_stampSleep = steady_poll::relativeSleep;  // r11 (A2)
    std::shared_ptr<Abandoned> m_abandoned;
    int m_maxAbandoned = kMaxAbandonedRunning;
    bool m_inFlight = false;
};

} // namespace clipload

#endif // CLIPLOADWORKER_H
