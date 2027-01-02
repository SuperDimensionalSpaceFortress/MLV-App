/*!
 * \file FocusPixelMapManager.cpp
 * \author masc4ii
 * \copyright 2020
 * \brief Check and install focus pixel maps
 */

#include "FocusPixelMapManager.h"
#include "FpmNameValidator.h"
#include "ProgramFolder.h"
#include <QByteArray>
#include <QDir>
#include <QPointer>
#include <QTemporaryFile>

namespace {
// Shared helper: waits for DownloadManager's downloadsFinished(bool) signal,
// starting the given URL's download only after the wait's connection is
// live (see SyncDownloadWaiter.h for why that ordering matters). On timeout
// or on the sender being destroyed mid-wait, aborts and reports failure --
// this bounds what used to be an unbounded polling loop that repeatedly
// pumped the Qt event queue with a finite deadline, ordered completion/cancel
// semantics, and destroyed-sender safety. It does NOT prove immunity to
// reentrancy from unrelated Qt event sources during the wait (see
// SyncDownloadWaiter.h).
bool waitForDownload(DownloadManager *manager, const QUrl &url, int timeoutMs)
{
    // Watched via QPointer, not the raw `manager` pointer: a synchronous
    // ready notification during startOp followed by the sender being
    // destroyed before startOp returns still latches result.senderDestroyed
    // (see SyncDownloadWaiter.h), and this guard is what stops the
    // downloadSuccess() call below from dereferencing a dead manager.
    QPointer<DownloadManager> guarded(manager);
    SyncDownloadWaiter waiter;
    SyncDownloadWaiter::Result result = waiter.wait(
        manager,
        [manager](std::function<void()> notify) {
            return QObject::connect(manager, &DownloadManager::downloadsFinished,
                                     [notify](bool) { notify(); });
        },
        [manager, url]() { manager->doDownload(url); },
        [manager]() { return manager->isDownloadReady(); },
        [manager]() { manager->abortDownloads(); },
        timeoutMs);
    if (result.senderDestroyed || guarded.isNull()) {
        return false;
    }
    return result.finished && guarded->downloadSuccess();
}
}

//Constructor
FocusPixelMapManager::FocusPixelMapManager(QObject *parent, QNetworkAccessManager *externalManager, const QString &appDirOverride)
    : QObject(parent)
    , m_programFolder( QDir( appDirOverride.isEmpty() ? QCoreApplication::applicationDirPath() : appDirOverride ).absolutePath() )
{
    manager = new DownloadManager( externalManager );
    manager->setFolder( m_programFolder );
    listManager = new DownloadManager( externalManager, nullptr, true );
    m_operationInProgress = false;
    m_downloadTimeoutMs = 30000;
}

//Destructor
FocusPixelMapManager::~FocusPixelMapManager()
{
    delete listManager;
    delete manager;
}

bool FocusPixelMapManager::canStoreMaps() const
{
    QTemporaryFile probe( QDir( m_programFolder ).filePath( "fpm_XXXXXX.tmp" ) );
    return probe.open();
}

bool FocusPixelMapManager::mapsAreUsed() const
{
    return isWorkingFolder( m_programFolder );
}

bool FocusPixelMapManager::isDownloaded(mlvObject_t *pMlvObject)
{
    QString searchName = getMapName( pMlvObject );
    return QFileInfo( QDir( m_programFolder ).filePath( searchName ) ).isFile();
}

//Check for fpm in repos online
bool FocusPixelMapManager::isMapAvailable(mlvObject_t *pMlvObject)
{
    SyncDownloadWaiter::ScopedOperationGuard guard(&m_operationInProgress);
    if( !guard.acquired() )
    {
        return false;
    }

    QString searchName = getMapName( pMlvObject );
    QJsonArray files = getMapList();
    if( files.empty() )
    {
        return false;
    }
    foreach( QJsonValue entry, files )
    {
        if( entry.toObject().value( "name" ).toString() == searchName && !mapUrl( entry ).isEmpty() ) return true;
    }
    return false;
}

//Download and install fpm from repos in application
bool FocusPixelMapManager::downloadMap(mlvObject_t *pMlvObject)
{
    SyncDownloadWaiter::ScopedOperationGuard guard(&m_operationInProgress);
    if( !guard.acquired() )
    {
        return false;
    }

    QString searchName = getMapName( pMlvObject );
    QJsonArray files = getMapList();
    if( files.empty() )
    {
        return false;
    }
    foreach( QJsonValue entry, files )
    {
        const QUrl url = mapUrl( entry );
        if( entry.toObject().value( "name" ).toString() == searchName && !url.isEmpty() )
        {
            return waitForDownload( manager, url, m_downloadTimeoutMs );
        }
    }
    return false;
}

