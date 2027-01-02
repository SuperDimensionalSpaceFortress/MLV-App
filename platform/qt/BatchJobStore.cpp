#include "BatchJobStore.h"

#include "AtomicFileReplace.h"
#include "../../src/batch/BatchJob.h"

#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonParseError>
#include <QPair>
#include <QUuid>

BatchJobStore::BatchJobStore( const QString &directory )
    : m_directory( directory )
{
}

QString BatchJobStore::queueFilePath() const
{
    return QDir( m_directory ).filePath( QStringLiteral("queue.json") );
}

QString BatchJobStore::jobFilePath( const QString &id ) const
{
    return QDir( m_directory ).filePath( QStringLiteral("jobs/%1.json").arg( id ) );
}

QString BatchJobStore::receiptPathFor( const QString &id, int clipIndex ) const
{
    return QDir( m_directory ).filePath( QStringLiteral("jobs/%1/clip%2.marxml").arg( id ).arg( clipIndex + 1 ) );
}

QString BatchJobStore::stateName( QueuedJobState state )
{
    switch( state )
    {
    case QueuedJobState::Queued:    return QStringLiteral("queued");
    case QueuedJobState::Running:   return QStringLiteral("running");
    case QueuedJobState::Paused:    return QStringLiteral("paused");
    case QueuedJobState::Done:      return QStringLiteral("done");
    case QueuedJobState::Failed:    return QStringLiteral("failed");
    case QueuedJobState::Cancelled: return QStringLiteral("cancelled");
    }
    return QStringLiteral("queued");
}

QueuedJobState BatchJobStore::stateFromName( const QString &name )
{
    if( name == QLatin1String("running") )   return QueuedJobState::Running;
    if( name == QLatin1String("paused") )    return QueuedJobState::Paused;
    if( name == QLatin1String("done") )      return QueuedJobState::Done;
    if( name == QLatin1String("failed") )    return QueuedJobState::Failed;
    if( name == QLatin1String("cancelled") ) return QueuedJobState::Cancelled;
    return QueuedJobState::Queued;
}

bool BatchJobStore::isSafeJobId( const QString &id )
{
    /* sol r5 A2: the id names jobs/<id> and jobs/<id>.json, which removal deletes recursively; ".", ".." or a
     * separator would reach outside the job's own folder */
    if( id.isEmpty() || id.size() > 64 ) return false;
    for( const QChar c : id )
    {
        const ushort u = c.unicode();
        const bool ok = ( u >= 'a' && u <= 'z' ) || ( u >= 'A' && u <= 'Z' ) || ( u >= '0' && u <= '9' )
                     || u == '-' || u == '_';
        if( !ok ) return false;
    }
    return true;
}

bool BatchJobStore::isFinished( QueuedJobState state )
{
    return state == QueuedJobState::Done || state == QueuedJobState::Failed || state == QueuedJobState::Cancelled;
}

