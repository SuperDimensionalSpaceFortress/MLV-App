#include "BatchReviewRules.h"

#include <QJsonValue>

#include <cstdlib>

namespace {

/* A level from a fingerprint event: a number (BatchProgressJson types "2048" as a number), else -1. */
int levelFrom( const QJsonObject &event, const QString &key )
{
    const QJsonValue v = event.value( key );
    if( v.isDouble() ) return v.toDouble() < 0.0 ? -1 : static_cast<int>( v.toDouble() );
    if( v.isString() )
    {
        bool ok = false;
        const int i = v.toString().toInt( &ok );
        return ok && i >= 0 ? i : -1;
    }
    return -1;
}

} // namespace

BatchReviewResult BatchReviewRules::evaluate( const QList<QJsonObject> &fingerprintEvents,
                                              const BatchReviewConfig &config )
{
    BatchReviewResult r;
    for( const QJsonObject &e : fingerprintEvents )
    {
        if( e.value( QStringLiteral("event") ).toString() != QLatin1String("fingerprint") ) continue;
        if( e.value( QStringLiteral("kind") ).toString() == QLatin1String("grade") ) continue;
        r.rawBlack = levelFrom( e, QStringLiteral("rawBlack") );
        r.rawWhite = levelFrom( e, QStringLiteral("rawWhite") );
    }

    if( r.rawBlack >= 0 && config.rawBlackTolerance > 0
        && std::abs( r.rawBlack - config.expectedRawBlack ) > config.rawBlackTolerance )
    {
        r.reasons << QStringLiteral("Raw black level is %1, more than %2 away from the expected %3.")
                         .arg( r.rawBlack ).arg( config.rawBlackTolerance ).arg( config.expectedRawBlack );
    }
    if( r.rawWhite >= 0 && config.rawWhiteTolerance > 0
        && std::abs( r.rawWhite - config.expectedRawWhite ) > config.rawWhiteTolerance )
    {
        r.reasons << QStringLiteral("Raw white level is %1, more than %2 away from the expected %3.")
                         .arg( r.rawWhite ).arg( config.rawWhiteTolerance ).arg( config.expectedRawWhite );
    }
    r.needsReview = !r.reasons.isEmpty();
    return r;
}

void BatchFingerprintTracker::observe( const QJsonObject &event )
{
    const QString kind = event.value( QStringLiteral("event") ).toString();
    if( kind == QLatin1String("file") )
    {
        m_currentClip = event.value( QStringLiteral("clip") ).toString();
        m_byClip.remove( m_currentClip ); /* a clip started again: only its new fingerprints count */
        return;
    }
    if( kind == QLatin1String("fingerprint") )
        m_byClip[m_currentClip].append( event );
}

void BatchFingerprintTracker::clear()
{
    m_currentClip.clear();
    m_byClip.clear();
}
