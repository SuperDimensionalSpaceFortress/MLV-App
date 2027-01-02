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

#include <QJsonArray>
#include <QJsonObject>
#include <QList>
#include <QMap>
#include <QSet>
#include <QString>
#include <QStringList>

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
    /* BATCH-QUEUE-IGNORES-WARNING-EVENTS-1: what the child of this run warned about. Persisted, never part of message
     * (a good end clears that, a failed one reads its reason from it). warnings holds the first different texts and the
     * newest (BatchJobStore::addWarning); warningCount counts every warning. Both are cleared by resetRun. */
    QStringList warnings;
    int warningCount = 0;

    /* Run-local (not persisted): per-clip counts, the rate window, and any CPU fallback reason of the current child. */
    QString gpuFallbackReason;
    QMap<QString, qint64> clipDone;
    QMap<QString, qint64> clipTotal;
    int clipOccurrence = 0; /* sol r4b A7: FILE events seen in this run; keys clipDone/clipTotal */
    /* INAPP-BATCH-SPLIT-C-GUI-1 (sol r8b A1): the current occurrence has had its FILE and no DONE or FAIL yet. A
     * DONE or FAIL that arrives with no clip open (the clip failed in its setup, before FILE) is a clip of its
     * own, so it never settles the clip before it. */
    bool clipOpen = false;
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
    /* BATCH-QUEUE-IGNORES-WARNING-EVENTS-1: a job keeps at most this many different warning texts, each this long */
    static constexpr int kMaxWarnings = 4;
    static constexpr int kMaxWarningChars = 1000;

    explicit BatchJobStore( const QString &directory );

    QString directory() const { return m_directory; }
    QString queueFilePath() const;
    QString jobFilePath( const QString &id ) const;
    QString receiptPathFor( const QString &id, int clipIndex ) const;

    /* Load queue.json. A job that was Running when the app stopped comes back Paused (it resumes with
     * --resume). A missing file is an empty queue, not an error. */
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

    /* Count one warning and keep its text if it is new: the first different texts stay and the last place holds the
     * newest different one (a text that comes again is counted and keeps its place). A long text is cut in its middle,
     * because a path with its file name stands at the end, and a mark of the whole text stands at the cut, so two long
     * texts are the same one only if all of them is. */
    static void addWarning( QueuedJob *job, const QString &text );
    /* BATCH-QUEUE-IGNORES-WARNING-EVENTS-1: the text of a job's Message cell in the panel, and its tooltip: the
     * message, then the warnings if there are any. The cell is plain text; the tooltip with warnings is rich text with
     * the message and the warnings escaped. */
    static QString rowText( const QueuedJob &job );
    static QString rowToolTip( const QueuedJob &job );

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
    static QueuedJobState stateFromName( const QString &name );
    static bool isFinished( QueuedJobState state );
    static bool isSafeJobId( const QString &id ); /* sol r5 A2: letters, digits, '-', '_' */

private:
    QString m_directory;
    QList<QueuedJob> m_jobs;
    /* sol r6 A4: queue.json entries this build cannot read (not an object, a job fromJson refuses, an unsafe or
     * repeated id). They are not listed, but save() writes them back verbatim, so a save never erases them. */
    QJsonArray m_unreadable;
};

#endif // BATCHJOBSTORE_H
