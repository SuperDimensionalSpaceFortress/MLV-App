#include "BatchWorkerPool.h"
#include "AppToggleSettings.h"

#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonParseError>
#include <QThread>
#include <QTimer>
#include <QUuid>

#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <cstddef>
#include <vector>
#ifndef PROC_THREAD_ATTRIBUTE_JOB_LIST
#define PROC_THREAD_ATTRIBUTE_JOB_LIST 0x0002000D /* ProcThreadAttributeValue( 13, FALSE, TRUE, FALSE ), Windows 10 */
#endif
#else
#include <cerrno>
#include <signal.h>
#include <sys/types.h>
#include <unistd.h>
#ifdef Q_OS_LINUX
#include <sys/prctl.h>
#endif
#endif

#if defined(Q_OS_LINUX) && QT_VERSION < QT_VERSION_CHECK(6, 0, 0)
namespace {

/* r15 (adversary c169d8ed A1): Qt 5 (a documented kit) has no QProcess::setChildProcessModifier. Its hook is the virtual
 * setupChildProcess, which runs in the child between fork and exec exactly as the Qt 6 modifier below does. */
class DeathSignalProcess : public QProcess
{
public:
    DeathSignalProcess( pid_t parentPid, QObject *parent ) : QProcess( parent ), m_parentPid( parentPid ) {}

protected:
    void setupChildProcess() override
    {
        if( ::prctl( PR_SET_PDEATHSIG, SIGKILL ) != 0 || ::getppid() != m_parentPid ) ::_exit( 127 );
    }

private:
    pid_t m_parentPid;
};

} // namespace
#endif

#ifdef Q_OS_WIN
namespace {

/* r5 A2 (adversary 09c50a6c A2): a job object that kills every process in it when its last handle closes. This
 * process holds the only handle (it is not inheritable), so the handle closes when this process ends in any way,
 * a crash or a TerminateProcess included, and Windows then kills every batch child (and anything a child started).
 * r6 (adversary b5b3d699 A3): one per child, so stopping a job ends that job's whole tree and no other's. */
HANDLE createKillOnCloseJob()
{
    HANDLE job = CreateJobObjectW( nullptr, nullptr );
    if( !job ) return nullptr;
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION info;
    ZeroMemory( &info, sizeof( info ) );
    info.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if( !SetInformationJobObject( job, JobObjectExtendedLimitInformation, &info, sizeof( info ) ) )
    {
        CloseHandle( job );
        return nullptr;
    }
    return job;
}

/* r11 (adversary f6ae05a8 A2): keepMember's close, handed over as a function pointer (no std::function allocates) */
void closeWinHandle( void *h )
{
    CloseHandle( static_cast<HANDLE>( h ) );
}

} // namespace
#endif

namespace {

/* r10 (adversary cb701453 A1 siblings): a census or a wait with no deadline. Handed over as a function pointer, so the
 * std::function it becomes never throws ([func.wrap.func.con]) into a kill, a settle or a shutdown. */
bool neverSpent()
{
    return false;
}

void sleepForMs( int ms )
{
    QThread::msleep( static_cast<unsigned long>( ms ) );
}

} // namespace

BatchWorkerPool::BatchWorkerPool( QObject *parent )
    : QObject( parent )
    , m_program( QCoreApplication::applicationFilePath() )
    , m_workerLockName( QStringLiteral("workers-%1.lock").arg( QUuid::createUuid().toString( QUuid::WithoutBraces ) ) )
{
}

BatchWorkerPool::~BatchWorkerPool()
{
    /* The window is closing: no child may outlive it holding a half-written frame. r6 (adversary b5b3d699 A3): nor may
     * its encoder, so the wait is for the whole tree. */
    stopAndWaitAll( 3000 );
}

bool BatchWorkerPool::stopAndWaitAll( int timeoutMs )
{
    bool allExited = true;
    const int waitMs = timeoutMs < 100 ? 100 : timeoutMs;
    for( auto it = m_children.begin(); it != m_children.end(); ++it )
    {
        Child &child = it.value();
        QProcess *process = child.process;
        if( !process ) continue;
        process->disconnect( this );
        /* CI-FLAKE-BATCH-WORKER-POOL-STOP-ENCODER-WAIT-1: one waitMs per child, for its process and its tree together */
        QElapsedTimer clock;
        clock.start();
        const auto elapsedMs = [&clock]() { return ( clock.nsecsElapsed() + 999999 ) / 1000000; }; /* whole ms, rounded up */
        /* r7 (adversary 1159b71c A1): the kill census is inside the same waitMs; one cut short is a lost census */
        const auto killSpent = [&]() { return treeWaitBudgetMs( waitMs, elapsedMs() ) <= 0; };
#ifdef Q_OS_WIN
        /* r21 (sol key r20): waited for on a handle of its own, never through QProcess. Once a process has ended, Qt's
         * waitForFinished drains its output pipes and waits for their callbacks with no time limit (Qt 6.10.2,
         * qwindowspipereader.cpp waitForNotification). QProcess holds the process open while it is not NotRunning, so the
         * pid still names this child here. */
        HANDLE ended = process->state() == QProcess::NotRunning
                     ? nullptr : OpenProcess( SYNCHRONIZE, FALSE, static_cast<DWORD>( process->processId() ) );
#endif
        /* r10 (adversary cb701453 A1 siblings): every callable reaches its std::function by reference (std::cref) or as a
         * function pointer, so none of these conversions allocates or throws into the shutdown */
        killTree( child, std::cref( killSpent ) );
        process->kill();
        /* r12 (adversary a3864a6e A1): the process wait in slices of at most waitSliceMs, each sampled right before it */
#ifdef Q_OS_WIN
        const auto waitFor = [ended]( int ms ) { return WaitForSingleObject( ended, static_cast<DWORD>( ms ) ) == WAIT_OBJECT_0; };
        const bool canWait = ended != nullptr; /* else only the confirmed tree can prove its end (childEnded) */
#else
        const auto waitFor = [process]( int ms ) {
            return process->waitForFinished( ms ) || process->state() == QProcess::NotRunning;
        };
        const bool canWait = true;
#endif
        const bool procFinished = process->state() == QProcess::NotRunning
                               || ( canWait && waitProcess( waitMs, std::cref( elapsedMs ), std::cref( waitFor ) ) );
        /* Gone means the job counts no active process and every census handle is signaled (BatchManager cleans scratch
         * folders after this returns), inside what is left of the same waitMs. */
        const auto probe = [&child]( const std::function<bool()> &spent ) {
            return lookAgain( child.census, treeAlive( child ), [&]() { trackMembers( child, spent ); }, child.members, spent );
        };
        const bool treeConfirmed = waitForTree( waitMs, std::cref( elapsedMs ), std::cref( probe ), &sleepForMs );
        /* r24: before closeTree. QProcess kept the pid this child's while each census took its handles (r21 above) */
        if( !childEnded( procFinished, treeConfirmed, child.memberPids, static_cast<quint32>( child.pid ) ) ) allExited = false;
        closeTree( child );
#ifdef Q_OS_WIN
        if( ended ) CloseHandle( ended );
#endif
        if( process->state() != QProcess::NotRunning )
        {
            /* ~QProcess() calls kill() and waitForFinished(), which would hold the shutdown past its wait on a wedged
             * child, and on Windows also on one that has ended (r21: the pipe callbacks above; Qt has not seen the end
             * yet, so this is every child waited for there). Detach it: it deletes itself once an event loop sees it
             * finish; when the app is exiting and no loop runs again, it goes with this process. */
            process->setParent( nullptr );
            connect( process, QOverload<int, QProcess::ExitStatus>::of( &QProcess::finished ),
                     process, &QObject::deleteLater );
            continue;
        }
        delete process;
    }
    m_children.clear();
    return allExited;
}

