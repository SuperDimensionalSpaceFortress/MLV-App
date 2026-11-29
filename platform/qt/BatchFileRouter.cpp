/* IN-APP-BATCH-ORCHESTRATOR-PARITY-1: outcome routing of a clip's source files (see BatchFileRouter.h for the
 * rules and the orchestrator files they came from). */

#include "BatchFileRouter.h"

#include <QDir>
#include <QFileInfo>
#include <QSet>
#include <QVector>

namespace {

Qt::CaseSensitivity pathCase()
{
#ifdef Q_OS_WIN
    return Qt::CaseInsensitive;
#else
    return Qt::CaseSensitive;
#endif
}

QString pathKey( const QString &path )
{
    const QString clean = QDir::cleanPath( QFileInfo( path ).absoluteFilePath() );
    return pathCase() == Qt::CaseInsensitive ? clean.toCaseFolded() : clean;
}

bool samePath( const QString &a, const QString &b )
{
    return !a.isEmpty() && !b.isEmpty() && pathKey( a ) == pathKey( b );
}

QString names( const QStringList &paths )
{
    QStringList out;
    for( const QString &p : paths ) out << QFileInfo( p ).fileName();
    return out.join( QStringLiteral(", ") );
}

} // namespace

QString BatchRouteRoots::folderFor( BatchRouteOutcome outcome ) const
{
    switch( outcome )
    {
    case BatchRouteOutcome::Processed: return processed;
    case BatchRouteOutcome::Failed:    return failed;
    case BatchRouteOutcome::Review:    return review;
    }
    return QString();
}

QString BatchFileRouter::outcomeName( BatchRouteOutcome outcome )
{
    switch( outcome )
    {
    case BatchRouteOutcome::Processed: return QStringLiteral("Processed");
    case BatchRouteOutcome::Failed:    return QStringLiteral("Failed");
    case BatchRouteOutcome::Review:    return QStringLiteral("Review");
    }
    return QString();
}

BatchFileRouter::BatchFileRouter( const QString &journalDir, BatchFileOps *ops )
    : m_journalDir( journalDir )
    , m_ops( ops ? ops : &m_realOps )
{
}

BatchRepairReport BatchFileRouter::repairOnStart()
{
    return BatchMoveJournal::repairAll( m_journalDir, *m_ops );
}

QStringList BatchFileRouter::currentSpans( const BatchClipFileSet &set )
{
    QStringList spans;
    const QStringList files = m_ops->listFiles( QFileInfo( set.mainPath ).absolutePath() );
    for( const QString &path : files )
        if( BatchWatchRules::isSpanForBaseName( QFileInfo( path ).fileName(), set.baseName ) ) spans << path;
    return spans;
}

