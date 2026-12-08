#ifndef BATCHCONTEXT_H
#define BATCHCONTEXT_H

#include <QString>
#include <cstdint>
#include "BatchRenderedVideoPlan.h"
#include "BatchTypes.h"

/* Static singleton holding batch-mode flags.
 * Set once at startup from CLI args, read throughout the codebase.
 * Intentionally uses a separate .cpp for static member definitions
 * to avoid MinGW linker issues with inline statics. */
class BatchContext
{
public:
    static void setBatchMode(bool enabled);
    static bool isBatchMode();

    static void setSkipErrors(bool skip);
    static bool skipErrors();

    static void setVerbose(bool verbose);
    static bool isVerbose();

    static void setLogPath(const QString &path);
    static QString logPath();

    static void setReceiptPath(const QString &path);
    static QString receiptPath();

    static void setUseDefaultReceipt(bool use);
    static bool useDefaultReceipt();

    static void setResumeEnabled(bool enabled);
    static bool resumeEnabled();

    static void setMaxFrames(uint32_t frames);
    static uint32_t maxFrames();

    /* RAW-LEVELS-AUTO-DETECT-1: validate-and-fix RAW levels at clip import (default on; --no-raw-levels-validate). */
    static void setRawLevelsValidate(bool enabled);
    static bool rawLevelsValidate();

    static void setCdngCodecOffset(int offset);
    static int cdngCodecOffset();

    static void setExportFormatRequest(const BatchExportFormatRequest &request);
    static BatchExportFormatRequest exportFormatRequest();

    static void setRenderedVideoRenderSettings(
        const BatchRenderedVideoRenderSettings &settings);
    static BatchRenderedVideoRenderSettings renderedVideoRenderSettings();

    static void setRenderedVideoFfmpegExecutable(const QString &executable);
    static QString renderedVideoFfmpegExecutable();

    /* DEBAYER-ADVISOR-1: --debayer-advisor-apply (rendered export only). Default false: the receipt's debayer. */
    static void setDebayerAdvisorApply(bool apply);
    static bool debayerAdvisorApply();

    /* --job <job.json>: the clip set, per-clip receipts, cut override and naming rule. */
    static void setJob(const BatchJob &job);
    static BatchJob job();
    static bool hasJob();

private:
    BatchContext() = delete; /* Pure static — no instances */

    static bool s_batchMode;
    static bool s_skipErrors;
    static bool s_verbose;
    static bool s_useDefaultReceipt;
    static bool s_resumeEnabled;
    static bool s_debayerAdvisorApply;
    static uint32_t s_maxFrames;
    static bool s_rawLevelsValidate;
    static int s_cdngCodecOffset;
    static BatchExportFormatRequest s_exportFormatRequest;
    static BatchRenderedVideoRenderSettings s_renderedVideoRenderSettings;
    static QString s_renderedVideoFfmpegExecutable;
    static QString s_logPath;
    static QString s_receiptPath;
};

#endif // BATCHCONTEXT_H
