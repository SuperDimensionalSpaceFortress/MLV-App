#include "BatchWatchFolder.h"

/* IN-APP-BATCH-ORCHESTRATOR-PARITY-1: see the header for which orchestrator file each rule came from. */

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFileSystemWatcher>
#include <QMap>
#include <QRegularExpression>
#include <QTimer>

#include <algorithm>

namespace {

bool lessCaseInsensitive( const QString &a, const QString &b )
{
    return a.compare( b, Qt::CaseInsensitive ) < 0;
}

QString pathKey( const QString &path )
{
    return QDir::cleanPath( QDir::fromNativeSeparators( path ) ).toCaseFolded();
}

const QRegularExpression &spanSuffixPattern()
{
    static const QRegularExpression pattern( QStringLiteral("^[Mm][0-9]{2}$") );
    return pattern;
}

qint64 sumSizes( const QStringList &files )
{
    qint64 total = 0;
    const QList<qint64> sizes = BatchWatchRules::captureSizes( files );
    for( qint64 size : sizes )
    {
        if( size != BatchWatchRules::kMissingSize ) total += size;
    }
    return total;
}

} // namespace

QStringList BatchClipFileSet::allFiles() const
{
    QStringList files;
    files << mainPath;
    files << spanPaths;
    return files;
}

QString BatchClipFileSet::key() const
{
    return BatchWatchRules::clipKey( baseName );
}

bool BatchWatchRules::isMainFile( const QString &path )
{
    if( path.isEmpty() ) return false;
    return QFileInfo( path ).suffix().compare( QLatin1String("mlv"), Qt::CaseInsensitive ) == 0;
}

bool BatchWatchRules::isSpanForBaseName( const QString &fileName, const QString &baseName )
{
    if( fileName.isEmpty() || baseName.isEmpty() ) return false;
    const QFileInfo info( fileName );
    if( info.completeBaseName().compare( baseName, Qt::CaseInsensitive ) != 0 ) return false;
    return spanSuffixPattern().match( info.suffix() ).hasMatch();
}

QString BatchWatchRules::clipKey( const QString &baseName )
{
    return baseName.toCaseFolded();
}

QList<BatchClipFileSet> BatchWatchRules::groupClips( const QStringList &paths )
{
    /* Files by folder, so a span only ever joins a main file from its own folder. */
    QMap<QString, QStringList> byFolder;
    QStringList mains;
    for( const QString &raw : paths )
    {
        if( raw.isEmpty() ) continue;
        const QString path = QDir::fromNativeSeparators( raw );
        byFolder[ pathKey( QFileInfo( path ).path() ) ] << path;
        if( isMainFile( path ) ) mains << path;
    }
    std::sort( mains.begin(), mains.end(), lessCaseInsensitive );

    QList<BatchClipFileSet> clips;
    for( const QString &mainPath : mains )
    {
        const QFileInfo info( mainPath );
        BatchClipFileSet set;
        set.mainPath = mainPath;
        set.baseName = info.completeBaseName();
        for( const QString &candidate : byFolder.value( pathKey( info.path() ) ) )
        {
            if( isSpanForBaseName( QFileInfo( candidate ).fileName(), set.baseName ) ) set.spanPaths << candidate;
        }
        std::sort( set.spanPaths.begin(), set.spanPaths.end(), lessCaseInsensitive );
        clips << set;
    }
    return clips;
}

bool BatchWatchRules::isStable( const QList<qint64> &first, const QList<qint64> &second, bool openSucceeded )
{
    if( first.isEmpty() || first.size() != second.size() ) return false;
    for( int i = 0; i < first.size(); ++i )
    {
        if( first.at( i ) == kMissingSize || second.at( i ) == kMissingSize ) return false;  /* vanished */
        if( first.at( i ) != second.at( i ) ) return false;                                    /* still being written */
    }
    return openSucceeded;
}

QList<BatchClipFileSet> BatchWatchRules::filterUnqueued( const QList<BatchClipFileSet> &clips,
                                                         const QSet<QString> &queuedKeys )
{
    QSet<QString> seen = queuedKeys;
    QList<BatchClipFileSet> out;
    for( const BatchClipFileSet &clip : clips )
    {
        const QString key = clip.key();
        if( key.isEmpty() || seen.contains( key ) ) continue;
        seen.insert( key );
        out << clip;
    }
    return out;
}