bool BatchJobStore::load( QString *error )
{
    QFile file( queueFilePath() );
    if( !file.exists() )
    {
        m_jobs.clear();
        m_unreadable = QJsonArray();
        return true;
    }
    if( !file.open( QIODevice::ReadOnly ) )
    {
        if( error ) *error = QStringLiteral("cannot read %1").arg( queueFilePath() );
        return false;
    }
    QJsonParseError parseError;
    const QJsonDocument doc = QJsonDocument::fromJson( file.readAll(), &parseError );
    if( !doc.isObject() )
    {
        if( error ) *error = QStringLiteral("queue file is not JSON (%1)").arg( parseError.errorString() );
        return false;
    }
    const QJsonObject root = doc.object();
    if( root.value( QStringLiteral("schema") ).toString() != QLatin1String( kSchema ) )
    {
        if( error ) *error = QStringLiteral("unsupported queue schema '%1'").arg( root.value( QStringLiteral("schema") ).toString() );
        return false;
    }
    /* sol r6 A4: "jobs" that is missing or not a list is a queue this build cannot interpret, not an empty one;
     * reading it as empty would let the next save replace every job the file holds. */
    const QJsonValue jobsValue = root.value( QStringLiteral("jobs") );
    if( !jobsValue.isArray() )
    {
        if( error ) *error = QStringLiteral("queue file has no list of jobs");
        return false;
    }
    /* sol r4b A4: the list is replaced only once the file has been read */
    m_jobs.clear();
    m_unreadable = QJsonArray();
    const QJsonArray jobs = jobsValue.toArray();
    /* r8 (adversary 15437f24 A2): an unreadable entry reserves its id wherever it stands, so readable ones wait */
    QList<QPair<QueuedJob, QJsonValue>> readable;
    for( const QJsonValue &value : jobs )
    {
        /* sol r6 A4: an entry that cannot be read is not listed, but it is kept verbatim and saved back */
        if( !value.isObject() )
        {
            m_unreadable.append( value );
            continue;
        }
        const QJsonObject o = value.toObject();
        QueuedJob q;
        QString jobError;
        const QJsonValue jobValue = o.value( QStringLiteral("job") );
        if( !jobValue.isObject()
         || !batch_job::fromJson( QJsonDocument( jobValue.toObject() ).toJson(), &q.job, &jobError )
         || !isSafeJobId( q.job.id ) )
        {
            m_unreadable.append( value );
            continue;
        }
        q.state = stateFromName( o.value( QStringLiteral("state") ).toString() );
        /* r17 (opus key3 B1): a saved running job launched, so it owns its output even when its claim was not saved */
        const bool wasRunning = q.state == QueuedJobState::Running;
        if( wasRunning ) q.state = QueuedJobState::Paused;
        q.framesDone = static_cast<qint64>( o.value( QStringLiteral("framesDone") ).toDouble() );
        q.framesTotal = static_cast<qint64>( o.value( QStringLiteral("framesTotal") ).toDouble() );
        q.estimateTotal = static_cast<qint64>( o.value( QStringLiteral("estimateTotal") ).toDouble( q.framesTotal ) );
        q.exitCode = o.value( QStringLiteral("exitCode") ).toInt( -1 );
        q.message = o.value( QStringLiteral("message") ).toString();
        /* sol r8b A3: a queue written before the flag existed still says a job wrote when it has frames done */
        q.outputClaimed = o.value( QStringLiteral("outputClaimed") ).toBool( false ) || q.framesDone > 0 || wasRunning;
        q.gpuExport = o.value( QStringLiteral("gpuExport") ).toBool( false );
        /* BATCH-QUEUE-IGNORES-WARNING-EVENTS-1: a key that is missing or has another type is no warning, never an error */
        const QJsonArray savedWarnings = o.value( QStringLiteral("warnings") ).toArray();
        for( const QJsonValue &text : savedWarnings )
            if( !text.toString().trimmed().isEmpty() ) addWarning( &q, text.toString() );
        const double savedCount = qBound( 0.0, o.value( QStringLiteral("warningCount") ).toDouble( 0.0 ), 1e9 );
        q.warningCount = qMax( q.warningCount, static_cast<int>( savedCount ) );
        readable.append( qMakePair( q, value ) );
    }
    QHash<QString, int> uses; /* r8 pass 8 A1: an id two entries share names one document, so neither is listed */
    for( const auto &entry : readable ) ++uses[entry.first.job.id.toLower()];
    for( const auto &entry : readable )
    {
        if( uses.value( entry.first.job.id.toLower() ) > 1 || idInUse( entry.first.job.id ) )
            m_unreadable.append( entry.second ); /* r5 A3: ignores case */
        else m_jobs.append( entry.first );
    }
    return true;
}