//Download and install all fpm for current camera from repos in application
bool FocusPixelMapManager::downloadAllMaps(mlvObject_t *pMlvObject)
{
    SyncDownloadWaiter::ScopedOperationGuard guard(&m_operationInProgress);
    if( !guard.acquired() )
    {
        return false;
    }

    bool installed = false;
    QString searchName = QString( "%1" ).arg( pMlvObject->IDNT.cameraModel, 0, 16 );
    QJsonArray files = getMapList();
    if( files.empty() )
    {
        return false;
    }
    foreach( QJsonValue entry, files )
    {
        const QUrl url = mapUrl( entry );
        if( entry.toObject().value( "name" ).toString().startsWith( searchName ) && !url.isEmpty() )
        {
            if( waitForDownload( manager, url, m_downloadTimeoutMs ) ) installed = true;
            else return false;
        }
    }

    return installed;
}

//Update all the downloaded maps
int FocusPixelMapManager::updateAllMaps( bool justCheck )
{
    SyncDownloadWaiter::ScopedOperationGuard guard(&m_operationInProgress);
    if( !guard.acquired() )
    {
        return 0;
    }

    //No update is offered when nothing can be saved there
    if( !canStoreMaps() )
    {
        return 0;
    }

    int installed = 0;
    QJsonArray files = getMapList();
    if( files.empty() )
    {
        return 0;
    }
    foreach( QJsonValue entry, files )
    {
        const QUrl url = mapUrl( entry );
        if( url.isEmpty() ) continue;
        QString fileName = entry.toObject().value( "name" ).toString();
        QByteArray shaJson = entry.toObject().value( "sha" ).toString().toUtf8();
        QByteArray shaFile;

        QFile f( QString( "%1/%2" ).arg( m_programFolder, fileName ) );
        if( f.open(QFile::ReadOnly ) )
        {
            QCryptographicHash hash(QCryptographicHash::Sha1);
            QByteArray header = QString( "blob %1" ).arg( f.size() ).toUtf8();
            hash.addData( header.data(), header.size() + 1 );
            hash.addData( f.readAll() );
            f.close();   // Windows does not replace a file that is open
            shaFile = hash.result().toHex();

            //qDebug() << "File" << shaFile;
            //qDebug() << "Json" << shaJson;

            if( shaFile != shaJson )
            {
                if( justCheck )
                {
                    installed++;
                }
                else
                {
                    if( waitForDownload( manager, url, m_downloadTimeoutMs ) ) installed++;
                    else return installed;
                }
            }
        }
    }

    return installed;
}

//Get map list online from repos
QJsonArray FocusPixelMapManager::getMapList()
{
    // NOTE: intentionally callable while a guard from an outer function
    // (isMapAvailable/downloadMap/downloadAllMaps/updateAllMaps) is held --
    // this helper does not try to re-acquire the mutually-exclusive guard.
    QUrl url( "https://api.github.com/repos/ilia3101/MLV-App/contents/pixel_maps" );
    bool ok = waitForDownload( listManager, url, m_downloadTimeoutMs );
    if( !ok )
    {
        // Timeout, destroyed sender, or a failed request: return an empty
        // list. Do NOT fall back to a previously-downloaded/cached catalog
        // as if it were a fresh success.
        QJsonArray a;
        return a;
    }

    // The list is never a file: one from an older version beside the program is not read and not changed.
    QJsonDocument doc = QJsonDocument::fromJson( listManager->body() );

    /* JSON is invalid */
    if (doc.isNull()) {
        qDebug() << "The list of focus pixel maps is no valid JSON.";
        QJsonArray a;
        return a;
    }

    return doc.array();
}

QUrl FocusPixelMapManager::mapUrl(const QJsonValue &entry)
{
    const QString name = entry.toObject().value( "name" ).toString();
    const QUrl url( entry.toObject().value( "download_url" ).toString() );
    const bool hasServer = url.isValid() && !url.isRelative() && !url.host().isEmpty();
    return hasServer && isValidFpmName( name ) && allowedDownloadBasenameForUrl( url ) == name ? url : QUrl();
}

//Get the map name for the current clip
QString FocusPixelMapManager::getMapName(mlvObject_t *pMlvObject)
{
    QString searchName = QString( "%1_%2x%3.fpm" ).arg( pMlvObject->IDNT.cameraModel, 0, 16 )
            .arg( pMlvObject->RAWI.raw_info.width )
            .arg( pMlvObject->RAWI.raw_info.height );

    return searchName;
}