void BatchWorkerPool::killTree( Child &child, const std::function<bool()> &spent )
{
#ifdef Q_OS_WIN
    /* CI-FLAKE-BATCH-WORKER-POOL-STOP-ENCODER-WAIT-1: a handle to every listed process of the tree is taken while each
     * still runs, so the slot can wait for each to be signaled (treeSettled). r7 (adversary 1159b71c A2): a kill census
     * that did not end whole may have left a member out, so the tree is never confirmed gone (treeGone). The kill
     * itself is never skipped. r8 (adversary f75cc0e5 A2): only a kill census before any whole one can lose the tree. */
    const bool whole = trackMembers( child, spent );
    child.census.lost = killCensusLatch( child.census.lost, child.killCensusWhole, whole );
    if( whole ) child.killCensusWhole = true;
    /* 0xf291 is the exit code QProcess::kill uses, which QProcess reports as a crash exit */
    if( child.job ) TerminateJobObject( static_cast<HANDLE>( child.job ), 0xf291 );
#else
    Q_UNUSED( spent );
    /* The child leads its own group (main.cpp exitWithBatchParent). Before it does, it has started nothing. */
    if( child.pid > 1 ) ::kill( -child.pid, SIGKILL );
#endif
}

bool BatchWorkerPool::treeAlive( const Child &child )
{
#ifdef Q_OS_WIN
    if( !child.job ) return false;
    JOBOBJECT_BASIC_ACCOUNTING_INFORMATION info;
    ZeroMemory( &info, sizeof( info ) );
    if( !QueryInformationJobObject( static_cast<HANDLE>( child.job ), JobObjectBasicAccountingInformation,
                                    &info, sizeof( info ), nullptr ) )
        return true; /* fail closed: cannot confirm process tree exited */
    return info.ActiveProcesses > 0;
#else
    if( child.pid <= 1 ) return false;
    if( ::kill( -child.pid, 0 ) == 0 ) return true;
    /* Only ESRCH confirms the process group is gone; EPERM or other errors fail closed as still alive. */
    return errno != ESRCH;
#endif
}