bool BatchJobStore::save( QString *error ) const
{
    QJsonArray jobs;
    for( const QueuedJob &q : m_jobs )
    {
        QJsonObject o;
        o.insert( QStringLiteral("job"), batch_job::toJsonObject( q.job ) );
        o.insert( QStringLiteral("state"), stateName( q.state ) );
        /* r4 B4 sibling: a running job comes back Paused after a restart, so it is saved at its committed frames,
         * never at the provisional FRAME counts of its child. */
        QueuedJob committed;
        if( q.state == QueuedJobState::Running )
        {
            committed = q;
            settleUncommitted( &committed );
        }
        const QueuedJob &saved = q.state == QueuedJobState::Running ? committed : q;
        o.insert( QStringLiteral("framesDone"), static_cast<double>( saved.framesDone ) );
        o.insert( QStringLiteral("framesTotal"), static_cast<double>( saved.framesTotal ) );
        o.insert( QStringLiteral("estimateTotal"), static_cast<double>( q.estimateTotal ) );
        o.insert( QStringLiteral("exitCode"), q.exitCode );
        o.insert( QStringLiteral("message"), q.message );
        o.insert( QStringLiteral("outputClaimed"), q.outputClaimed ); /* sol r8b A3 */
        o.insert( QStringLiteral("gpuExport"), q.gpuExport );
        if( q.warningCount > 0 ) /* an entry without warnings stays as it was before these keys */
        {
            o.insert( QStringLiteral("warnings"), QJsonArray::fromStringList( q.warnings ) );
            o.insert( QStringLiteral("warningCount"), q.warningCount );
        }
        jobs.append( o );
    }
    for( const QJsonValue &kept : m_unreadable ) jobs.append( kept ); /* sol r6 A4 */
    QJsonObject root;
    root.insert( QStringLiteral("schema"), QLatin1String( kSchema ) );
    root.insert( QStringLiteral("jobs"), jobs );
    QDir().mkpath( m_directory );
    if( !writeAtomically( queueFilePath(), QJsonDocument( root ).toJson( QJsonDocument::Indented ) ) )
    {
        if( error ) *error = QStringLiteral("cannot write %1").arg( queueFilePath() );
        return false;
    }
    return true;
}

bool BatchJobStore::writeJobFile( const QueuedJob &job, QString *error ) const
{
    const QString path = jobFilePath( job.job.id );
    QDir().mkpath( QFileInfo( path ).absolutePath() );
    if( !writeAtomically( path, batch_job::toJson( job.job ) ) )
    {
        if( error ) *error = QStringLiteral("cannot write %1").arg( path );
        return false;
    }
    return true;
}

QString BatchJobStore::newJobId()
{
    QString id;
    do
    {
        id = QStringLiteral("%1-%2")
                 .arg( QDateTime::currentDateTimeUtc().toString( QStringLiteral("yyyyMMddTHHmmss") ) )
                 .arg( QUuid::createUuid().toString( QUuid::Id128 ).left( 8 ) );
    } while( idInUse( id ) || idTakenOnDisk( id ) ); /* r5 A3 sibling */
    return id;
}

bool BatchJobStore::idTakenOnDisk( const QString &id ) const
{
    /* r8 A2: a kept entry whose id cannot be read may own any name under jobs */
    const QStringList names = QDir( QDir( m_directory ).filePath( QStringLiteral("jobs") ) )
                                  .entryList( QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot );
    for( const QString &name : names )
        if( sameJobId( name, id ) || sameJobId( name, id + QStringLiteral(".json") ) ) return true;
    return false;
}

bool BatchJobStore::sameJobId( const QString &a, const QString &b )
{
    /* r5 A3 (adversary 09c50a6c A3): the id names jobs/<id> and jobs/<id>.json, and Windows storage ignores case, so
     * "a" and "A" are one folder and one job. Ids are ASCII letters, digits, '-' and '_', so this compare is exact. */
    return a.compare( b, Qt::CaseInsensitive ) == 0;
}

int BatchJobStore::indexOf( const QString &id ) const
{
    for( int i = 0; i < m_jobs.size(); ++i ) if( sameJobId( m_jobs.at( i ).job.id, id ) ) return i;
    return -1;
}

