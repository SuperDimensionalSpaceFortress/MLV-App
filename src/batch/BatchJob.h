#ifndef BATCHJOB_H
#define BATCHJOB_H

/* BATCH-CLI-JOB-FILE-PROGRESS-JSON-1: the job file (`MLVApp --batch --job <job.json>`).
 *
 * One reader and one writer, used by the CLI and by the GUI's JobStore, so the queue's persisted jobs and
 * the jobs a child process runs are the same document. Widget-free.
 *
 *   {
 *     "schema": "mlvapp.batch-job/1",
 *     "id": "...", "name": "...",
 *     "clips": [ { "path": "<clip>", "receipt": "<clip receipt .marxml>", "outputName": "" } ],
 *     "receipt": "",                      job-wide receipt (used where a clip has none)
 *     "output": "<destination directory>",
 *     "format": "cdng" | "rendered" | any --export-format alias,
 *     "cdngCodec": "uncompressed" | "lossless" | "fast-pass",
 *     "rendered": { "codec": "prores", "container": "mov", "resizeWidth": 0, "resizeHeight": 0,
 *                   "resizeHeightLocked": false, "ffmpeg": "" },
 *     "cutIn": 0, "cutOut": 0,             0 = the clip receipt's own range
 *     "naming": "{clip}",                  tokens {clip} {index} {index:N} {job}
 *     "skipErrors": false, "resume": false, "maxFrames": 0
 *   }
 */

#include "BatchTypes.h"

#include <QByteArray>
#include <QJsonObject>
#include <QString>
#include <QStringList>

namespace batch_job {

constexpr const char *kSchema = "mlvapp.batch-job/1";

/* Parse a job document. False with *error set on a malformed or incomplete job (no clips, no output). */
bool fromJson(const QByteArray &json, BatchJob *job, QString *error);
bool loadFile(const QString &path, BatchJob *job, QString *error);

QJsonObject toJsonObject(const BatchJob &job);
QByteArray toJson(const BatchJob &job);

/* The output name for clip `index` (0-based) of `job`: the clip's explicit outputName, else the naming rule
 * expanded. Empty with *error set when the result is empty or would leave the destination directory. */
QString outputNameFor(const BatchJob &job, int index, QString *error);

/* The folder Windows makes of a name: trailing dots and spaces dropped, case folded. Two output names with one key
 * export into one folder (the queue's cross-job check uses it too, INAPP-BATCH-SPLIT-C-GUI-1 r4 B2). */
QString windowsFolderKey(const QString &name);

/* sol r4b A8: "<a> and <b>" for the first two clip paths whose base names are one name ignoring case (on a
 * case-sensitive file system, clip files whose names differ only in case would both export to <output>/<name>),
 * or empty. */
QString folderOutputClash(const QStringList &clipPaths);

/* Expand a naming rule: {clip} = clip base name, {index} = 1-based index, {index:N} = zero-padded to N,
 * {job} = job name. Unknown tokens are kept literally. */
QString expandNamingRule(const QString &rule, const QString &clipBaseName, int index1, const QString &jobName);

/* The batch flags this job means, in QCommandLineParser form (without the program name): --input <first
 * clip> --output <dir> --export-format ... . The runner then validates them exactly as typed flags. Empty for a
 * job without clips (fromJson never returns one). */
QStringList toBatchArguments(const BatchJob &job);

/* IN-APP-BATCH-GPU-EXPORT-GATE-1: when MLVAPP_GPU_EXPORT is enabled and
 * MLVAPP_GPU_EXPORT_EXPECTED_DLL_SHA256 is set, open the resolved CUDA backend DLL with an exclusive
 * non-writable/non-deletable share lock (Windows) or O_NOFOLLOW fd (POSIX), verify its exact SHA-256
 * directly from that handle/fd, and keep the handle pinned for the worker's lifetime so the DLL cannot
 * be replaced between verification and LoadLibrary. On missing/mismatched/malformed hash, unset
 * MLVAPP_GPU_EXPORT and MLVAPP_GPU_EXPORT_TRUSTED so the worker fails closed safely to CPU. */
bool verifyPinnedGpuExportDllBeforeRun(QString *reasonOut = nullptr);
/* Test-only: release the process-lifetime pinned DLL handle so temporary test directories can be cleaned. */
void releasePinnedGpuExportDllForTests();

} // namespace batch_job

#endif // BATCHJOB_H