bool BatchWorkerPool::takeCensus( const std::function<CensusRead( quint32 capacity, QVector<quint32> &pids, quint32 &assigned )> &read,
                                  const std::function<bool( quint32 pid )> &hold, const std::function<bool()> &spent,
                                  QVector<quint32> &owed )
{
    /* r7 (adversary 1159b71c A1): no read and no hold starts once the wait is spent; a census cut short is not whole.
     * A2: only a read that ends Whole lists the job whole; a Short read's pids are held first, then the job is asked
     * again with room for twice what it said it holds (never more than censusMaxCapacity). r8 (adversary 5b052375 A2,
     * 5e4e1ad5 A3): a Failed or throwing read, or a Whole one that leaves a pid owed, is asked again too; every attempt
     * counts against censusReads. r8 (adversary 5e4e1ad5 A1/A2): every owed pid is checked again on every attempt,
     * listed or not, and leaves owed only once decided; nothing listed is ever dropped undecided. r9 (adversary 9ca82620
     * A1): also on an attempt whose read failed or threw. A3: every pid of an attempt is owed before its first hold, and
     * nothing is recorded once the wait is spent: a read that ends after it only hands its pids to owed, and a hold cut
     * short or ending after it leaves owed as it was before the holds. A2: what this bookkeeping throws is the caller's
     * (censusOrLost): it may have dropped a listed pid. r10 (adversary cb701453 A1): only a hand-over to owed that throws
     * can; every other allocation after the read has room set up before it, and a throw there is a read asked again. */
    quint32 capacity = censusFirstCapacity;
    bool listed = false;
    for( int attempt = 0; attempt < censusReads; ++attempt )
    {
        if( spent() ) return false;
        QVector<quint32> pids; /* r10 (adversary cb701453 A1): new each attempt, so never a clear (which can allocate) */
        QVector<quint32> check;
        QVector<quint32> undecided;
        quint32 assigned = 0;
        CensusRead answer = CensusRead::Failed;
        bool room = true;
        try
        {
            pids.reserve( static_cast<int>( capacity ) ); /* r9 (adversary 58774617 A3): collecting a list never allocates */
            /* r10 (adversary cb701453 A1): nor does anything recorded after the read: a late read's hand-over to owed, the
             * union and the undecided each have room for every pid the attempt may hold (the owed and what it lists).
             * r10 (adversary 8077d1a0 A1): spent() is asked before each of these steps, so none starts once the wait is
             * spent. Advisory 8077d1a0 A4: owed is made the census's own list first (a shared list whose room is reserved
             * would stay shared through reserve, and its hand-over would allocate). */
            const auto most = owed.size() + static_cast<int>( capacity );
            if( spent() ) return false;
            owed.detach();
            if( spent() ) return false; /* r11 (adversary f6ae05a8 A2 sibling): no reserve after a detach that took the wait */
            /* r13 (adversary ba7e2e4d A1): owed holds each pid once before the read, since a late hand-over appends with no
             * lookup; a dedup cut short ends the census with every pid still owed (most, taken before it, is room enough) */
            if( !dedupOwed( owed, spent ) || spent() ) return false;
            owed.reserve( most );
            if( spent() ) return false;
            check.reserve( most );
            if( spent() ) return false;
            undecided.reserve( most );
        }
        catch( ... )
        {
            room = false; /* out of memory once: a failed read, asked again; nothing has been read */
        }
        if( spent() ) return false; /* r9 (adversary 58774617 A3): no read after a setup that took the wait */
        try
        {
            if( room ) answer = read( capacity, pids, assigned );
        }
        catch( ... )
        {
            answer = CensusRead::Failed; /* r8 (adversary 5e4e1ad5 A3): out of memory once: ask again */
        }
        /* r9 (9ca82620 A1): lists nothing; the owed are still checked. r10: an assignment, never a clear (no allocation) */
        if( answer == CensusRead::Failed ) pids = QVector<quint32>();
        if( spent() )
        {
            handOver( owed, pids ); /* r9 (adversary 9ca82620 A3): a read that ended after the wait: its pids are owed, nothing more */
            return false;
        }
        /* r10 (adversary 8077d1a0 A2): the census is whole only when its last read that listed the job did so whole; a
         * Short read after a Whole one proves that list is no longer whole (a Failed read lists nothing, so says nothing) */
        if( answer == CensusRead::Whole ) listed = true;
        else if( answer == CensusRead::Short ) listed = false;
        /* r9 (adversary e59820bd A3): the union (the owed, then what was listed, without repeats) asks spent() before each
         * pid and once after the last; a deadline it meets ends the census as a late read does. r11 (adversary 6a4baf9a
         * A1 sibling): also between each lookup that finds a new pid and its append */
        const QVector<quint32> &owedBefore = owed;
        const QVector<quint32> &listedNow = pids;
        const int toUnite = owedBefore.size() + listedNow.size();
        try
        {
            for( int i = 0;; ++i )
            {
                if( spent() )
                {
                    handOver( owed, pids ); /* r12 (adversary ab7a74ac A2): repeats go at the next census */
                    return false;
                }
                if( i == toUnite ) break;
                const quint32 pid = i < owedBefore.size() ? owedBefore.at( i ) : listedNow.at( i - owedBefore.size() );
                if( check.contains( pid ) ) continue;
                if( spent() ) /* r11 (adversary 6a4baf9a A1 sibling): no append after a lookup that took the wait */
                {
                    handOver( owed, pids ); /* r12 (adversary ab7a74ac A2): repeats go at the next census */
                    return false;
                }
                check.append( pid );
            }
        }
        catch( ... )
        {
            /* r10 (adversary cb701453 A1): out of memory in the union (its setup failed, so it had no room): owed is still
             * what it was, so the read's pids are handed to it and the job is asked again; only a hand-over that throws
             * as well may drop a listed pid (censusOrLost) */
            handOver( owed, pids ); /* r12 (adversary ab7a74ac A2): repeats go at the next census */
            continue;
        }
        owed = check; /* r9 (adversary 9ca82620 A3): all owed before the first hold, so a check cut short records nothing */
        const QVector<quint32> &toCheck = check; /* shared with owed: read only, never detached */
        bool recorded = true;
        for( quint32 pid : toCheck )
        {
            if( spent() ) return false; /* cut short: every pid of the attempt stays owed, never dropped */
            bool decided = false;
            try
            {
                decided = hold( pid );
            }
            catch( ... )
            {
                decided = false; /* r8 (adversary 5e4e1ad5 A3): a check that threw leaves its pid owed */
            }
            if( spent() ) return false; /* r9 (adversary 9ca82620 A3): a check that ended after the wait records nothing */
            if( decided ) continue;
            try
            {
                undecided.append( pid ); /* r7 (2354944c A2/A3): undecided */
            }
            catch( ... )
            {
                recorded = false; /* r10 (adversary cb701453 A1): every pid of the attempt is still owed (owed = check) */
                break;
            }
        }
        if( !recorded ) continue; /* r10 (adversary cb701453 A1): nothing dropped, nothing published: asked again */
        if( spent() ) return false; /* r9 (adversary e59820bd A3): nothing is published once the wait is spent */
        owed = undecided;
        if( answer == CensusRead::Whole && owed.isEmpty() ) break;
        if( answer != CensusRead::Short ) continue; /* Failed, or Whole leaving a pid owed: asked again, same capacity */
        const quint64 next = 2ull * qMax( assigned, capacity );
        capacity = next > quint64( censusMaxCapacity ) ? quint32( censusMaxCapacity ) : quint32( next );
    }
    return listed && !spent(); /* r8 (advisory 5b052375 A3): a census that ended after the wait is not whole */
}

