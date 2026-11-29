#include "BatchRunReport.h"

#include "AtomicFileReplace.h"
#include "../../src/batch/BatchJob.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QMap>
#include <QPair>

namespace {

QString isoUtc( qint64 msSinceEpoch )
{
    return QDateTime::fromMSecsSinceEpoch( msSinceEpoch ).toUTC().toString( Qt::ISODateWithMs );
}

QString number1( double v )
{
    return QString::number( v, 'f', 1 );
}

QString safeMarkdownText( const QString &value )
{
    QString s = value;
    s.replace( QLatin1Char('\r'), QLatin1Char(' ') );
    s.replace( QLatin1Char('\n'), QLatin1Char(' ') );
    return s.trimmed();
}

QString markdownCell( const QString &value )
{
    return safeMarkdownText( value ).replace( QLatin1Char('|'), QStringLiteral("\\|") );
}

QJsonArray stringArray( const QStringList &list )
{
    QJsonArray a;
    for( const QString &s : list ) a.append( s );
    return a;
}

void appendUnique( QStringList *list, const QStringList &more )
{
    for( const QString &s : more ) if( !list->contains( s ) ) list->append( s );
}

/* The reason shown in Action Items, most specific first (RunManifestWriter.BuildActionReason). */
QString clipActionReason( const BatchRunReportClip &c )
{
    if( c.needsReview && !c.reviewReasons.isEmpty() ) return c.reviewReasons.join( QLatin1Char(' ') );
    if( !c.error.isEmpty() ) return c.error;
    return c.destination;
}

QString jobActionReason( const BatchRunReportJob &j )
{
    QString reason;
    if( j.needsReview && !j.reviewReasons.isEmpty() ) reason = j.reviewReasons.join( QLatin1Char(' ') );
    else if( !j.message.isEmpty() ) reason = j.message;
    else reason = j.state;
    if( j.retryAttempts > 0 )
        reason += QStringLiteral(" (retried %1 times; last: %2)").arg( QString::number( j.retryAttempts ), j.lastRetryError );
    return reason;
}

} // namespace

/* ---- BatchRunEvent ---- */

QJsonObject BatchRunEvent::toJson() const
{
    QJsonObject o;
    o.insert( QStringLiteral("version"), 1 );
    o.insert( QStringLiteral("at"), isoUtc( atMs ) );
    o.insert( QStringLiteral("type"), type.isEmpty() ? QStringLiteral("event") : type );
    if( !jobId.isEmpty() ) o.insert( QStringLiteral("jobId"), jobId );
    if( !clip.isEmpty() ) o.insert( QStringLiteral("clip"), clip );
    if( !message.isEmpty() ) o.insert( QStringLiteral("message"), message );
    if( exitCode != kUnset ) o.insert( QStringLiteral("exitCode"), exitCode );
    if( attempt != kUnset ) o.insert( QStringLiteral("attempt"), attempt );
    if( exported >= 0 ) o.insert( QStringLiteral("exported"), static_cast<double>( exported ) );
    if( skipped >= 0 ) o.insert( QStringLiteral("skipped"), static_cast<double>( skipped ) );
    if( elapsedSeconds >= 0.0 ) o.insert( QStringLiteral("elapsed"), elapsedSeconds );
    return o;
}

bool BatchRunEvent::fromChildEvent( const QString &jobId, qint64 atMs, const QJsonObject &childEvent,
                                    BatchRunEvent *out )
{
    const QString kind = childEvent.value( QStringLiteral("event") ).toString();
    BatchRunEvent e;
    if( kind == QLatin1String("done") ) e.type = QStringLiteral("clip_done");
    else if( kind == QLatin1String("fail") )
    {
        e.type = QStringLiteral("clip_failed");
        e.message = childEvent.value( QStringLiteral("error") ).toString();
    }
    else if( kind == QLatin1String("resume") )
    {
        e.type = QStringLiteral("clip_resumed");
        e.message = childEvent.value( QStringLiteral("state") ).toString();
    }
    else return false;
    e.atMs = atMs;
    e.jobId = jobId;
    e.clip = childEvent.value( QStringLiteral("clip") ).toString();
    if( childEvent.contains( QStringLiteral("exported") ) )
        e.exported = static_cast<qint64>( childEvent.value( QStringLiteral("exported") ).toDouble() );
    if( childEvent.contains( QStringLiteral("skipped") ) )
        e.skipped = static_cast<qint64>( childEvent.value( QStringLiteral("skipped") ).toDouble() );
    if( childEvent.contains( QStringLiteral("elapsed") ) )
        e.elapsedSeconds = childEvent.value( QStringLiteral("elapsed") ).toDouble();
    if( out ) *out = e;
    return true;
}

