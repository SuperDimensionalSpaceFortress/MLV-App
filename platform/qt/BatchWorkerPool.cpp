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

/* Adversary b18048d4 A1: a completion port on which the job names every process it takes in (JOB_OBJECT_MSG_NEW_PROCESS,
 * the pid in the overlapped field). Tied to the job before the child is created. Windows does not promise delivery, so a
 * name is extra evidence beside the census, never a count. */
HANDLE createJobPort( HANDLE job )
{
    HANDLE port = CreateIoCompletionPort( INVALID_HANDLE_VALUE, nullptr, 0, 1 );
    if( !port ) return nullptr;
    JOBOBJECT_ASSOCIATE_COMPLETION_PORT association;
    association.CompletionKey = job;
    association.CompletionPort = port;
    if( !SetInformationJobObject( job, JobObjectAssociateCompletionPortInformation, &association, sizeof( association ) ) )
    {
        CloseHandle( port );
        return nullptr;
    }
    return port;
}

/* r5 (adversary 9ed5ad9f A6): the closers start() hands its StartupHandles */
void closeWinHandle( void *handle )
{
    CloseHandle( static_cast<HANDLE>( handle ) );
}

void deleteWinAttributeList( void *attributes )
{
    DeleteProcThreadAttributeList( static_cast<LPPROC_THREAD_ATTRIBUTE_LIST>( attributes ) );
}

} // namespace
#endif

namespace {
/* r5 (adversary d1a4e189 A2): the unconfirmed-release log line, emitted through BatchWorkerPool::runGuarded */
struct LossLog
{
    BatchWorkerPool *pool;
    const QString *jobId;
    qint64 heldMs;
};

void emitLossLog( void *context )
{
    const LossLog *log = static_cast<const LossLog *>( context );
    emit log->pool->jobLog( *log->jobId, QStringLiteral("batch: the job's process tree could not be confirmed gone after %1 ms; "
                                                      "its slot is given back unconfirmed").arg( log->heldMs ) );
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
    try
    {
        stopAndWaitAll( 3000 );
    }
    catch( ... )
    {
        /* r5 (adversary 9ed5ad9f A6): nothing leaves a destructor; each job object still closes with this process */
    }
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
        QElapsedTimer clock; /* adversary b18048d4 A2: one waitMs per child, for its process and its tree together */
        clock.start();
        const auto elapsedMs = [&clock]() { return ( clock.nsecsElapsed() + 999999 ) / 1000000; }; /* whole ms, rounded up */
        /* r3 (adversary bd5845f5 A2): the kill census is inside the same waitMs; one cut short leaves the tree unproven */
        killTree( child, [&]() { return treeWaitBudgetMs( waitMs, elapsedMs() ) <= 0; } );
        process->kill();
        /* r3 (adversary 247cfe7d A2): no zero-ms process wait starts once the budget is spent */
        const int processLeftMs = treeWaitBudgetMs( waitMs, elapsedMs() );
        const bool procFinished = process->state() == QProcess::NotRunning
                               || ( processLeftMs > 0 && process->waitForFinished( processLeftMs ) );
        /* CI-FLAKE-BATCH-WORKER-POOL-STOP-ENCODER-WAIT-1: gone means every process of the tree is signaled, not only that the
         * job counts none (BatchManager cleans scratch folders after this returns). Adversary e242d87f A3: inside what is
         * left of the same waitMs. */
        const bool treeGone = waitForTree( waitMs, elapsedMs,
                                           [&child]( const std::function<bool()> &spent ) { return settledNow( child, spent ); },
                                           []( int ms ) { QThread::msleep( static_cast<unsigned long>( ms ) ); } );
        closeTree( child );
        if( !procFinished || !treeGone )
        {
            allExited = false;
            /* r4 (adversary 6d317a6a A1 sibling): never started again by this pool */
            recordLostJob( m_lostJobIds, m_lostUnrecorded, it.key(), &appendLostJob );
            if( !procFinished && process->state() != QProcess::NotRunning )
            {
                /* ~QProcess() calls kill()+waitForFinished(-1), which would hang shutdown unboundedly
                 * on a wedged child. Detach it so it self-deletes if it exits later. */
                process->setParent( nullptr );
                connect( process, QOverload<int, QProcess::ExitStatus>::of( &QProcess::finished ),
                         process, &QObject::deleteLater );
                continue;
            }
        }
        delete process;
    }
    m_children.clear();
    return shutdownResult( allExited, m_treeLost ); /* r4 (adversary 247cfe7d A4): a tree lost earlier stays lost */
}