bool BatchJobStore::idInUse( const QString &id ) const
{
    if( indexOf( id ) >= 0 ) return true;
    /* r5 A3: an entry kept verbatim (sol r6 A4) still names its files, so its id stays taken */
    for( const QJsonValue &kept : m_unreadable )
    {
        const QJsonValue keptId = kept.toObject().value( QStringLiteral("job") ).toObject().value( QStringLiteral("id") );
        if( keptId.isString() && sameJobId( keptId.toString(), id ) ) return true;
    }
    return false;
}

QueuedJob *BatchJobStore::find( const QString &id )
{
    const int i = indexOf( id );
    return i < 0 ? nullptr : &m_jobs[i];
}

bool BatchJobStore::add( const BatchJob &job, qint64 estimatedFrames, QString *error )
{
    /* r5 A3 sibling: an id that differs from a queued (or kept) one only in case is taken too */
    if( !isSafeJobId( job.id ) || idInUse( job.id ) )
    {
        if( error ) *error = QStringLiteral("job id is empty, not letters, digits, '-' and '_', or already queued");
        return false;
    }
    if( job.clips.isEmpty() )
    {
        if( error ) *error = QStringLiteral("job has no clips");
        return false;
    }
    QueuedJob q;
    q.job = job;
    q.framesTotal = estimatedFrames > 0 ? estimatedFrames : 0;
    q.estimateTotal = q.framesTotal;
    m_jobs.append( q );
    return true;
}

bool BatchJobStore::remove( const QString &id )
{
    const int i = indexOf( id );
    if( i < 0 ) return false;
    m_jobs.removeAt( i );
    return true;
}

void BatchJobStore::insert( int index, const QueuedJob &job )
{
    m_jobs.insert( qBound( 0, index, int( m_jobs.size() ) ), job );
}

bool BatchJobStore::move( const QString &id, int delta )
{
    const int from = indexOf( id );
    if( from < 0 ) return false;
    const int to = from + delta;
    if( to < 0 || to >= m_jobs.size() || to == from ) return false;
    m_jobs.move( from, to );
    return true;
}

QString BatchJobStore::nextQueued() const
{
    for( const QueuedJob &q : m_jobs ) if( q.state == QueuedJobState::Queued ) return q.job.id;
    return QString();
}

void BatchJobStore::resetRun( QueuedJob *job )
{
    job->clipDone.clear();
    job->clipTotal.clear();
    job->clipOccurrence = 0;
    job->clipOpen = false;
    job->clipCredit.clear();
    job->clipProcessed.clear();
    job->clipSettled.clear();
    job->framesDone = 0;
    job->framesTotal = job->estimateTotal;
    job->fps = 0.0;
    job->etaMs = -1;
    job->rateStartMs = -1;
    job->rateStartFrames = 0;
    job->exitCode = -1;
    job->message.clear();
    job->gpuFallbackReason.clear();
    job->warnings.clear();
    job->warningCount = 0;
}

namespace {

/* The job's frames done and total from its per-clip counts. Clips the child has not reached yet keep their share
 * of the estimate. INAPP-BATCH-SPLIT-C-GUI-1 (adversary df68a662 A1): every event that changes a clip's count
 * (FRAME, DONE, FAIL) refreshes these, so a clip settled by DONE alone (a resume that found every frame on disk)
 * is never left at 0/0. */
void refreshTotals( QueuedJob *job )
{
    qint64 sumDone = 0;
    for( qint64 v : job->clipDone ) sumDone += v;
    qint64 sumTotal = 0;
    for( qint64 v : job->clipTotal ) sumTotal += v;
    const int clipsSeen = job->clipTotal.size();
    const int clipCount = job->job.clips.size();
    if( clipCount > clipsSeen && job->estimateTotal > 0 && clipCount > 0 )
        sumTotal += job->estimateTotal * ( clipCount - clipsSeen ) / clipCount;
    job->framesDone = sumDone;
    /* r8 (adversary 15437f24 A3): with no estimate, a clip not reached or open with no total of its own leaves the
     * total unknown (0: no percent). A clip DONE or FAIL settled is complete at its count. */
    bool unknown = false;
    if( job->estimateTotal <= 0 )
    {
        int counted = 0;
        for( auto it = job->clipDone.constBegin(); it != job->clipDone.constEnd(); ++it )
        {
            if( job->clipTotal.contains( it.key() ) || job->clipSettled.contains( it.key() ) ) ++counted;
            else unknown = true;
        }
        unknown = unknown || counted < clipCount;
    }
    job->framesTotal = unknown ? 0 : qMax( sumTotal, sumDone );
}

} // namespace