BatchRouteResult BatchFileRouter::route( BatchClipFileSet &set, BatchRouteOutcome outcome, const BatchRouteRoots &roots,
                                         const QString &operation )
{
    BatchRouteResult res;
    const QString label = outcomeName( outcome );
    const QString dest = roots.folderFor( outcome );
    res.destinationFolder = dest;

    if( set.mainPath.isEmpty() )
    {
        res.summary = QStringLiteral("No clip file was given, so nothing was moved.");
        return res;
    }
    if( set.baseName.isEmpty() ) set.baseName = QFileInfo( set.mainPath ).completeBaseName();
    const QString clip = set.baseName;
    const QString sourceDir = QFileInfo( set.mainPath ).absolutePath();
    if( dest.isEmpty() )
    {
        res.summary = QStringLiteral("No %1 folder is set, so %2 was not moved.").arg( label, clip );
        return res;
    }

    /* Late span before the move: refresh the set, then refuse (FolderScanner.cs, RefreshAndValidateNoLateSpansForMove). */
    const BatchClipFileSet original = set;
    res.lateSpansBefore = BatchWatchRules::mergeLateSpans( &set, currentSpans( set ) );
    if( !res.lateSpansBefore.isEmpty() )
    {
        res.summary = QStringLiteral("%1 was not moved to %2: new span file(s) %3 appeared in %4 after it was queued. "
                                     "They were added to the clip; move it once the whole set has finished copying. "
                                     "Nothing was moved.")
                          .arg( clip, label, names( res.lateSpansBefore ), sourceDir );
        return res;
    }

    if( !m_ops->mkpath( dest ) )
    {
        res.summary = QStringLiteral("%1 was not moved: the %2 folder %3 could not be created. Nothing was moved.")
                          .arg( clip, label, dest );
        return res;
    }

    /* Preflight every file before anything moves (FileMovementService.cs, MoveClipSetWithJournal). */
    QStringList blockers;
    QSet<QString> destKeys;
    for( const QString &path : set.allFiles() )
    {
        BatchFileMoveResult f;
        f.source = path;
        f.destination = QDir( dest ).filePath( QFileInfo( path ).fileName() );
        f.size = m_ops->size( path );
        f.status = BatchFileMoveStatus::Planned;
        if( path.isEmpty() || !m_ops->exists( path ) )
        {
            f.status = BatchFileMoveStatus::Failed;
            f.error = QStringLiteral("the file was not found");
            blockers << QStringLiteral("%1 is missing from %2").arg( QFileInfo( path ).fileName(), sourceDir );
        }
        else if( samePath( f.source, f.destination ) )
        {
            f.status = BatchFileMoveStatus::SkippedSameDestination;
        }
        else if( m_ops->exists( f.destination ) )
        {
            f.status = BatchFileMoveStatus::Failed;
            f.error = QStringLiteral("a file with this name already exists in the destination");
            blockers << QStringLiteral("%1 already exists in %2").arg( QFileInfo( path ).fileName(), dest );
        }
        else if( m_ops->exists( f.destination + BatchMoveJournal::partialSuffix() ) )
        {
            f.status = BatchFileMoveStatus::Failed;
            f.error = QStringLiteral("a partial copy from an earlier attempt is in the way");
            blockers << QStringLiteral("a leftover partial copy %1 is in %2")
                            .arg( QFileInfo( f.destination ).fileName() + BatchMoveJournal::partialSuffix(), dest );
        }
        else if( destKeys.contains( pathKey( f.destination ) ) )
        {
            f.status = BatchFileMoveStatus::Failed;
            f.error = QStringLiteral("two files of the set have the same name");
            blockers << QStringLiteral("two files of the set are named %1").arg( QFileInfo( path ).fileName() );
        }
        destKeys.insert( pathKey( f.destination ) );
        res.files << f;
    }
    if( !blockers.isEmpty() )
    {
        for( BatchFileMoveResult &f : res.files )
            if( f.status == BatchFileMoveStatus::Planned ) f.status = BatchFileMoveStatus::NotStarted;
        res.summary = QStringLiteral("%1 was not moved to %2: %3. Nothing was moved or overwritten.")
                          .arg( clip, label, blockers.join( QStringLiteral("; ") ) );
        return res;
    }

    QList<BatchJournalFile> jfiles;
    QList<int> resultIndex;
    for( int k = 0; k < res.files.size(); ++k )
    {
        if( res.files.at( k ).status != BatchFileMoveStatus::Planned ) continue;
        BatchJournalFile jf;
        jf.source = res.files.at( k ).source;
        jf.destination = res.files.at( k ).destination;
        jf.size = res.files.at( k ).size;
        jfiles << jf;
        resultIndex << k;
    }
    if( jfiles.isEmpty() )
    {
        res.status = BatchRouteStatus::Routed;
        res.summary = QStringLiteral("%1 is already in the %2 folder %3; nothing needed to move.").arg( clip, label, dest );
        return res;
    }

    BatchMoveJournal journal( *m_ops );
    QString e;
    if( !journal.begin( m_journalDir, clip, operation, label, dest, jfiles, &e ) )
    {
        for( BatchFileMoveResult &f : res.files )
            if( f.status == BatchFileMoveStatus::Planned ) f.status = BatchFileMoveStatus::NotStarted;
        res.journalPath = journal.path();
        res.summary = QStringLiteral("%1 was not moved to %2: %3. Nothing moves without a move record, so nothing was moved.")
                          .arg( clip, label, e );
        return res;
    }
    res.journalPath = journal.path();

    const int m = jfiles.size();
    QVector<bool> copied( m, false );
    QVector<BatchFileMoveStatus> st( m, BatchFileMoveStatus::NotStarted );
    int failedAt = -1;
    QString reason;
    bool anyCopied = false;
    for( int j = 0; j < m; ++j )
    {
        BatchFileMoveResult &f = res.files[resultIndex.at( j )];
        bool usedCopy = false;
        const BatchTransferResult t = journal.transfer( j, jfiles.at( j ).source, jfiles.at( j ).destination,
                                                        BatchJournalPhase::Forward, &usedCopy, &e );
        copied[j] = usedCopy;
        f.copied = usedCopy;
        if( t == BatchTransferResult::Moved )
        {
            st[j] = BatchFileMoveStatus::Moved;
            f.status = BatchFileMoveStatus::Moved;
            anyCopied = anyCopied || usedCopy;
            continue;
        }
        /* BothRemain: identical copies in both places; marked Moved so the rollback withdraws ours. */
        st[j] = t == BatchTransferResult::BothRemain ? BatchFileMoveStatus::Moved : BatchFileMoveStatus::Failed;
        f.status = BatchFileMoveStatus::Failed;
        f.error = e;
        failedAt = j;
        reason = e;
        break;
    }

    if( failedAt < 0 )
    {
        journal.finish( BatchJournalTerminal::Committed, QString() );
        res.status = BatchRouteStatus::Routed;
        /* FileMovementService.cs, UpdateFileSetPaths. */
        set.mainPath = QDir( dest ).filePath( QFileInfo( set.mainPath ).fileName() );
        for( QString &span : set.spanPaths ) span = QDir( dest ).filePath( QFileInfo( span ).fileName() );

        /* Late span after the move: a span that showed up in the source folder while the set was moving. It is
         * left where it is (it may still be copying) and reported, never moved blind. */
        BatchClipFileSet probe = original;
        res.lateSpansAfter = BatchWatchRules::mergeLateSpans( &probe, currentSpans( original ) );

        QString text = QStringLiteral("Moved %1 (%2 file(s)) to %3: %4.").arg( clip ).arg( m ).arg( label, dest );
        if( anyCopied )
            text += QStringLiteral(" It was on another drive, so each file was copied, checked byte for byte, and only "
                                   "then removed from %1.").arg( sourceDir );
        if( !res.lateSpansAfter.isEmpty() )
            text += QStringLiteral(" Warning: new span file(s) %1 appeared in %2 during the move and were left there; "
                                   "move them into %3 next to the clip once they have finished copying.")
                        .arg( names( res.lateSpansAfter ), sourceDir, dest );
        if( !journal.healthy() )
            text += QStringLiteral(" The move record %1 could not be fully written.").arg( res.journalPath );
        res.summary = text;
        return res;
    }

    /* Roll back newest first (FileMovementService.cs catch block). */
    journal.markRollbackBegin( reason );
    QStringList errors;
    const bool allBack = journal.rollBack( jfiles, failedAt, copied, &st, &errors );
    int putBack = 0;
    for( int j = 0; j <= failedAt; ++j )
    {
        BatchFileMoveResult &f = res.files[resultIndex.at( j )];
        if( st.at( j ) == BatchFileMoveStatus::RolledBack )
        {
            if( j != failedAt ) ++putBack;
            f.status = j == failedAt ? BatchFileMoveStatus::Failed : BatchFileMoveStatus::RolledBack;
        }
        else if( st.at( j ) == BatchFileMoveStatus::RollbackSkipped || st.at( j ) == BatchFileMoveStatus::RollbackFailed )
        {
            f.status = st.at( j );
            if( !f.error.isEmpty() ) f.error += QStringLiteral(" | ");
            f.error += QStringLiteral("could not be put back");
        }
    }
    for( int j = failedAt + 1; j < m; ++j ) res.files[resultIndex.at( j )].status = BatchFileMoveStatus::NotStarted;

    if( allBack )
    {
        journal.finish( BatchJournalTerminal::RolledBack, reason );
        res.status = BatchRouteStatus::RolledBack;
        res.summary = QStringLiteral("%1 could not be moved to %2 (%3). %4 Nothing was lost or overwritten.")
                          .arg( clip, label, reason,
                                putBack == 0 ? QStringLiteral("No file had moved yet, so all are still in %1.").arg( sourceDir )
                                             : QStringLiteral("The %1 file(s) already moved were put back in %2.").arg( putBack ).arg( sourceDir ) );
    }
    else
    {
        journal.finish( BatchJournalTerminal::NeedsAttention, errors.join( QStringLiteral("; ") ) );
        res.status = BatchRouteStatus::NeedsAttention;
        res.summary = QStringLiteral("%1 could not be moved to %2 (%3), and some files could not be put back: %4. The "
                                     "clip's files may be split between %5 and %6; do not run it again until they are "
                                     "together. Move record: %7.")
                          .arg( clip, label, reason, errors.join( QStringLiteral("; ") ), sourceDir, dest, res.journalPath );
    }
    if( !journal.healthy() )
        res.summary += QStringLiteral(" The move record %1 could not be fully written.").arg( res.journalPath );
    return res;
}
