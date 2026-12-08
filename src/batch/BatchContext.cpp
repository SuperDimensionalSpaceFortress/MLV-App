#include "BatchContext.h"

/* Static member definitions */
bool BatchContext::s_batchMode = false;
bool BatchContext::s_skipErrors = false;
bool BatchContext::s_verbose = false;
bool BatchContext::s_useDefaultReceipt = false;
bool BatchContext::s_resumeEnabled = false;
bool BatchContext::s_debayerAdvisorApply = false;
uint32_t BatchContext::s_maxFrames = 0;
int BatchContext::s_cdngCodecOffset = 0;
BatchExportFormatRequest BatchContext::s_exportFormatRequest;
BatchRenderedVideoRenderSettings BatchContext::s_renderedVideoRenderSettings;
QString BatchContext::s_renderedVideoFfmpegExecutable;
QString BatchContext::s_logPath;
QString BatchContext::s_receiptPath;

void BatchContext::setBatchMode(bool enabled) { s_batchMode = enabled; }
bool BatchContext::isBatchMode() { return s_batchMode; }

void BatchContext::setSkipErrors(bool skip) { s_skipErrors = skip; }
bool BatchContext::skipErrors() { return s_skipErrors; }

void BatchContext::setVerbose(bool verbose) { s_verbose = verbose; }
bool BatchContext::isVerbose() { return s_verbose; }

void BatchContext::setLogPath(const QString &path) { s_logPath = path; }
QString BatchContext::logPath() { return s_logPath; }

void BatchContext::setReceiptPath(const QString &path) { s_receiptPath = path; }
QString BatchContext::receiptPath() { return s_receiptPath; }

void BatchContext::setUseDefaultReceipt(bool use) { s_useDefaultReceipt = use; }
bool BatchContext::useDefaultReceipt() { return s_useDefaultReceipt; }

void BatchContext::setResumeEnabled(bool enabled) { s_resumeEnabled = enabled; }
bool BatchContext::resumeEnabled() { return s_resumeEnabled; }

bool BatchContext::s_rawLevelsValidate = true;
void BatchContext::setRawLevelsValidate(bool enabled) { s_rawLevelsValidate = enabled; }
bool BatchContext::rawLevelsValidate() { return s_rawLevelsValidate; }

void BatchContext::setMaxFrames(uint32_t frames) { s_maxFrames = frames; }
uint32_t BatchContext::maxFrames() { return s_maxFrames; }

void BatchContext::setCdngCodecOffset(int offset) { s_cdngCodecOffset = offset; }
int BatchContext::cdngCodecOffset() { return s_cdngCodecOffset; }

void BatchContext::setExportFormatRequest(const BatchExportFormatRequest &request)
{
    s_exportFormatRequest = request;
}

BatchExportFormatRequest BatchContext::exportFormatRequest()
{
    return s_exportFormatRequest;
}

void BatchContext::setRenderedVideoRenderSettings(
    const BatchRenderedVideoRenderSettings &settings)
{
    s_renderedVideoRenderSettings = settings;
}

BatchRenderedVideoRenderSettings BatchContext::renderedVideoRenderSettings()
{
    return s_renderedVideoRenderSettings;
}

void BatchContext::setRenderedVideoFfmpegExecutable(const QString &executable)
{
    s_renderedVideoFfmpegExecutable = executable.trimmed();
}

QString BatchContext::renderedVideoFfmpegExecutable()
{
    return s_renderedVideoFfmpegExecutable;
}

void BatchContext::setDebayerAdvisorApply(bool apply) { s_debayerAdvisorApply = apply; }
bool BatchContext::debayerAdvisorApply() { return s_debayerAdvisorApply; }

static BatchJob s_job;

void BatchContext::setJob(const BatchJob &job)
{
    s_job = job;
}

BatchJob BatchContext::job()
{
    return s_job;
}

bool BatchContext::hasJob()
{
    return s_job.loaded;
}