bool BatchJobStore::applyEvent( QueuedJob *job, const QJsonObject &event )
{
    const QString kind = event.value( QStringLiteral("event") ).toString();
    const qint64 ms = static_cast<qint64>( event.value( QStringLiteral("ms") ).toDouble( -1 ) );
    if( kind == QLatin1String("gpu_fallback") )
    {
        const QString reason = event.value( QStringLiteral("reason") ).toString().trimmed();
        if( !reason.isEmpty() )
        {
            job->gpuFallbackReason = reason;
            job->message = QStringLiteral("GPU export disabled (%1); running on the CPU").arg( reason );
            return true;
        }
        return false;
    }
    /* BATCH-QUEUE-IGNORES-WARNING-EVENTS-1: a warning changes no state, no count and not the message */
    if( kind == QLatin1String("warning") )
    {
        const QString text = event.value( QStringLiteral("message") ).toString();
        if( text.trimmed().isEmpty() ) return false;
        addWarning( job, text ); /* as it was sent: a path at its end may end in a space */
        return true;
    }
    /* sol r4b A7: a job can export one clip twice (two output names), and both exports report the clip's
     * name. The child exports its clips one after another and opens each with a FILE event, so progress is
     * counted per FILE event, not per name. */
    if( kind == QLatin1String("file") )
    {
        job->clipOccurrence++;
        job->clipOpen = true;
        return true;
    }
    /* INAPP-BATCH-SPLIT-C-GUI-1 (sol r8b A1): a clip that fails in its setup (a missing receipt, an unreadable clip,
     * a naming refusal) ends with FAIL and never had a FILE. Once FILE events key the counts, that FAIL (or DONE)
     * opens its own occurrence, so it settles that clip at its own count and the clip before it keeps its credit. */
    const bool settles = kind == QLatin1String("done") || kind == QLatin1String("fail");
    if( settles && job->clipOccurrence > 0 && !job->clipOpen ) job->clipOccurrence++;
    if( settles ) job->clipOpen = false;
    /* r5 A1 (adversary f8b017a7 A1): occurrence keys and clip-name keys never share a spelling. A FAIL before any FILE is
     * keyed by its clip's name; that name ("1") must not be the key of the next clip's first occurrence. */
    const QString clip = job->clipOccurrence > 0 ? QStringLiteral("#%1").arg( job->clipOccurrence )
                                                 : QStringLiteral("name:") + event.value( QStringLiteral("clip") ).toString();
    /* r4 B4: a DONE line settles its clip at what was written. A FAIL settles it only with its exported= count; a
     * FAIL without one leaves the clip's frames provisional, so an abnormal end still takes them back. */
    if( kind == QLatin1String("done")
     || ( kind == QLatin1String("fail") && event.value( QStringLiteral("exported") ).isDouble() ) )
        job->clipSettled.insert( clip );
    /* sol r5 A3: a resumed clip starts past the frames already on disk; its RESUME event says how many, and
     * they count as done, so a resume shows 91/200 rather than 1/110. */
    if( kind == QLatin1String("resume") )
    {
        const qint64 credit = static_cast<qint64>( event.value( QStringLiteral("credit") ).toDouble( 0 ) );
        if( credit > 0 )
        {
            job->clipCredit.insert( clip, credit );
            /* r5 A1 (adversary 09c50a6c A1): the credit is committed work, so it counts in the clip's frames at once.
             * A stop before the clip's first FRAME then settles it at the credit, never at 0. */
            job->clipDone.insert( clip, qMax( job->clipDone.value( clip, 0 ), credit ) );
            refreshTotals( job );
        }
        /* r10 (adversary 27cc02ae A2): a clip found complete says existing=N and no credit; its N frames are on disk,
         * so it is settled at N at once (a stop or a save before its DONE keeps them). Its DONE skipped=N settles it
         * at N again, never 2N: the clip has no credit to add. */
        const qint64 existing = static_cast<qint64>( event.value( QStringLiteral("existing") ).toDouble( 0 ) );
        if( event.value( QStringLiteral("state") ).toString() == QLatin1String("already_complete") && existing > 0 )
        {
            job->clipDone.insert( clip, existing );
            job->clipTotal.insert( clip, existing );
            job->clipSettled.insert( clip );
            refreshTotals( job );
        }
        return true;
    }
    const qint64 credit = job->clipCredit.value( clip, 0 );
    if( kind == QLatin1String("frame") )
    {
        const qint64 done = static_cast<qint64>( event.value( QStringLiteral("frame") ).toDouble() );
        const qint64 total = static_cast<qint64>( event.value( QStringLiteral("total") ).toDouble() );
        job->clipDone.insert( clip, credit + done );
        if( total > 0 ) job->clipTotal.insert( clip, credit + total );
        job->clipProcessed.insert( clip, qMax<qint64>( 0, done ) );
        refreshTotals( job );

        /* sol r6 A5: the rate counts frames processed in this run. A resume credit is work done by an earlier
         * run, so it counts toward progress (framesDone) but never toward the speed. r4 B3 (adversary r2 A2): nor
         * does a clip RESUME found already complete (DONE skipped=N, no credit field): the rate sums only what
         * this run's FRAME events reported, never framesDone minus the credits. */
        qint64 processed = 0;
        for( qint64 v : job->clipProcessed ) processed += v;
        if( ms >= 0 )
        {
            if( job->rateStartMs < 0 )
            {
                job->rateStartMs = ms;
                job->rateStartFrames = processed;
            }
            else if( ms > job->rateStartMs )
            {
                job->fps = ( processed - job->rateStartFrames ) * 1000.0 / double( ms - job->rateStartMs );
                job->etaMs = job->fps > 0.0 && frameFraction( *job ) >= 0.0 /* r8 A3: no ETA to an unknown total */
                    ? static_cast<qint64>( ( job->framesTotal - job->framesDone ) * 1000.0 / job->fps ) : -1;
            }
        }
        return true;
    }
    if( kind == QLatin1String("done") )
    {
        const qint64 exported = static_cast<qint64>( event.value( QStringLiteral("exported") ).toDouble() );
        const qint64 skipped = static_cast<qint64>( event.value( QStringLiteral("skipped") ).toDouble() );
        if( exported + skipped > 0 )
        {
            job->clipDone.insert( clip, credit + exported + skipped );
            job->clipTotal.insert( clip, credit + exported + skipped );
        }
        refreshTotals( job ); /* adversary df68a662 A1: a clip settled by DONE alone (no FRAME) counts at once */
        return true;
    }
    if( kind == QLatin1String("fail") )
    {
        job->message = event.value( QStringLiteral("error") ).toString();
        /* sol r7b A5: frame events are provisional (the async CDNG writer reports a frame when it is queued, a
         * rendered export when it is piped to ffmpeg). The FAIL line carries what was committed, so it settles
         * the clip at that count, plus any resume credit. */
        const QJsonValue exportedValue = event.value( QStringLiteral("exported") );
        if( exportedValue.isDouble() )
        {
            const qint64 exported = qMax<qint64>( 0, static_cast<qint64>( exportedValue.toDouble() ) );
            job->clipDone.insert( clip, credit + exported );
            refreshTotals( job ); /* adversary df68a662 A1 sibling: the total follows too */
        }
        return true;
    }
    if( kind == QLatin1String("error") )
    {
        job->message = event.value( QStringLiteral("message") ).toString();
        return true;
    }
    return false;
}

