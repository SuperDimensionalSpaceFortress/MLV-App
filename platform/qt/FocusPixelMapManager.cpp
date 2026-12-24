/*!
 * \file FocusPixelMapManager.cpp
 * \author masc4ii
 * \copyright 2020
 * \brief Check and install focus pixel maps
 */

#include "FocusPixelMapManager.h"
#include "FpmNameValidator.h"   // r13: allowedDownloadBasenameForUrl
#include <QByteArray>
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QFileInfo>

namespace {
const char *kFocusPixelCatalogUrl = "https://api.github.com/repos/ilia3101/MLV-App/contents/pixel_maps";

// PR1140-FPM-DIALOG-CANCEL-CLEANUP-1 r13 (adversary 1e3caeb0 A3): a catalog entry's download link, only when it names the
// entry's own map (a reply is saved as its link's basename); a link that names another map, or none, is not this entry's
// map, so it is an empty (invalid) URL: never requested, and never counted as this entry's install
QUrl entryMapUrl( const QJsonObject &entry )
{
    const QUrl url( entry.value( "download_url" ).toString() );
    const QString name = entry.value( "name" ).toString();
    return !name.isEmpty() && allowedDownloadBasenameForUrl( url ) == name ? url : QUrl();
}
}

FocusPixelMapManager::FocusPixelMapManager(QObject *parent,
                                           QNetworkAccessManager *externalManager,
                                           const QString &appDirOverride,
                                           int downloadTimeoutMs)
    : QObject(parent)
    , manager(new DownloadManager(externalManager, this))
    , m_timeoutTimer(this)
    , m_downloadTimeoutMs(downloadTimeoutMs)
    , m_appDirOverride(appDirOverride)
{
    m_timeoutTimer.setSingleShot(true);
    connect(&m_timeoutTimer, &QTimer::timeout,
            this, &FocusPixelMapManager::onRequestTimeout);
    connect(manager, &DownloadManager::downloadsFinished,
            this, &FocusPixelMapManager::onDownloadsFinished);
}

FocusPixelMapManager::~FocusPixelMapManager()
{
    cancel();
}

QString FocusPixelMapManager::baseDir() const
{
    return m_appDirOverride.isEmpty()
        ? QCoreApplication::applicationDirPath()
        : m_appDirOverride;
}

bool FocusPixelMapManager::isDownloaded(mlvObject_t *pMlvObject)
{
    if( !pMlvObject ) return false;
    const QString searchName = getMapName( pMlvObject );
    const QString fileName = QString( "%1/%2" ).arg( baseDir(), searchName );
    return QFileInfo( fileName ).exists();
}

void FocusPixelMapManager::cancel()
{
    m_cancelled = true;
    ++m_generation;
    m_timeoutTimer.stop();
    const bool wasActive = m_operationInProgress;
    resetOperation();
    if( wasActive && manager )
    {
        manager->abortDownloads();
    }
}

void FocusPixelMapManager::resetOperation()
{
    m_operationInProgress = false;
    m_mode = Mode::Idle;
    m_step = Step::None;
    m_targetExactName.clear();
    m_targetCameraPrefix.clear();
    m_pendingUrls.clear();
    m_pendingNames.clear();
    m_currentName.clear();
    m_targetCredited = false;
    m_creditedNames.clear();
    m_pendingLocalPaths.clear();
    m_pendingShas.clear();
    m_pendingCounted.clear();
    m_expectedCount = 0;
    m_installedCount = 0;
}

void FocusPixelMapManager::checkMapAvailabilityAsync(mlvObject_t *pMlvObject)
{
    if( m_operationInProgress ) cancel();
    if( !pMlvObject )
    {
        emit mapAvailabilityChecked( false, false );
        return;
    }
    m_targetExactName = getMapName( pMlvObject );
    startCatalogStep( Mode::CheckAvailability );
}

void FocusPixelMapManager::downloadMapAsync(mlvObject_t *pMlvObject)
{
    if( m_operationInProgress ) cancel();
    if( !pMlvObject )
    {
        emit downloadFinished( false );
        return;
    }
    m_targetExactName = getMapName( pMlvObject );
    startCatalogStep( Mode::DownloadSingle );
}

void FocusPixelMapManager::downloadAllMapsAsync(mlvObject_t *pMlvObject)
{
    if( m_operationInProgress ) cancel();
    if( !pMlvObject )
    {
        emit downloadFinished( false );
        return;
    }
    m_targetCameraPrefix = QString( "%1" ).arg( pMlvObject->IDNT.cameraModel, 0, 16 );
    // CLEANUP-2 r1 (F1): the set succeeds iff the current clip's own map is saved
    m_targetExactName = getMapName( pMlvObject );
    startCatalogStep( Mode::DownloadAll );
}

