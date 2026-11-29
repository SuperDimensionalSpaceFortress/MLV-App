#include "BatchRetryPolicy.h"

#include "../../src/batch/BatchJob.h"

#include <QDir>
#include <QStringList>

bool BatchRetryPolicy::isSuccessfulExitCode( int exitCode )
{
    return exitCode == 0 || exitCode == 1;
}

bool BatchRetryPolicy::isPartialExitCode( int exitCode )
{
    return exitCode == 1;
}

bool BatchRetryPolicy::isLaunchFailureExitCode( int exitCode )
{
    return exitCode == kStatusDllNotFound
        || exitCode == kStatusEntryPointNotFound
        || exitCode == kStatusInvalidImageFormat;
}

bool BatchRetryPolicy::isNonRetryableExitCode( int exitCode )
{
    return exitCode == 2 || exitCode == 5 || isLaunchFailureExitCode( exitCode );
}

QString BatchRetryPolicy::describeExitCode( int exitCode )
{
    switch( exitCode )
    {
    case 0: return QStringLiteral("The export finished.");
    case 1: return QStringLiteral("The export finished, but at least one clip or frame was skipped (exit 1).");
    case 2: return QStringLiteral("MLV App rejected the job's command line or setup (exit 2).");
    case 3: return QStringLiteral("An input or output path could not be used (exit 3).");
    case 4: return QStringLiteral("The export failed (exit 4).");
    case 5: return QStringLiteral("The receipt could not be applied (exit 5).");
    default: break;
    }
    if( exitCode == kStatusDllNotFound )
        return QStringLiteral("MLV App could not start: a required DLL is missing (0xC0000135).");
    if( exitCode == kStatusEntryPointNotFound )
        return QStringLiteral("MLV App could not start: a DLL entry point was not found (0xC0000139).");
    if( exitCode == kStatusInvalidImageFormat )
        return QStringLiteral("MLV App could not start: a 32/64-bit DLL mismatch (0xC000007B).");
    if( exitCode < 0 ) return QStringLiteral("The export process crashed.");
    return QStringLiteral("The export ended with exit code %1.").arg( exitCode );
}

QString BatchRetryPolicy::outcomeName( BatchExitOutcome outcome )
{
    switch( outcome )
    {
    case BatchExitOutcome::Done:    return QStringLiteral("done");
    case BatchExitOutcome::Partial: return QStringLiteral("partial");
    case BatchExitOutcome::Retry:   return QStringLiteral("retry");
    case BatchExitOutcome::Final:   return QStringLiteral("final");
    case BatchExitOutcome::Stopped: return QStringLiteral("stopped");
    }
    return QStringLiteral("final");
}

BatchRetryDecision BatchRetryPolicy::decide( int exitCode, int attempt, bool stoppedByUser, bool watchdogFired,
                                             int maxRetries, const QString &childError )
{
    BatchRetryDecision d;
    d.maxRetries = qMax( 0, maxRetries );
    d.attempt = qMax( 0, attempt );

    /* A stop the user asked for is not a real success or failure. A watchdog kill is not the user's stop. */
    if( stoppedByUser && !watchdogFired )
    {
        d.outcome = BatchExitOutcome::Stopped;
        d.reason = QStringLiteral("Stopped by the user.");
        return d;
    }

    /* The watchdog killed the child, so its exit code says nothing; the stall itself is the failure. */
    if( !watchdogFired && isSuccessfulExitCode( exitCode ) )
    {
        d.outcome = isPartialExitCode( exitCode ) ? BatchExitOutcome::Partial : BatchExitOutcome::Done;
        d.needsReview = isPartialExitCode( exitCode );
        d.reason = describeExitCode( exitCode );
        return d;
    }

    QString failure;
    if( watchdogFired )
        failure = childError.isEmpty() ? QStringLiteral("No progress within the watchdog interval; the export was stopped.")
                                       : childError;
    else
    {
        failure = describeExitCode( exitCode );
        if( !childError.isEmpty() ) failure += QStringLiteral(" ") + childError;
    }

    const bool retryable = watchdogFired || !isNonRetryableExitCode( exitCode );
    if( retryable && d.attempt < d.maxRetries )
    {
        d.outcome = BatchExitOutcome::Retry;
        d.attempt = d.attempt + 1;
        d.reason = QStringLiteral("%1 Retry %2 of %3 scheduled.").arg( failure, QString::number( d.attempt ), QString::number( d.maxRetries ) );
        return d;
    }

    d.outcome = BatchExitOutcome::Final;
    d.pausesQueue = !watchdogFired && isNonRetryableExitCode( exitCode );
    if( d.pausesQueue )
        d.reason = QStringLiteral("%1 This would fail every remaining job the same way, so the queue was paused.").arg( failure );
    else if( retryable && d.maxRetries > 0 )
        d.reason = QStringLiteral("%1 Gave up after %2 retries.").arg( failure, QString::number( d.attempt ) );
    else
        d.reason = failure;
    return d;
}

bool BatchWatchdog::shouldFire( qint64 lastProgressMs, qint64 nowMs, qint64 intervalMs )
{
    if( intervalMs <= 0 ) return false;
    if( lastProgressMs < 0 ) return false;
    return nowMs - lastProgressMs >= intervalMs;
}

QString BatchWatchdog::reason( qint64 lastProgressMs, qint64 nowMs )
{
    const qint64 silent = lastProgressMs < 0 ? 0 : qMax( qint64( 0 ), nowMs - lastProgressMs );
    return QStringLiteral("No progress for %1 s; the export was stopped.").arg( silent / 1000 );
}

bool BatchResumeDetector::hasPartialExport( const QString &outputSubfolder )
{
    if( outputSubfolder.isEmpty() ) return false;
    const QDir dir( outputSubfolder );
    if( !dir.exists() ) return false;
    return !dir.entryList( QStringList() << QStringLiteral("*.dng") << QStringLiteral("*.DNG"),
                           QDir::Files ).isEmpty();
}

QString BatchResumeDetector::clipOutputFolder( const BatchJob &job, int index )
{
    if( index < 0 || index >= job.clips.size() || job.outputPath.isEmpty() ) return QString();
    QString error;
    const QString name = batch_job::outputNameFor( job, index, &error );
    if( name.isEmpty() ) return QString();
    return QDir( job.outputPath ).filePath( name );
}

bool BatchResumeDetector::jobHasPartialExport( const BatchJob &job )
{
    for( int i = 0; i < job.clips.size(); ++i )
        if( hasPartialExport( clipOutputFolder( job, i ) ) ) return true;
    return false;
}
