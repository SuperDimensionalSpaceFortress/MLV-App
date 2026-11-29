#ifndef BATCHMOVEJOURNAL_H
#define BATCHMOVEJOURNAL_H

/* IN-APP-BATCH-ORCHESTRATOR-PARITY-1: the move journal behind the Batch Queue's outcome routing, ported from
 * MLV Batch Orchestrator. It moves the user's ORIGINAL footage, so every rule below serves "never overwrite,
 * never lose a file".
 *
 * Rules kept from the orchestrator (file named on each):
 *  - one journal file per clip-set move, named move-journal-<local time>-<base name>-<id8>, holding the
 *    operation, the outcome folder and every file's source, destination and size, written before the first
 *    move (Services/MoveJournalService.cs, BeginJournal / BuildInitialRecords / MakeSafeFileName);
 *  - per-file states Planned, Moved, SkippedSameDestination, Failed, RolledBack, RollbackSkipped,
 *    RollbackFailed (Services/FileMovementService.cs, ClipMoveRecordStatus);
 *  - rollback walks the moved files newest first; a file whose destination exists and source does not is
 *    moved back, one already back at the source counts as rolled back, anything else is skipped as
 *    ambiguous and never touched (FileMovementService.cs, MoveClipSetWithJournal catch block);
 *  - at startup an unfinished journal is classified per file (source only, destination only, both, neither)
 *    and repaired TOWARD THE DESTINATION only when the layout is unambiguous; a file missing from both
 *    places, or present in both with no proof they are the same bytes, stops the repair and leaves every file
 *    where it is for the operator (Services/StartupRecoveryRepairService.cs, BuildRepairPlan /
 *    RepairToDestination; MoveJournalService.cs, BuildStartupRecoveryItem / DeterminePhysicalState);
 *  - a repair that fails part way rolls back the files it moved (StartupRecoveryRepairService.cs,
 *    RollBackMovedFiles).
 *
 * Format (changed from the orchestrator's rewritten JSON document, see the .cpp): JSON Lines, append-only.
 * Each record is one line, written, flushed and synced to disk before the file-system step it announces, so
 * an intent is durable before its move starts and a crash can tear at most the last line. A torn last line
 * is ignored on read (the step it announced never started, or physical state shows it finished); damage
 * anywhere else makes the journal unreadable and it is reported, never acted on.
 *
 * QtCore only. The file-system boundary is BatchFileOps so tests can fail or "crash" any single step. */

#include <QJsonObject>
#include <QList>
#include <QString>
#include <QStringList>
#include <QVector>

class QFile;

/* The file-system steps the journal and the router use. Every mutating call refuses to overwrite. */
class BatchFileOps
{
public:
    virtual ~BatchFileOps() = default;

    virtual bool exists( const QString &path ) = 0;
    virtual qint64 size( const QString &path ) = 0;              /* -1 when missing */
    virtual bool mkpath( const QString &dir ) = 0;
    virtual QStringList listFiles( const QString &dir ) = 0;     /* absolute paths of the files in dir */
    /* True only when both directories are known to be on the same volume; unknown = false (copy path). */
    virtual bool sameVolume( const QString &dirA, const QString &dirB ) = 0;
    /* Native rename that fails when `to` exists and never falls back to copying. */
    virtual bool renameNoReplace( const QString &from, const QString &to, QString *error ) = 0;
    /* Copy into a NEW file (fails when `to` exists), flushed and synced. On failure `to` is removed. */
    virtual bool copyNoReplace( const QString &from, const QString &to, QString *error ) = 0;
    /* Byte-for-byte comparison. */
    virtual bool filesEqual( const QString &a, const QString &b, QString *error ) = 0;
    virtual bool remove( const QString &path, QString *error ) = 0;
};

class BatchRealFileOps : public BatchFileOps
{
public:
    bool exists( const QString &path ) override;
    qint64 size( const QString &path ) override;
    bool mkpath( const QString &dir ) override;
    QStringList listFiles( const QString &dir ) override;
    bool sameVolume( const QString &dirA, const QString &dirB ) override;
    bool renameNoReplace( const QString &from, const QString &to, QString *error ) override;
    bool copyNoReplace( const QString &from, const QString &to, QString *error ) override;
    bool filesEqual( const QString &a, const QString &b, QString *error ) override;
    bool remove( const QString &path, QString *error ) override;
};

/* FileMovementService.cs, ClipMoveRecordStatus (NotStarted added: a file the batch never reached). */
enum class BatchFileMoveStatus { NotStarted, Planned, Moved, SkippedSameDestination, Failed, RolledBack,
                                 RollbackSkipped, RollbackFailed };

enum class BatchJournalPhase { Forward, Rollback };

/* How a journal ended. Committed: every file at the destination. RolledBack: every file back at its source.
 * NeedsAttention: files may be split or doubled; nothing more is done automatically. */
