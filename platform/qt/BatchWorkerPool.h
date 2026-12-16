#ifndef BATCHWORKERPOOL_H
#define BATCHWORKERPOOL_H

/* IN-APP-BATCH-QUEUE-1: one child `MLVApp --batch --job <file> --progress-json` per job.
 *
 * Process isolation is the point: a crash, a hang or an out-of-memory in one export takes down that child,
 * never the window, and the window's own decode/playback state is never shared with an export. The pool
 * only starts, reads and stops children; what a job's events mean is BatchJobStore's business. Everything
 * runs on the UI thread through QProcess signals, so nothing here blocks. */

#include <QElapsedTimer>
#include <QHash>
#include <QJsonObject>
#include <QObject>
#include <QProcess>
#include <QString>
#include <QStringList>
#include <QVector>

#include <functional>

class BatchWorkerPool : public QObject
{
    Q_OBJECT
public:
    explicit BatchWorkerPool( QObject *parent = nullptr );
    ~BatchWorkerPool() override;

    /* The program the children run; defaults to this executable. */
    void setProgram( const QString &program ) { m_program = program; }
    QString program() const { return m_program; }

    void setMaxConcurrent( int n ) { m_maxConcurrent = n < 1 ? 1 : n; }
    int maxConcurrent() const { return m_maxConcurrent; }
    int runningCount() const { return m_children.size(); }
    int runningGpuCount() const;
    bool hasRunningGpuJob() const { return runningGpuCount() > 0; }
    bool hasFreeSlot() const { return m_children.size() < m_maxConcurrent; }
    bool isRunning( const QString &jobId ) const { return m_children.contains( jobId ); }
    bool isRunningGpu( const QString &jobId ) const;

    /* The child arguments for a job file (public for tests and for the log). */
    static QStringList childArguments( const QString &jobFile );
    /* IN-APP-BATCH-GPU-EXPORT-GATE-1: the child's environment. gpuExport sets MLVAPP_GPU_EXPORT=1 and
     * MLVAPP_GPU_EXPORT_TRUSTED=1; without it both are removed, so a CPU job (and a GPU proof's CPU reference)
     * never inherits them from the shell that started the app. When pinnedReconDllPath is given and gpuExport is
     * true, MLVAPP_GPU_EXPORT_DLL is pinned to that exact resolved DLL path so the child loads the exact DLL
     * GpuExportProof hashed; when pinnedGpuUuid is given and gpuExport is true, CUDA_VISIBLE_DEVICES is pinned
     * to that GPU UUID (which CUDA honors regardless of CUDA_DEVICE_ORDER). Other CLI switches (such as
     * MLVAPP_CDNG_EXPORT_ASYNC_WRITER) pass through unchanged. */
    static QProcessEnvironment childEnvironment( const QProcessEnvironment &base, bool gpuExport,
                                                 const QString &appPath = QString(),
                                                 const QString &pinnedReconDllPath = QString(),
                                                 const QString &pinnedGpuUuid = QString(),
                                                 const QString &pinnedReconDllSha256 = QString() );
    /* CI-FLAKE-BATCH-WORKER-POOL-STOP-ENCODER-WAIT-1: whether a job's tree is gone, so its slot may be given back.
     * jobHasActiveProcesses is treeAlive(); memberHandles are SYNCHRONIZE handles (Windows) of the tree's processes.
     * Settled = no active process AND every handle signaled (Windows); elsewhere only the first (public for tests). */
    static bool treeSettled( bool jobHasActiveProcesses, const QVector<void*> &memberHandles );
    /* Whether a Windows job still counts as running, from its accounting (activeProcesses, totalProcesses = every process
     * it ever held) and the names its port gave the pool (membersSeen). Adversary e242d87f A1/A2: only activeProcesses
     * decides; names are best effort and may repeat, so they are never counted against the total (public for tests). */
    static bool jobPending( quint32 activeProcesses, quint32 totalProcesses, quint32 membersSeen );
    /* Adversary b18048d4 A2: what is left of one child's stopAndWaitAll wait once elapsedMs of it are spent (public for
     * tests). */
    static int treeWaitBudgetMs( int waitMs, qint64 elapsedMs );
    /* Adversary e242d87f A3: polls probe until it reports the tree gone, inside what is left of one waitMs on the child's
     * clock (elapsedMs, whole ms rounded up). No probe starts once the wait is spent, and one that ends after it does not
     * count. sleepMs sleeps. Returns whether the tree was confirmed gone in time (public for tests). Adversary b44b6d63 A3:
     * the probe is handed spent(), true once the wait is spent, and starts no further step of its own after that. */
    static bool waitForTree( int waitMs, const std::function<qint64()> &elapsedMs,
                             const std::function<bool( const std::function<bool()> &spent )> &probe,
                             const std::function<void( int )> &sleepMs );

