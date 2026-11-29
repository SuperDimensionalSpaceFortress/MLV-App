#ifndef BATCHTYPES_H
#define BATCHTYPES_H

#include "../../platform/qt/ExportCodecIds.h"
#include "../../platform/qt/StretchFactors.h"
#include "RawAspectStretchPolicy.h"

#include <QList>
#include <QString>

#include <cstdint>

/* Shared type header for batch mode.
 * Include this instead of MainWindow.h to avoid circular dependencies.
 * Keep this header lightweight — no Qt widget includes. */

enum class BatchExportFormat : int
{
    Cdng = 0,
    RenderedVideo = 1,
    Unknown = -1
};

/* Processing profile for batch export.
 * v1 (Phases 1-5): Uses MLV-App defaults on file open. Only receiptPath
 * and exportFormat are stored here.
 * v1.1 (Phase 6): receiptPath will point to a .marxml file whose parsed
 * settings are applied to the mlvObject_t before export. */
struct ProcessingProfile
{
    QString receiptPath;                 /* Path to .marxml receipt (Phase 6) */
    QString exportFormat = QStringLiteral("cdng"); /* Export format identifier */
};

/* BATCH-CLI-JOB-FILE-PROGRESS-JSON-1: one batch job, as read from `--job <job.json>` (BatchJob.cpp) and
 * written by the GUI's JobStore. One job = a set of clips sharing one export preset. */
struct BatchJobClip
{
    QString path;        /* the .mlv to export */
    QString receiptPath; /* this clip's own .marxml (its grade); empty = the job receipt */
    QString outputName;  /* explicit output name; empty = expand the job's naming rule */
};

struct BatchJob
{
    QString id;                  /* stable id (the GUI queue's row key); informational for the CLI */
    QString name;                /* display name */
    QList<BatchJobClip> clips;
    QString receiptPath;         /* job-wide .marxml; empty = defaults / GUI default-receipt rules */
    QString outputPath;          /* destination directory */
    QString exportFormat = QStringLiteral("cdng"); /* any --export-format value */
    QString cdngCodec;           /* --cdng-codec value; empty = default */
    QString renderedCodec;       /* --rendered-codec value */
    QString renderedContainer;   /* --rendered-container value */
    int renderedResizeWidth = 0;
    int renderedResizeHeight = 0;
    bool renderedResizeHeightLocked = false;
    QString renderedFfmpeg;      /* --rendered-ffmpeg value */
    uint32_t cutIn = 0;          /* 0 = each clip's receipt cut-in */
    uint32_t cutOut = 0;         /* 0 = each clip's receipt cut-out */
    QString namingRule = QStringLiteral("{clip}");
    bool skipErrors = false;
    bool resume = false;
    uint32_t maxFrames = 0;
    bool lookSidecar = false;    /* CDNG: write the Look Assist .cube beside each DNG folder (--look-sidecar) */
    bool loaded = false;         /* true once read from a job file */
};

/* Result of exporting a single MLV clip to CDNG. */
struct ProcessResult
{
    bool success = false;
    QString errorMessage;
    int framesExported = 0;
    int framesSkipped = 0;
    int gpuFrames = 0;   /* exported frames whose Dual ISO reconstruction came from the trusted GPU path */
    double elapsedSeconds = 0.0;
    QString outputFolder; /* the clip's DNG folder, once created (CDNG-LOOK-ASSIST-SIDECAR-1 writes beside it) */
};

#endif // BATCHTYPES_H