void BatchWorkerPool::killTree( Child &child, const std::function<bool()> &spent )
{
#ifdef Q_OS_WIN
    /* CI-FLAKE-BATCH-WORKER-POOL-STOP-ENCODER-WAIT-1: a handle to every live process of the tree is taken while each still
     * runs, so the slot can wait for each to be signaled (settledNow). One that joins later is named on the job's port. */
    /* r3 (adversary 247cfe7d A3): once a frozen whole census is held, the job can take in no process, so a later kill
     * (finish() after stop()) takes no census whose failure could unprove the tree. */
    if( !child.killCensusHeld )
    {
        /* adversary b44b6d63 A1: no process joins between this census and TerminateJobObject. r3 (adversary 247cfe7d A2):
         * no freeze step starts once the wait is spent. */
        bool frozen = false;
        bool censusComplete = false;
        /* r4 (adversary 73240874 A2): a failed freeze or census is tried again before the kill */
        takeKillCensus( [&]() { return freezeJob( child.job, spent ); }, [&]() { return trackMembers( child, spent ); }, spent,
                        &frozen, &censusComplete );
        /* r3 (adversary bd5845f5 A3/A4, A2 sibling): a census the freeze did not close, or one that lost a pid, backs nothing */
        noteKillCensus( child.killCensusHeld, child.unproven, frozen, censusComplete );
    }
    /* The kill itself is never skipped, deadline or not: it is what the wait waits for. */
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
    return jobPending( info.ActiveProcesses, info.TotalProcesses, child.membersSeen );
#else
    if( child.pid <= 1 ) return false;
    if( ::kill( -child.pid, 0 ) == 0 ) return true;
    /* Only ESRCH confirms the process group is gone; EPERM or other errors fail closed as still alive. */
    return errno != ESRCH;
#endif
}

BatchWorkerPool::MemberCheck BatchWorkerPool::addMember( Child &child, quint32 pid, const std::function<bool()> &spent )
{
#ifdef Q_OS_WIN
    if( child.memberPids.contains( pid ) ) return MemberCheck::Held; /* a held handle keeps its pid from being reused */
    if( spent() ) return MemberCheck::Undecided; /* r3 (adversary bd5845f5 A2): no substep starts once the wait is spent */
    try
    {
        /* adversary b18048d4 A3: the only allocation, made before a handle is open, so the appends below cannot throw */
        child.members.reserve( child.members.size() + 1 );
        if( spent() ) return MemberCheck::Undecided; /* r3 (adversary 247cfe7d A2): no second reserve after the wait */
        child.memberPids.reserve( child.memberPids.size() + 1 );
    }
    catch( ... )
    {
        return MemberCheck::Undecided; /* out of memory: undecided, asked again */
    }
    if( spent() ) return MemberCheck::Undecided;
    HANDLE h = OpenProcess( SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid );
    if( !h )
    {
        /* r4 (adversary 73240874 A1): no census is read for a denial; it decides nothing (openFailure) */
        return openFailure( GetLastError(), false, false );
    }
    if( spent() )
    {
        CloseHandle( h );
        return MemberCheck::Undecided;
    }
    BOOL in = FALSE;
    if( !IsProcessInJob( h, static_cast<HANDLE>( child.job ), &in ) )
    {
        CloseHandle( h );
        return MemberCheck::Undecided;
    }
    if( !in )
    {
        CloseHandle( h ); /* the pid now names a process outside this job: the one named is gone */
        return MemberCheck::Gone;
    }
    child.members.append( h );
    child.memberPids.append( pid );
    return MemberCheck::Held;
#else
    Q_UNUSED( child );
    Q_UNUSED( pid );
    Q_UNUSED( spent );
    return MemberCheck::Gone;
#endif
}

namespace {
/* r3 (adversary bd5845f5 A2): what decideMember needs to ask one pending name: the child and the probe's spent() */
struct DecideContext
{
    void *child;
    const std::function<bool()> *spent;
};
}

BatchWorkerPool::MemberCheck BatchWorkerPool::decideMember( void *context, quint32 pid )
{
    const DecideContext *c = static_cast<const DecideContext *>( context );
    return addMember( *static_cast<Child *>( c->child ), pid, *c->spent );
}

bool BatchWorkerPool::pendingAdd( PendingNames &pending, quint32 pid )
{
    /* Adversary b44b6d63 A4: fixed storage, so keeping a name cannot fail for want of memory */
    if( !countsValid( pending ) ) return false; /* r5 (adversary 9ed5ad9f A7) */
    for( int i = 0; i < pending.count; ++i )
        if( pending.pid[i] == pid ) return true;
    if( pending.count >= PendingNames::capacity ) return false;
    pending.pid[pending.count] = pid;
    pending.attempts[pending.count] = 0;
    ++pending.count;
    return true;
}

bool BatchWorkerPool::killCensusHolds( bool frozen, bool censusComplete )
{
    /* r3 (adversary bd5845f5 A3/A4, A2 sibling): an unfrozen job may take in a process after the census, and a census
     * that did not hold, decide or keep every pid it listed has lost one; neither proves what the tree holds. */
    return frozen && censusComplete;
}

