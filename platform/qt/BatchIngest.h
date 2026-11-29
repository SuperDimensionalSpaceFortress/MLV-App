#ifndef BATCHINGEST_H
#define BATCHINGEST_H

/* IN-APP-BATCH-ORCHESTRATOR-PARITY-1: drag-drop ingest into the watch folder, ported from MLV Batch
 * Orchestrator's Services/DropIngestService.cs (IngestDroppedClips / IngestOneClip).
 *
 * Rules kept:
 *  - only dropped main clip files count; each brings its span files from its own folder
 *    (FolderScanner.BuildClipFileSet, here BatchWatchRules::buildClipFileSet);
 *  - a clip whose key is already known (queued, or ingested earlier in the same drop) is AlreadyQueued and
 *    nothing is copied;
 *  - a clip already in the target folder is AlreadyInTarget and nothing is copied;
 *  - every destination is checked BEFORE the first copy: if any file of the set already exists in the
 *    target the whole clip is a Collision and nothing is copied (refuse; never rename, never overwrite);
 *  - copies never overwrite (QFile::copy refuses an existing destination); a copy failure part-way removes
 *    what this call copied for that clip and reports Failed;
 *  - the source files are never removed.
 *
 * QtCore only; synchronous. Run it off the GUI thread for large clips. */

#include <QList>
#include <QSet>
#include <QString>
#include <QStringList>

enum class BatchIngestStatus { Copied, AlreadyInTarget, AlreadyQueued, Collision, Failed };

struct BatchIngestOutcome
{
    QString baseName;
    QString sourcePath;
    QString destinationPath;
    int spanCount = 0;
    qint64 totalSizeBytes = 0;
    BatchIngestStatus status = BatchIngestStatus::Failed;
    QString message;

    /* Copied or AlreadyInTarget: the clip is now in the target folder (DropIngestClipResult.AddedToInput). */
    bool addedToTarget() const
    {
        return status == BatchIngestStatus::Copied || status == BatchIngestStatus::AlreadyInTarget;
    }
};

namespace BatchIngest
{
    /* One outcome per dropped main file, in drop order; other dropped paths are ignored. knownKeys are
     * BatchWatchRules::clipKey values of clips already queued. */
    QList<BatchIngestOutcome> ingestDroppedClips( const QStringList &droppedPaths,
                                                  const QString &targetFolder,
                                                  const QSet<QString> &knownKeys );

    QString statusName( BatchIngestStatus status );
}

#endif // BATCHINGEST_H