void BatchJobStore::settleUncommitted( QueuedJob *job )
{
    /* r4 B4 (adversary r2 A4, sol r3 B4): FILE; FRAME 1/1; crash with no DNG written must read 0 frames, not 1 (and
     * not a 100% queue). Keys are the clip occurrences (or names) clipDone already uses. */
    bool changed = false;
    /* r5 A1 sibling: a clip with a resume credit is counted even when no event put it in clipDone */
    for( auto it = job->clipCredit.constBegin(); it != job->clipCredit.constEnd(); ++it )
    {
        if( !job->clipDone.contains( it.key() ) )
        {
            job->clipDone.insert( it.key(), it.value() );
            changed = true;
        }
    }
    for( auto it = job->clipDone.begin(); it != job->clipDone.end(); ++it )
    {
        if( job->clipSettled.contains( it.key() ) ) continue;
        const qint64 committed = job->clipCredit.value( it.key(), 0 );
        if( it.value() != committed )
        {
            it.value() = committed;
            changed = true;
        }
    }
    job->clipProcessed.clear();
    job->clipOpen = false;
    if( changed || !job->clipDone.isEmpty() ) refreshTotals( job );
}

namespace {

/* A warning over the limit: its start, a mark and its end. The mark holds a hash of the WHOLE text, so two texts that differ
 * only in the part that is cut out stay two texts where the kept ones are compared (sol r5 blocker 1). */
QString cutInTheMiddle( const QString &text, int limit )
{
    const QByteArray units = QByteArray::fromRawData( reinterpret_cast<const char *>( text.utf16() ),
                                                      text.size() * int( sizeof( QChar ) ) );
    const QString mark = QStringLiteral("...[cut ")
        + QString::fromLatin1( QCryptographicHash::hash( units, QCryptographicHash::Sha256 ).toHex().left( 16 ) )
        + QStringLiteral("]...");
    int head = 300;
    int tail = int( text.size() ) - ( limit - head - int( mark.size() ) );
    /* never through a character of two units: half of one does not survive the save */
    if( text.at( head ).isLowSurrogate() ) --head;
    if( text.at( tail ).isLowSurrogate() ) ++tail;
    return text.left( head ) + mark + text.mid( tail );
}

} // namespace