void BatchWorkerPool::noteKillCensus( bool &held, bool &unproven, bool frozen, bool censusComplete )
{
    /* r3 (adversary 247cfe7d A3): a frozen whole census already taken covers every process the job can ever hold */
    if( held ) return;
    if( !killCensusHolds( frozen, censusComplete ) ) unproven = true;
    else held = true;
}

bool BatchWorkerPool::freezeJob( void *job, const std::function<bool()> &spent )
{
#ifdef Q_OS_WIN
    /* r3 (adversary 247cfe7d A2): freezeJob below, with one spent() check before its query and one before its update */
    if( !job || spent() ) return false;
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION info;
    ZeroMemory( &info, sizeof( info ) );
    if( !QueryInformationJobObject( static_cast<HANDLE>( job ), JobObjectExtendedLimitInformation, &info, sizeof( info ), nullptr ) )
        return false;
    if( spent() ) return false;
    info.BasicLimitInformation.LimitFlags |= JOB_OBJECT_LIMIT_ACTIVE_PROCESS;
    info.BasicLimitInformation.ActiveProcessLimit = 1;
    return SetInformationJobObject( static_cast<HANDLE>( job ), JobObjectExtendedLimitInformation, &info, sizeof( info ) ) != FALSE;
#else
    Q_UNUSED( job );
    return !spent();
#endif
}

bool BatchWorkerPool::shouldAskName( const PendingNames &pending, quint32 pid, bool unproven )
{
    /* r3 (adversary bd5845f5 A5): a kept name is asked by pendingRetry, once per probe, with its attempts; asked again
     * here it would be asked twice, and once dropped it could come back at attempt 0. An unproven tree asks nothing. */
    if( unproven ) return false;
    if( !countsValid( pending ) ) return false; /* r5 (adversary 9ed5ad9f A7): trackMembers unproves such a tree */
    for( int i = 0; i < pending.count; ++i )
        if( pending.pid[i] == pid ) return false;
    for( int i = 0; i < pending.decidedCount; ++i ) /* r3 (adversary 247cfe7d A5): decided in this probe already */
        if( pending.decided[i] == pid ) return false;
    return true;
}

bool BatchWorkerPool::treeSettled( bool jobHasActiveProcesses, const QVector<void*> &memberHandles,
                                   const std::function<bool()> &spent )
{
    /* r3 (adversary bd5845f5 A2): one spent() check before each handle poll; none starts once the wait is spent */
    if( jobHasActiveProcesses || spent() ) return false;
#ifdef Q_OS_WIN
    for( int i = 0; i < memberHandles.size(); ++i )
    {
        if( i > 0 && spent() ) return false;
        if( WaitForSingleObject( static_cast<HANDLE>( memberHandles[i] ), 0 ) != WAIT_OBJECT_0 ) return false; /* fail closed */
    }
#else
    Q_UNUSED( memberHandles );
#endif
    return true;
}

bool BatchWorkerPool::pendingRetry( PendingNames &pending, MemberCheck ( *decide )( void *context, quint32 pid ), void *context,
                                    const std::function<bool()> &spent, bool *unproven )
{
    /* Adversary b44b6d63 A2: each kept name is asked once per probe, and one still undecided after maxAttempts asks is
     * dropped, so a pid that a process outside the job now holds keeps the slot for a bounded number of probes only. */
    if( !countsValid( pending ) ) /* r5 (adversary 9ed5ad9f A7): a record that cannot be read proves nothing */
    {
        if( unproven ) *unproven = true;
        return false;
    }
    /* r3 (adversary 247cfe7d A5) recorded the names decided in a probe. r5 (adversary d1a4e189 A1): the record lasts for
     * the tree, never reset per probe. Every probe runs after the kill's freeze, so a pid decided gone names no member
     * later; a duplicate read in a later probe, its pid since reused outside the job, is not asked (and denied) again. */
    int i = 0;
    while( i < pending.count )
    {
        if( spent() ) return false; /* A3: no further ask once the wait is spent */
        if( unproven && *unproven ) return false; /* r3 (adversary 247cfe7d A5): an unproven tree asks nothing further */
        const MemberCheck answer = decide( context, pending.pid[i] );
        if( answer == MemberCheck::Undecided && spent() ) return false; /* r3 A2: an ask cut short by the wait counts nothing */
        if( answer == MemberCheck::Undecided && ++pending.attempts[i] < PendingNames::maxAttempts )
        {
            ++i;
            continue;
        }
        /* r3 (adversary bd5845f5 A1): a name dropped undecided is no evidence that its process is gone; the tree it
         * names stays unproven and is never confirmed (the asks still end here, as b44b6d63 A2 asked). */
        if( answer == MemberCheck::Undecided && unproven ) *unproven = true;
        /* r5 (adversary fb56930b A3): a gone decision the full record cannot hold leaves the tree unproven */
        if( !noteDecided( pending, pending.pid[i] ) && answer == MemberCheck::Gone && unproven ) *unproven = true;
        --pending.count; /* decided, or out of attempts: it leaves (the last entry takes its place) */
        pending.pid[i] = pending.pid[pending.count];
        pending.attempts[i] = pending.attempts[pending.count];
    }
    return pending.count == 0;
}