void FocusPixelMapManager::checkUpdatesAsync()
{
    if( m_operationInProgress ) cancel();
    startCatalogStep( Mode::CheckUpdates );
}

void FocusPixelMapManager::installUpdatesAsync()
{
    if( m_operationInProgress ) cancel();
    startCatalogStep( Mode::InstallUpdates );
}

void FocusPixelMapManager::startCatalogStep( Mode mode )
{
    m_cancelled = false;
    m_operationInProgress = true;
    m_mode = mode;
    m_step = Step::FetchingCatalog;
    m_pendingUrls.clear();
    m_pendingNames.clear();
    m_currentName.clear();
    m_targetCredited = false;
    m_creditedNames.clear();
    m_pendingLocalPaths.clear();
    m_pendingShas.clear();
    m_pendingCounted.clear();
    m_expectedCount = 0;
    m_installedCount = 0;
    ++m_generation;
    startDownloadUrl( QUrl( QString::fromLatin1( kFocusPixelCatalogUrl ) ) );
}

void FocusPixelMapManager::startDownloadUrl( const QUrl &url )
{
    if( m_downloadTimeoutMs > 0 )
    {
        m_timeoutTimer.start( m_downloadTimeoutMs );
    }
    // CLEANUP-2 r1 (F1): only a name this download saves is read when it ends
    manager->takeSavedFileNames();
    manager->doDownload( url );
}

void FocusPixelMapManager::onRequestTimeout()
{
    if( !m_operationInProgress || m_cancelled )
    {
        return;
    }
    // fix iteration 1 (adversary e78bf75c A1): in All Maps a map of the set whose request times out is that map's failure
    // only, as a failed download is: its request is aborted, and the abort's downloadsFinished( false ) moves the set on
    // to its next map (onDownloadsFinished), so the clip's own map is still requested
    if( m_mode == Mode::DownloadAll && m_step == Step::DownloadingFile && manager && !manager->isDownloadReady() )
    {
        manager->abortDownloads();
        return;
    }
    const Mode mode = m_mode;
    const int installed = m_installedCount;
    const int expected = m_expectedCount;
    const bool targetCredited = m_targetCredited;
    ++m_generation;
    resetOperation();
    if( manager )
    {
        manager->abortDownloads();
    }
    switch( mode )
    {
    case Mode::CheckAvailability:
        emit mapAvailabilityChecked( false, false );
        break;
    case Mode::DownloadSingle:
    case Mode::DownloadAll:
        emit downloadFinished( targetCredited );   // CLEANUP-2 r1 (F1): a sibling's timeout does not undo the clip's map
        break;
    case Mode::CheckUpdates:
        emit updateCheckFinished( 0, false );
        break;
    case Mode::InstallUpdates:
        emit updatesInstalled( installed, expected, false );
        break;
    case Mode::Idle:
        break;
    }
}

void FocusPixelMapManager::finishWithFailure()
{
    const Mode mode = m_mode;
    const int installed = m_installedCount;
    const int expected = m_expectedCount;
    const bool targetCredited = m_targetCredited;
    resetOperation();
    switch( mode )
    {
    case Mode::CheckAvailability:
        emit mapAvailabilityChecked( false, false );
        break;
    case Mode::DownloadSingle:
    case Mode::DownloadAll:
        emit downloadFinished( targetCredited );   // CLEANUP-2 r1 (F1)
        break;
    case Mode::CheckUpdates:
        emit updateCheckFinished( 0, false );
        break;
    case Mode::InstallUpdates:
        emit updatesInstalled( installed, expected, false );
        break;
    case Mode::Idle:
        break;
    }
}