void BatchJobStore::addWarning( QueuedJob *job, const QString &text )
{
    const QString kept = text.size() <= kMaxWarningChars ? text : cutInTheMiddle( text, kMaxWarningChars );
    ++job->warningCount;
    if( job->warnings.contains( kept ) ) return;
    if( job->warnings.size() >= kMaxWarnings ) job->warnings.removeLast();
    job->warnings.append( kept );
}

namespace {

QString warningCountText( int count )
{
    return QString::number( count ) + ( count == 1 ? QStringLiteral(" warning") : QStringLiteral(" warnings") );
}

/* A warning on one line of the panel: a path may hold a line break (POSIX). */
QString onOneLine( QString text )
{
    text.replace( QStringLiteral("\r\n"), QStringLiteral(" ") );
    for( const ushort lineBreak : { 0x000A, 0x000D, 0x2028, 0x2029 } ) text.replace( QChar( lineBreak ), QLatin1Char(' ') );
    return text;
}

/* The same for the tooltip, as rich text, where each kind of line break has a sign of its own on a red ground. An escaped
 * text holds no tag, so a sign that is part of a file name never has that ground. It is a colour and not an underline or a
 * weight, because the font of the tooltip can have those itself. */
QString warningAsRichText( const QString &text )
{
    const auto sign = []( ushort code ) -> QString
    {
        return QStringLiteral("<span style=\"background-color:#b00020;color:#ffffff\">") + QChar( code ) + QStringLiteral("</span>");
    };
    QString html = text.toHtmlEscaped();
    html.replace( QChar( 0x000A ), sign( 0x240A ) ); /* SYMBOL FOR LINE FEED */
    html.replace( QChar( 0x000D ), sign( 0x240D ) ); /* SYMBOL FOR CARRIAGE RETURN */
    html.replace( QChar( 0x2028 ), sign( 0x21B5 ) );
    html.replace( QChar( 0x2029 ), sign( 0x00B6 ) );
    return html;
}

} // namespace

