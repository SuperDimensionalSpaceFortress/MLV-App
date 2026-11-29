#ifndef BATCHPREFLIGHT_H
#define BATCHPREFLIGHT_H

/* IN-APP-BATCH-ORCHESTRATOR-PARITY-1: the Batch Queue's preflight check, ported from the external
 * orchestrator's PreflightValidator (Services/PreflightValidator.cs) and adapted to in-app jobs.
 *
 * run() looks at every queued job before the queue starts and returns plain-language issues, each with a
 * suggested fix. A Blocker means the job would fail or damage other output; a Warning means it can run.
 *
 * The checks are pure: every filesystem question (does a file exist, can a folder be written, how much
 * space is free, what does a receipt reference) goes through PreflightProbes, so the console suite fakes
 * the filesystem. realProbes() is the QtCore implementation (QFileInfo, QStorageInfo, a probe file,
 * ReceiptLoader).
 *
 * The output-size estimate is separate and pure as well: the caller knows each clip's width, height, bit
 * depth and frame count, calls estimateCdngBytes() (or estimateFromSourceBytes() when it only knows the
 * source size) and passes the per-job total in PreflightInput::estimatedBytes. 0 means unknown, and then
 * only the low-space check runs for that job.
 *
 * QtCore only, widget-free. */

#include "../../src/batch/BatchTypes.h"

#include <QList>
#include <QString>

#include <functional>

namespace batch_preflight {

enum class PreflightSeverity { Blocker, Warning };

struct PreflightIssue
{
    PreflightSeverity severity = PreflightSeverity::Warning;
    QString jobId;    /* the job the issue belongs to; empty = the whole queue */
    QString code;     /* stable machine code, e.g. OUTPUT_NOT_WRITABLE */
    QString message;  /* plain language, ending with the suggested fix */
};

struct PreflightInput
{
    BatchJob job;
    qint64 estimatedBytes = 0; /* the job's estimated output size; 0 = unknown */
};

struct PreflightOptions
{
    /* Create a missing destination folder now (the "Start" case); otherwise a missing one is a Warning
     * (the manual "Check" case). Orchestrator: PreflightOptions.ForStart / ForManualCheck. */
    bool createMissingDirectories = false;
    bool checkWritable = true;
    bool checkDiskSpace = true;
    /* Warn when a drive would be left with less than this free. Orchestrator default: 10 GiB. */
    qint64 minimumFreeBytes = 10LL * 1024 * 1024 * 1024;
};

/* What a receipt references on disk (ReceiptSettings: lutEnabled/lutName, darkFrameEnabled/darkFrameFileName). */
struct PreflightReceiptRefs
{
    bool lutEnabled = false;
    QString lutName;
    int darkFrameMode = 0; /* 0 = off, 1 = external file, 2 = internal */
    QString darkFrameFileName;
};

struct PreflightVolume
{
    bool ok = false;           /* false = free space could not be read */
    QString root;              /* volume identity, e.g. "D:/" */
    QString displayName;       /* e.g. "D:" */
    qint64 bytesAvailable = 0;
};

struct PreflightProbes
{
    std::function<bool( const QString &path )> fileExists;   /* an existing regular file */
    std::function<bool( const QString &path )> fileReadable;
    std::function<bool( const QString &path )> dirExists;
    /* Create and delete a probe file in an existing folder. */
    std::function<bool( const QString &dir, QString *error )> canWrite;
    /* Create a folder and its parents. */
    std::function<bool( const QString &dir, QString *error )> makePath;
    /* The volume holding an existing folder. */
    std::function<PreflightVolume( const QString &existingDir )> volume;
    /* Parse a receipt; false with *error set when it cannot be read. */
    std::function<bool( const QString &receiptPath, PreflightReceiptRefs *refs, QString *error )> readReceipt;
};

/* The real filesystem. */
PreflightProbes realProbes();

QList<PreflightIssue> run( const QList<PreflightInput> &inputs );
QList<PreflightIssue> run( const QList<PreflightInput> &inputs, const PreflightProbes &probes,
                           const PreflightOptions &options = PreflightOptions() );

bool hasBlockers( const QList<PreflightIssue> &issues );

/* ---- output-size estimate (pure) ---- */

/* Bytes the CDNG writer adds to every frame (src/dng/dng.c HEADER_SIZE). */
constexpr qint64 kDngHeaderBytes = 1536;
/* Assumed lossless (LJ92) size relative to uncompressed. An assumption, not a measurement: raw frames
 * typically compress to 50-65%; the upper end keeps the space check on the safe side. */
constexpr double kLosslessRatio = 0.65;
/* The orchestrator's fallback: output is about 12x the source clip bytes (ExportSizeMultiplier). */
constexpr int kSourceExpansionMultiplier = 12;

/* Estimated CDNG output for one clip: frames * (header + width*height*bitsPerPixel/8), scaled by
 * kLosslessRatio for "lossless"/"compressed". "fast-pass" copies the source frames, so it is estimated as
 * uncompressed (an upper bound). 0 when any input is invalid. Saturates instead of overflowing. */
qint64 estimateCdngBytes( int width, int height, int bitsPerPixel, qint64 frames, const QString &cdngCodec );

/* Orchestrator fallback when only the source size is known: sourceBytes * multiplier, saturating. */
qint64 estimateFromSourceBytes( qint64 sourceBytes, int multiplier = kSourceExpansionMultiplier );

/* "412.0 GB" (GiB arithmetic, labelled GB as the orchestrator does). */
QString formatBytes( qint64 bytes );

} // namespace batch_preflight

#endif // BATCHPREFLIGHT_H