bool BatchWorkerPool::trackMembers( Child &child, const std::function<bool()> &spent )
{
#ifdef Q_OS_WIN
    /* The job's census (nested jobs included), through takeCensus. Each pid not yet held is opened and kept only when
     * IsProcessInJob confirms it is still this job's (residual r2 in the header). Holding the handle keeps the pid from
     * being reused. Nothing here throws into a kill or a shutdown; what is held stays held. Returns whether the census
     * ended whole (r7, adversary 1159b71c A2). */
    if( !child.job ) return true;
    HANDLE job = static_cast<HANDLE>( child.job );
    const auto query = [job, &spent]( quint32 capacity, CensusState &tree, unsigned long &error, quint32 &assigned ) {
        /* r15: into the tree's own list (CensusState), after the list's header, which fills whole elements */
        const size_t header = offsetof( JOBOBJECT_BASIC_PROCESS_ID_LIST, ProcessIdList );
        static_assert( sizeof( ULONG_PTR ) == sizeof( quintptr )
                       && offsetof( JOBOBJECT_BASIC_PROCESS_ID_LIST, ProcessIdList ) % sizeof( quintptr ) == 0,
                       "a job's pid list is read in place as quintptr" );
        const int first = static_cast<int>( header / sizeof( quintptr ) );
        tree.listed = QVector<quintptr>( first + static_cast<int>( capacity ) );
        if( spent() ) return false; /* r7 (adversary 2354944c A2): no query after a buffer that took the wait */
        auto list = reinterpret_cast<JOBOBJECT_BASIC_PROCESS_ID_LIST *>( tree.listed.data() );
        const bool whole = QueryInformationJobObject( job, JobObjectBasicProcessIdList, list,
                                                      static_cast<DWORD>( header + capacity * sizeof( ULONG_PTR ) ), nullptr ) != FALSE;
        error = whole ? 0 : GetLastError();
        if( !whole && error != ERROR_MORE_DATA ) return false; /* it listed nothing */
        assigned = list->NumberOfAssignedProcesses;
        tree.nextUnread = first;
        tree.unreadEnd = first + static_cast<int>( qMin<quint32>( list->NumberOfProcessIdsInList, capacity ) );
        return whole;
    };
    const auto hold = [&child, job, &spent]( quint32 pid ) {
        return holdPid(
            pid, [&child]( quint32 p ) { return child.memberPids.contains( p ); },
            []( quint32 p, unsigned long &error ) -> void * {
                HANDLE h = OpenProcess( SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, p );
                error = h ? 0 : GetLastError();
                return h;
            },
            [job]( void *h, bool &inJob ) {
                BOOL in = FALSE;
                const bool read = IsProcessInJob( static_cast<HANDLE>( h ), job, &in ) != FALSE;
                inJob = in != FALSE;
                return read;
            },
            []( void *h ) { CloseHandle( static_cast<HANDLE>( h ) ); },
            [&child, &spent]( void *h, quint32 p ) {
                /* r11 (adversary f6ae05a8 A2): through keepMember; a function pointer, so no std::function allocates */
                keepMember( child.members, child.memberPids, h, p, &closeWinHandle, spent );
            },
            spent );
    };
    return runCensus( child.census, query, hold, spent );
#else
    Q_UNUSED( child );
    Q_UNUSED( spent );
    return true;
#endif
}

BatchWorkerPool::PidCheck BatchWorkerPool::pidCheck( bool opened, unsigned long openError, bool membershipRead, bool inJob )
{
    /* r7 (adversary 2354944c A3): only a freed process object (ERROR_INVALID_PARAMETER) proves a pid gone, and only a
     * read membership that says "not this job" names another process (residual r2); everything else is undecided */
    if( !opened ) return openError == 87 /* ERROR_INVALID_PARAMETER */ ? PidCheck::Gone : PidCheck::Undecided;
    if( !membershipRead ) return PidCheck::Undecided;
    return inJob ? PidCheck::Held : PidCheck::Other;
}

bool BatchWorkerPool::holdPid( quint32 pid, const std::function<bool( quint32 pid )> &isHeld,
                               const std::function<void*( quint32 pid, unsigned long &error )> &open,
                               const std::function<bool( void *handle, bool &inJob )> &membership,
                               const std::function<void( void *handle )> &close,
                               const std::function<void( void *handle, quint32 pid )> &keep,
                               const std::function<bool()> &spent )
{
    if( isHeld( pid ) ) return true;
    if( spent() ) return false; /* r9 (adversary e59820bd A4): no OpenProcess after a lookup that took the wait */
    unsigned long openError = 0;
    void *h = open( pid, openError );
    /* r7 (adversary 2354944c A2): no membership check once the wait is spent. r11 (advisory f6ae05a8 A3): an open that
     * ended after it decides nothing, failed (a late ERROR_INVALID_PARAMETER) or not. r17: its handle is only closed */
    if( spent() )
    {
        if( h ) close( h );
        return false;
    }
    bool inJob = false;
    bool membershipRead = false;
    try
    {
        membershipRead = h && membership( h, inJob );
    }
    catch( ... )
    {
        close( h ); /* r9 (advisory 58774617 A4): an opened handle is never leaked */
        throw;
    }
    if( h && spent() ) /* r9 (adversary e59820bd A2): a membership read that ended after the wait keeps nothing */
    {
        close( h );
        return false;
    }
    const PidCheck check = pidCheck( h != nullptr, h ? 0 : openError, membershipRead, inJob );
    if( check != PidCheck::Held )
    {
        if( h ) close( h );
        return check != PidCheck::Undecided; /* Gone, or residual r2 (Other); Undecided: owed (takeCensus) */
    }
    keep( h, pid );
    /* r9 (adversary 58774617 A2): a keep that ended after the wait does not count as decided (the pid stays owed); what it
     * kept is a live member's handle, which never eases a release (treeSettled waits for it) and closeTree closes */
    return !spent();
}

void BatchWorkerPool::keepMember( QVector<void*> &members, QVector<quint32> &memberPids, void *handle, quint32 pid,
                                  const std::function<void( void *handle )> &close, const std::function<bool()> &spent )
{
    /* r11 (adversary f6ae05a8 A2): spent() is asked before each append, so none starts once the wait is spent. A handle
     * not kept is closed, and its pid stays owed (holdPid answers !spent()), never a handle held without its pid. */
    if( spent() )
    {
        close( handle );
        return;
    }
    try
    {
        members.append( handle );
    }
    catch( ... )
    {
        close( handle );
        throw;
    }
    if( spent() ) /* the handle's append ended after the wait: the pid's append does not start */
    {
        members.removeLast();
        close( handle );
        return;
    }
    try
    {
        memberPids.append( pid );
    }
    catch( ... )
    {
        /* r9 (advisory 5b052375 A4): no handle is held without its pid, so a later census holds no duplicate */
        members.removeLast();
        close( handle );
        throw;
    }
}

bool BatchWorkerPool::killCensusLatch( bool censusLost, bool earlierWhole, bool thisWhole )
{
    /* r8 (adversary f75cc0e5 A2): a kill census after a whole one adds nothing the whole one missed (residual r1) */
    return censusLost || ( !thisWhole && !earlierWhole );
}