QStringList BatchWatchRules::mergeLateSpans( BatchClipFileSet *known, const QStringList &currentSpanPaths )
{
    QStringList added;
    if( !known ) return added;

    QSet<QString> knownKeys;
    QStringList merged;
    for( const QString &span : known->spanPaths )
    {
        if( span.isEmpty() ) continue;
        knownKeys.insert( pathKey( span ) );
        merged << span;
    }
    for( const QString &span : currentSpanPaths )
    {
        if( span.isEmpty() || knownKeys.contains( pathKey( span ) ) ) continue;
        knownKeys.insert( pathKey( span ) );
        merged << span;
        added << span;
    }
    std::sort( merged.begin(), merged.end(), lessCaseInsensitive );
    known->spanPaths = merged;
    return added;
}

QList<BatchClipFileSet> BatchWatchRules::scanFolder( const QString &folder )
{
    QList<BatchClipFileSet> clips;
    if( folder.isEmpty() ) return clips;
    const QDir dir( folder );
    if( !dir.exists() ) return clips;

    QStringList paths;
    const QStringList names = dir.entryList( QDir::Files | QDir::Hidden | QDir::System, QDir::NoSort );
    for( const QString &name : names ) paths << dir.absoluteFilePath( name );

    clips = groupClips( paths );
    for( BatchClipFileSet &clip : clips ) clip.totalSizeBytes = sumSizes( clip.allFiles() );
    return clips;
}

BatchClipFileSet BatchWatchRules::buildClipFileSet( const QString &mainPath )
{
    const QFileInfo info( mainPath );
    const QDir dir( info.absolutePath() );
    BatchClipFileSet set;
    set.mainPath = QDir::fromNativeSeparators( mainPath );
    set.baseName = info.completeBaseName();
    const QStringList names = dir.entryList( QDir::Files | QDir::Hidden | QDir::System, QDir::NoSort );
    for( const QString &name : names )
    {
        if( isSpanForBaseName( name, set.baseName ) ) set.spanPaths << dir.absoluteFilePath( name );
    }
    std::sort( set.spanPaths.begin(), set.spanPaths.end(), lessCaseInsensitive );
    set.totalSizeBytes = sumSizes( set.allFiles() );
    return set;
}

bool BatchWatchRules::refreshClipFileSet( BatchClipFileSet *set )
{
    if( !set || set->mainPath.isEmpty() || !QFileInfo::exists( set->mainPath ) ) return false;
    const BatchClipFileSet fresh = buildClipFileSet( set->mainPath );
    set->spanPaths = fresh.spanPaths;
    set->totalSizeBytes = fresh.totalSizeBytes;
    return true;
}

QList<qint64> BatchWatchRules::captureSizes( const QStringList &files )
{
    QList<qint64> sizes;
    for( const QString &path : files )
    {
        const QFileInfo info( path );   /* a fresh QFileInfo per sample: no cached size */
        sizes << ( info.exists() && info.isFile() ? info.size() : kMissingSize );
    }
    return sizes;
}

bool BatchWatchRules::canOpenAllForSharedRead( const QStringList &files )
{
    if( files.isEmpty() ) return false;
    for( const QString &path : files )
    {
        QFile file( path );
        if( !file.open( QIODevice::ReadOnly ) ) return false;
        file.close();
    }
    return true;
}

/* ---------------------------------------------------------------------------------------------------- */

BatchWatchFolder::BatchWatchFolder( QObject *parent )
    : QObject( parent )
    , m_probeTimer( new QTimer( this ) )
    , m_pollTimer( new QTimer( this ) )
    , m_sampleTimer( new QTimer( this ) )
{
    m_probeTimer->setSingleShot( true );
    m_probeTimer->setInterval( kProbeDelayMilliseconds );
    connect( m_probeTimer, &QTimer::timeout, this, &BatchWatchFolder::scanNow );

    m_pollTimer->setInterval( kPollMilliseconds );
    connect( m_pollTimer, &QTimer::timeout, this, [this]() {
        if( m_watcher && m_watcher->directories().isEmpty() ) restartWatcher();  /* folder came back */
        scanNow();
    } );

    m_sampleTimer->setSingleShot( true );
    m_sampleTimer->setInterval( kSampleGapMilliseconds );
    connect( m_sampleTimer, &QTimer::timeout, this, &BatchWatchFolder::onSample );
}

BatchWatchFolder::~BatchWatchFolder() = default;

void BatchWatchFolder::setFolder( const QString &folder )
{
    if( folder == m_folder ) return;
    m_folder = folder;
    m_pending.clear();
    m_sampleTimer->stop();
    if( m_enabled )
    {
        restartWatcher();
        scanNow();
    }
}

