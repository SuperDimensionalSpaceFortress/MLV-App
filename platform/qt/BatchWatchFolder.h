#ifndef BATCHWATCHFOLDER_H
#define BATCHWATCHFOLDER_H

/* IN-APP-BATCH-ORCHESTRATOR-PARITY-1: the Batch Queue's watch folder, ported from MLV Batch Orchestrator.
 *
 * Rules kept from the orchestrator (file named on each):
 *  - a clip is its main file plus its numbered span files (suffix M00..M99, two digits, any case), in the
 *    same folder, grouped by base name; spans sort case-insensitively (Services/FolderScanner.cs,
 *    BuildClipFileSet / CreateSpanPattern; Models/ClipFileSet.cs);
 *  - a clip is stable when every file's size is read twice ~1.5 s apart, nothing vanished or changed size,
 *    and then every file opens for shared read (FolderScanner.cs, IsClipSetStable / CanReadFile);
 *  - a clip is never queued twice: the key is its base name, case-insensitive, across folders
 *    (Services/OrchestratorEngine.cs, EnqueueStableClips; MainForm.cs, RunScanAndEnqueueAsync);
 *  - a late span refreshes an already-known clip's file set, keeping the spans it already had
 *    (FolderScanner.cs, RefreshClipFileSet / RefreshClipFileSetForMove; OrchestratorEngine.cs refresh path);
 *  - a file-system watcher event schedules a delayed probe (2 s), and a poll (30 s) catches missed events
 *    (MainForm.cs, ScheduleCandidateProbe / PollingTimer_Tick).
 *
 * The pure rules live in BatchWatchRules so the console suite tests them without a window or a clock.
 * BatchWatchFolder is QtCore only (QFileSystemWatcher + QTimer). */

#include <QList>
#include <QHash>
#include <QMetaType>
#include <QObject>
#include <QSet>
#include <QString>
#include <QStringList>

class QFileSystemWatcher;
class QTimer;

struct BatchClipFileSet
{
    QString mainPath;
    QStringList spanPaths;  /* sorted case-insensitively */
    QString baseName;
    qint64 totalSizeBytes = 0;

    QStringList allFiles() const;   /* main file first, then the spans */
    QString key() const;            /* BatchWatchRules::clipKey( baseName ) */
};

Q_DECLARE_METATYPE( BatchClipFileSet )

namespace BatchWatchRules
{
    /* The size the stability check records for a file that is missing or unreadable. */
    constexpr qint64 kMissingSize = -1;

    /* True when the path's suffix is the clip suffix (compared without the dot, case-insensitively). */
    bool isMainFile( const QString &path );

    /* True when fileName is baseName + "." + M + two digits (any case). Anchored: "A001_2.M00" is not a
     * span of "A001". (FolderScanner.cs, IsSpanForBaseName) */
    bool isSpanForBaseName( const QString &fileName, const QString &baseName );

    /* The de-duplication key for a base name: case-folded. */
    QString clipKey( const QString &baseName );

    /* Pure: group a flat list of paths into clip sets, one per main file, each with the spans from the
     * same folder. Paths that are neither a main file nor a span of one are ignored; a span with no main
     * file is ignored. Output is sorted by main path, case-insensitively. totalSizeBytes is left 0. */
    QList<BatchClipFileSet> groupClips( const QStringList &paths );

    /* Pure: the stability decision. first/second are per-file sizes from the two samples (same file order);
     * openSucceeded is whether every file opened for shared read after the second sample. Stable only when
     * both samples are non-empty and the same length, no size is kMissingSize, every size is unchanged,
     * and openSucceeded. (FolderScanner.cs, IsClipSetStable) */
    bool isStable( const QList<qint64> &first, const QList<qint64> &second, bool openSucceeded );

    /* Pure: drop clips whose key is in queuedKeys, and later duplicates of a key within the list itself. */
    QList<BatchClipFileSet> filterUnqueued( const QList<BatchClipFileSet> &clips, const QSet<QString> &queuedKeys );

    /* Pure: merge the spans currently on disk into a known set. Spans already known are kept (even if not
     * listed now), new ones are appended, the result is re-sorted. Returns the spans that were added.
     * (FolderScanner.cs, RefreshClipFileSetForMove) */
    QStringList mergeLateSpans( BatchClipFileSet *known, const QStringList &currentSpanPaths );

    /* File system: list a folder and group it (FolderScanner.cs, ScanForClips). Missing folder -> empty. */
    QList<BatchClipFileSet> scanFolder( const QString &folder );

    /* File system: build one clip set from its main file, with spans and total size (BuildClipFileSet). */
    BatchClipFileSet buildClipFileSet( const QString &mainPath );

    /* File system: re-read the spans of a set in place; false if the main file is gone (RefreshClipFileSet). */
    bool refreshClipFileSet( BatchClipFileSet *set );

    /* File system: per-file sizes; kMissingSize for a file that is not there. */
    QList<qint64> captureSizes( const QStringList &files );

    /* File system: every file opens read-only. Qt opens files on Windows with read and write sharing,
     * which is the orchestrator's FileAccess.Read + FileShare.ReadWrite (CanReadFile). */
    bool canOpenAllForSharedRead( const QStringList &files );
}

class BatchWatchFolder : public QObject
{
    Q_OBJECT
public:
    static constexpr int kSampleGapMilliseconds = 1500;   /* FolderScanner.cs, Thread.Sleep(1500) */
    static constexpr int kProbeDelayMilliseconds = 2000;  /* MainForm.cs, ScheduleCandidateProbe Task.Delay(2000) */
    static constexpr int kPollMilliseconds = 30000;       /* MainForm.cs, 30-second polling timer */

    explicit BatchWatchFolder( QObject *parent = nullptr );
    ~BatchWatchFolder() override;

    void setFolder( const QString &folder );
    QString folder() const { return m_folder; }
    void setEnabled( bool enabled );
    bool isEnabled() const { return m_enabled; }

    /* Keys (BatchWatchRules::clipKey) the queue already holds; those clips are never emitted. */
    void setQueuedKeys( const QSet<QString> &keys );
    /* Let a key be emitted again (e.g. the user removed that job from the queue). */
    void forget( const QString &key );

    /* Scan now (also what the watcher and the poll call). */
    void scanNow();

signals:
    /* Each clip appears here once, after it passed the stability check. */
    void clipsReady( const QList<BatchClipFileSet> &clips );
    /* A clip already emitted gained span files; the set carries the old spans plus the new ones. */
    void clipSpansChanged( const BatchClipFileSet &clip, const QStringList &addedSpans );

private:
    struct Pending
    {
        BatchClipFileSet set;
        QList<qint64> firstSizes;
        bool refresh = false;   /* an already-emitted clip whose spans changed */
    };

    void restartWatcher();
    void onSample();

    QString m_folder;
    bool m_enabled = false;
    QFileSystemWatcher *m_watcher = nullptr;
    QTimer *m_probeTimer = nullptr;
    QTimer *m_pollTimer = nullptr;
    QTimer *m_sampleTimer = nullptr;
    QSet<QString> m_queuedKeys;
    QHash<QString, BatchClipFileSet> m_emitted;
    QHash<QString, Pending> m_pending;
};

#endif // BATCHWATCHFOLDER_H