bool BatchWorkerPool::treeGone( bool censusLost, bool censusOpen, bool jobHasActiveProcesses, const QVector<void*> &memberHandles,
                                const std::function<bool()> &spent )
{
    /* r7 (adversary 1159b71c A2): a lost census; r8 (adversary 5e4e1ad5 A1/A2): a listed pid not yet decided; r15: a last
     * census that was incomplete */
    return !censusLost && !censusOpen && treeSettled( jobHasActiveProcesses, memberHandles, spent );
}

bool BatchWorkerPool::membersSignaled( int count, const std::function<bool( int i )> &signaled,
                                       const std::function<bool()> &spent )
{
    /* r8 (adversary f75cc0e5 A3): spent() is asked before every wait, so none starts once the shared wait is spent */
    for( int i = 0; i < count; ++i )
        if( spent() || !signaled( i ) ) return false; /* fail closed */
    return !spent(); /* r8 (advisory 5e4e1ad5 A5): nothing is confirmed once the wait is spent */
}

bool BatchWorkerPool::treeSettled( bool jobHasActiveProcesses, const QVector<void*> &memberHandles,
                                   const std::function<bool()> &spent )
{
#ifdef Q_OS_WIN
    if( jobHasActiveProcesses ) return false;
    return membersSignaled( memberHandles.size(),
                            [&memberHandles]( int i ) {
                                return WaitForSingleObject( static_cast<HANDLE>( memberHandles[i] ), 0 ) == WAIT_OBJECT_0;
                            },
                            spent );
#else
    Q_UNUSED( memberHandles );
    /* r12 (adversary ab7a74ac A3 sibling): an answer given once the wait is spent settles nothing, here as on Windows */
    return !jobHasActiveProcesses && !spent();
#endif
}

int BatchWorkerPool::treeWaitBudgetMs( int waitMs, qint64 elapsedMs )
{
    if( elapsedMs <= 0 ) return waitMs;
    return elapsedMs >= waitMs ? 0 : static_cast<int>( waitMs - elapsedMs );
}

bool BatchWorkerPool::waitForTree( int waitMs, const std::function<qint64()> &elapsedMs,
                                   const std::function<bool( const std::function<bool()> &spent )> &probe,
                                   const std::function<void( int )> &sleepMs )
{
    const auto spentNow = [&]() { return treeWaitBudgetMs( waitMs, elapsedMs() ) <= 0; };
    const std::function<bool()> spent = std::cref( spentNow ); /* r10 (cb701453 A1 sibling): never allocates */
    for( ;; )
    {
        if( spent() ) return false; /* no probe starts once the wait is spent */
        const bool gone = probe( spent );
        const int left = treeWaitBudgetMs( waitMs, elapsedMs() );
        if( left <= 0 ) return false; /* a probe that ended after the wait does not count */
        if( gone ) return true;
        sleepMs( qMin( int( waitSliceMs ), left ) ); /* r12 (adversary a3864a6e A1 sibling): one slice, sampled right before */
    }
}

bool BatchWorkerPool::waitProcess( int waitMs, const std::function<qint64()> &elapsedMs, const std::function<bool( int ms )> &waitFor )
{
    /* r12 (adversary a3864a6e A1): never the whole budget in one call, so a call its thread starts late (descheduled
     * after the sample) asks for at most waitSliceMs from when the thread resumed */
    for( ;; )
    {
        const int left = treeWaitBudgetMs( waitMs, elapsedMs() );
        if( left <= 0 ) return false;
        if( waitFor( qMin( int( waitSliceMs ), left ) ) ) return true;
    }
}

bool BatchWorkerPool::childEnded( bool waitSawEnd, bool treeConfirmed, const QVector<quint32> &heldPids, quint32 workerPid )
{
    return treeConfirmed && ( waitSawEnd || heldPids.contains( workerPid ) );
}

bool BatchWorkerPool::settleTickSpent( qint64 tickElapsedMs )
{
    return tickElapsedMs >= settleTickMs; /* r12 (adversary a3864a6e A2) */
}

BatchWorkerPool::CensusRead BatchWorkerPool::listedPids( bool queried, unsigned long error, quint32 count, const quintptr *ids,
                                                         quint32 assignedNow, quint32 capacity, QVector<quint32> &pids,
                                                         quint32 &assigned, const std::function<bool()> &spent )
{
    if( !queried && error != 234 /* ERROR_MORE_DATA */ ) return CensusRead::Failed;
    /* r12 (adversary ab7a74ac A1): spent() before each append and once before the first, so a query that ended after the
     * wait collects nothing, and no append starts once the wait is spent. r12 (adversary b321b1b4 A2): what it collected
     * before is never dropped: that list answers Short (not whole), and takeCensus hands its pids to owed; only a list
     * cut before its first append answers Failed (it holds nothing to drop) */
    for( quint32 i = 0;; ++i )
    {
        if( spent() ) return i == 0 ? CensusRead::Failed : CensusRead::Short;
        if( i == count || i == capacity ) break;
        pids.append( static_cast<quint32>( ids[i] ) );
    }
    assigned = assignedNow;
    return queried ? CensusRead::Whole : CensusRead::Short;
}

BatchWorkerPool::CensusRead BatchWorkerPool::readList( CensusState &tree, const CensusQuery &query, quint32 capacity,
                                                       QVector<quint32> &pids, quint32 &assigned, const std::function<bool()> &spent )
{
    bool whole = false;
    unsigned long error = 234; /* ERROR_MORE_DATA: the rest of an earlier list is never the job's whole list */
    quint32 assignedNow = static_cast<quint32>( tree.unreadEnd - tree.nextUnread );
    if( assignedNow == 0 )
    {
        error = 0; /* nothing listed, until the query says otherwise */
        tree.nextUnread = tree.unreadEnd = 0;
        whole = query( capacity, tree, error, assignedNow );
    }
    const CensusRead answer = listedPids( whole, error, static_cast<quint32>( tree.unreadEnd - tree.nextUnread ),
                                          tree.listed.constData() + tree.nextUnread, assignedNow, capacity, pids, assigned, spent );
    tree.nextUnread += static_cast<int>( pids.size() ); /* each attempt's pids start empty (takeCensus) */
    return answer;
}

