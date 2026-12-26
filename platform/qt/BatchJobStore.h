#ifndef BATCHJOBSTORE_H
#define BATCHJOBSTORE_H

/* IN-APP-BATCH-QUEUE-1: the persistent batch queue (Phase 1).
 *
 * The queue lives in one directory (the app data dir's "batch-queue"): queue.json is the ordered job list
 * with each job's state and progress, written atomically on every change; jobs/<id>.json is the job file
 * the child `MLVApp --batch --job ... --progress-json` runs (the same document the CLI reads, via
 * batch_job); jobs/<id>/ holds the per-clip receipts the GUI wrote for it.
 *
 * Widget-free and QtCore-only, so the console suite tests the state machine and the progress arithmetic
 * (per-job frames, fps, ETA; the cumulative bar weighted by frames) without a window. */

#include "../../src/batch/BatchTypes.h"

#include <QByteArray>
#include <QFile>
#include <QJsonArray>
#include <QJsonObject>
#include <QList>
#include <QMap>
#include <QSet>
#include <QString>

enum class QueuedJobState { Queued, Running, Paused, Done, Failed, Cancelled };

struct QueuedJob
{
    BatchJob job;
    QueuedJobState state = QueuedJobState::Queued;

    /* Progress across all the job's clips. framesTotal starts as the GUI's estimate (the receipt's cut
     * range) and is replaced by the child's own totals as its frame events arrive. */
    qint64 framesDone = 0;
    qint64 framesTotal = 0;
    double fps = 0.0;
    qint64 etaMs = -1;
    int exitCode = -1;
    QString message;
    /* INAPP-BATCH-SPLIT-C-GUI-1 (sol r8b A3): the job has written, or may have written, into its output (it was
     * started, or it was read back with frames done). Persisted, and kept through resume, retry and reorder, so
     * the job stays the owner of that output name until it is removed. */
    bool outputClaimed = false;
    /* IN-APP-BATCH-GPU-EXPORT-GATE-1: asked for GPU export. It is used only while a GPU export proof is valid
     * for this machine (BatchManager::gpuExportAllowed); otherwise the job runs on the CPU. */
    bool gpuExport = false;

    /* Run-local (not persisted): per-clip counts, the rate window, and any CPU fallback reason of the current child. */
    QString gpuFallbackReason;
    QMap<QString, qint64> clipDone;
    QMap<QString, qint64> clipTotal;
    int clipOccurrence = 0; /* sol r4b A7: FILE events seen in this run; keys clipDone/clipTotal */
    /* INAPP-BATCH-SPLIT-C-GUI-1 (sol r8b A1): the current occurrence has had its FILE and no DONE or FAIL yet. A
     * DONE or FAIL that arrives with no clip open (the clip failed in its setup, before FILE) is a clip of its
     * own, so it never settles the clip before it. */
    bool clipOpen = false;
    /* INAPP-BATCH-GUI-HARDENING-1 r2 (sol B5): a FILE event arrived in this run. Before the first FILE, FRAME and RESUME
     * are keyed by clip name (as before this card), and a DONE or FAIL settles that name when it holds progress. */
    bool clipFileSeen = false;
    QMap<QString, qint64> clipCredit; /* sol r5 A3: frames a resumed clip already had on disk */
    /* r4 B3 (adversary r2 A2): frames each clip's FRAME events reported in this run, the only source of the rate.
     * Work an earlier run left on disk (a resume credit, a clip RESUME found already complete and DONE skipped=N)
     * counts toward framesDone, never toward fps or ETA. */
    QMap<QString, qint64> clipProcessed;
    /* r4 B4 (adversary r2 A4): clips whose count a DONE or FAIL line settled at what was committed. Any other
     * clip's count is provisional (FRAME events are queued, not written, frames). */
    QSet<QString> clipSettled;
    qint64 estimateTotal = 0;
    qint64 rateStartMs = -1;
    qint64 rateStartFrames = 0;
};

class BatchJobStore
{
public:
    static constexpr const char *kSchema = "mlvapp.batch-queue/1";

    explicit BatchJobStore( const QString &directory );

    QString directory() const { return m_directory; }
    QString queueFilePath() const;
    QString jobFilePath( const QString &id ) const;
    QString receiptPathFor( const QString &id, int clipIndex ) const;

    /* Load queue.json. A job that was Running when the app stopped comes back Paused (it resumes with
     * --resume). A missing file is an empty queue, not an error; r16 item 10: one that is not a regular file (a
     * folder, a FIFO) is refused before it is opened, with an error that says "is not a regular file". */
    bool load( QString *error );
    /* Write queue.json atomically. */
    bool save( QString *error ) const;
    /* Write jobs/<id>.json for a job (atomically). */
    bool writeJobFile( const QueuedJob &job, QString *error ) const;

    QString newJobId();

