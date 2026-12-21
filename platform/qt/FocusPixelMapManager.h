/*!
 * \file FocusPixelMapManager.h
 * \author masc4ii
 * \copyright 2020
 * \brief Check and install focus pixel maps
 */

#ifndef FOCUSPIXELMAPMANAGER_H
#define FOCUSPIXELMAPMANAGER_H

#include <QObject>
#include "../../src/mlv_include.h"
#include "DownloadManager.h"
#include <QDebug>
#include <QFile>
#include <QJsonDocument>
#include <QJsonArray>
#include <QJsonObject>
#include <QList>
#include <QStringList>
#include <QTimer>
#include <QUrl>

class QNetworkAccessManager;

class FocusPixelMapManager : public QObject
{
    Q_OBJECT
public:
    explicit FocusPixelMapManager( QObject *parent = nullptr,
                                   QNetworkAccessManager *externalManager = nullptr,
                                   const QString &appDirOverride = QString(),
                                   int downloadTimeoutMs = 30000 );
    ~FocusPixelMapManager();

    bool isDownloaded( mlvObject_t *pMlvObject );
    bool isOperationInProgress( void ) const { return m_operationInProgress; }

    void checkMapAvailabilityAsync( mlvObject_t *pMlvObject );
    void downloadMapAsync( mlvObject_t *pMlvObject );
    void downloadAllMapsAsync( mlvObject_t *pMlvObject );
    void checkUpdatesAsync( void );
    void installUpdatesAsync( void );
    void cancel( void );

signals:
    void mapAvailabilityChecked( bool available, bool success );
    void downloadFinished( bool success );
    void updateCheckFinished( int updateCount, bool success );
    void updatesInstalled( int installedCount, int expectedCount, bool success );

private slots:
    void onDownloadsFinished( bool success );
    void onRequestTimeout( void );

private:
    enum class Mode {
        Idle,
        CheckAvailability,
        DownloadSingle,
        DownloadAll,
        CheckUpdates,
        InstallUpdates
    };

    enum class Step {
        None,
        FetchingCatalog,
        DownloadingFile
    };

    void startCatalogStep( Mode mode );
    void startDownloadUrl( const QUrl &url );
    void finishWithFailure( void );
    void resetOperation( void );
    QJsonArray parseMapList( bool *ok ) const;
    QString baseDir( void ) const;
    QString getMapName( mlvObject_t *pMlvObject ) const;
    void advanceDownloadQueue( void );
    QList<QUrl> collectOutdatedMapUrls( const QJsonArray &files ) const;
    int queueInstalledMapUpdates( const QJsonArray &files );
    static bool installedMapOutdated( const QString &path, const QByteArray &catalogSha );

    DownloadManager *manager;
    QTimer m_timeoutTimer;
    bool m_operationInProgress = false;
    bool m_cancelled = false;
    int m_downloadTimeoutMs = 30000;
    quint64 m_generation = 0;
    Mode m_mode = Mode::Idle;
    Step m_step = Step::None;
    QString m_appDirOverride;
    QString m_targetExactName;
    QString m_targetCameraPrefix;
    QList<QUrl> m_pendingUrls;
    // InstallUpdates only (one per URL, same order): the installed map each pending URL replaces, its catalog blob id and
    // whether it was outdated at listing (already in m_expectedCount)
    QStringList m_pendingLocalPaths;
    QList<QByteArray> m_pendingShas;
    QList<bool> m_pendingCounted;
    int m_expectedCount = 0;
    int m_installedCount = 0;
    int m_skippedCount = 0;   // r14 (adversary 475c6a5b A1): DownloadAll entries of the camera whose link names another map
    unsigned long long m_mapsSavedBefore = 0;   // r11 (adversary d79713ec A5): the manager's map count at a download's start
};

#endif // FOCUSPIXELMAPMANAGER_H
