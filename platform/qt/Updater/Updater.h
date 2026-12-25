/*!
 * \file Updater.h
 * \author masc4ii
 * \copyright 2022
 * \brief Check for new MLVApp releases via github JSON API
 */

#ifndef UPDATER_H
#define UPDATER_H

#include <QObject>
#include "../DownloadManager.h"
#include <QFile>
#include <QJsonDocument>
#include <QJsonArray>
#include <QJsonObject>
#include <QUrl>

class QNetworkAccessManager;

class Updater : public QObject
{
    Q_OBJECT
public:
    struct VersionEntry {
        QString versionString;
        QString versionChanges;
        QString versionUpdateUrl;
    };
    typedef std::vector<VersionEntry> ChangeLog;

    explicit Updater( QObject *parent = nullptr,
                      QUrl url = QUrl(),
                      QString version = "",
                      QNetworkAccessManager *externalManager = nullptr,
                      const QString &releasesFilePath = QString() );
    ~Updater();

    void checkForUpdatesAsync( void );
    // Hands over an update that another Updater has already found: the next check reports it and makes no request.
    // An empty changelog hands over nothing.
    void setFinishedResult( const ChangeLog &changelog, const QString &downloadUrl );
    void cancel( void );
    bool isChecking( void ) const { return m_inFlight; }
    // The latest check got a usable answer. Stays true when cancel() follows the answer; a handed-over result counts.
    bool checkSucceeded( void ) const { return m_checkSucceeded; }
    ChangeLog getUpdateChangelog( void ){ return m_changelog; }
    QString getDownloadUrl( void ){ return m_downloadUrl; }

signals:
    void checkFinished( bool available, bool success );

private slots:
    void onDownloadsFinished( bool success );

private:
    QJsonArray parseReleaseList( bool *ok ) const;
    DownloadManager *m_manager;
    ChangeLog m_changelog;
    QUrl m_url;
    QString m_version;
    QString m_downloadUrl;
    QString m_releasesFilePath;
    ChangeLog m_finishedChangelog;
    QString m_finishedDownloadUrl;
    bool m_inFlight = false;
    bool m_cancelled = false;
    bool m_checkSucceeded = false;
    quint64 m_requestGeneration = 0;
};

#endif // UPDATER_H