    int count() const { return m_jobs.size(); }
    const QueuedJob &at( int index ) const { return m_jobs.at( index ); }
    const QList<QueuedJob> &jobs() const { return m_jobs; }
    /* r5 A3: ids compare without case (sameJobId), as Windows storage compares the files they name */
    int indexOf( const QString &id ) const;
    QueuedJob *find( const QString &id );
    /* r5 A3: a listed job or an entry kept verbatim (m_unreadable) has this id, ignoring case: its files are in use */
    bool idInUse( const QString &id ) const;
    /* r8 A2: jobs/<id> or jobs/<id>.json is already on disk (ignoring case); newJobId never returns such an id */
    bool idTakenOnDisk( const QString &id ) const;
    /* INAPP-BATCH-GUI-HARDENING-1 r2 (sol B3): the job document of every entry kept verbatim whose "job" still reads.
     * Such an entry is not listed, but it may own its output, so the collision checks count it as an owner. */
    const QList<BatchJob> &keptJobs() const { return m_keptJobs; }
    /* r2 (sol B6): open path for reading only when it is a regular file, deciding on the OPENED file (POSIX: a
     * non-blocking open, then fstat), so a FIFO swapped in after any earlier check is refused and never waited on. */
    static bool openRegularFileForRead( const QString &path, QFile *file, QString *error );
    static bool sameJobId( const QString &a, const QString &b );

    /* Append a job (Queued, with framesTotal = estimatedFrames). The id must be set and unique. */
    bool add( const BatchJob &job, qint64 estimatedFrames, QString *error );
    bool remove( const QString &id );
    /* Put a removed job back at index (clamped), for a removal whose save failed. */
    void insert( int index, const QueuedJob &job );
    /* Move a job by delta places; false at the ends. */
    bool move( const QString &id, int delta );

    /* The first Queued job in queue order, or empty. */
    QString nextQueued() const;

    /* Fold one --progress-json event of the job's child into its progress. True when something visible
     * changed. */
    static bool applyEvent( QueuedJob *job, const QJsonObject &event );
    /* Reset run-local progress before a (re)start. */
    static void resetRun( QueuedJob *job );
    /* r4 B4: the child ended without settling every clip (crash, non-zero exit, pause, cancel). A clip no DONE or
     * FAIL settled drops back to what is committed: its resume credit (frames an earlier run wrote), else 0; the
     * job's totals follow. Settled clips keep their counts. */
    static void settleUncommitted( QueuedJob *job );

    /* The cumulative bar: frames done over frames total across every job that is not Cancelled, so a long
     * clip weighs more than a short one. Done jobs count as complete. 0..1; r8 A3: -1 (no percent) when a job
     * still to finish has an unknown total. */
    static double cumulativeFraction( const QList<QueuedJob> &jobs );
    /* r8 A3: one job's frames done over its total, 0..1 (Done is 1); -1 when the total is unknown */
    static double frameFraction( const QueuedJob &job );
    static qint64 cumulativeFramesDone( const QList<QueuedJob> &jobs );
    static qint64 cumulativeFramesTotal( const QList<QueuedJob> &jobs );
    /* Remaining time for the queue at the current rate of the running jobs, -1 when unknown. */
    static qint64 cumulativeEtaMs( const QList<QueuedJob> &jobs );

    static QString stateName( QueuedJobState state );
    /* r16 item 6 (sol S5): *known (when given) says the name is one of the six stateName() writes; any other name
     * returns Queued with *known false */
    static QueuedJobState stateFromName( const QString &name, bool *known = nullptr );
    static bool isFinished( QueuedJobState state );
    static bool isSafeJobId( const QString &id ); /* sol r5 A2: letters, digits, '-', '_' */

private:
    /* r16 item 6 (sol S5): an entry's state, counts, exit code, flags and message, each present key of its exact kind
     * (counts integral in [0, 2^53], the exit code in the int range); false leaves the entry for m_unreadable */
    /* r2 (sol B1): rawEntry is the entry's own text; each count is decided on its literal, exactly, never on Qt's double */
    static bool readEntryFields( const QJsonObject &entry, const QByteArray &rawEntry, QueuedJob *job );

    QString m_directory;
    QList<QueuedJob> m_jobs;
    /* r2 (sol B2): the text of each m_unreadable entry, as the file held it; save() writes this, never a re-serialized
     * value, so a number Qt cannot hold exactly is not changed. Parallel to m_unreadable. */
    QList<QByteArray> m_unreadableText;
    QList<BatchJob> m_keptJobs; /* r2 (sol B3) */
    /* sol r6 A4: queue.json entries this build cannot read (not an object, a job fromJson refuses, an unsafe or
     * repeated id; r16 item 6: an unknown state, or a count, flag or message of the wrong kind). They are not
     * listed, but save() writes them back verbatim, so a save never erases them. */
    QJsonArray m_unreadable;
};

#endif // BATCHJOBSTORE_H