BatchWorkerPool::MemberCheck BatchWorkerPool::openFailure( unsigned long error, bool censusKnown, bool pidInCensus )
{
    const unsigned long accessDenied = 5, invalidParameter = 87;
#ifdef Q_OS_WIN
    static_assert( ERROR_ACCESS_DENIED == 5 && ERROR_INVALID_PARAMETER == 87, "Windows error codes" );
#endif
    if( error == invalidParameter ) return MemberCheck::Gone; /* no process object: gone for good */
    /* r4 (adversary 73240874 A1): a denial is no proof. A pid reused by someone else's process and our own terminating
     * encoder that denies access both look the same, whatever the census lists, so the name stays undecided: it is asked
     * again (an exited process soon answers ERROR_INVALID_PARAMETER) and, once out of attempts, leaves the tree unproven,
     * whose slot goes back only on the bounded unconfirmed hold (settleStep), never as confirmed. */
    Q_UNUSED( accessDenied );
    Q_UNUSED( censusKnown );
    Q_UNUSED( pidInCensus );
    return MemberCheck::Undecided;
}

bool BatchWorkerPool::freezeJob( void *job )
{
#ifdef Q_OS_WIN
    /* Adversary b44b6d63 A1: an active-process limit of 1. Whatever already runs (at least one process while any member
     * can start another) meets or exceeds it, so every new process is refused; none already running is touched. */
    if( !job ) return false;
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION info;
    ZeroMemory( &info, sizeof( info ) );
    if( !QueryInformationJobObject( static_cast<HANDLE>( job ), JobObjectExtendedLimitInformation, &info, sizeof( info ), nullptr ) )
        return false;
    info.BasicLimitInformation.LimitFlags |= JOB_OBJECT_LIMIT_ACTIVE_PROCESS;
    info.BasicLimitInformation.ActiveProcessLimit = 1;
    return SetInformationJobObject( static_cast<HANDLE>( job ), JobObjectExtendedLimitInformation, &info, sizeof( info ) ) != FALSE;
#else
    Q_UNUSED( job );
    return true;
#endif
}

void BatchWorkerPool::takeKillCensus( const std::function<bool()> &freeze, const std::function<bool()> &census,
                                      const std::function<bool()> &spent, bool *frozen, bool *censusComplete )
{
    /* r4 (adversary 73240874 A2): the job is frozen once; the census (re-run safely: a pid held already is Held, one kept
     * is not asked twice) is tried until it holds. Every try is one of killCensusTries, and none starts once spent(). */
    *frozen = false;
    *censusComplete = false;
    for( int t = 0; t < killCensusTries; ++t )
    {
        if( spent() ) return;
        if( !*frozen ) *frozen = freeze();
        if( !*frozen ) continue;
        if( spent() ) return;
        if( census() )
        {
            *censusComplete = true;
            return;
        }
    }
}

BatchWorkerPool::SettleStep BatchWorkerPool::settleStep( bool settled, bool unproven, qint64 heldMs )
{
    /* r4 (adversary 73240874 A2/A1): an unproven tree can never be confirmed, so holding it longer proves nothing; after
     * unprovenHoldMs its slot goes back, recorded as unconfirmed. A tree that is only not settled yet is still held. */
    if( settled ) return SettleStep::Release;
    if( unproven && heldMs >= unprovenHoldMs ) return SettleStep::ReleaseUnconfirmed;
    return SettleStep::Wait;
}

bool BatchWorkerPool::shutdownResult( bool allExited, bool &treeLost )
{
    if( !allExited ) treeLost = true; /* r4 (adversary 247cfe7d A4): sticky, for every later call */
    return allExited && !treeLost;
}

void BatchWorkerPool::finishedReport( SettleStep step, int exitCode, bool normalExit, bool stopping, int *reportExit,
                                      bool *reportStopped )
{
    /* r4 (adversary 6d317a6a A1): an unconfirmed release is a crash to every consumer: never Done, Paused or Cancelled */
    const bool confirmed = step == SettleStep::Release;
    *reportExit = confirmed && normalExit ? exitCode : -1;
    *reportStopped = confirmed && stopping;
}

bool BatchWorkerPool::mayStartAgain( const QStringList &lostJobIds, bool unrecorded, const QString &jobId )
{
    /* r5 (adversary 9ed5ad9f A6): a loss that could not be recorded cannot be told apart from any job, so none starts */
    if( unrecorded ) return false;
    /* r5 (adversary d1a4e189 A3): an exact compare. A case-insensitive one took a user job GPU-PROOF-CPU for the fixed proof
     * stage gpu-proof-cpu; the alias and fresh-id routes (9ed5ad9f A5) need a guard keyed by output, not by id. */
    return !lostJobIds.contains( jobId ); /* r4 (adversary 6d317a6a A1) */
}

