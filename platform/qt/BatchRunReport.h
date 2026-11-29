#ifndef BATCHRUNREPORT_H
#define BATCHRUNREPORT_H

/* IN-APP-BATCH-ORCHESTRATOR-PARITY-1: the Batch Queue's run report: a manifest (JSON, CSV, Markdown) and the
 * event timeline (JSON lines), written into one folder when a queue run ends.
 *
 * Ported from MLV-Batch-Orchestrator:
 *  - BatchRunEvent / appendEvent / toEventsJsonl: Services/RunEventWriter.cs (one standalone JSON object per
 *    line, appended as it happens so a crash leaves the earlier events readable; event names follow its
 *    session_started / worker_exited / clip_retry_scheduled vocabulary).
 *  - build / toJson / toCsv / toMarkdown / write: Services/RunManifestWriter.cs (<completedAt>.json/.csv/.md
 *    with a unique-name suffix, Totals / Action Items / Clips sections, CSV formula neutralization, Markdown
 *    cell escaping, per-clip Processed / Review / Failed destination).
 *  - the failure detail a failed clip carries: Services/ErrorLogWriter.cs (exit code, frames exported), here as
 *    report columns instead of a separate .error.log.
 *
 * Every file is written with writeAtomically (AtomicFileReplace.h), as BatchJobStore does. QtCore only. */

#include "BatchJobStore.h"

#include <QByteArray>
#include <QJsonObject>
#include <QList>
#include <QString>
#include <QStringList>

#include <limits>

struct BatchRunEvent
{
    static constexpr int kUnset = std::numeric_limits<int>::min();

    qint64 atMs = 0;     /* ms since the epoch (UTC) */
    QString type;        /* session_started, job_started, clip_done, clip_failed, clip_resumed, review_flagged,
                          * watchdog_fired, retry_scheduled, job_finished, session_completed */
    QString jobId;
    QString clip;        /* empty = the whole job */
    QString message;
    int exitCode = kUnset;
    int attempt = kUnset;
    qint64 exported = -1;
    qint64 skipped = -1;
    double elapsedSeconds = -1.0;

    QJsonObject toJson() const;
    /* The child's done / fail / resume events as timeline events (clip_done, clip_failed, clip_resumed).
     * False for every other event. */
    static bool fromChildEvent( const QString &jobId, qint64 atMs, const QJsonObject &childEvent,
                                BatchRunEvent *out );
};

struct BatchRunReportClip
{
    QString jobId;
    QString jobName;
    QString clip;
    QString status;      /* done, failed, cancelled, or the job's state when the child never reported it */
    QString destination; /* Processed, Review, Failed, Cancelled, Not run */
    qint64 exported = 0;
    qint64 skipped = 0;
    double elapsedSeconds = 0.0;
    double averageFps = 0.0;
    QString error;
    bool needsReview = false;
    QStringList reviewReasons;
};

struct BatchRunReportJob
{
    QString id;
    QString name;
    QString state;
    int exitCode = -1;
    int retryAttempts = 0;
    QString lastRetryError;
    bool watchdogFired = false;
    bool needsReview = false;
    QStringList reviewReasons; /* job-level and clip-level, in order */
    QString message;
    qint64 framesDone = 0;
    qint64 framesTotal = 0;
};

struct BatchRunReport
{
    static constexpr const char *kSchema = "mlvapp.batch-run-report/1";

    qint64 startedAtMs = 0;
    qint64 completedAtMs = 0;
    QString machineName;
    int totalJobs = 0;
    int doneJobs = 0;
    int failedJobs = 0;
    int cancelledJobs = 0;
    int reviewJobs = 0;
    int totalClips = 0;
    int processedClips = 0;
    int reviewClips = 0;
    int failedClips = 0;
    qint64 framesExported = 0;
    double averageFps = 0.0;
    QList<BatchRunReportJob> jobs;
    QList<BatchRunReportClip> clips;
    QList<BatchRunEvent> timeline;
};

struct BatchRunReportPaths
{
    QString json;
    QString csv;
    QString markdown;
    QString events;
};

namespace batch_run_report {

/* Build the report. A job's clip status and review flags come from its events after its last job_started
 * (the attempt that settled it); retries are counted across the whole timeline. */
BatchRunReport build( const QList<QueuedJob> &jobs, const QList<BatchRunEvent> &timeline,
                      qint64 startedAtMs, qint64 completedAtMs, const QString &machineName );

QByteArray toJson( const BatchRunReport &report, const QString &eventLogFileName = QString() );
QByteArray toCsv( const BatchRunReport &report );
QByteArray toMarkdown( const BatchRunReport &report, const QString &eventLogFileName = QString() );
QByteArray toEventsJsonl( const QList<BatchRunEvent> &timeline );

/* One CSV field: quoted when needed; with neutralizeFormula a value whose first non-blank character is
 * = + - @ gets a leading ' so a spreadsheet does not run it. */
QString csvField( const QString &value, bool neutralizeFormula );
/* hh:mm:ss (hours may exceed 24). */
QString formatElapsed( double seconds );

/* Write <completedAt>.events.jsonl, .csv, .md and .json (last) into folder, each atomically. The base name is
 * the UTC completion time, yyyyMMdd-HHmmss-zzz, with -1, -2 ... when a report of that name exists. */
bool write( const BatchRunReport &report, const QString &folder, BatchRunReportPaths *paths, QString *error );

/* Append one event line to a live timeline file (not atomic by design: earlier lines survive a crash). */
bool appendEvent( const QString &eventLogPath, const BatchRunEvent &event );

} // namespace batch_run_report

#endif // BATCHRUNREPORT_H
