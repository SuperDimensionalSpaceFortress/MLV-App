#ifndef BATCHWORKERPOOL_H
#define BATCHWORKERPOOL_H

/* IN-APP-BATCH-QUEUE-1: one child `MLVApp --batch --job <file> --progress-json` per job.
 *
 * Process isolation is the point: a crash, a hang or an out-of-memory in one export takes down that child,
 * never the window, and the window's own decode/playback state is never shared with an export. The pool
 * only starts, reads and stops children; what a job's events mean is BatchJobStore's business. Everything
 * runs on the UI thread through QProcess signals, so nothing here blocks. */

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
     * jobHasActiveProcesses is treeAlive(); memberHandles are SYNCHRONIZE handles (Windows) of the tree's processes,
     * taken by the census (trackMembers). The kernel lowers a job's ActiveProcesses before an exiting process object
     * is signaled, so settled = no active process AND every handle signaled (Windows); elsewhere only the first
     * (public for tests). r8 (adversary f75cc0e5 A3): no handle wait starts once spent() (membersSignaled). */
    static bool treeSettled( bool jobHasActiveProcesses, const QVector<void*> &memberHandles,
                             const std::function<bool()> &spent );
    /* r8 (adversary f75cc0e5 A3): whether count members are all signaled, signaled(i) being member i's zero-time wait.
     * Stops at the first one that is not; no wait starts once spent(), and the answer is then false, also when there was
     * nothing to wait for or the last wait ended after it (r8, advisory 5e4e1ad5 A5) (public for tests). */
    static bool membersSignaled( int count, const std::function<bool( int i )> &signaled, const std::function<bool()> &spent );
    /* r7 (adversary 1159b71c A2): the release rule. A tree whose kill census did not end whole (censusLost) is never
     * gone: a member it left out may still run. It is held, like a tree whose accounting cannot be read (treeAlive), and
     * stopAndWaitAll reports it not exited. r8 (adversary 5e4e1ad5 A1/A2): nor is a tree that owes a pid: one
     * a census listed but could not decide (takeCensus owed). r15: nor one whose last census was incomplete, so censusOpen is
     * either of the two (CensusState open). Otherwise treeSettled decides (public for tests). */
    static bool treeGone( bool censusLost, bool censusOpen, bool jobHasActiveProcesses, const QVector<void*> &memberHandles,
                          const std::function<bool()> &spent );
    /* r8 (adversary f75cc0e5 A2): the kill-census latch. Returns the tree's censusLost after one more kill census that
     * ended whole or not (thisWhole), given censusLost so far and whether an earlier kill census of the tree ended whole
     * (earlierWhole). Only a kill census taken before any whole one loses the tree: a later one (finish()'s, after
     * stop()'s whole census and the kill) re-lists a tree already held and killed, like a settle() census, whose result
     * never latched either; a member only it could have seen is residual r1 (public for tests). */
    static bool killCensusLatch( bool censusLost, bool earlierWhole, bool thisWhole );
    /* r9 (adversary 9ca82620 A2): runs one census (census, a takeCensus call) and answers whether it ended whole. Nothing
     * it throws reaches a kill or a shutdown. A census that throws (out of memory in its own bookkeeping) may have
     * dropped a listed pid before it was owed, so it is not whole and it sets censusLost: like a first kill census that
     * did not end whole, the tree is then never confirmed gone, and its slot stays held. r9 (adversary e59820bd A1): the
     * census is taken as it is, never copied into a std::function (which may allocate, and would throw before the try)
     * (public for tests). */
    template <typename Census>
    static bool censusOrLost( const Census &census, bool &censusLost )
    {
        try
        {
            return census();
        }
        catch( ... )
        {
            censusLost = true; /* out of memory: a listed pid may have been dropped before it was owed */
            return false;
        }
    }
    /* r10 (adversary cb701453 A1): one census of a tree (trackMembers): takeCensus over read and hold, through
     * censusOrLost. read and hold reach takeCensus by reference (std::cref): a std::function made from a
     * std::reference_wrapper never throws ([func.wrap.func.con]), so setting up a census copies nothing and allocates
     * nothing, and an allocation that fails before anything is read can never lose the tree (public for tests). */
    template <typename Read, typename Hold>
    static bool censusOf( const Read &read, const Hold &hold, const std::function<bool()> &spent, QVector<quint32> &owed,
                          bool &censusLost )
    {
        return censusOrLost( [&]() { return takeCensus( std::cref( read ), std::cref( hold ), spent, owed ); }, censusLost );
    }
    /* r7 (adversary 1159b71c A1/A2): one census of a job, its Windows query behind read (public for tests). read lists
     * up to capacity pids into pids, sets assigned (the job's NumberOfAssignedProcesses) and answers Whole, Short
     * (ERROR_MORE_DATA: pids holds what fit) or Failed. Every pid of every read, a Short one included, is handed to hold
     * before the job is asked again with room for all (twice what it said it holds), at most censusReads reads. hold
     * answers whether it decided the pid (pidCheck). r8 (adversary 5e4e1ad5 A1/A2): owed is the tree's pids that a census
     * listed and could not decide (an open denied, a membership unread, a check that threw or was cut short). Every owed
     * pid is handed to hold again on every attempt, listed or not, and leaves owed only once decided; an undecided pid
     * joins it. A pid that leaves the job's list is not decided by that, since it may be exiting and still unsignaled.
     * r8 (adversary 5b052375 A2, 5e4e1ad5 A3): a Failed read, a read that throws, or a Whole read that leaves a pid owed is
     * asked again (same capacity) while attempts remain, so a query, an allocation or an open that fails once does not
     * lose the tree; a hold that throws leaves its pid owed. Returns true when a read ended Whole (the job's list was
     * whole) and the wait was not spent when the census ended (r8, advisory 5b052375 A3); what it could not decide stays
     * in owed either way. No read and no hold starts once spent(). r9 (adversary 9ca82620 A1): the owed are checked also
     * on an attempt whose read failed or threw. A3: every pid of an attempt (the owed, then what its read listed) is owed
     * before its first hold, and nothing more is recorded once spent(): a read that ends after the wait hands its pids to
     * owed and the census ends; a hold cut short, or one that ends after the wait, ends it with owed as it was before the
     * holds (a pid already decided in that attempt is then checked again by the next census). A2: what its own
     * bookkeeping throws is left to the caller (censusOrLost). r9 (adversary e59820bd A3): spent() is asked before each
     * pid an attempt unites (a deadline met there ends the census as a late read does) and before owed is published.
     * r9 (adversary 58774617 A3): the census gives pids room for capacity before it asks spent() and calls read, so the
     * read's only setup is its own query buffer and collecting a list never allocates; a reserve that throws counts as a
     * failed read. r10 (adversary cb701453 A1): nothing it records after the read allocates either: the same setup gives
     * owed (a late read's hand-over), the union and the undecided room for every pid the attempt may hold. Should the
     * union still throw (no room was set up), the read's pids are handed to owed and the job is asked again; should
     * recording the undecided throw, every pid of the attempt is already owed and the job is asked again. Only a hand-over
     * that throws can drop a listed pid, and that alone is left to censusOrLost. r10 (adversary 8077d1a0 A1): spent() is
     * asked before each step of that setup too, and owed is made the census's own list first (advisory A4). A2: "a read
     * ended Whole" means the last read that listed the job (Whole or Short; a Failed read lists nothing) was Whole: a
     * Short read after a Whole one proves the earlier list no longer whole, so the census is then not whole. */
    enum class CensusRead { Whole, Short, Failed };
    enum { censusReads = 4, censusFirstCapacity = 64, censusMaxCapacity = 65536 };
    static bool takeCensus( const std::function<CensusRead( quint32 capacity, QVector<quint32> &pids, quint32 &assigned )> &read,
                            const std::function<bool( quint32 pid )> &hold, const std::function<bool()> &spent,
                            QVector<quint32> &owed );
    /* r7 (adversary 2354944c A3): what one census pid's check says. opened: OpenProcess(SYNCHRONIZE |
     * PROCESS_QUERY_LIMITED_INFORMATION) gave a handle, else openError is its GetLastError(); membershipRead:
     * IsProcessInJob answered, inJob its answer. Held: a handle to a live member. Gone: ERROR_INVALID_PARAMETER, the
     * process object is freed (so it was signaled). Other: the pid now names a process outside the job (residual r2).
     * Undecided: anything else (access denied, a failed IsProcessInJob): it may be a member, so it is owed (takeCensus)
     * and the tree is not gone until a later check decides it (public for tests). */
    enum class PidCheck { Held, Gone, Other, Undecided };
    static PidCheck pidCheck( bool opened, unsigned long openError, bool membershipRead, bool inJob );
    /* r9 (adversary e59820bd A2/A4): one pid's check in a census (takeCensus's hold), its Windows calls behind seams
     * (public for tests). isHeld: a handle to it is already held. open: OpenProcess(SYNCHRONIZE |
     * PROCESS_QUERY_LIMITED_INFORMATION), nullptr with error set (GetLastError) when it fails. membership:
     * IsProcessInJob, answering whether it read the membership and setting inJob. close: CloseHandle. keep: the handle and
     * pid join the tree's members (it closes the handle itself when it throws). Answers whether the pid was decided
     * (pidCheck). No open, membership read or keep starts once spent(), and one that ends after it decides nothing (r9,
     * adversary 58774617 A2). An opened handle that is not kept is closed, also when membership throws (advisory 58774617
     * A4). r17 (sol key r16): once a step here has met the deadline, of these seams only close is still called
     * (settleTickSpent). A pid already held answers true without asking spent(); takeCensus asks it right after and then
     * records nothing. */
    static bool holdPid( quint32 pid, const std::function<bool( quint32 pid )> &isHeld,
                         const std::function<void*( quint32 pid, unsigned long &error )> &open,
                         const std::function<bool( void *handle, bool &inJob )> &membership,
                         const std::function<void( void *handle )> &close,
                         const std::function<void( void *handle, quint32 pid )> &keep,
                         const std::function<bool()> &spent );
    /* r11 (adversary f6ae05a8 A2): holdPid's keep in a census (trackMembers). The handle joins members, then its pid joins
     * memberPids; a throw closes the handle and leaves neither (r9, advisory 5b052375 A4). spent() is asked before each
     * append, so no append starts once the wait is spent (one that ends after it is the last): a handle not kept is taken
     * out of members if it was in, and closed, and holdPid then answers not decided, so the pid stays owed (public for
     * tests). */
    static void keepMember( QVector<void*> &members, QVector<quint32> &memberPids, void *handle, quint32 pid,
                            const std::function<void( void *handle )> &close, const std::function<bool()> &spent );
    /* What is left of one child's stopAndWaitAll wait once elapsedMs of it are spent: the child's process wait and its
     * tree wait share the one waitMs (public for tests). */
    static int treeWaitBudgetMs( int waitMs, qint64 elapsedMs );
    /* Polls probe until it reports the tree gone, inside what is left of waitMs on the child's clock (elapsedMs, whole
     * ms rounded up). No probe starts once the wait is spent, and one that ends after it does not count. probe is
     * handed spent() and starts no further step once it is true, only what settleTickSpent names (r17). sleepMs
     * sleeps. Returns whether the tree was confirmed gone in time (public for tests). */
    static bool waitForTree( int waitMs, const std::function<qint64()> &elapsedMs,
                             const std::function<bool( const std::function<bool()> &spent )> &probe,
                             const std::function<void( int )> &sleepMs );
    /* r12 (adversary a3864a6e A1): the longest single wait or sleep stopAndWaitAll asks for (waitProcess, waitForTree), and
     * how long a settle() tick may start census steps and handle waits (settleTickSpent, which states when they end). */
    enum { waitSliceMs = 10, settleTickMs = 10 };
    /* r12 (adversary a3864a6e A1): stopAndWaitAll's process wait. waitFor(ms) waits up to ms for the child's process and
     * answers whether it has ended. Each call is handed at most waitSliceMs of what is left of waitMs on the child's clock
     * (elapsedMs), sampled right before it, and none starts once nothing is left. No code can stop a call its thread
     * starts late (descheduled between that sample and the call): such a call then asks for at most waitSliceMs from when
     * the thread resumed, never the whole budget it sampled later. r21 (sol key r20): asks for, since the system may wake a
     * wait or a sleep later than asked. On Windows waitFor waits on the process handle, so no pipe work of Qt is in it;
     * elsewhere it is QProcess::waitForFinished, which has no untimed pipe wait there (Qt 6.10.2). Returns whether a wait
     * saw the process end (public for tests). */
    static bool waitProcess( int waitMs, const std::function<qint64()> &elapsedMs, const std::function<bool( int ms )> &waitFor );
    /* r24 (review of c20fb4b2, A1): stopAndWaitAll's answer for one child. The tree must be confirmed, and the worker's end
     * seen by its own wait or by that tree, which says so only if it held the worker (heldPids) (public for tests). */
    static bool childEnded( bool waitSawEnd, bool treeConfirmed, const QVector<quint32> &heldPids, quint32 workerPid );
    /* r12 (adversary a3864a6e A2): settle() runs on the UI thread, once per timer tick. Its census and its member waits
     * are handed this as spent(), tickElapsedMs being the tick's own clock (whole ms, rounded up). r17 (sol key r16), the
     * bound: they end by settleTickMs (the deadline), plus the one step that started before it (a native call, or a lookup
     * or an allocation of the census's own), plus the cleanup of what that step left. No census query, open, membership
     * read or handle wait starts after the deadline: spent() is asked right before each. r19: the tick's first query,
     * treeAlive's job accounting query, is not asked; it starts right after the tick's clock does. (A thread descheduled
     * before any of these starts it late, see waitProcess.) The cleanup is one of these two, or neither, never both:
     *  - one CloseHandle, when an open, a membership read or a keep ended late or threw: its pid is already owed (holdPid,
     *    keepMember);
     *  - one append to owed of the pids already copied from the job's list, at most one list, when the reading or the
     *    uniting of that list met the deadline (handOver).
     * r18 (adversary 0358f282 A1/A2): beside it the census runs only the GetLastError of a late failed query or open
     * (trackMembers) and bookkeeping in memory, no other native call, no lookup and no other append: a handle just
     * appended whose pid will not follow is taken out of members again (keepMember), a list a late query wrote gets its
     * bounds (trackMembers), the read position moves past the pids copied (readList), incomplete is set (runCensus), and
     * the census's temporary lists are freed.
     * The shutdown wait's census has the same bound at its own deadline. A census cut short keeps every pid it had not
     * decided owed (takeCensus), and the next tick asks again. r12 (adversary ab7a74ac A3): the release that follows a tick
     * which confirmed the tree gone within its budget (closing the held handles and the job, then jobFinished) is not a
     * census step and is not inside that bound; it runs once per job (public for tests). */
    static bool settleTickSpent( qint64 tickElapsedMs );
    /* r12 (adversary ab7a74ac A1): what the Windows census read collects once its JobObjectBasicProcessIdList query has
     * returned. queried: the query succeeded (the list is whole); else error is its GetLastError() (ERROR_MORE_DATA: the
     * list is short). count and ids are the list (NumberOfProcessIdsInList, ProcessIdList), assignedNow its
     * NumberOfAssignedProcesses. At most capacity pids are appended to pids, and spent() is asked before each append and
     * once after the last: a query that ended after the wait collects nothing (Failed), and no append starts once the wait
     * is spent. r12 (adversary b321b1b4 A2): a list cut after its first append answers Short and keeps what it collected,
     * which takeCensus then hands to owed, so a collected pid is never dropped. r15: nor is one it did not
     * collect, which stays unread in the tree's list (CensusState) (public for tests). */
    static CensusRead listedPids( bool queried, unsigned long error, quint32 count, const quintptr *ids, quint32 assignedNow,
                                  quint32 capacity, QVector<quint32> &pids, quint32 &assigned,
                                  const std::function<bool()> &spent );
    /* r12 (adversary ab7a74ac A2): takeCensus's hand-over of a read's pids to owed once the wait is spent (a late read, a
     * union cut short or out of memory). r13 (adversary ba7e2e4d A1): the list is appended as it is, with no lookup, so
     * nothing searches owed once the wait is spent; a pid it repeats is removed by the next census's setup (dedupOwed),
     * before its read, so owed holds at most its distinct pids plus one list and cannot grow across censuses cut short at
     * the same step. Its room was set up before the read (takeCensus), so it allocates only where that setup failed
     * (public for tests). */
    static void handOver( QVector<quint32> &owed, const QVector<quint32> &pids );
    /* r13 (adversary ba7e2e4d A1): takeCensus's setup step, after owed is made the census's own list and before the read:
     * owed is compacted in place to each pid once, in first-seen order. spent() is asked before each pid's lookup and
     * between a lookup that finds a new pid and its write, so no step starts once the wait is spent; a cut leaves owed as
     * long as it was and holding every pid it held. It never allocates. Answers whether it ran to the end (public for
     * tests). */
    static bool dedupOwed( QVector<quint32> &owed, const std::function<bool()> &spent );
    /* r15 (sol key r14): what a tree's censuses have left open, one per child (public for tests). listed is the list the
     * last query wrote, its pids at nextUnread to unreadEnd not yet read. A deadline met while a list is being read
     * therefore drops nothing and copies nothing more from it (what was copied before goes to owed, handOver): the rest is
     * still there, and the next census reads it before it asks the job again. That matters because a process that has left
     * the job's active count is in no later list, while it may still be unsignaled. incomplete: the last census, whoever
     * took it, did not end whole. */
    struct CensusState
    {
        bool lost = false; /* r7 (adversary 1159b71c A2): a kill census did not end whole; never confirmed gone */
        bool incomplete = false;
        QVector<quint32> owed; /* r8 (adversary 5e4e1ad5 A1/A2): listed by a census, not yet decided (takeCensus) */
        QVector<quintptr> listed;
        int nextUnread = 0;
        int unreadEnd = 0;
        bool open() const { return incomplete || !owed.isEmpty(); }
    };
    /* r15: asks the job for its list, with room for capacity pids: writes it into tree.listed and sets nextUnread and
     * unreadEnd to it, and assigned. Answers whether the list is whole; else error is its GetLastError(). */
    typedef std::function<bool( quint32 capacity, CensusState &tree, unsigned long &error, quint32 &assigned )> CensusQuery;
    /* r15: takeCensus's read. Asks the job only when no pid of an earlier list is unread; that rest is read as a Short list,
     * so the job is then asked again and only its own answer can end the census whole (public for tests). */
    static CensusRead readList( CensusState &tree, const CensusQuery &query, quint32 capacity, QVector<quint32> &pids,
                                quint32 &assigned, const std::function<bool()> &spent );
    /* r15: one census of a tree (trackMembers), through censusOf. It alone sets incomplete, so a census cut short or failed
     * counts the same for the kill, the shutdown wait and settle(). Returns whether it ended whole (public for tests). */
    template <typename Query, typename Hold>
    static bool runCensus( CensusState &tree, const Query &query, const Hold &hold, const std::function<bool()> &spent )
    {
        const auto read = [&]( quint32 capacity, QVector<quint32> &pids, quint32 &assigned ) {
            return readList( tree, std::cref( query ), capacity, pids, assigned, spent );
        };
        tree.incomplete = !censusOf( read, hold, spent, tree.owed, tree.lost );
        return !tree.incomplete;
    }
    /* r15: one look at a killed tree, the same for settle() and the shutdown wait. track (trackMembers) takes a census while
     * the job counts an active process, a pid is owed, or the last census was incomplete; then treeGone decides, and a tree
     * whose last census is incomplete is not gone, as one that owes a pid is not (public for tests). */
    template <typename Track>
    static bool lookAgain( const CensusState &tree, bool jobHasActiveProcesses, const Track &track,
                           const QVector<void*> &memberHandles, const std::function<bool()> &spent )
    {
        if( ( jobHasActiveProcesses || tree.open() ) && !spent() ) track();
        return treeGone( tree.lost, tree.open(), jobHasActiveProcesses, memberHandles, spent );
    }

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
        /* CI-FLAKE-BATCH-WORKER-POOL-STOP-ENCODER-WAIT-1 (Windows): SYNCHRONIZE handles of the tree's processes, and
         * their pids, from the census (trackMembers). The slot waits for each handle to be signaled. */
        QVector<void*> members;
        QVector<quint32> memberPids;
        CensusState census;
        bool killCensusWhole = false; /* r8 (adversary f75cc0e5 A2): a kill census of this tree ended whole */
        /* The child's own process ended; the job's slot is given back once the rest of its tree has ended too. */
        bool exited = false;
        int exitCode = -1;
        QProcess::ExitStatus exitStatus = QProcess::CrashExit;
    };

    /* CI-FLAKE-BATCH-WORKER-POOL-STOP-ENCODER-WAIT-1, release rule (hub ruling r7, option B). At the kill, and on each
     * settle()/stopAndWaitAll probe while the job still counts an active process, trackMembers takes a census of the
     * job (JobObjectBasicProcessIdList) and holds a SYNCHRONIZE handle to each listed pid that OpenProcess opens and
     * IsProcessInJob confirms. The slot is given back only when the job counts no active process AND every held handle
     * is signaled, the first kill census ended whole (treeGone, killCensusLatch), the last census ended whole (r15,
     * CensusState incomplete), and no listed pid is still undecided (owed; each census, also one taken once the job counts
     * no active process, checks them again); stopAndWaitAll does the same inside
     * its one waitMs per child, and starts no census step and no handle wait once that wait is spent (takeCensus,
     * membersSignaled), only what settleTickSpent names (r17).
     * ACCEPTED RESIDUALS (documented, not defects of this rule; card BATCH-WORKER-POOL-HANDLE-MEMBERSHIP-1 closes them by
     * knowing members by handle from creation):
     *  (r1) a tree member created after the last census, which can leave the active count unseen by any census;
     *  (r2) PID reuse between a census and its OpenProcess: the pid then names another process, which IsProcessInJob
     *       refuses, so it is not held (pidCheck Other). A pid whose open is denied, or whose membership cannot be
     *       read, is never taken as reuse: it is owed, and a tree that owes a pid is not gone (r7, adversary 2354944c
     *       A3; since r8 owed rather than "not whole", r9 advisory e59820bd A7);
     *  (r3) an output-alias or fresh-id restart of a job on the same output; the pool keys nothing by output.
     * Not new here, and not closed by it either: a member that had already left the active count before the first
     * census (it was exiting on its own when the kill came) is listed by no census; the base code did not wait for it
     * either. The same card closes it.
     * HELD BY DESIGN (hub ruling r7 B): a first kill census none of whose censusReads reads lists the job whole loses the
     * tree, and its slot stays held: once the kill has run, no later census can list a member that already left the
     * active count, so nothing could prove it signaled. A query that fails once is asked again (r8). A pid that stays
     * undecided (its open denied for as long as its process object lives) holds the slot until a check decides it; an
     * exited process whose object is freed answers ERROR_INVALID_PARAMETER and is then Gone. A census whose own
     * bookkeeping throws loses the tree the same way, whenever it runs (r9, censusOrLost), but since r10 (adversary
     * cb701453 A1) only one that may have dropped a listed pid: its setup copies nothing (censusOf) and an allocation
     * that fails before or after the read is a read asked again (takeCensus).
     * r12 (adversary a3864a6e A2): a settle() tick starts census steps for at most settleTickMs (settleTickSpent). A tree
     * whose checks are so slow that every tick is cut short before its census or its member waits end is held, as one
     * that owes a pid is (fail closed); a tick cut short drops nothing owed. The kill census (killTree, from stop() and
     * finish()) is not cut by a tick: it runs once per kill, and one cut short before a whole one would lose the tree. */
    static void killTree( Child &child, const std::function<bool()> &spent );
    static bool trackMembers( Child &child, const std::function<bool()> &spent );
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
};

#endif // BATCHWORKERPOOL_H