bool BatchWorkerPool::runGuarded( void ( *step )( void *context ), void *context )
{
    /* r5 (adversary d1a4e189 A2): a step on the loss path (the log line and its directly connected slots) never skips
     * what follows it (jobFinished) */
    try
    {
        step( context );
        return true;
    }
    catch( ... )
    {
        return false;
    }
}

bool BatchWorkerPool::mayReadName( const PendingNames &pending )
{
    /* r5 (adversary d1a4e189 A1): only a full pending list leaves names on the port (one undecided could not be kept) */
    return countsValid( pending ) && pending.count < PendingNames::capacity;
}

bool BatchWorkerPool::batchOver( int asks, int reads )
{
    return asks >= maxAsksPerCall || reads >= maxReadsPerCall; /* r5 (adversary d1a4e189 A1) */
}

bool BatchWorkerPool::nameIsHeld( const QVector<quint32> &memberPids, quint32 pid )
{
    return memberPids.contains( pid ); /* r5 (adversary fb56930b A4 sibling) */
}

bool BatchWorkerPool::skippedNameHoldsProbe( const PendingNames &pending, quint32 pid )
{
    /* r5 (adversary 9ed5ad9f A2): a kept name is still undecided and holds the probe; a duplicate of one decided in this
     * probe is no news, so packet multiplicity never changes the result. A record that cannot be read holds it. */
    if( !countsValid( pending ) ) return true;
    for( int i = 0; i < pending.count; ++i )
        if( pending.pid[i] == pid ) return true;
    return false;
}

bool BatchWorkerPool::countsValid( const PendingNames &pending )
{
    /* r5 (adversary 9ed5ad9f A7) */
    return pending.count >= 0 && pending.count <= PendingNames::capacity
        && pending.decidedCount >= 0 && pending.decidedCount <= PendingNames::decidedCapacity;
}

bool BatchWorkerPool::recordLostJob( QStringList &lostJobIds, bool &unrecorded, const QString &jobId,
                                     void ( *append )( QStringList &lostJobIds, const QString &jobId ) )
{
    /* r5 (adversary 9ed5ad9f A6): nothing thrown here leaves stopAndWaitAll (the destructor's path) or settle() */
    try
    {
        append( lostJobIds, jobId );
        return true;
    }
    catch( ... )
    {
        unrecorded = true;
        return false;
    }
}

void BatchWorkerPool::appendLostJob( QStringList &lostJobIds, const QString &jobId )
{
    lostJobIds.append( jobId );
}

BatchWorkerPool::StartupHandles::~StartupHandles()
{
    /* r5 (adversary 9ed5ad9f A6, start() sibling): what start() still holds when it leaves, by a return or an exception */
    if( attributes && deleteList ) deleteList( attributes );
    if( port && closeHandle ) closeHandle( port );
    if( job && closeHandle ) closeHandle( job );
}

bool BatchWorkerPool::noteDecided( PendingNames &pending, quint32 pid )
{
    /* r4 (adversary 6d317a6a A3): the same record pendingRetry fills; shouldAskName reads it */
    if( !countsValid( pending ) || pending.decidedCount >= PendingNames::decidedCapacity ) return false; /* r5 A7 */
    pending.decided[pending.decidedCount++] = pid;
    return true;
}

bool BatchWorkerPool::keepCensusName( PendingNames &pending, quint32 pid, bool &unproven )
{
    /* r5 (adversary 9ed5ad9f A1, reversing r4's 6d317a6a A2 rule): a census pid the full list refuses is lost at once.
     * A later census try that no longer lists it (it left the active list while its process object still runs, and the
     * port never named it) says nothing of it, so no retry can make the tree whole again: it is unproven, and its slot
     * goes back only on the bounded unconfirmed hold (settleStep), which is what bounds 6d317a6a A2's liveness now. */
    if( pendingAdd( pending, pid ) ) return true;
    unproven = true;
    return false;
}