void BatchWorkerPool::handOver( QVector<quint32> &owed, const QVector<quint32> &pids )
{
    /* r13 (adversary ba7e2e4d A1): the list as it is, with no lookup, so nothing searches owed once the wait is spent. A pid
     * it repeats is left to the next census's setup (dedupOwed, before its read), so owed still cannot grow across censuses
     * cut short at the same step (r12, adversary ab7a74ac A2): it holds at most its distinct pids plus one list. */
    for( quint32 pid : pids ) owed.append( pid );
}

bool BatchWorkerPool::dedupOwed( QVector<quint32> &owed, const std::function<bool()> &spent )
{
    /* r13 (adversary ba7e2e4d A1): owed compacted in place to each pid once, in first-seen order. spent() is asked before
     * each pid's lookup and between a lookup that finds a new pid and its write, so no step starts once the wait is spent.
     * Every pid not yet compacted is still at or past the read index, so a cut leaves owed as long as it was and holding
     * every pid it held. owed is the census's own list (takeCensus detached it), so nothing here allocates. */
    const qsizetype n = owed.size();
    if( n == 0 ) return true;
    quint32 *const ids = owed.data();
    qsizetype w = 0;
    for( qsizetype r = 0; r < n; ++r )
    {
        if( spent() ) return false;
        const quint32 pid = ids[r];
        bool seen = false;
        for( qsizetype k = 0; k < w && !seen; ++k ) seen = ids[k] == pid;
        if( seen ) continue;
        if( spent() ) return false; /* no write after a lookup that took the wait */
        ids[w++] = pid;
    }
    if( w == n ) return true;
    if( spent() ) return false; /* nothing is recorded once the wait is spent: owed keeps every pid, as long as it was */
    owed.resize( w ); /* a shrink of the census's own list: no allocation */
    return true;
}

void BatchWorkerPool::closeTree( Child &child )
{
#ifdef Q_OS_WIN
    for( void *h : child.members ) CloseHandle( static_cast<HANDLE>( h ) );
    if( child.job ) CloseHandle( static_cast<HANDLE>( child.job ) ); /* kill-on-close: anything left dies here */
#endif
    child.members.clear();
    child.memberPids.clear();
    child.census = CensusState();
    child.killCensusWhole = false;
    child.job = nullptr;
    child.pid = 0;
}

int BatchWorkerPool::runningGpuCount() const
{
    int n = 0;
    for( auto it = m_children.constBegin(); it != m_children.constEnd(); ++it )
        if( it.value().gpuExport ) ++n;
    return n;
}

bool BatchWorkerPool::isRunningGpu( const QString &jobId ) const
{
    const auto it = m_children.constFind( jobId );
    return it != m_children.constEnd() && it.value().gpuExport;
}

QStringList BatchWorkerPool::childArguments( const QString &jobFile )
{
    return QStringList() << QStringLiteral("--batch") << QStringLiteral("--job") << jobFile
                         << QStringLiteral("--progress-json");
}

QProcessEnvironment BatchWorkerPool::childEnvironment( const QProcessEnvironment &base, bool gpuExport,
                                                       const QString &appPath,
                                                       const QString &pinnedReconDllPath,
                                                       const QString &pinnedGpuUuid,
                                                       const QString &pinnedReconDllSha256 )
{
    QProcessEnvironment env = base;
    app_toggle_settings::stripGuiManagedEnvVars( env );
    env.remove( QStringLiteral("MLVAPP_GPU_EXPORT") );
    env.remove( QStringLiteral("MLVAPP_GPU_EXPORT_TRUSTED") );
    env.remove( QStringLiteral("MLVAPP_GPU_EXPORT_EXPECTED_DLL_SHA256") );
    if( gpuExport )
    {
        env.insert( QStringLiteral("MLVAPP_GPU_EXPORT"), QStringLiteral("1") );
        env.insert( QStringLiteral("MLVAPP_GPU_EXPORT_TRUSTED"), QStringLiteral("1") );
        if( !pinnedGpuUuid.isEmpty() )
            env.insert( QStringLiteral("CUDA_VISIBLE_DEVICES"), pinnedGpuUuid );
        if( !pinnedReconDllPath.isEmpty() )
        {
            const QFileInfo fi( pinnedReconDllPath );
            const QString canonical = fi.canonicalFilePath();
            const QString normalized = canonical.isEmpty() ? QDir::cleanPath( fi.absoluteFilePath() ) : canonical;
            env.insert( QStringLiteral("MLVAPP_GPU_EXPORT_DLL"), normalized );
            env.remove( QStringLiteral("MLVAPP_GPU_RECON_DLL") );
        }
        else if( !appPath.isEmpty() )
        {
            const QString appDir = QFileInfo( appPath ).absolutePath();
            for( const QString &key : { QStringLiteral("MLVAPP_GPU_EXPORT_DLL"), QStringLiteral("MLVAPP_GPU_RECON_DLL") } )
            {
                const QString raw = env.value( key ).trimmed();
                if( raw.isEmpty() ) continue;
                const QString resolved = QFileInfo( raw ).isRelative() ? QDir( appDir ).absoluteFilePath( raw ) : raw;
                const QFileInfo fi( resolved );
                const QString canonical = fi.canonicalFilePath();
                env.insert( key, canonical.isEmpty() ? QDir::cleanPath( fi.absoluteFilePath() ) : canonical );
            }
        }
        if( !pinnedReconDllSha256.isEmpty() )
            env.insert( QStringLiteral("MLVAPP_GPU_EXPORT_EXPECTED_DLL_SHA256"), pinnedReconDllSha256 );
    }
    return env;
}