void FocusPixelMapManager::onDownloadsFinished( bool success )
{
    if( !m_operationInProgress || m_cancelled )
    {
        return;
    }
    m_timeoutTimer.stop();

    if( !success )
    {
        // CLEANUP-2 r1 (F1): in All Maps a map of the set that fails to download is not the clip's own map's failure, so
        // the set goes on with the next map; the result is whether the clip's own map was saved
        if( m_step == Step::DownloadingFile && m_mode == Mode::DownloadAll )
        {
            manager->takeSavedFileNames();
            advanceDownloadQueue();
            return;
        }
        finishWithFailure();
        return;
    }

    if( m_step == Step::FetchingCatalog )
    {
        bool parsedOk = false;
        const QJsonArray files = parseMapList( &parsedOk );
        if( !parsedOk )
        {
            finishWithFailure();
            return;
        }

        if( m_mode == Mode::CheckAvailability )
        {
            bool found = false;
            for( const QJsonValue &entry : files )
            {
                if( entry.toObject().value( "name" ).toString() == m_targetExactName )
                {
                    found = true;
                    break;
                }
            }
            resetOperation();
            emit mapAvailabilityChecked( found, true );
            return;
        }

        if( m_mode == Mode::DownloadSingle )
        {
            QUrl foundUrl;
            for( const QJsonValue &entry : files )
            {
                if( entry.toObject().value( "name" ).toString() == m_targetExactName )
                {
                    foundUrl = entryMapUrl( entry.toObject() );   // r13 (adversary 1e3caeb0 A3)
                    break;
                }
            }
            if( !foundUrl.isValid() )
            {
                finishWithFailure();
                return;
            }
            m_pendingUrls.append( foundUrl );
            m_pendingNames.append( m_targetExactName );
            m_expectedCount = 1;
            m_step = Step::DownloadingFile;
            advanceDownloadQueue();
            return;
        }

        if( m_mode == Mode::DownloadAll )
        {
            for( const QJsonValue &entry : files )
            {
                // r13 (adversary 1e3caeb0 A3): an entry whose link names another map is skipped. CLEANUP-2 r1 (F1): a
                // skipped or failed map of the set does not decide the result; the clip's own map saved does
                const QString name = entry.toObject().value( "name" ).toString();
                if( !name.startsWith( m_targetCameraPrefix ) ) continue;
                const QUrl url = entryMapUrl( entry.toObject() );
                if( !url.isValid() ) continue;
                m_pendingUrls.append( url );
                m_pendingNames.append( name );
            }
            if( m_pendingUrls.isEmpty() )
            {
                resetOperation();
                emit downloadFinished( false );
                return;
            }
            m_expectedCount = m_pendingUrls.size();
            m_step = Step::DownloadingFile;
            advanceDownloadQueue();
            return;
        }

        if( m_mode == Mode::CheckUpdates )
        {
            const QList<QUrl> outdated = collectOutdatedMapUrls( files );
            resetOperation();
            emit updateCheckFinished( outdated.size(), true );
            return;
        }

        if( m_mode == Mode::InstallUpdates )
        {
            // PR1140-FPM-DIALOG-CANCEL-CLEANUP-1 r2 (adversary d081645f A3): the whole catalog is queued in order and each
            // installed map is checked at its turn, as updateAllMaps did; one current now can be outdated by then
            // r3 (adversary d0f0204d A5): none outdated at listing still walks every entry at its turn (one can be outdated
            // by then); an empty catalog ends at once in advanceDownloadQueue with updatesInstalled( 0, 0, true )
            m_expectedCount = queueInstalledMapUpdates( files );
            m_step = Step::DownloadingFile;
            advanceDownloadQueue();
            return;
        }
        return;
    }

    if( m_step == Step::DownloadingFile )
    {
        // CLEANUP-2 r1 (F1): a download is credited to its catalog entry only when it saved that entry's own name (a reply
        // whose URL names another map, or a catalog, is not this entry's install)
        // fix iteration 1 (adversary e78bf75c A2): a save under another entry's name leaves that file holding this reply's
        // bytes, so that entry's earlier credit is void; A8: only a focus pixel map name is credited (a metadata cache
        // such as releases is not a map)
        const QStringList saved = manager->takeSavedFileNames();
        for( const QString &name : saved )
            if( name != m_currentName ) m_creditedNames.remove( name );
        if( isValidFpmName( m_currentName ) && saved.contains( m_currentName ) ) m_creditedNames.insert( m_currentName );
        m_installedCount = m_creditedNames.size();
        m_targetCredited = !m_targetExactName.isEmpty() && m_creditedNames.contains( m_targetExactName );
        advanceDownloadQueue();
    }
}

void FocusPixelMapManager::advanceDownloadQueue()
{
    while( !m_pendingUrls.isEmpty() )
    {
        const QUrl nextUrl = m_pendingUrls.takeFirst();
        const QString nextName = m_pendingNames.isEmpty() ? QString() : m_pendingNames.takeFirst();
        const QString localPath = m_pendingLocalPaths.isEmpty() ? QString() : m_pendingLocalPaths.takeFirst();
        const QByteArray catalogSha = m_pendingShas.isEmpty() ? QByteArray() : m_pendingShas.takeFirst();
        const bool counted = m_pendingCounted.isEmpty() ? true : m_pendingCounted.takeFirst();
        // PR1140-FPM-DIALOG-CANCEL-CLEANUP-1 (adversary 3d9d3918 A5, 0d187240 A4, d081645f A3): an update replaces an
        // installed map that is outdated at its turn, as the synchronous updateAllMaps checked it: one removed, unreadable
        // or current by then is skipped (not requested, recreated or counted as installed), and one that was current at
        // listing but is outdated by its turn is requested and counted as expected too
        if( m_mode == Mode::InstallUpdates )
        {
            if( !installedMapOutdated( localPath, catalogSha ) ) continue;
            if( !counted ) ++m_expectedCount;
            // r13 (adversary 1e3caeb0 A3): an outdated map whose link names another map is expected but cannot be
            // installed from that link: it is not requested, so the update reports it as not installed
            if( !nextUrl.isValid() ) continue;
        }
        m_currentName = nextName;
        startDownloadUrl( nextUrl );
        return;
    }

    const Mode mode = m_mode;
    const int installed = m_installedCount;
    const int expected = m_expectedCount;
    const bool targetCredited = m_targetCredited;
    resetOperation();
    if( mode == Mode::InstallUpdates )
    {
        emit updatesInstalled( installed, expected, installed == expected );
    }
    else
    {
        // CLEANUP-2 r1 (F1): Single Map and All Maps succeed iff the current clip's own map was saved in this operation
        emit downloadFinished( targetCredited );
    }
}