namespace batch_run_report {

/* ---- build ---- */

BatchRunReport build( const QList<QueuedJob> &jobs, const QList<BatchRunEvent> &timeline,
                      qint64 startedAtMs, qint64 completedAtMs, const QString &machineName )
{
    BatchRunReport r;
    r.startedAtMs = startedAtMs;
    r.completedAtMs = completedAtMs;
    r.machineName = machineName;
    r.timeline = timeline;

    double fpsFrames = 0.0;
    double fpsSeconds = 0.0;

    for( const QueuedJob &q : jobs )
    {
        const QString id = q.job.id;
        BatchRunReportJob j;
        j.id = id;
        j.name = q.job.name;
        j.state = BatchJobStore::stateName( q.state );
        j.exitCode = q.exitCode;
        j.message = q.message;
        j.framesDone = q.framesDone;
        j.framesTotal = q.framesTotal;

        /* The settling attempt starts at the job's last job_started. */
        int lastStart = -1;
        for( int i = 0; i < timeline.size(); ++i )
        {
            const BatchRunEvent &e = timeline.at( i );
            if( e.jobId != id ) continue;
            if( e.type == QLatin1String("job_started") ) lastStart = i;
            if( e.type == QLatin1String("retry_scheduled") )
            {
                j.retryAttempts++;
                j.lastRetryError = e.message;
            }
        }

        QStringList jobReviews;
        QMap<QString, QStringList> clipReviews;
        QMap<QString, BatchRunEvent> lastClipEvent;
        QStringList eventClipOrder;
        for( int i = qMax( 0, lastStart ); i < timeline.size(); ++i )
        {
            const BatchRunEvent &e = timeline.at( i );
            if( e.jobId != id ) continue;
            if( e.type == QLatin1String("watchdog_fired") ) j.watchdogFired = true;
            else if( e.type == QLatin1String("review_flagged") )
            {
                if( e.clip.isEmpty() ) appendUnique( &jobReviews, QStringList() << e.message );
                else appendUnique( &clipReviews[e.clip], QStringList() << e.message );
            }
            else if( e.type == QLatin1String("clip_done") || e.type == QLatin1String("clip_failed") )
            {
                if( !lastClipEvent.contains( e.clip ) ) eventClipOrder << e.clip;
                lastClipEvent.insert( e.clip, e );
            }
        }

        /* Clip rows in job order, then any clip the child named that the job does not list. */
        QStringList names;
        for( int i = 0; i < q.job.clips.size(); ++i )
        {
            QString error;
            QString name = batch_job::outputNameFor( q.job, i, &error );
            if( name.isEmpty() ) name = QFileInfo( q.job.clips.at( i ).path ).completeBaseName();
            names << name;
        }
        for( const QString &c : eventClipOrder ) if( !names.contains( c ) ) names << c;

        const bool jobDone = q.state == QueuedJobState::Done;
        for( const QString &name : names )
        {
            BatchRunReportClip c;
            c.jobId = id;
            c.jobName = q.job.name;
            c.clip = name;
            if( lastClipEvent.contains( name ) )
            {
                const BatchRunEvent &e = lastClipEvent.value( name );
                c.exported = qMax( qint64( 0 ), e.exported );
                c.skipped = qMax( qint64( 0 ), e.skipped );
                c.elapsedSeconds = e.elapsedSeconds < 0.0 ? 0.0 : e.elapsedSeconds;
                if( c.elapsedSeconds > 0.0 )
                {
                    c.averageFps = double( c.exported ) / c.elapsedSeconds;
                    fpsFrames += double( c.exported );
                    fpsSeconds += c.elapsedSeconds;
                }
                if( e.type == QLatin1String("clip_failed") )
                {
                    c.status = QStringLiteral("failed");
                    c.destination = QStringLiteral("Failed");
                    c.error = e.message;
                }
                else
                {
                    c.status = QStringLiteral("done");
                    c.reviewReasons = clipReviews.value( name );
                    appendUnique( &c.reviewReasons, jobReviews );
                    c.needsReview = !c.reviewReasons.isEmpty();
                    c.destination = c.needsReview ? QStringLiteral("Review") : QStringLiteral("Processed");
                }
            }
            else if( q.state == QueuedJobState::Cancelled )
            {
                c.status = QStringLiteral("cancelled");
                c.destination = QStringLiteral("Cancelled");
            }
            else
            {
                c.status = j.state;
                c.destination = jobDone ? QStringLiteral("Processed") : QStringLiteral("Not run");
                if( jobDone && !jobReviews.isEmpty() )
                {
                    c.reviewReasons = jobReviews;
                    c.needsReview = true;
                    c.destination = QStringLiteral("Review");
                }
            }
            r.framesExported += c.exported;
            r.totalClips++;
            if( c.destination == QLatin1String("Processed") ) r.processedClips++;
            else if( c.destination == QLatin1String("Review") ) r.reviewClips++;
            else if( c.destination == QLatin1String("Failed") ) r.failedClips++;
            r.clips.append( c );
        }

        j.reviewReasons = jobReviews;
        for( const QString &name : names ) appendUnique( &j.reviewReasons, clipReviews.value( name ) );
        j.needsReview = jobDone && !j.reviewReasons.isEmpty();

        r.totalJobs++;
        if( jobDone ) r.doneJobs++;
        if( q.state == QueuedJobState::Failed ) r.failedJobs++;
        if( q.state == QueuedJobState::Cancelled ) r.cancelledJobs++;
        if( j.needsReview ) r.reviewJobs++;
        r.jobs.append( j );
    }
    r.averageFps = fpsSeconds > 0.0 ? fpsFrames / fpsSeconds : 0.0;
    return r;
}

/* ---- formats ---- */

QString formatElapsed( double seconds )
{
    const qint64 total = seconds < 0.0 ? 0 : static_cast<qint64>( seconds );
    return QStringLiteral("%1:%2:%3")
        .arg( total / 3600, 2, 10, QLatin1Char('0') )
        .arg( ( total / 60 ) % 60, 2, 10, QLatin1Char('0') )
        .arg( total % 60, 2, 10, QLatin1Char('0') );
}

QString csvField( const QString &value, bool neutralizeFormula )
{
    bool neutralized = false;
    if( neutralizeFormula )
    {
        for( const QChar ch : value )
        {
            if( ch.isSpace() ) continue;
            neutralized = ch == QLatin1Char('=') || ch == QLatin1Char('+') || ch == QLatin1Char('-')
                       || ch == QLatin1Char('@');
            break;
        }
    }
    QString safe = neutralized ? QStringLiteral("'") + value : value;
    const bool mustQuote = neutralized || safe.contains( QLatin1Char(',') ) || safe.contains( QLatin1Char('"') )
                        || safe.contains( QLatin1Char('\r') ) || safe.contains( QLatin1Char('\n') );
    safe.replace( QLatin1Char('"'), QStringLiteral("\"\"") );
    return mustQuote ? QStringLiteral("\"") + safe + QStringLiteral("\"") : safe;
}

QByteArray toJson( const BatchRunReport &report, const QString &eventLogFileName )
{
    QJsonObject root;
    root.insert( QStringLiteral("schema"), QLatin1String( BatchRunReport::kSchema ) );
    root.insert( QStringLiteral("startedAt"), isoUtc( report.startedAtMs ) );
    root.insert( QStringLiteral("completedAt"), isoUtc( report.completedAtMs ) );
    root.insert( QStringLiteral("elapsedSeconds"), double( report.completedAtMs - report.startedAtMs ) / 1000.0 );
    root.insert( QStringLiteral("machineName"), report.machineName );
    if( !eventLogFileName.isEmpty() ) root.insert( QStringLiteral("eventLog"), eventLogFileName );

    QJsonObject totals;
    totals.insert( QStringLiteral("jobs"), report.totalJobs );
    totals.insert( QStringLiteral("doneJobs"), report.doneJobs );
    totals.insert( QStringLiteral("failedJobs"), report.failedJobs );
    totals.insert( QStringLiteral("cancelledJobs"), report.cancelledJobs );
    totals.insert( QStringLiteral("reviewJobs"), report.reviewJobs );
    totals.insert( QStringLiteral("clips"), report.totalClips );
    totals.insert( QStringLiteral("processedClips"), report.processedClips );
    totals.insert( QStringLiteral("reviewClips"), report.reviewClips );
    totals.insert( QStringLiteral("failedClips"), report.failedClips );
    totals.insert( QStringLiteral("framesExported"), static_cast<double>( report.framesExported ) );
    totals.insert( QStringLiteral("averageFps"), report.averageFps );
    root.insert( QStringLiteral("totals"), totals );

    QJsonArray jobs;
    for( const BatchRunReportJob &j : report.jobs )
    {
        QJsonObject o;
        o.insert( QStringLiteral("id"), j.id );
        o.insert( QStringLiteral("name"), j.name );
        o.insert( QStringLiteral("state"), j.state );
        o.insert( QStringLiteral("exitCode"), j.exitCode );
        o.insert( QStringLiteral("retryAttempts"), j.retryAttempts );
        o.insert( QStringLiteral("lastRetryError"), j.lastRetryError );
        o.insert( QStringLiteral("watchdogFired"), j.watchdogFired );
        o.insert( QStringLiteral("needsReview"), j.needsReview );
        o.insert( QStringLiteral("reviewReasons"), stringArray( j.reviewReasons ) );
        o.insert( QStringLiteral("message"), j.message );
        o.insert( QStringLiteral("framesDone"), static_cast<double>( j.framesDone ) );
        o.insert( QStringLiteral("framesTotal"), static_cast<double>( j.framesTotal ) );
        jobs.append( o );
    }
    root.insert( QStringLiteral("jobs"), jobs );

    QJsonArray clips;
    for( const BatchRunReportClip &c : report.clips )
    {
        QJsonObject o;
        o.insert( QStringLiteral("jobId"), c.jobId );
        o.insert( QStringLiteral("clip"), c.clip );
        o.insert( QStringLiteral("status"), c.status );
        o.insert( QStringLiteral("destination"), c.destination );
        o.insert( QStringLiteral("exported"), static_cast<double>( c.exported ) );
        o.insert( QStringLiteral("skipped"), static_cast<double>( c.skipped ) );
        o.insert( QStringLiteral("elapsedSeconds"), c.elapsedSeconds );
        o.insert( QStringLiteral("averageFps"), c.averageFps );
        o.insert( QStringLiteral("error"), c.error );
        o.insert( QStringLiteral("needsReview"), c.needsReview );
        o.insert( QStringLiteral("reviewReasons"), stringArray( c.reviewReasons ) );
        clips.append( o );
    }
    root.insert( QStringLiteral("clips"), clips );
    return QJsonDocument( root ).toJson( QJsonDocument::Indented );
}

QByteArray toCsv( const BatchRunReport &report )
{
    QHash<QString, const BatchRunReportJob *> jobById;
    for( const BatchRunReportJob &j : report.jobs ) jobById.insert( j.id, &j );

    QString out = QStringLiteral("jobId,jobName,clip,status,destination,needsReview,exported,skipped,"
                                 "elapsedSeconds,averageFps,jobState,exitCode,retryAttempts,lastRetryError,"
                                 "error,reviewReasons\r\n");
    for( const BatchRunReportClip &c : report.clips )
    {
        const BatchRunReportJob *j = jobById.value( c.jobId, nullptr );
        QStringList f;
        f << csvField( c.jobId, true )
          << csvField( c.jobName, true )
          << csvField( c.clip, true )
          << csvField( c.status, true )
          << csvField( c.destination, true )
          << csvField( c.needsReview ? QStringLiteral("true") : QStringLiteral("false"), false )
          << csvField( QString::number( c.exported ), false )
          << csvField( QString::number( c.skipped ), false )
          << csvField( number1( c.elapsedSeconds ), false )
          << csvField( number1( c.averageFps ), false )
          << csvField( j ? j->state : QString(), true )
          << csvField( j ? QString::number( j->exitCode ) : QString(), false )
          << csvField( j ? QString::number( j->retryAttempts ) : QString(), false )
          << csvField( j ? j->lastRetryError : QString(), true )
          << csvField( c.error, true )
          << csvField( c.reviewReasons.join( QLatin1Char(' ') ), true );
        out += f.join( QLatin1Char(',') ) + QStringLiteral("\r\n");
    }
    return out.toUtf8();
}

QByteArray toMarkdown( const BatchRunReport &report, const QString &eventLogFileName )
{
    QString md;
    md += QStringLiteral("# MLV App Batch Run Summary\n\n");
    md += QStringLiteral("- Started: %1\n").arg( isoUtc( report.startedAtMs ) );
    md += QStringLiteral("- Completed: %1\n").arg( isoUtc( report.completedAtMs ) );
    md += QStringLiteral("- Elapsed: %1\n").arg( formatElapsed( double( report.completedAtMs - report.startedAtMs ) / 1000.0 ) );
    md += QStringLiteral("- Machine: %1\n").arg( safeMarkdownText( report.machineName ) );
    if( !eventLogFileName.isEmpty() )
        md += QStringLiteral("- Event log: %1\n").arg( safeMarkdownText( eventLogFileName ) );

    md += QStringLiteral("\n## Totals\n\n");
    md += QStringLiteral("- Jobs: %1 (done %2, failed %3, cancelled %4, needs review %5)\n")
              .arg( report.totalJobs ).arg( report.doneJobs ).arg( report.failedJobs )
              .arg( report.cancelledJobs ).arg( report.reviewJobs );
    md += QStringLiteral("- Clips: %1 (processed %2, needs review %3, failed %4)\n")
              .arg( report.totalClips ).arg( report.processedClips ).arg( report.reviewClips ).arg( report.failedClips );
    md += QStringLiteral("- Frames exported: %1\n").arg( report.framesExported );
    md += QStringLiteral("- Average FPS: %1\n").arg( number1( report.averageFps ) );

    md += QStringLiteral("\n## Action Items\n\n");
    QStringList rows;
    for( const BatchRunReportJob &j : report.jobs )
    {
        if( !( j.needsReview || j.state == QLatin1String("failed") ) ) continue;
        rows << QStringLiteral("| %1 | (job) | %2 | %3 | %4 |")
                    .arg( markdownCell( j.name.isEmpty() ? j.id : j.name ),
                          j.needsReview ? QStringLiteral("Review") : QStringLiteral("Failed"),
                          markdownCell( j.state ), markdownCell( jobActionReason( j ) ) );
    }
    for( const BatchRunReportClip &c : report.clips )
    {
        if( !( c.needsReview || c.destination == QLatin1String("Failed") || !c.error.isEmpty() ) ) continue;
        rows << QStringLiteral("| %1 | %2 | %3 | %4 | %5 |")
                    .arg( markdownCell( c.jobName.isEmpty() ? c.jobId : c.jobName ), markdownCell( c.clip ),
                          markdownCell( c.destination ), markdownCell( c.status ),
                          markdownCell( clipActionReason( c ) ) );
    }
    if( rows.isEmpty() ) md += QStringLiteral("No failed or review jobs or clips.\n");
    else
    {
        md += QStringLiteral("| Job | Clip | Destination | Status | Reason |\n|---|---|---|---|---|\n");
        md += rows.join( QLatin1Char('\n') ) + QStringLiteral("\n");
    }

    md += QStringLiteral("\n## Clips\n\n");
    md += QStringLiteral("| Job | Clip | Status | Destination | Exported | Skipped | FPS | Notes |\n"
                         "|---|---|---|---|---:|---:|---:|---|\n");
    for( const BatchRunReportClip &c : report.clips )
    {
        const QString notes = c.needsReview ? c.reviewReasons.join( QLatin1Char(' ') ) : c.error;
        md += QStringLiteral("| %1 | %2 | %3 | %4 | %5 | %6 | %7 | %8 |\n")
                  .arg( markdownCell( c.jobName.isEmpty() ? c.jobId : c.jobName ), markdownCell( c.clip ),
                        markdownCell( c.status ), markdownCell( c.destination ),
                        QString::number( c.exported ), QString::number( c.skipped ),
                        number1( c.averageFps ), markdownCell( notes ) );
    }
    return md.toUtf8();
}

QByteArray toEventsJsonl( const QList<BatchRunEvent> &timeline )
{
    QByteArray out;
    for( const BatchRunEvent &e : timeline )
    {
        out += QJsonDocument( e.toJson() ).toJson( QJsonDocument::Compact );
        out += '\n';
    }
    return out;
}

/* ---- files ---- */

bool write( const BatchRunReport &report, const QString &folder, BatchRunReportPaths *paths, QString *error )
{
    if( folder.isEmpty() )
    {
        if( error ) *error = QStringLiteral("report folder is empty");
        return false;
    }
    if( !QDir().mkpath( folder ) )
    {
        if( error ) *error = QStringLiteral("cannot create %1").arg( folder );
        return false;
    }
    const QDir dir( folder );
    const QString stamp = QDateTime::fromMSecsSinceEpoch( report.completedAtMs ).toUTC()
                              .toString( QStringLiteral("yyyyMMdd-HHmmss-zzz") );
    QString base = stamp;
    for( int i = 1; QFileInfo::exists( dir.filePath( base + QStringLiteral(".json") ) ); ++i )
        base = QStringLiteral("%1-%2").arg( stamp ).arg( i );

    BatchRunReportPaths p;
    p.events = dir.filePath( base + QStringLiteral(".events.jsonl") );
    p.csv = dir.filePath( base + QStringLiteral(".csv") );
    p.markdown = dir.filePath( base + QStringLiteral(".md") );
    p.json = dir.filePath( base + QStringLiteral(".json") );
    const QString eventsName = QFileInfo( p.events ).fileName();

    /* The JSON goes last: a reader that finds <base>.json finds the rest beside it. */
    const QList<QPair<QString, QByteArray>> files = {
        { p.events, toEventsJsonl( report.timeline ) },
        { p.csv, toCsv( report ) },
        { p.markdown, toMarkdown( report, eventsName ) },
        { p.json, toJson( report, eventsName ) },
    };
    for( const auto &f : files )
    {
        if( !writeAtomically( f.first, f.second ) )
        {
            if( error ) *error = QStringLiteral("cannot write %1").arg( f.first );
            return false;
        }
    }
    if( paths ) *paths = p;
    return true;
}

bool appendEvent( const QString &eventLogPath, const BatchRunEvent &event )
{
    if( eventLogPath.isEmpty() ) return false;
    QDir().mkpath( QFileInfo( eventLogPath ).absolutePath() );
    QFile file( eventLogPath );
    if( !file.open( QIODevice::WriteOnly | QIODevice::Append ) ) return false;
    QByteArray line = QJsonDocument( event.toJson() ).toJson( QJsonDocument::Compact );
    line += '\n';
    return file.write( line ) == line.size();
}

} // namespace batch_run_report