bool BatchWorkerPool::trackMembers( Child &child, const std::function<bool()> &spent )
{
#ifdef Q_OS_WIN
    /* The job's live processes (its census, nested jobs included), each held while it still runs: lossless for what is
     * alive now. What joins later, or has already left the active count, is named on the job's port (readNews). Adversary
     * b18048d4 A3: nothing here throws into a kill or a shutdown. r3 (adversary bd5845f5): returns whether every pid the
     * census listed was held, decided or kept before the wait was spent (A2: no retry or ask starts after it; A4: a pid
     * the full pending list refuses leaves the tree unproven, since no later census need list it again). */
    if( !child.job ) return true;
    if( !countsValid( child.pending ) ) /* r5 (adversary 9ed5ad9f A7): no name could be kept, so none is skipped */
    {
        child.unproven = true;
        return false;
    }
    HANDLE job = static_cast<HANDLE>( child.job );
    std::vector<char> buffer;
    JOBOBJECT_BASIC_PROCESS_ID_LIST *list = nullptr;
    try
    {
        DWORD capacity = 64;
        for( int attempt = 0; attempt < 8; ++attempt )
        {
            if( spent() )
            {
                list = nullptr;
                break;
            }
            buffer.assign( offsetof( JOBOBJECT_BASIC_PROCESS_ID_LIST, ProcessIdList ) + capacity * sizeof( ULONG_PTR ), 0 );
            if( spent() ) /* r3 (adversary 247cfe7d A2): the query does not start after a buffer that took the wait */
            {
                list = nullptr;
                break;
            }
            list = reinterpret_cast<JOBOBJECT_BASIC_PROCESS_ID_LIST *>( buffer.data() );
            if( QueryInformationJobObject( job, JobObjectBasicProcessIdList, list, static_cast<DWORD>( buffer.size() ), nullptr ) )
                break;
            if( GetLastError() != ERROR_MORE_DATA )
            {
                list = nullptr;
                break;
            }
            /* The list holds what fit; the tree may grow between calls, so it is asked again with room for all of it. */
            const DWORD needed = list->NumberOfAssignedProcesses;
            capacity = needed > capacity ? needed + 16 : capacity * 2;
            list = nullptr; /* r3: eight short reads are no census */
        }
    }
    catch( ... )
    {
        list = nullptr;
    }
    if( !list ) return false; /* the port still names every member; the caller decides what an unread census costs */
    for( DWORD i = 0; i < list->NumberOfProcessIdsInList; ++i )
    {
        if( spent() ) return false; /* adversary b44b6d63 A3: the next probe takes the census again */
        const quint32 pid = static_cast<quint32>( list->ProcessIdList[i] );
        if( !shouldAskName( child.pending, pid, child.unproven ) ) continue; /* r3 A5: kept, asked by pendingRetry */
        /* Adversary b44b6d63 A4: an undecided one is kept (fixed storage) and asked again. r3 (adversary bd5845f5 A4): one
         * the full list refuses is lost to every later step, so the tree is unproven. */
        if( addMember( child, pid, spent ) == MemberCheck::Undecided )
        {
            if( spent() ) return false;
            /* r5 (adversary 9ed5ad9f A1): a pid the full list refuses latches the tree unproven */
            if( !keepCensusName( child.pending, pid, child.unproven ) ) return false;
        }
    }
    return true;
#else
    Q_UNUSED( child );
    Q_UNUSED( spent );
    return true;
#endif
}

bool BatchWorkerPool::readNews( Child &child, const std::function<bool()> &spent )
{
#ifdef Q_OS_WIN
    /* Adversary b18048d4 A1: the job names each process it takes in (JOB_OBJECT_MSG_NEW_PROCESS, the pid in the overlapped
     * field) as it takes it in, so one that joined after the census, or had left the active count before it, is still
     * named here. Adversary e242d87f A1/A2: Windows does not promise these messages and a nested job may name a process
     * twice, so names are never counted; each is only a pid to hold or to prove gone. A4: a bounded batch per call, read
     * after the kill, never before it; the rest is read on the next call. Returns true once nothing is left to read.
     * Adversary b44b6d63 A2/A4: a name that cannot be decided yet is kept in child.pending (fixed storage) and asked again
     * on each call, a bounded number of times; it is never put back on the port. A3: no step starts once spent(). */
    DecideContext context = { &child, &spent };
    bool pendingClear = pendingRetry( child.pending, &decideMember, &context, spent, &child.unproven );
    if( !child.port || spent() ) return pendingClear && !spent();
    HANDLE port = static_cast<HANDLE>( child.port );
    int asks = 0;
    for( int reads = 0; ; ++reads )
    {
        if( spent() ) return false;
        /* r5 (adversary d1a4e189 A1): the batch bounds the asks; a duplicate or other message costs none, so one at the
         * boundary never ends the batch. A total bound keeps the UI thread's work per call finite. */
        if( batchOver( asks, reads ) ) return false;
        /* left on the port until there is room. r5 (adversary d1a4e189 A1): a full decision record no longer defers a
         * name across a probe; the name is asked, unrecorded (mayReadName). */
        if( !mayReadName( child.pending ) ) return false;
        DWORD message = 0;
        ULONG_PTR key = 0;
        LPOVERLAPPED overlapped = nullptr;
        if( !GetQueuedCompletionStatus( port, &message, &key, &overlapped, 0 ) )
        {
            /* nothing dequeued. r3 (adversary bd5845f5 A6): only WAIT_TIMEOUT says the port is empty; any other error
             * proves nothing, so the tree is not confirmed on it. */
            const DWORD error = GetLastError();
            return pendingClear && overlapped == nullptr && error == WAIT_TIMEOUT;
        }
        if( message != JOB_OBJECT_MSG_NEW_PROCESS ) continue;
        const quint32 pid = static_cast<quint32>( reinterpret_cast<ULONG_PTR>( overlapped ) );
        if( child.unproven ) continue; /* r3 A5: nothing is asked or kept for an unproven tree */
        if( nameIsHeld( child.memberPids, pid ) ) continue; /* r5 (adversary fb56930b A4): held already; no news, no ask */
        if( !shouldAskName( child.pending, pid, child.unproven ) ) /* r3 A5: kept, and asked this probe by pendingRetry */
        {
            /* r5 (adversary 9ed5ad9f A2): only one still kept holds the probe; a duplicate of a decided name does not */
            if( skippedNameHoldsProbe( child.pending, pid ) ) pendingClear = false;
            continue;
        }
        ++asks;
        const MemberCheck answer = addMember( child, pid, spent );
        if( answer == MemberCheck::Undecided )
        {
            if( spent() ) return false; /* r3 A2: the name is kept below only when the ask was not cut short */
            pendingAdd( child.pending, pid ); /* room was checked above, so it is kept */
            pendingClear = false;
            continue;
        }
        /* r4 (adversary 6d317a6a A3): recorded. r5 (adversary fb56930b A3): a gone decision the full record cannot hold
         * would be asked again as new once its pid is reused, so the tree is unproven instead (a held one is in memberPids) */
        if( answer == MemberCheck::Gone && !noteDecided( child.pending, pid ) ) child.unproven = true;
        ++child.membersSeen;
    }
#else
    Q_UNUSED( child );
    Q_UNUSED( spent );
    return true;
#endif
}

