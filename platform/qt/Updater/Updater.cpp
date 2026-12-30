/*!
 * \file Updater.cpp
 * \author masc4ii
 * \copyright 2022
 * \brief Check for new MLVApp releases via github JSON API
 */

#include "Updater.h"
#include <QByteArray>
#include <QCollator>
#include <QDebug>
#include <QRegularExpression>

static const auto naturalSortQstringComparator = [](const QString& l, const QString& r) {
    static QCollator collator;
    collator.setNumericMode(true);
    collator.setCaseSensitivity(Qt::CaseInsensitive);
    return collator.compare(l, r) < 0;
};

Updater::Updater(QObject *parent,
                 QUrl url,
                 QString version,
                 QNetworkAccessManager *externalManager)
    : QObject{parent}
    , m_manager(new DownloadManager(externalManager, this, true))
    , m_url(url)
    , m_version(version)
    , m_downloadUrl("")
{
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
    const bool wasInFlight = m_inFlight;
    m_inFlight = false;
    if( wasInFlight && m_manager )
    {
        // The answer has come and only its result still waits, which is not reported any more. Without an update in it the
        // answer keeps its success and its day. An update in it was never shown: that check does not count, and nothing
        // of it is left, so a startup check that is owed stays owed and finds the update again.
        if( m_manager->resultWaits() && readAnswer( m_manager->downloadSuccess() ) )
        {
            m_changelog.clear();
            m_downloadUrl.clear();
            m_checkSucceeded = false;
            m_answeredOn = QDate();
        }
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
    const bool available = readAnswer( success );
    emit checkFinished( available, m_checkSucceeded );
}

// Takes over what the answer says, and returns whether it has an update.
bool Updater::readAnswer( bool received )
{
    m_changelog.clear();
    m_downloadUrl.clear();
    m_checkSucceeded = false;
    if( !received ) return false;

    bool parsedOk = false;
    const QJsonArray releases = parseReleaseList( m_manager->body(), &parsedOk );
    if( !parsedOk ) return false;

    bool available = false;
    // An empty list has nothing to offer. A list without one version in its tags says nothing about the latest one.
    bool usable = releases.isEmpty();

    for( const QJsonValue &entry : releases )
    {
        const QJsonObject obj = entry.toObject();
        const QString releaseTag = obj.value( "tag_name" ).toString();
        if( !releaseTag.contains( QRegularExpression( "[0-9]" ) ) ) continue;
        usable = true;
        if( m_version.isEmpty() ) continue;
        if( !naturalSortQstringComparator( m_version, releaseTag ) ) continue;
        if( !releaseTag.startsWith( m_version.at(0) ) ) continue;
        if( !available )
        {
            // Without a web address of its own the release is on the page that belongs to the address asked.
            m_downloadUrl = obj.value( "html_url" ).toString();
            const QUrl link( m_downloadUrl );
            if( !link.isValid() || link.host().isEmpty() || ( link.scheme() != "https" && link.scheme() != "http" ) ) m_downloadUrl = m_url.toString().replace( "api.github.com/repos/", "github.com/" );
        }
        available = true;
        m_changelog.push_back({ releaseTag,
                              obj.value( "body" ).toString(),
                              m_url.toString() });
    }

    m_checkSucceeded = usable;
    // Not today: midnight can pass while the result waits for its turn, and during the parsing.
    if( usable ) m_answeredOn = m_manager->bodyDay();
    return available;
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
