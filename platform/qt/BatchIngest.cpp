#include "BatchIngest.h"

/* IN-APP-BATCH-ORCHESTRATOR-PARITY-1: port of Services/DropIngestService.cs; see the header. */

#include "BatchWatchFolder.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QPair>

namespace {

QString normalizedDir( const QString &path )
{
    return QDir::cleanPath( QDir::fromNativeSeparators( QFileInfo( path ).absoluteFilePath() ) );
}

bool sameDirectory( const QString &a, const QString &b )
{
    if( a.trimmed().isEmpty() || b.trimmed().isEmpty() ) return false;
    return normalizedDir( a ).compare( normalizedDir( b ), Qt::CaseInsensitive ) == 0;
}

BatchIngestOutcome failed( const QString &baseName, const QString &sourcePath, const QString &message )
{
    BatchIngestOutcome outcome;
    outcome.baseName = baseName;
    outcome.sourcePath = sourcePath;
    outcome.status = BatchIngestStatus::Failed;
    outcome.message = message;
    return outcome;
}

BatchIngestOutcome ingestOneClip( const QString &mainPath, const QString &targetFolder )
{
    const QFileInfo mainInfo( mainPath );
    const QString baseName = mainInfo.completeBaseName();
    if( targetFolder.trimmed().isEmpty() ) return failed( baseName, mainPath, QStringLiteral("Target folder is not configured.") );
    if( !mainInfo.isFile() ) return failed( baseName, mainPath, QStringLiteral("Dropped clip file was not found.") );

    const BatchClipFileSet set = BatchWatchRules::buildClipFileSet( mainPath );

    BatchIngestOutcome outcome;
    outcome.baseName = set.baseName;
    outcome.sourcePath = mainPath;
    outcome.spanCount = set.spanPaths.size();
    outcome.totalSizeBytes = set.totalSizeBytes;

    if( sameDirectory( mainInfo.absolutePath(), targetFolder ) )
    {
        outcome.destinationPath = mainPath;
        outcome.status = BatchIngestStatus::AlreadyInTarget;
        outcome.message = QStringLiteral("Already in the watch folder.");
        return outcome;
    }

    const QDir target( targetFolder );
    if( !QDir().mkpath( target.absolutePath() ) )
        return failed( baseName, mainPath, QStringLiteral("Could not create the target folder: %1").arg( targetFolder ) );

    QList<QPair<QString, QString>> plan;
    for( const QString &source : set.allFiles() )
    {
        if( source.isEmpty() ) continue;
        plan << qMakePair( source, target.absoluteFilePath( QFileInfo( source ).fileName() ) );
    }

    /* Check every file before the first copy, so a collision never leaves a partial clip behind. */
    for( const auto &item : plan )
    {
        if( !QFileInfo::exists( item.first ) )
            return failed( baseName, mainPath, QStringLiteral("Source file was not found: %1").arg( item.first ) );
        if( QFileInfo::exists( item.second ) )
        {
            outcome.destinationPath = item.second;
            outcome.status = BatchIngestStatus::Collision;
            outcome.message = QStringLiteral("Target already contains %1.").arg( QFileInfo( item.second ).fileName() );
            return outcome;
        }
    }

    QStringList copied;
    for( const auto &item : plan )
    {
        QFile source( item.first );
        if( !source.copy( item.second ) )   /* QFile::copy never overwrites an existing destination */
        {
            const QString why = source.errorString();
            for( int i = copied.size() - 1; i >= 0; --i ) QFile::remove( copied.at( i ) );  /* best effort */
            return failed( baseName, mainPath,
                           QStringLiteral("Copy failed for %1: %2").arg( QFileInfo( item.first ).fileName(), why ) );
        }
        copied << item.second;
    }

    outcome.destinationPath = target.absoluteFilePath( mainInfo.fileName() );
    outcome.status = BatchIngestStatus::Copied;
    outcome.message = QStringLiteral("Copied to the watch folder.");
    return outcome;
}

} // namespace

QList<BatchIngestOutcome> BatchIngest::ingestDroppedClips( const QStringList &droppedPaths,
                                                           const QString &targetFolder,
                                                           const QSet<QString> &knownKeys )
{
    QList<BatchIngestOutcome> outcomes;
    QSet<QString> known = knownKeys;
    for( const QString &dropped : droppedPaths )
    {
        if( dropped.trimmed().isEmpty() || !BatchWatchRules::isMainFile( dropped ) ) continue;

        const QString baseName = QFileInfo( dropped ).completeBaseName();
        const QString key = BatchWatchRules::clipKey( baseName );
        if( known.contains( key ) )
        {
            BatchIngestOutcome outcome;
            outcome.baseName = baseName;
            outcome.sourcePath = dropped;
            outcome.status = BatchIngestStatus::AlreadyQueued;
            outcome.message = QStringLiteral("Already queued or being ingested.");
            outcomes << outcome;
            continue;
        }

        const BatchIngestOutcome outcome = ingestOneClip( dropped, targetFolder );
        outcomes << outcome;
        if( outcome.addedToTarget() ) known.insert( key );
    }
    return outcomes;
}

QString BatchIngest::statusName( BatchIngestStatus status )
{
    switch( status )
    {
    case BatchIngestStatus::Copied:          return QStringLiteral("copied");
    case BatchIngestStatus::AlreadyInTarget: return QStringLiteral("already-in-target");
    case BatchIngestStatus::AlreadyQueued:   return QStringLiteral("already-queued");
    case BatchIngestStatus::Collision:       return QStringLiteral("collision");
    case BatchIngestStatus::Failed:          return QStringLiteral("failed");
    }
    return QStringLiteral("failed");
}