QString BatchJobStore::rowText( const QueuedJob &job )
{
    if( job.warningCount <= 0 ) return job.message;
    QString text = warningCountText( job.warningCount );
    /* a queue file can hold a count without a text */
    if( !job.warnings.isEmpty() ) text += QStringLiteral(": ") + onOneLine( job.warnings.last() );
    return job.message.isEmpty() ? text : job.message + QStringLiteral(" | ") + text;
}

QString BatchJobStore::rowToolTip( const QueuedJob &job )
{
    if( job.warningCount <= 0 ) return job.message;
    QString text = job.message.isEmpty() ? QString() : job.message + QLatin1Char('\n');
    text += warningCountText( job.warningCount ) + QStringLiteral(", different texts kept: ")
          + QString::number( job.warnings.size() );
    /* Qt reads a tooltip as rich text when its first line holds a known tag, and a file name may hold one (POSIX). So it is
     * always rich text here, with every character of the texts escaped and every space and line kept. */
    QString html = text.toHtmlEscaped();
    for( const QString &warning : job.warnings ) html += QLatin1Char('\n') + warningAsRichText( warning );
    return QStringLiteral("<p style=\"white-space:pre-wrap\">") + html + QStringLiteral("</p>");
}

qint64 BatchJobStore::cumulativeFramesTotal( const QList<QueuedJob> &jobs )
{
    qint64 total = 0;
    for( const QueuedJob &q : jobs )
    {
        if( q.state == QueuedJobState::Cancelled ) continue;
        /* sol r6 A6: a failed job is settled at the frames it exported; the rest of its estimate is neither
         * done nor still to come */
        if( q.state == QueuedJobState::Failed ) total += q.framesDone;
        else total += qMax( q.framesTotal, q.framesDone );
    }
    return total;
}

qint64 BatchJobStore::cumulativeFramesDone( const QList<QueuedJob> &jobs )
{
    qint64 done = 0;
    for( const QueuedJob &q : jobs )
    {
        if( q.state == QueuedJobState::Cancelled ) continue;
        if( q.state == QueuedJobState::Done ) done += qMax( q.framesTotal, q.framesDone );
        else done += q.framesDone; /* sol r6 A6: a failed job counts only the frames it exported */
    }
    return done;
}

double BatchJobStore::frameFraction( const QueuedJob &job )
{
    if( job.state == QueuedJobState::Done ) return 1.0;
    /* r8 (adversary 15437f24 A3): no total, or fewer than the frames done, is an unknown total, never 100% */
    if( job.framesTotal <= 0 || job.framesTotal < job.framesDone ) return -1.0;
    return double( job.framesDone ) / double( job.framesTotal );
}

double BatchJobStore::cumulativeFraction( const QList<QueuedJob> &jobs )
{
    /* r8 A3: a job still to finish whose total is unknown makes the queue's fraction unknown too */
    for( const QueuedJob &q : jobs )
        if( !isFinished( q.state ) && frameFraction( q ) < 0.0 ) return -1.0;
    const qint64 total = cumulativeFramesTotal( jobs );
    if( total <= 0 ) return 0.0;
    const double f = double( cumulativeFramesDone( jobs ) ) / double( total );
    return f < 0.0 ? 0.0 : ( f > 1.0 ? 1.0 : f );
}

qint64 BatchJobStore::cumulativeEtaMs( const QList<QueuedJob> &jobs )
{
    double fps = 0.0;
    for( const QueuedJob &q : jobs ) if( q.state == QueuedJobState::Running ) fps += q.fps;
    if( fps <= 0.0 || cumulativeFraction( jobs ) < 0.0 ) return -1;
    const qint64 remaining = cumulativeFramesTotal( jobs ) - cumulativeFramesDone( jobs );
    return remaining <= 0 ? 0 : static_cast<qint64>( remaining * 1000.0 / fps );
}