bool BatchWorkerPool::settledNow( Child &child, const std::function<bool()> &spent )
{
    /* CI-FLAKE-BATCH-WORKER-POOL-STOP-ENCODER-WAIT-1: the count first. While a process of the tree is active, the live ones
     * are held (census) and the tree is not gone. Once none is, no member is left to start another, so the port's names
     * are complete once read; the tree is gone when every process held is signaled (the count drops before that).
     * Adversary b44b6d63 A3: each step starts only while the wait is not spent. */
    if( spent() ) return false;
    if( child.unproven ) return false; /* r3 (adversary bd5845f5 A1/A3/A4): lost track of a possible member, never confirmed */
    if( treeAlive( child ) )
    {
        trackMembers( child, spent );
        return false;
    }
    if( spent() || !readNews( child, spent ) || spent() || child.unproven ) return false;
    return treeSettled( false, child.members, spent ); /* r3 A2: no handle poll once spent */
}

bool BatchWorkerPool::jobPending( quint32 activeProcesses, quint32 totalProcesses, quint32 membersSeen )
{
    /* Adversary e242d87f A1/A2: the names read (membersSeen) are not a count of members, so neither they nor the job's
     * TotalProcesses decide; the processes held are waited for in treeSettled instead. */
    Q_UNUSED( totalProcesses );
    Q_UNUSED( membersSeen );
    return activeProcesses > 0;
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
    /* Adversary b44b6d63 A3: the probe asks this between its steps and starts none once the wait is spent */
    const std::function<bool()> spent = [&]() { return treeWaitBudgetMs( waitMs, elapsedMs() ) <= 0; };
    for( ;; )
    {
        if( treeWaitBudgetMs( waitMs, elapsedMs() ) <= 0 ) return false; /* no probe starts once the wait is spent */
        const bool gone = probe( spent );
        const int left = treeWaitBudgetMs( waitMs, elapsedMs() );
        if( left <= 0 ) return false; /* a probe that ended after the wait does not count */
        if( gone ) return true;
        sleepMs( qMin( 10, left ) );
    }
}

bool BatchWorkerPool::treeSettled( bool jobHasActiveProcesses, const QVector<void*> &memberHandles )
{
#ifdef Q_OS_WIN
    if( jobHasActiveProcesses ) return false;
    for( void *h : memberHandles )
        if( WaitForSingleObject( static_cast<HANDLE>( h ), 0 ) != WAIT_OBJECT_0 ) return false; /* fail closed */
    return true;
#else
    Q_UNUSED( memberHandles );
    return !jobHasActiveProcesses;
#endif
}

