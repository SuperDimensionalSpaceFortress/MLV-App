#ifndef BATCHRETRYPOLICY_H
#define BATCHRETRYPOLICY_H

/* IN-APP-BATCH-ORCHESTRATOR-PARITY-1: what the Batch Queue does when a child export ends, when a silent
 * child is stopped, and when a retried CDNG job resumes from frames already written.
 *
 * Ported from MLV-Batch-Orchestrator:
 *  - decide():            Services/OrchestratorEngine.cs ApplyWorkerExit, IsSuccessfulExitCode,
 *                         IsPartialExitCode, IsNonRetryableExitCode, IsConverterLaunchFailureExitCode,
 *                         ShouldPauseRunAfterExit, DescribeSetupFailure, BuildFailureReason;
 *                         the max-retries default (0) is Models/OrchestratorConfig.cs MaxRetryAttempts.
 *                         A stop the user asked for is not a success or a failure (MainForm.cs worker exit:
 *                         "If we're stopping ... skip all file movement").
 *  - BatchWatchdog:       Services/WorkerWatchdog.cs Evaluate (fires once silent >= timeout; 0 disables);
 *                         the 10 minute default is OrchestratorConfig.cs WorkerTimeoutMinutes. A killed
 *                         worker goes through the normal exit rules (MainForm.cs CheckHungWorkers), so here
 *                         watchdogFired is a retryable failure.
 *  - BatchResumeDetector: Services/ResumeDetector.cs HasPartialExport (any DNG in the clip's output folder
 *                         means pass --resume; the child does all frame arithmetic itself).
 *
 * Exit codes of the child (`MLVApp --batch`): 0 OK, 1 partial, 2 usage, 3 input, 4 export failure,
 * 5 receipt. 2 and 5 (and a Windows loader failure) are final and pause the queue, because every remaining
 * job would fail the same way; 3, 4, a crash and anything else are retryable. There is no backoff in the
 * orchestrator: a retry is simply queued again.
 *
 * Pure and QtCore-only (the resume detector reads the file system, nothing else). */

#include "../../src/batch/BatchTypes.h"

#include <QString>

enum class BatchExitOutcome
{
    Done,    /* exit 0: Processed */
    Partial, /* exit 1: the job finished but skipped something; Done, and the job goes to Review */
    Retry,   /* retryable failure with attempts left: queue it again */
    Final,   /* failed for good */
    Stopped  /* the user paused or cancelled it: neither success nor failure, no attempt used */
};

struct BatchRetryDecision
{
    BatchExitOutcome outcome = BatchExitOutcome::Final;
    bool needsReview = false;  /* Partial */
    bool pausesQueue = false;  /* Final on a setup failure (2, 5, loader): stop starting new jobs */
    int attempt = 0;           /* retries used after this decision (attempt + 1 on Retry) */
    int maxRetries = 0;
    QString reason;            /* plain-language, for the job's message and the run report */
};

class BatchRetryPolicy
{
public:
    /* OrchestratorConfig.cs MaxRetryAttempts default. */
    static constexpr int kDefaultMaxRetries = 0;

    /* Windows loader NTSTATUS exits: the process never ran MLV App code. */
    static constexpr int kStatusDllNotFound = static_cast<int>( 0xC0000135u );
    static constexpr int kStatusEntryPointNotFound = static_cast<int>( 0xC0000139u );
    static constexpr int kStatusInvalidImageFormat = static_cast<int>( 0xC000007Bu );

    /* attempt = retries already used for this job (0 on the first run). childError = the child's last fail
     * or error text (QueuedJob::message), used as the failure reason when present. */
    static BatchRetryDecision decide( int exitCode, int attempt, bool stoppedByUser, bool watchdogFired,
                                      int maxRetries = kDefaultMaxRetries,
                                      const QString &childError = QString() );

    static bool isSuccessfulExitCode( int exitCode );
    static bool isPartialExitCode( int exitCode );
    static bool isNonRetryableExitCode( int exitCode );
    static bool isLaunchFailureExitCode( int exitCode );
    /* One plain sentence for an exit code. */
    static QString describeExitCode( int exitCode );
    static QString outcomeName( BatchExitOutcome outcome );
};

class BatchWatchdog
{
public:
    /* OrchestratorConfig.cs WorkerTimeoutMinutes = 10. */
    static constexpr qint64 kDefaultIntervalMs = 10LL * 60LL * 1000LL;

    /* True when a running job has been silent for at least intervalMs. lastProgressMs is the clock value of
     * the child's last event (set it when the child starts); -1 = unknown, never fires. intervalMs <= 0
     * disables the watchdog. The clock is the caller's (any monotonic ms counter). */
    static bool shouldFire( qint64 lastProgressMs, qint64 nowMs, qint64 intervalMs = kDefaultIntervalMs );
    /* "No progress for 612 s; the export was stopped." */
    static QString reason( qint64 lastProgressMs, qint64 nowMs );
};

class BatchResumeDetector
{
public:
    /* Any .dng file in the folder (not recursive), as ResumeDetector.HasPartialExport. */
    static bool hasPartialExport( const QString &outputSubfolder );
    /* The output folder the child writes clip `index` of `job` to: outputPath/<outputNameFor>. Empty when
     * the name cannot be derived. */
    static QString clipOutputFolder( const BatchJob &job, int index );
    /* True when any clip of the job has a partial export, so the retry should run with --resume. */
    static bool jobHasPartialExport( const BatchJob &job );
};

#endif // BATCHRETRYPOLICY_H
