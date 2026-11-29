#ifndef BATCHFILEROUTER_H
#define BATCHFILEROUTER_H

/* IN-APP-BATCH-ORCHESTRATOR-PARITY-1: outcome routing of a clip's source file set (the main clip file plus
 * every span) into the Processed, Failed or Review folder, ported from MLV Batch Orchestrator.
 *
 * Rules kept from the orchestrator (file named on each):
 *  - the whole set moves as one unit into the outcome folder, flat, keeping each file name
 *    (Models/ClipFileSet.cs; Services/FileMovementService.cs, MoveClipSetWithJournal);
 *  - NEVER OVERWRITE: every file is checked before the first move; a missing source or a name already taken
 *    in the destination refuses the whole set and nothing moves. No alternative name is chosen
 *    (FileMovementService.cs, preflight loop: "Destination file already exists");
 *  - a file whose destination is itself is skipped (SkippedSameDestination);
 *  - a failure part way rolls back the files already moved, newest first (FileMovementService.cs catch);
 *  - after a successful move the set's paths point at the destination (UpdateFileSetPaths);
 *  - LATE SPAN: just before moving, the source folder is re-read; a span that appeared after the clip was
 *    queued is added to the set and the move is BLOCKED, so the set is never split between folders
 *    (Services/FolderScanner.cs, RefreshAndValidateNoLateSpansForMove / LateSpanDetectedException;
 *    MainForm.cs, called before MoveClipSetWithPersistentJournal);
 *  - Processed / Failed / Review are the three outcome folders (MainForm.cs; OrchestratorConfig).
 *
 * QtCore only. Filesystem steps go through BatchFileOps (BatchMoveJournal.h) so tests can fail any step.
 * One router per thread: it does not lock. */

#include "BatchMoveJournal.h"
#include "BatchWatchFolder.h"   /* BatchClipFileSet, BatchWatchRules */

#include <QList>
#include <QString>
#include <QStringList>

enum class BatchRouteOutcome { Processed, Failed, Review };

struct BatchRouteRoots
{
    QString processed;
    QString failed;
    QString review;

    QString folderFor( BatchRouteOutcome outcome ) const;
};

struct BatchFileMoveResult
{
    QString source;
    QString destination;
    qint64 size = -1;
    BatchFileMoveStatus status = BatchFileMoveStatus::NotStarted;
    bool copied = false;   /* moved across volumes by copy + verify + delete */
    QString error;
};

enum class BatchRouteStatus
{
    Routed,          /* every file is in the outcome folder */
    Blocked,         /* refused before anything moved (collision, missing file, late span, bad input) */
    RolledBack,      /* a move failed; every file moved so far was put back */
    NeedsAttention   /* a move failed and some files could not be put back: the set may be split */
};

struct BatchRouteResult
{
    BatchRouteStatus status = BatchRouteStatus::Blocked;
    QString destinationFolder;
    QList<BatchFileMoveResult> files;
    QStringList lateSpansBefore;   /* appeared before the move: added to the set, move blocked */
    QStringList lateSpansAfter;    /* appeared in the source folder while the set was moving: left there */
    QString journalPath;           /* empty when blocked before the journal was opened */
    QString summary;               /* plain language */

    bool ok() const { return status == BatchRouteStatus::Routed; }
};

class BatchFileRouter
{
public:
    /* journalDir: where move journals live (e.g. the batch queue's "move-journal" folder). ops: the file
     * system; nullptr = the real one. */
    explicit BatchFileRouter( const QString &journalDir, BatchFileOps *ops = nullptr );
    BatchFileRouter( const BatchFileRouter & ) = delete;
    BatchFileRouter &operator=( const BatchFileRouter & ) = delete;

    /* Move every file of `set` into roots.folderFor( outcome ). On success the set's paths are updated to
     * the destination. operation is recorded in the journal (e.g. "worker_success"). */
    BatchRouteResult route( BatchClipFileSet &set, BatchRouteOutcome outcome, const BatchRouteRoots &roots,
                            const QString &operation = QString() );

    /* Call once at startup, before any new work: finish or roll back moves a crash interrupted. */
    BatchRepairReport repairOnStart();

    static QString outcomeName( BatchRouteOutcome outcome );   /* "Processed", "Failed", "Review" */

private:
    QStringList currentSpans( const BatchClipFileSet &set );

    QString m_journalDir;
    BatchRealFileOps m_realOps;
    BatchFileOps *m_ops;
};

#endif