    /* Adversary b44b6d63 A2/A4: what one check of a named pid found. Held: a handle to the job member is kept. Gone: the
     * pid names no process of this job any more. Undecided: it could not be told (out of memory, an unexpected error). */
    enum class MemberCheck { Held, Gone, Undecided };
    /* Undecided names, kept in place (fixed storage, nothing allocated, so keeping one cannot fail) and asked again on
     * each probe, never put back on the port. One still undecided after maxAttempts asks is dropped, so a name can hold
     * the slot only for a bounded number of probes. */
    struct PendingNames
    {
        /* r5 (adversary fb56930b A3): the decision record lasts for the tree, so it has room of its own (decidedCapacity);
         * a gone decision it cannot hold leaves the tree unproven, never re-asked as new. */
        enum { capacity = 32, maxAttempts = 50, decidedCapacity = 1024 };
        quint32 pid[capacity] = {};
        int attempts[capacity] = {};
        int count = 0;
        /* r3 (adversary 247cfe7d A5): the names pendingRetry decided, so the port or census does not ask them again; r5
         * (adversary d1a4e189 A1): for the whole tree, not one probe. */
        quint32 decided[decidedCapacity] = {};
        int decidedCount = 0;
    };
    /* Keeps pid (once); false only when the list is full, and then the caller leaves the name where it was (public for
     * tests). */
    static bool pendingAdd( PendingNames &pending, quint32 pid );
    /* Asks decide once for each kept pid, until spent(): a decided one leaves the list, an undecided one counts an attempt
     * and leaves after maxAttempts. Returns whether the list is empty (public for tests). */
    static bool pendingRetry( PendingNames &pending, MemberCheck ( *decide )( void *context, quint32 pid ), void *context,
                              const std::function<bool()> &spent, bool *unproven = nullptr );
    /* r3 (adversary bd5845f5 A1/A3/A4, A2 kill-census sibling): whether the kill census can back a settlement. It can only
     * when the job was frozen first and every pid it listed was held, decided or kept, before the wait was spent. When it
     * cannot, the tree is unproven: it is never confirmed gone (public for tests). */
    static bool killCensusHolds( bool frozen, bool censusComplete );
    /* r3 (adversary 247cfe7d A3): records one kill census. Once a frozen, whole census was taken (held), no process can
     * join the job, so a later kill takes none and its failure cannot unprove the tree; a census that does not hold
     * leaves it unproven (public for tests). */
    static void noteKillCensus( bool &held, bool &unproven, bool frozen, bool censusComplete );
    /* r3 (adversary 247cfe7d A2): freezeJob that starts neither its query nor its update once spent() (public for tests). */
    static bool freezeJob( void *job, const std::function<bool()> &spent );
    /* r3 (adversary bd5845f5 A5): whether a named pid is asked now. A kept name is asked once per probe by pendingRetry
     * only; an unproven tree asks nothing more (public for tests). */
    static bool shouldAskName( const PendingNames &pending, quint32 pid, bool unproven );
    /* r3 (adversary bd5845f5 A2): treeSettled that starts no handle poll once spent() (public for tests). */
    static bool treeSettled( bool jobHasActiveProcesses, const QVector<void*> &memberHandles,
                             const std::function<bool()> &spent );
    /* What an OpenProcess failure (Windows error code) says of a named pid. ERROR_INVALID_PARAMETER: no such process, gone.
     * Anything else, ERROR_ACCESS_DENIED included, is undecided, whatever the census says (censusKnown, pidInCensus): r4
     * (adversary 73240874 A1) withdraws the b44b6d63 A2 rule, since our own terminating encoder can deny access and be
     * absent from the census too (public for tests). */
    static MemberCheck openFailure( unsigned long error, bool censusKnown, bool pidInCensus );
    /* Adversary b44b6d63 A1: from here on the job admits no new process (an active-process limit of 1, met or exceeded by
     * whatever already runs), so a kill census taken after it lists every member that can exist before TerminateJobObject.
     * Keeps the job's other limits (kill-on-close). Windows; true elsewhere (public for tests). */
    static bool freezeJob( void *job );
    /* r4 (adversary 73240874 A2): the kill census, the freeze then the census, a failed step tried again, up to
     * killCensusTries tries in all, while spent() is false; no step starts once it is true. A transient failure (one
     * bad_alloc) no longer unproves the tree. Sets *frozen and *censusComplete (public for tests). */
    enum { killCensusTries = 3 };
    static void takeKillCensus( const std::function<bool()> &freeze, const std::function<bool()> &census,
                                const std::function<bool()> &spent, bool *frozen, bool *censusComplete );
    /* r4 (adversary 73240874 A2, 73240874 A1, 247cfe7d A4): what settle() does on one probe. A settled tree gives its
     * slot back. An unproven tree (never confirmed gone) holds it for unprovenHoldMs after the child's own process ended
     * (heldMs), then gives it back UNCONFIRMED: the pool records a lost tree (treeLost) and logs it, so the queue cannot
     * stall on it forever. Any other tree is held until it settles, as before (public for tests). */
    enum class SettleStep { Wait, Release, ReleaseUnconfirmed };
    enum { unprovenHoldMs = 5000 };
    static SettleStep settleStep( bool settled, bool unproven, qint64 heldMs );
    /* r4 (adversary 247cfe7d A4): a tree once lost (not confirmed gone at shutdown, or given back unconfirmed) is never
     * confirmed later; every later shutdown reports it (public for tests). */
    static bool shutdownResult( bool allExited, bool &treeLost );
    bool treeLost() const { return m_treeLost; }
    /* r4 (adversary 6d317a6a A1): what jobFinished reports for a released tree. A confirmed release reports the child's own
     * result (exitCode when it exited normally, else -1; stopped as asked). An unconfirmed one reports a crash (-1, not
     * stopped), so no consumer reads it as Done, Paused or Cancelled, and a verification run fails (public for tests). */
    static void finishedReport( SettleStep step, int exitCode, bool normalExit, bool stopping, int *reportExit,
                                bool *reportStopped );
    /* r4 (adversary 6d317a6a A1): a job whose tree was given back unconfirmed is not started again by this pool, so a
     * resume never writes beside what may still run of the earlier run. r5 (adversary 9ed5ad9f A6): a loss that could not
     * be recorded refuses every job. Ids compare exactly (d1a4e189 A3); a guard keyed by output is owed (public for tests). */
    static bool mayStartAgain( const QStringList &lostJobIds, bool unrecorded, const QString &jobId );
    /* r4 (adversary 6d317a6a A3): records a name the port decided directly (held or gone) in this probe, so a duplicate is
     * not asked again in it; false once the record is full, and the caller then leaves the rest on the port for the next
     * probe (public for tests). */
    static bool noteDecided( PendingNames &pending, quint32 pid );
    /* Keeps an undecided census name. r5 (adversary 9ed5ad9f A1, reversing r4's 6d317a6a A2 rule): a pid the full list
     * refuses latches unproven at once, since a later census try need not list it again; the bounded unconfirmed hold
     * (settleStep) keeps the slot from being held forever (public for tests). */
    static bool keepCensusName( PendingNames &pending, quint32 pid, bool &unproven );
    /* r5 (adversary 9ed5ad9f A2): whether a port name that is not asked again in this probe (shouldAskName said no) keeps
     * the probe from completing. Only one still kept in pending does; a duplicate of a name already decided in this probe
     * neither holds nor frees the tree (public for tests). */
    static bool skippedNameHoldsProbe( const PendingNames &pending, quint32 pid );
    /* r5 (adversary 9ed5ad9f A7): whether the fixed-storage counters are inside their arrays; every helper that reads
     * them refuses a record that is not (public for tests). */
    static bool countsValid( const PendingNames &pending );
    /* r5 (adversary 9ed5ad9f A6): records a lost job id without letting an allocation failure escape (stopAndWaitAll runs
     * from the destructor, settle() from a timer). A record that could not be made sets unrecorded, and mayStartAgain then
     * refuses every job, since the lost one can no longer be told apart. append is the list append (a seam for tests). */
    static bool recordLostJob( QStringList &lostJobIds, bool &unrecorded, const QString &jobId,
                               void ( *append )( QStringList &lostJobIds, const QString &jobId ) );
    static void appendLostJob( QStringList &lostJobIds, const QString &jobId );
    /* r5 (adversary d1a4e189 A2): runs one step of the loss path; whatever it throws (an allocation, or a slot connected
     * to a signal it emits) stays here, so the steps after it still run. Returns whether it completed (public for tests). */
    static bool runGuarded( void ( *step )( void *context ), void *context );
    /* r5 (adversary d1a4e189 A1): whether readNews may take one more name off the port. Only a full pending list (an
     * undecided name could not be kept) leaves names there; a full decision record does not, since deferring a name past
     * the probe would let its pid be reused before it is read (public for tests). */
    static bool mayReadName( const PendingNames &pending );
    /* r5 (adversary d1a4e189 A1): whether one readNews call has done its share. It counts the port's asks (each an
     * OpenProcess) toward maxAsksPerCall; a duplicate, a held pid or another message costs no ask, so one at the boundary
     * never ends the batch. maxReadsPerCall bounds the reads in all. pendingRetry asks its kept names first, at most
     * PendingNames::capacity more, so one call opens at most maxAsksPerCall + capacity processes (fb56930b A4) (public
     * for tests). */
    enum { maxAsksPerCall = 256, maxReadsPerCall = 4096 };
    static bool batchOver( int asks, int reads );
    /* r5 (adversary fb56930b A4 sibling): a pid the tree already holds a handle for. Its name on the port is no news: it is
     * neither asked, nor recorded, nor does it hold the probe (public for tests). */
    static bool nameIsHeld( const QVector<quint32> &memberPids, quint32 pid );
    /* r5 (adversary 9ed5ad9f A6, start() sibling): the job, port and attribute list start() acquires before the child
     * owns them. Whatever is still held when it goes out of scope (an early return or an exception) is released with
     * closeHandle and deleteList; handOver() gives them to the child (public for tests, with counting closers). */
    struct StartupHandles
    {
        void *job = nullptr;
        void *port = nullptr;
        void *attributes = nullptr;
        void ( *closeHandle )( void *handle ) = nullptr;
        void ( *deleteList )( void *attributes ) = nullptr;
        StartupHandles( void ( *closer )( void * ), void ( *deleter )( void * ) ) : closeHandle( closer ), deleteList( deleter ) {}
        StartupHandles( const StartupHandles & ) = delete;
        StartupHandles &operator=( const StartupHandles & ) = delete;
        ~StartupHandles();
        void handOver() { job = nullptr; port = nullptr; }
    };