bool BatchWorkerPool::start( const QString &jobId, const QString &jobFile, bool gpuExport,
                             const QString &pinnedReconDllPath, const QString &pinnedGpuUuid,
                             const QString &pinnedReconDllSha256, QString *error )
{
    if( m_children.contains( jobId ) )
    {
        if( error ) *error = QStringLiteral("job is already running");
        return false;
    }
    if( gpuExport && hasRunningGpuJob() )
    {
        if( error ) *error = QStringLiteral("a GPU export job is already running");
        return false;
    }
    if( !QFileInfo( jobFile ).isFile() )
    {
        if( error ) *error = QStringLiteral("job file is missing: %1").arg( jobFile );
        return false;
    }

#ifdef Q_OS_WIN
    /* r5 A2 (adversary 09c50a6c A2): the child is created inside the kill-on-close job (PROC_THREAD_ATTRIBUTE_JOB_LIST),
     * so there is no moment in which it runs outside it. If the job cannot be set up, the child is not started: a
     * child that could outlive an abruptly ended window could be started a second time on the same output by the
     * next window that takes the queue. */
    HANDLE job = createKillOnCloseJob();
    SIZE_T attributeBytes = 0;
    InitializeProcThreadAttributeList( nullptr, 1, 0, &attributeBytes );
    std::vector<char> attributeStorage( attributeBytes ? attributeBytes : 1 );
    auto attributes = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>( attributeStorage.data() );
    const bool listReady = job && attributeBytes > 0 && InitializeProcThreadAttributeList( attributes, 1, 0, &attributeBytes );
    const bool jobListed = listReady
        && UpdateProcThreadAttribute( attributes, 0, PROC_THREAD_ATTRIBUTE_JOB_LIST, &job, sizeof( job ), nullptr, nullptr );
    if( !jobListed )
    {
        const DWORD code = GetLastError();
        if( listReady ) DeleteProcThreadAttributeList( attributes );
        if( job ) CloseHandle( job );
        if( error ) *error = QStringLiteral("could not tie the export to this window (Windows job object, error %1); "
                                            "not started").arg( code );
        return false;
    }
    STARTUPINFOEXW startupEx;
    ZeroMemory( &startupEx, sizeof( startupEx ) );
#endif

#if defined(Q_OS_LINUX) && QT_VERSION < QT_VERSION_CHECK(6, 0, 0)
    QProcess *process = new DeathSignalProcess( ::getpid(), this );
#else
    QProcess *process = new QProcess( this );
#endif
    process->setProgram( m_program );
    process->setArguments( childArguments( jobFile ) );
    QProcessEnvironment environment = childEnvironment( QProcessEnvironment::systemEnvironment(), gpuExport,
                                                        m_program, pinnedReconDllPath, pinnedGpuUuid, pinnedReconDllSha256 );
#ifndef Q_OS_WIN
    /* r5 A3 (adversary f8b017a7 A3): no job object here, so the child watches this process itself (main.cpp
     * exitWithBatchParent) and exits once it is gone, on macOS as on Linux. */
    environment.insert( QStringLiteral("MLVAPP_BATCH_PARENT_PID"), QString::number( QCoreApplication::applicationPid() ) );
    /* r6 (adversary b5b3d699 A2): beside the job documents, so every window of this queue sees every window's lock */
    environment.insert( QStringLiteral("MLVAPP_BATCH_WORKER_LOCK"),
                        QFileInfo( jobFile ).absolutePath() + QLatin1Char('/') + m_workerLockName );
#endif
    process->setProcessEnvironment( environment );
    process->setProcessChannelMode( QProcess::SeparateChannels );
    process->setWorkingDirectory( QFileInfo( m_program ).absolutePath() );
#ifdef Q_OS_WIN
    /* MLV-LANE-CONSOLE-HIDDEN-1 doctrine: a spawned child never opens a window of its own. r5 A2: Qt's own startup info
     * (its pipe handles) is copied into an extended one that carries the job list. Both live until start() returns. */
    process->setCreateProcessArgumentsModifier( [&startupEx, attributes]( QProcess::CreateProcessArguments *args ) {
        args->flags |= 0x08000000; /* CREATE_NO_WINDOW */
        startupEx.StartupInfo = *args->startupInfo;
        startupEx.StartupInfo.cb = sizeof( STARTUPINFOEXW );
        startupEx.lpAttributeList = attributes;
        args->startupInfo = &startupEx.StartupInfo;
        args->flags |= EXTENDED_STARTUPINFO_PRESENT;
    } );
#elif defined(Q_OS_LINUX)
    /* r5 A2 sibling: on Linux the kernel kills the child when the thread that started it (the UI thread) ends.
     * A Qt 5 build does the same in DeathSignalProcess::setupChildProcess (r15, adversary c169d8ed A1). */
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
    const pid_t parentPid = ::getpid();
    process->setChildProcessModifier( [parentPid]() {
        /* r5 A3 sibling: a PDEATHSIG that did not take, or a window that ended before it did, ends the child here */
        if( ::prctl( PR_SET_PDEATHSIG, SIGKILL ) != 0 || ::getppid() != parentPid ) ::_exit( 127 );
    } );
#endif
#endif

    Child child;
    child.process = process;
    child.gpuExport = gpuExport;
#ifdef Q_OS_WIN
    child.job = job;
#endif
    m_children.insert( jobId, child );

    connect( process, &QProcess::readyReadStandardOutput, this, [this, jobId]() { drainStdout( jobId, false ); } );
    connect( process, &QProcess::readyReadStandardError, this, [this, jobId]() { drainStderr( jobId, false ); } );
    connect( process, QOverload<int, QProcess::ExitStatus>::of( &QProcess::finished ), this, /* Qt 5 overloads finished */
             [this, jobId]( int exitCode, QProcess::ExitStatus status ) { finish( jobId, exitCode, status ); } );
    /* fable key3 B3: on Windows QProcess emits FailedToStart from inside start(). Finishing the job there would
     * report it Failed before the caller marks it Running, and the caller would then overwrite Failed with
     * Running for a child that does not exist. A failure inside start() is returned to the caller instead; a
     * later (asynchronous) FailedToStart still finishes the job through the signal. */
    connect( process, &QProcess::errorOccurred, this, [this, jobId]( QProcess::ProcessError e ) {
        if( e != QProcess::FailedToStart ) return;
        if( m_startingJobId == jobId ) { m_startFailed = true; return; }
        finish( jobId, -1, QProcess::CrashExit );
    } );

    m_startingJobId = jobId;
    m_startFailed = false;
    process->start();
    m_startingJobId.clear();
#ifdef Q_OS_WIN
    /* r5 A2: CreateProcess has run; the modifier refers to locals of this call, so it must never run again */
    process->setCreateProcessArgumentsModifier( QProcess::CreateProcessArgumentModifier() );
    DeleteProcThreadAttributeList( attributes );
#endif
    if( m_startFailed )
    {
        m_startFailed = false;
        if( error ) *error = QStringLiteral("could not start %1: %2").arg( m_program, process->errorString() );
        Child failed = m_children.take( jobId );
        closeTree( failed );
        process->disconnect( this );
        process->deleteLater();
        return false;
    }
    /* r6 A3: kept here because QProcess forgets the pid when the child ends, while its group may still hold an encoder */
    auto started = m_children.find( jobId );
    if( started != m_children.end() ) started.value().pid = static_cast<int>( process->processId() );
    return true;
}