void BatchWorkerPool::closeTree( Child &child )
{
#ifdef Q_OS_WIN
    for( void *h : child.members ) CloseHandle( static_cast<HANDLE>( h ) );
    if( child.job ) CloseHandle( static_cast<HANDLE>( child.job ) ); /* kill-on-close: anything left dies here */
    if( child.port ) CloseHandle( static_cast<HANDLE>( child.port ) );
#endif
    child.members.clear();
    child.memberPids.clear();
    child.port = nullptr;
    child.membersSeen = 0;
    child.pending = PendingNames();
    child.unproven = false;
    child.killCensusHeld = false;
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
    if( !mayStartAgain( m_lostJobIds, m_lostUnrecorded, jobId ) ) /* r4 (adversary 6d317a6a A1) */
    {
        if( error ) *error = QStringLiteral("the job's last run could not be confirmed stopped; restart the app to run it again");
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
    /* r5 (adversary 9ed5ad9f A6): held releases the job, the port and the attribute list on every early way out of this
     * call, an exception included, until the child owns them (handOver). The storage is declared first: it outlives held. */
    std::vector<char> attributeStorage;
    StartupHandles held( &closeWinHandle, &deleteWinAttributeList );
    HANDLE job = createKillOnCloseJob();
    held.job = job;
    DWORD setupError = job ? 0 : GetLastError(); /* adversary e242d87f A5: the first failure is the one reported */
    HANDLE port = job ? createJobPort( job ) : nullptr;
    held.port = port;
    if( job && !port ) setupError = GetLastError();
    SIZE_T attributeBytes = 0;
    InitializeProcThreadAttributeList( nullptr, 1, 0, &attributeBytes );
    attributeStorage.assign( attributeBytes ? attributeBytes : 1, 0 );
    auto attributes = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>( attributeStorage.data() );
    const bool listReady = job && port && attributeBytes > 0
                        && InitializeProcThreadAttributeList( attributes, 1, 0, &attributeBytes );
    if( listReady ) held.attributes = attributes;
    const bool jobListed = listReady
        && UpdateProcThreadAttribute( attributes, 0, PROC_THREAD_ATTRIBUTE_JOB_LIST, &job, sizeof( job ), nullptr, nullptr );
    if( !jobListed )
    {
        const DWORD code = setupError ? setupError : GetLastError();
        if( error ) *error = QStringLiteral("could not tie the export to this window (Windows job object, error %1); "
                                            "not started").arg( code );
        return false; /* held releases the list, the port and the job */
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
    child.port = port;
#endif
    m_children.insert( jobId, child );
#ifdef Q_OS_WIN
    held.handOver(); /* r5 (adversary 9ed5ad9f A6): the listed child owns the job and the port now */
#endif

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
    held.attributes = nullptr;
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
    killTree( it.value(), []() { return false; } ); /* no deadline here: the slot is held until the tree is gone */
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
    it.value().heldClock.start(); /* r4 (adversary 73240874 A2): the unproven hold is timed from here */
    it.value().exitCode = exitCode;
    it.value().exitStatus = status;
    killTree( it.value(), []() { return false; } ); /* r6 A3: a crashed child's encoder too; nothing it started outlives the job */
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
     * CI-FLAKE-BATCH-WORKER-POOL-STOP-ENCODER-WAIT-1: "nothing runs" is every tracked process object signaled, not only
     * the job's ActiveProcesses at 0 (the kernel lowers that first). No deadline, as before: the slot is held until then.
     * r4 (adversary 73240874 A2): except for an unproven tree, which can never be confirmed: it is held for unprovenHoldMs,
     * then given back UNCONFIRMED (settleStep), recorded in treeLost and logged, so the queue never stalls on it. */
    const bool settled = settledNow( it.value(), []() { return false; } ); /* no deadline inside one probe */
    const qint64 heldMs = it.value().heldClock.isValid() ? it.value().heldClock.elapsed() : 0;
    const SettleStep step = settleStep( settled, it.value().unproven, heldMs );
    if( step == SettleStep::Wait )
    {
        QTimer::singleShot( 20, this, [this, jobId]() { settle( jobId ); } );
        return;
    }
    Child child = it.value();
    m_children.erase( it );
    closeTree( child );
    if( step == SettleStep::ReleaseUnconfirmed )
    {
        m_treeLost = true; /* every later stopAndWaitAll reports false, so shutdown keeps its scratch folders */
        /* r4 (adversary 6d317a6a A1): never started again by this pool */
        recordLostJob( m_lostJobIds, m_lostUnrecorded, jobId, &appendLostJob );
        /* r5 (adversary 9ed5ad9f A6, d1a4e189 A2): the record is gone already; neither the line's allocation nor a slot
         * connected to jobLog that throws skips jobFinished below */
        LossLog log = { this, &jobId, heldMs };
        runGuarded( &emitLossLog, &log );
    }
    if( child.process )
    {
        child.process->disconnect( this );
        child.process->deleteLater();
    }
    int reportExit = -1;
    bool reportStopped = false;
    /* r4 (adversary 6d317a6a A1): an unconfirmed release reports a crash, never the ordinary result */
    finishedReport( step, child.exitCode, child.exitStatus == QProcess::NormalExit, child.stopping, &reportExit, &reportStopped );
    emit jobFinished( jobId, reportExit, reportStopped );
}