void BatchWatchFolder::setEnabled( bool enabled )
{
    if( enabled == m_enabled ) return;
    m_enabled = enabled;
    if( enabled )
    {
        restartWatcher();
        m_pollTimer->start();
        scanNow();
    }
    else
    {
        m_probeTimer->stop();
        m_pollTimer->stop();
        m_sampleTimer->stop();
        m_pending.clear();
        delete m_watcher;
        m_watcher = nullptr;
    }
}

void BatchWatchFolder::setQueuedKeys( const QSet<QString> &keys )
{
    m_queuedKeys = keys;
}

void BatchWatchFolder::forget( const QString &key )
{
    m_queuedKeys.remove( key );
    m_emitted.remove( key );
    m_pending.remove( key );
}

void BatchWatchFolder::restartWatcher()
{
    delete m_watcher;
    m_watcher = nullptr;
    if( m_folder.isEmpty() || !QDir( m_folder ).exists() ) return;
    m_watcher = new QFileSystemWatcher( this );
    m_watcher->addPath( m_folder );
    /* Any add / rename / size change restarts the probe delay, so a burst of events is one scan. */
    connect( m_watcher, &QFileSystemWatcher::directoryChanged, m_probeTimer, [this]() { m_probeTimer->start(); } );
}

void BatchWatchFolder::scanNow()
{
    if( !m_enabled || m_folder.isEmpty() ) return;

    const QList<BatchClipFileSet> clips = BatchWatchRules::scanFolder( m_folder );
    for( const BatchClipFileSet &clip : clips )
    {
        const QString key = clip.key();
        if( key.isEmpty() ) continue;

        auto pending = m_pending.constFind( key );
        if( pending != m_pending.constEnd() && pending->set.allFiles() == clip.allFiles() ) continue;  /* sampling */

        if( m_emitted.contains( key ) )
        {
            /* Already emitted: only a span it does not have yet matters. */
            BatchClipFileSet merged = m_emitted.value( key );
            if( BatchWatchRules::mergeLateSpans( &merged, clip.spanPaths ).isEmpty() ) continue;
            Pending refresh;
            refresh.set = clip;
            refresh.firstSizes = BatchWatchRules::captureSizes( clip.allFiles() );
            refresh.refresh = true;
            m_pending.insert( key, refresh );
            continue;
        }
        if( m_queuedKeys.contains( key ) ) continue;  /* queued elsewhere (another folder, a drop, a restart) */

        Pending fresh;
        fresh.set = clip;
        fresh.firstSizes = BatchWatchRules::captureSizes( clip.allFiles() );
        m_pending.insert( key, fresh );
    }

    if( !m_pending.isEmpty() && !m_sampleTimer->isActive() ) m_sampleTimer->start();
}

void BatchWatchFolder::onSample()
{
    QList<BatchClipFileSet> ready;
    const QStringList keys = m_pending.keys();
    for( const QString &key : keys )
    {
        Pending &p = m_pending[ key ];
        if( !QFileInfo::exists( p.set.mainPath ) )
        {
            m_pending.remove( key );  /* vanished before the probe */
            continue;
        }

        const BatchClipFileSet now = BatchWatchRules::buildClipFileSet( p.set.mainPath );
        const QStringList files = now.allFiles();
        if( files != p.set.allFiles() )
        {
            /* A span arrived (or left) between the samples: start the two-sample check over on the new set. */
            p.set = now;
            p.firstSizes = BatchWatchRules::captureSizes( files );
            continue;
        }

        const QList<qint64> second = BatchWatchRules::captureSizes( files );
        const bool opened = BatchWatchRules::canOpenAllForSharedRead( files );
        if( !BatchWatchRules::isStable( p.firstSizes, second, opened ) )
        {
            p.firstSizes = second;  /* not stable yet: the second sample is the next check's first */
            continue;
        }

        const bool refresh = p.refresh;
        m_pending.remove( key );
        if( refresh )
        {
            BatchClipFileSet merged = m_emitted.value( key );
            const QStringList added = BatchWatchRules::mergeLateSpans( &merged, now.spanPaths );
            merged.totalSizeBytes = now.totalSizeBytes;
            m_emitted.insert( key, merged );
            if( !added.isEmpty() ) emit clipSpansChanged( merged, added );
        }
        else if( !m_emitted.contains( key ) && !m_queuedKeys.contains( key ) )
        {
            m_emitted.insert( key, now );
            ready << now;
        }
    }

    if( !ready.isEmpty() ) emit clipsReady( ready );
    if( !m_pending.isEmpty() ) m_sampleTimer->start();
}