void BatchWorkerPool::stop( const QString &jobId )
{
    auto it = m_children.find( jobId );
    if( it == m_children.end() || !it.value().process ) return;
    if( it.value().exited ) return; /* r6 A3: it ended on its own and its tree is already being ended */
    it.value().stopping = true;
    /* A console child ignores WM_CLOSE on Windows; kill is the only stop that always lands. A CDNG job
     * resumes from the frames already on disk (--resume), so nothing finished is lost. r6 (adversary b5b3d699 A3): the
     * whole tree, so a rendered export's encoder stops with it. */
    killTree( it.value(), &neverSpent ); /* no deadline here: the slot is held until the tree is gone */
    it.value().process->kill();
}

void BatchWorkerPool::stopAll()
{
    const QStringList ids = m_children.keys();
    for( const QString &id : ids ) stop( id );
}

void BatchWorkerPool::drainStdout( const QString &jobId, bool flush )
{
    auto it = m_children.find( jobId );
    if( it == m_children.end() ) return;
    Child &child = it.value();
    child.stdoutBuffer += child.process->readAllStandardOutput();
    for( ;; )
    {
        int nl = child.stdoutBuffer.indexOf( '\n' );
        if( nl < 0 )
        {
            if( !flush || child.stdoutBuffer.trimmed().isEmpty() ) break;
            nl = child.stdoutBuffer.size();
        }
        const QByteArray line = child.stdoutBuffer.left( nl ).trimmed();
        child.stdoutBuffer.remove( 0, qMin( nl + 1, child.stdoutBuffer.size() ) );
        if( line.isEmpty() ) continue;
        QJsonParseError parseError;
        const QJsonDocument doc = QJsonDocument::fromJson( line, &parseError );
        if( doc.isObject() ) emit jobEvent( jobId, doc.object() );
        else emit jobLog( jobId, QString::fromUtf8( line ) );
        /* An emitted signal may have stopped the job; re-find before touching the buffer again. */
        it = m_children.find( jobId );
        if( it == m_children.end() ) return;
    }
}

void BatchWorkerPool::drainStderr( const QString &jobId, bool flush )
{
    auto it = m_children.find( jobId );
    if( it == m_children.end() ) return;
    Child &child = it.value();
    child.stderrBuffer += child.process->readAllStandardError();
    for( ;; )
    {
        int nl = child.stderrBuffer.indexOf( '\n' );
        if( nl < 0 )
        {
            if( !flush || child.stderrBuffer.trimmed().isEmpty() ) break;
            nl = child.stderrBuffer.size();
        }
        const QByteArray line = child.stderrBuffer.left( nl ).trimmed();
        child.stderrBuffer.remove( 0, qMin( nl + 1, child.stderrBuffer.size() ) );
        if( !line.isEmpty() ) emit jobLog( jobId, QString::fromUtf8( line ) );
        it = m_children.find( jobId );
        if( it == m_children.end() ) return;
    }
}

void BatchWorkerPool::finish( const QString &jobId, int exitCode, QProcess::ExitStatus status )
{
    auto it = m_children.find( jobId );
    if( it == m_children.end() || it.value().exited ) return;
    it.value().exited = true;
    it.value().exitCode = exitCode;
    it.value().exitStatus = status;
    killTree( it.value(), &neverSpent ); /* r6 A3: a crashed child's encoder too; nothing it started outlives the job */
    drainStdout( jobId, true );
    drainStderr( jobId, true );
    settle( jobId );
}

void BatchWorkerPool::settle( const QString &jobId )
{
    auto it = m_children.find( jobId );
    if( it == m_children.end() ) return;
    /* r6 (adversary b5b3d699 A3): the slot and the job's output are given back only once nothing of its tree runs. A
     * timer, not a wait: the UI thread never blocks here, and the job cannot restart while it is listed.
     * CI-FLAKE-BATCH-WORKER-POOL-STOP-ENCODER-WAIT-1: "nothing runs" is every census handle signaled, not only the job's
     * ActiveProcesses at 0 (the kernel lowers that first). No deadline for the slot, as before: it is held until then.
     * r12 (adversary a3864a6e A2): each tick has settleTickMs, so the UI thread starts no census step and no handle wait
     * past it. r17 (sol key r16): the whole rule, with what still runs after the deadline and the one query below that
     * spent() is not asked for, is at settleTickSpent. A tick cut short leaves the tree not gone; the next tick asks again.
     * r12 (adversary ab7a74ac A3): the release below is not a census step. It runs once per job, only after a tick
     * confirmed the tree gone within its budget (treeGone answers false once spent): one CloseHandle per census handle held
     * (this card's), then the job's close and jobFinished, which settle() ran before this card too. */
    QElapsedTimer tick;
    tick.start();
    const auto tickSpent = [&tick]() { return settleTickSpent( ( tick.nsecsElapsed() + 999999 ) / 1000000 ); };
    const std::function<bool()> spent = std::cref( tickSpent );
    Child &look = it.value();
    if( !lookAgain( look.census, treeAlive( look ), [&]() { trackMembers( look, spent ); }, look.members, spent ) )
    {
        QTimer::singleShot( 20, this, [this, jobId]() { settle( jobId ); } );
        return;
    }
    Child child = it.value();
    m_children.erase( it );
    closeTree( child );
    if( child.process )
    {
        child.process->disconnect( this );
        child.process->deleteLater();
    }
    emit jobFinished( jobId, child.exitStatus == QProcess::NormalExit ? child.exitCode : -1, child.stopping );
}