// An installed map that opens and whose Git blob id differs from the catalog's (the updateAllMaps test).
bool FocusPixelMapManager::installedMapOutdated( const QString &path, const QByteArray &catalogSha )
{
    QFile f( path );
    if( path.isEmpty() || !f.open( QFile::ReadOnly ) ) return false;
    QCryptographicHash hash( QCryptographicHash::Sha1 );
    const QByteArray header = QString( "blob %1" ).arg( f.size() ).toUtf8();
    hash.addData( header.data(), header.size() + 1 );
    hash.addData( f.readAll() );
    return hash.result().toHex() != catalogSha;
}

QList<QUrl> FocusPixelMapManager::collectOutdatedMapUrls( const QJsonArray &files ) const
{
    QList<QUrl> urls;
    for( const QJsonValue &entry : files )
    {
        const QJsonObject obj = entry.toObject();
        const QString path = QString( "%1/%2" ).arg( baseDir(), obj.value( "name" ).toString() );
        if( installedMapOutdated( path, obj.value( "sha" ).toString().toUtf8() ) )
        {
            urls.append( QUrl( obj.value( "download_url" ).toString() ) );
        }
    }
    return urls;
}

// PR1140-FPM-DIALOG-CANCEL-CLEANUP-1 r2 (adversary d081645f A3): every catalog entry in catalog order, each with the
// installed map it would replace, its catalog blob id and whether it is outdated now; returns how many are outdated now
// (the expected count, raised at a turn that finds a map outdated only by then).
int FocusPixelMapManager::queueInstalledMapUpdates( const QJsonArray &files )
{
    m_pendingUrls.clear();
    m_pendingNames.clear();
    m_pendingLocalPaths.clear();
    m_pendingShas.clear();
    m_pendingCounted.clear();
    int outdatedNow = 0;
    for( const QJsonValue &entry : files )
    {
        const QJsonObject obj = entry.toObject();
        const QString path = QString( "%1/%2" ).arg( baseDir(), obj.value( "name" ).toString() );
        const QByteArray shaJson = obj.value( "sha" ).toString().toUtf8();
        const bool outdated = installedMapOutdated( path, shaJson );
        if( outdated ) ++outdatedNow;
        m_pendingUrls.append( entryMapUrl( obj ) );   // r13 (adversary 1e3caeb0 A3): empty when it names another map
        m_pendingNames.append( obj.value( "name" ).toString() );   // CLEANUP-2 r1 (F1): credited only under this name
        m_pendingLocalPaths.append( path );
        m_pendingShas.append( shaJson );
        m_pendingCounted.append( outdated );
    }
    return outdatedNow;
}

QJsonArray FocusPixelMapManager::parseMapList( bool *ok ) const
{
    if( ok ) *ok = false;
    const QString fileName = QString( "%1/pixel_maps" ).arg( baseDir() );
    QFile file( fileName );
    if( !file.open( QIODevice::ReadOnly | QIODevice::Text ) )
    {
        qDebug() << "open paths json file failed.";
        return QJsonArray();
    }
    QJsonParseError parseError;
    const QJsonDocument doc = QJsonDocument::fromJson( file.readAll(), &parseError );
    file.close();

    if( parseError.error != QJsonParseError::NoError || doc.isNull() || !doc.isArray() )
    {
        qDebug() << "paths json file invalid.";
        return QJsonArray();
    }

    if( ok ) *ok = true;
    return doc.array();
}

QString FocusPixelMapManager::getMapName(mlvObject_t *pMlvObject) const
{
    return QString( "%1_%2x%3.fpm" ).arg( pMlvObject->IDNT.cameraModel, 0, 16 )
            .arg( pMlvObject->RAWI.raw_info.width )
            .arg( pMlvObject->RAWI.raw_info.height );
}
