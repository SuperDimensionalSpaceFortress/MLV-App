/*!
 * \file Updater.cpp
 * \author masc4ii
 * \copyright 2022
 * \brief Check for new MLVApp releases via github JSON API
 */

#include "Updater.h"
#include <QByteArray>
#include <QCollator>
#include <QCoreApplication>
#include <QDebug>

static const auto naturalSortQstringComparator = [](const QString& l, const QString& r) {
    static QCollator collator;
    collator.setNumericMode(true);
    collator.setCaseSensitivity(Qt::CaseInsensitive);
    return collator.compare(l, r) == -1;
};

Updater::Updater(QObject *parent,
                 QUrl url,
                 QString version,
                 QNetworkAccessManager *externalManager,
                 const QString &releasesFilePath)
    : QObject{parent}
    , m_manager(new DownloadManager(externalManager, this))
    , m_url(url)
    , m_version(version)
    , m_downloadUrl("")
{
    m_manager->setBodyCopyPath(releasesFilePath.isEmpty()
                                   ? QString("%1/releases").arg(QCoreApplication::applicationDirPath())
                                   : releasesFilePath);
    connect(m_manager, &DownloadManager::downloadsFinished,
            this, &Updater::onDownloadsFinished);
}

Updater::~Updater()
{
    cancel();
}

void Updater::checkForUpdatesAsync( void )
{
    if( m_inFlight )
    {
        cancel();
    }
    m_changelog.clear();
    m_downloadUrl.clear();
    m_cancelled = false;
    m_answeredOn = QDate();
    m_checkSucceeded = !m_finishedChangelog.empty();
    if( m_checkSucceeded )
    {
        m_changelog.swap( m_finishedChangelog );
        m_downloadUrl.swap( m_finishedDownloadUrl );
        emit checkFinished( true, true );
        return;
    }
    m_inFlight = true;
    ++m_requestGeneration;
    m_manager->doDownload( m_url );
}

void Updater::setFinishedResult( const ChangeLog &changelog, const QString &downloadUrl )
{
    m_finishedChangelog = changelog;
    m_finishedDownloadUrl = downloadUrl;
    m_answeredOn = QDate();
    m_checkSucceeded = !changelog.empty();
}

void Updater::cancel( void )
{
    m_cancelled = true;
    ++m_requestGeneration;
    const bool wasInFlight = m_inFlight;
    m_inFlight = false;
    if( wasInFlight && m_manager )
    {
        m_manager->abortDownloads();
    }
}

void Updater::onDownloadsFinished( bool success )
{
    if( !m_inFlight || m_cancelled )
    {
        return;
    }
    m_inFlight = false;

    if( !success )
    {
        m_changelog.clear();
        m_downloadUrl.clear();
        emit checkFinished( false, false );
        return;
    }

    bool parsedOk = false;
    // The bytes this check received itself. The file beside the app can already hold the answer of another copy.
    const QJsonArray releases = parseReleaseList( m_manager->body(), &parsedOk );
    if( !parsedOk )
    {
        m_changelog.clear();
        m_downloadUrl.clear();
        emit checkFinished( false, false );
        return;
    }

    m_changelog.clear();
    m_downloadUrl.clear();
    bool available = false;
    // An empty list has nothing to offer. A list of releases that all lack a tag says nothing about the latest version.
    bool usable = releases.isEmpty();

    for( const QJsonValue &entry : releases )
    {
        const QJsonObject obj = entry.toObject();
        const QString releaseTag = obj.value( "tag_name" ).toString();
        if( releaseTag.trimmed().isEmpty() ) continue;
        usable = true;
        if( m_version.isEmpty() ) continue;
        if( !naturalSortQstringComparator( m_version, releaseTag ) ) continue;
        if( !releaseTag.startsWith( m_version.at(0) ) ) continue;
        if( !available )
        {
            // Without a link of its own the release is on the page that belongs to the address asked.
            m_downloadUrl = obj.value( "html_url" ).toString();
            if( QUrl( m_downloadUrl ).host().isEmpty() ) m_downloadUrl = m_url.toString().replace( "api.github.com/repos/", "github.com/" );
        }
        available = true;
        m_changelog.push_back({ releaseTag,
                              obj.value( "body" ).toString(),
                              m_url.toString() });
    }

    m_checkSucceeded = usable;
    if( usable ) m_answeredOn = m_today();
    emit checkFinished( available, usable );
}

QJsonArray Updater::parseReleaseList( const QByteArray &answer, bool *ok )
{
    if( ok ) *ok = false;

    QJsonParseError parseError;
    const QJsonDocument doc = QJsonDocument::fromJson( answer, &parseError );

    if( parseError.error != QJsonParseError::NoError || doc.isNull() || !doc.isArray() )
    {
        qDebug() << "release list invalid.";
        return QJsonArray();
    }

    const QJsonArray array = doc.array();
    for( const QJsonValue &entry : array )
    {
        if( !entry.isObject() )
        {
            qDebug() << "release list contains non-object release entry.";
            return QJsonArray();
        }
    }

    if( ok ) *ok = true;
    return array;
}