enum class BatchJournalTerminal { None, Committed, RolledBack, NeedsAttention, Acknowledged };

/* What one journaled transfer left behind. BothRemain: a cross-volume copy reached the destination but the
 * original could not be removed and the copy could not be withdrawn; the two are verified identical. */
enum class BatchTransferResult { Moved, NotMoved, BothRemain };

struct BatchJournalFile
{
    QString source;
    QString destination;
    qint64 size = -1;
};

/* A journal as read back from disk. */
struct BatchJournalRead
{
    QString path;
    bool readable = false;
    QString error;
    QString journalId;
    QString baseName;
    QString operation;
    QString outcome;
    QString destinationFolder;
    QList<BatchJournalFile> files;
    BatchJournalTerminal terminal = BatchJournalTerminal::None;
    bool rollbackBegun = false;
    QVector<bool> forwardCopyIntent;   /* a cross-volume copy toward the destination was announced */
    QVector<bool> rollbackCopyIntent;  /* a cross-volume copy back to the source was announced */
};

enum class BatchRepairAction { Completed, RolledBack, NeedsAttention, StillNeedsAttention };

struct BatchRepairItem
{
    QString journalPath;
    QString baseName;
    BatchRepairAction action = BatchRepairAction::NeedsAttention;
    QString summary;   /* plain language */
};

struct BatchRepairReport
{
    int journalsInspected = 0;
    int needsAttention = 0;
    QList<BatchRepairItem> items;   /* only journals that were unfinished or still need the operator */
    QString summary;                /* plain language; empty when nothing was unfinished */
};

class BatchMoveJournal
{
public:
    static constexpr const char *kSchema = "mlvapp.move-journal/1";

    /* Suffix of the temporary file a cross-volume copy writes before it is renamed into place. */
    static QString partialSuffix();
    static QString journalNameFilter();   /* "move-journal-*.jsonl" */

    explicit BatchMoveJournal( BatchFileOps &ops );
    ~BatchMoveJournal();
    BatchMoveJournal( const BatchMoveJournal & ) = delete;
    BatchMoveJournal &operator=( const BatchMoveJournal & ) = delete;

    /* Create a new journal file (never replaces one) and write the begin record. Nothing may move first. */
    bool begin( const QString &journalDir, const QString &baseName, const QString &operation,
                const QString &outcome, const QString &destinationFolder, const QList<BatchJournalFile> &files,
                QString *error );
    /* Reopen an existing journal to append repair records. */
    bool reopen( const QString &path, QString *error );

    QString path() const { return m_path; }
    bool isOpen() const;
    /* False once any record failed to reach the disk. */
    bool healthy() const { return m_healthy; }

    /* One journaled move of file `index` from `from` to `to`: the intent is synced first, then the move
     * (rename on one volume; copy to a partial file, verify, rename into place, remove the original across
     * volumes), then the done record. A failed step records a fail line and leaves the original in place. */
    BatchTransferResult transfer( int index, const QString &from, const QString &to, BatchJournalPhase phase,
                                  bool *usedCopy, QString *error );
    /* Remove `victim` only after proving it is byte-identical to `keep` (journaled). */
    bool removeDuplicate( int index, const QString &victim, const QString &keep, QString *error );
    /* Remove a partial copy this journal announced, only while its original still exists (journaled). */
    bool discardPartial( int index, const QString &partial, const QString &original, QString *error );

    bool markRollbackBegin( const QString &reason );
    bool markFailed( int index, BatchJournalPhase phase, const QString &error );
    bool finish( BatchJournalTerminal terminal, const QString &note );

    /* Put files [0, lastIndex] back at their sources, newest first (FileMovementService.cs rollback).
     * status/errors are indexed like `files`; copied[i] says file i was moved by a verified copy, which is
     * what allows a byte-identical duplicate at the destination to be withdrawn. True when all are back. */
    bool rollBack( const QList<BatchJournalFile> &files, int lastIndex, const QVector<bool> &copied,
                   QVector<BatchFileMoveStatus> *status, QStringList *errors );

    static BatchJournalRead read( const QString &path );
    static QStringList listJournals( const QString &journalDir );
    /* Startup: finish or roll back every unfinished journal in journalDir, report the ones that need the
     * operator. Safe to run any number of times; it decides from what is on disk. */
    static BatchRepairReport repairAll( const QString &journalDir, BatchFileOps &ops );
    /* The operator has dealt with a NeedsAttention journal; it is no longer reported. */
    static bool acknowledge( const QString &path, const QString &note, QString *error );

    static QString terminalName( BatchJournalTerminal terminal );
    static QString statusName( BatchFileMoveStatus status );

private:
    bool append( QJsonObject record, QString *error );

    BatchFileOps &m_ops;
    QFile *m_file = nullptr;
    QString m_path;
    bool m_healthy = true;
};

#endif