    /* Start the job's child. r5 A2: on Windows the child is created inside a kill-on-close job object, so it never
     * outlives this process (a crash or a killed window included); when that cannot be set up, it is not started.
     * IN-APP-BATCH-GPU-EXPORT-GATE-1: at most one GPU child runs at a time. */
    bool start( const QString &jobId, const QString &jobFile, QString *error )
    {
        return start( jobId, jobFile, false, QString(), QString(), error );
    }
    bool start( const QString &jobId, const QString &jobFile, bool gpuExport, QString *error )
    {
        return start( jobId, jobFile, gpuExport, QString(), QString(), error );
    }
    bool start( const QString &jobId, const QString &jobFile, bool gpuExport,
                const QString &pinnedReconDllPath, QString *error )
    {
        return start( jobId, jobFile, gpuExport, pinnedReconDllPath, QString(), QString(), error );
    }
    bool start( const QString &jobId, const QString &jobFile, bool gpuExport,
                const QString &pinnedReconDllPath, const QString &pinnedGpuUuid, QString *error )
    {
        return start( jobId, jobFile, gpuExport, pinnedReconDllPath, pinnedGpuUuid, QString(), error );
    }
    bool start( const QString &jobId, const QString &jobFile, bool gpuExport,
                const QString &pinnedReconDllPath, const QString &pinnedGpuUuid,
                const QString &pinnedReconDllSha256, QString *error );
    /* Kill the job's child and everything it started. jobFinished follows with stopped = true once all of it is gone
     * (r6, adversary b5b3d699 A3); until then the job still holds its slot. */
    void stop( const QString &jobId );
    void stopAll();
    /* Synchronously kill and wait (up to timeoutMs per child) for all running child trees to exit.
     * Returns true only when every child process and process tree is confirmed exited.
     * Used during shutdown so verification scratch folders have no open child handles before cleanup. */
    bool stopAndWaitAll( int timeoutMs = 3000 );

signals:
    void jobEvent( const QString &jobId, const QJsonObject &event );
    void jobLog( const QString &jobId, const QString &line );
    /* exitCode is the child's exit code (-1 when it crashed or was killed); stopped = stop() asked for it. */
    void jobFinished( const QString &jobId, int exitCode, bool stopped );

private:
    struct Child
    {
        QProcess *process = nullptr;
        QByteArray stdoutBuffer;
        QByteArray stderrBuffer;
        bool stopping = false;
        bool gpuExport = false;
        /* r6 (adversary b5b3d699 A3): the child and everything it started (a rendered export's encoder). Windows: a job
         * object (HANDLE) of its own, kill-on-close. Elsewhere: the process group the child leads (its pid). */
        void *job = nullptr;
        int pid = 0;
        /* CI-FLAKE-BATCH-WORKER-POOL-STOP-ENCODER-WAIT-1 (Windows): SYNCHRONIZE handles of the tree's processes and their
         * pids. The job's ActiveProcesses drops before an exiting process is signaled, so the slot waits for these
         * handles too. Adversary b18048d4 A1: the job names each process it takes in on port (an I/O completion port),
         * read once the job counts no active process. membersSeen counts the names read; it is not a count of members
         * (adversary e242d87f A1/A2) and decides nothing. */
        QVector<void*> members;
        QVector<quint32> memberPids;
        void *port = nullptr;
        quint32 membersSeen = 0;
        PendingNames pending; /* adversary b44b6d63 A2/A4: names not yet decided, asked again on each probe */
        /* r3 (adversary bd5845f5 A1/A3/A4): the pool lost track of a possible member (a name dropped undecided, a job it
         * could not freeze before the kill census, a census pid it could not keep, a kill census cut short). Sticky: the
         * tree is never confirmed gone, so stopAndWaitAll reports it not exited, and settle() gives its slot back only
         * after unprovenHoldMs, unconfirmed (r4, adversary 73240874 A2). */
        bool unproven = false;
        bool killCensusHeld = false; /* r3 (adversary 247cfe7d A3): a frozen whole kill census was taken */
        /* The child's own process ended; the job's slot is given back once the rest of its tree has ended too. */
        bool exited = false;
        QElapsedTimer heldClock; /* r4 (adversary 73240874 A2): started when it ended; times the unproven hold */
        int exitCode = -1;
        QProcess::ExitStatus exitStatus = QProcess::CrashExit;
    };

