/*!
 * \file CrashForensics.h
 * \brief Crash forensics / logging bundle: rotating qInstallMessageHandler
 *        sink, optional Windows minidump handler, and run-metadata stamp
 *        tying logs to dumps to profile JSONs.
 *
 * The always-on rotating log is written to
 *   <AppDataLocation>/logs/mlvapp-YYYYMMDD.log
 * with the 5 most recent date-stamped files kept on startup. Test and
 * profiling harnesses may redirect this directory with
 * MLVAPP_CRASH_FORENSICS_LOG_DIR.
 *
 * On Windows, the unhandled-exception filter writes
 *   <AppDataLocation>/logs/mlvapp-YYYYMMDD-HHMMSS.dmp
 * and appends a "CRASH:" line to today's rotating log.
 *
 * The BatchLogger --log mechanism (src/batch/BatchLogger.cpp) is NOT
 * replaced; it remains the flag-driven batch log. CrashForensics is
 * the always-on durable sink, complementary to it.
 */

#ifndef CRASH_FORENSICS_H
#define CRASH_FORENSICS_H

#include <QJsonObject>
#include <QString>

namespace CrashForensics {

/*!
 * Install the rotating qInstallMessageHandler file sink and, on Windows,
 * the SetUnhandledExceptionFilter minidump hook.  Idempotent — safe to
 * call once at process start; subsequent calls are no-ops.
 *
 * \param argc, argv  Original command line.  Captured for the
 *                    run-metadata JSON stamp.
 * \return absolute path to the rotating log file opened for this run,
 *         or an empty QString if initialization failed (e.g. the logs
 *         directory could not be created).
 */
QString install(int argc, char * argv[]);

/*!
 * Absolute path of the rotating log file for today.  Returns the same
 * path install() returned (or empty if install() wasn't called yet).
 */
QString currentLogFilePath();

/*!
 * CPU-S1-FS-PLAY-FREEZE-940MS-2 r1 (sol r9 A1): what the calling thread's last write to the rotating log
 * did. NotAttempted: no write since resetLastLogAppendStatus() (a message the logging rules filtered never
 * reaches the sink); NoSink: install() did not open a log; Written: the line was appended and flushed;
 * Failed: the open, the write or the flush failed and the line is not in the log.
 */
enum class LogAppendStatus { NotAttempted, NoSink, Written, Failed };
void resetLastLogAppendStatus();
LogAppendStatus lastLogAppendStatus();

/*!
 * Absolute path of the logs directory (the parent of the rotating log).
 */
QString logsDirectoryPath();

/*!
 * Build the run-metadata JSON object (as a compact JSON string) shared
 * between the rotating log's startup stamp and the --profile-playback
 * JSON output.
 *
 * Keys: build_sha, app_version, qt_version, os, cpu_features, command_line.
 */
QString runMetadataJson();

/*!
 * Build the opt-in perf identity block used by playback/export telemetry.
 * Schema: machine-fingerprint.v1.
 */
QJsonObject machineFingerprintObject();

/*!
 * Compact JSON form of machineFingerprintObject().
 */
QString machineFingerprintJson();

/*!
 * Publish the machine fingerprint as environment variables for C-only
 * telemetry writers. Safe to call more than once; values are cached.
 */
void publishMachineFingerprintEnvironment();

/*!
 * Persistent GUI-facing opt-in for the compact playback/export perf JSONL log.
 * Environment flags remain supported for script-driven profiling.
 */
bool performanceFieldLogSettingsEnabled();
void setPerformanceFieldLogSettingsEnabled(bool enabled);
bool performanceFieldLogRuntimeEnabled();
QString performanceFieldLogPath();
void applyPerformanceFieldLogEnvironment(bool enabled);

/*! GUI-owned opt-in presets for normal dogfooding. These remain off by
 * default and only manage environment variables marked with matching
 * *_GUI_MANAGED sentinels, so script-provided profiling environments are not
 * overwritten by the dialog.
 */
bool cudaPlaybackProfilingSettingsEnabled();
void setCudaPlaybackProfilingSettingsEnabled(bool enabled);
void applyCudaPlaybackProfilingEnvironment(bool enabled);
/*! PLAYBACK-BACKEND-SETTING-UI-1: the user's Playback Backend setting (CUDA). Only the backend rows of the
 * preset above (never its quality / scale / spin pins), with the same *_GUI_MANAGED semantics. */
void applyCudaPlaybackBackendEnvironment(bool enabled);
/*! Hybrid CPU-decode + OpenGL display shader backend (non-NVIDIA / OpenGL 3.3+ GPUs). Sets only
 *  MLVAPP_EXPERIMENTAL_GL_WINDOW_VIEWPORT and MLVAPP_EXPERIMENTAL_GPU_PROCESSING with *_GUI_MANAGED markers,
 *  clearing any inherited GUI-managed CUDA recon / AMaZE flags. */
void applyOpenGlPlaybackBackendEnvironment(bool enabled);
/*! PLAYBACK-BACKEND-SETTING-UI-1 r2: the MLVAPP_GPU_PLAYBACK_RECON_BACKEND value both functions above pin, and the
 * name the startup probe creates (adversary A1 / key3 H6 on d1312e56: they must name the same backend). */
constexpr const char *kCudaPlaybackReconBackendName = "cuda";
constexpr const char *kOpenGlPlaybackReconBackendName = "opengl";

bool dngAsyncCompressionProfilingSettingsEnabled();
int dngAsyncCompressionQueueDepthSettingsValue();
int dngAsyncCompressionThreadCountSettingsValue();
void setDngAsyncCompressionProfilingSettings(bool enabled,
                                             int queueDepth,
                                             int threadCount);
void applyDngAsyncCompressionProfilingEnvironment(bool enabled,
                                                  int queueDepth,
                                                  int threadCount);

/*!
 * Emit the startup metadata line through qInfo() so it is captured in
 * the rotating log.  Call this immediately after install().
 */
void logStartupMetadata();

} // namespace CrashForensics

#endif // CRASH_FORENSICS_H