    static void killTree( Child &child, const std::function<bool()> &spent );
    static bool trackMembers( Child &child, const std::function<bool()> &spent );
    static MemberCheck addMember( Child &child, quint32 pid, const std::function<bool()> &spent );
    static MemberCheck decideMember( void *child, quint32 pid );
    static bool readNews( Child &child, const std::function<bool()> &spent );
    static bool settledNow( Child &child, const std::function<bool()> &spent );
    static bool treeAlive( const Child &child );
    static void closeTree( Child &child );
    void settle( const QString &jobId );

    void drainStdout( const QString &jobId, bool flush );
    void drainStderr( const QString &jobId, bool flush );
    void finish( const QString &jobId, int exitCode, QProcess::ExitStatus status );

    QString m_program;
    int m_maxConcurrent = 1;
    QHash<QString, Child> m_children;
    /* The job whose process->start() is on the stack, and whether it reported FailedToStart from inside it. */
    QString m_startingJobId;
    bool m_startFailed = false;
    /* r6 (adversary b5b3d699 A2): names this window's worker lock file (main.cpp takeBatchWorkerLock); new for every
     * pool, so a worker of an earlier window never shares it. */
    QString m_workerLockName;
    bool m_treeLost = false; /* r4 (adversary 247cfe7d A4): a tree was released or shut down unconfirmed */
    QStringList m_lostJobIds; /* r4 (adversary 6d317a6a A1): the jobs whose trees were; mayStartAgain refuses them */
    bool m_lostUnrecorded = false; /* r5 (adversary 9ed5ad9f A6): a lost id that could not be recorded */
};

#endif // BATCHWORKERPOOL_H
