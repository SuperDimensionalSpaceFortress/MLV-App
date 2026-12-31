#ifndef BATCHRUNNER_H
#define BATCHRUNNER_H

#include <QAtomicInt>
#include <QByteArray>
#include <QString>
#include <QStringList>
#include "BatchJob.h"
#include "BatchRenderedVideoPlan.h"
#include "RawAspectStretchPolicy.h"
#include "CdngSequenceExport.h"

#include <cstdint>
#include <string>

class ReceiptSettings;
class QCommandLineParser;
namespace debayeradvisor { struct Verdict; }

/* Orchestrates headless batch CDNG export.
 * Called from main.cpp after CLI args are parsed.
 * Opens each MLV, calls CdngSequenceExport::exportCdngSequence(), logs results. */
class BatchRunner
{
public:
    /* Run the batch export.
     * inputPath: single .mlv file or folder of .mlv files
     * outputPath: root output directory
     * Returns process exit code (see CLAUDE.md exit code table). */
    static int run(const QString &inputPath, const QString &outputPath);

    /* --job <file>: replace the flag in args (QCommandLineParser form, program name first) with the flags the job
     * means (batch_job::toBatchArguments), put exactly where --job was typed (so always before any "--"), so every
     * existing check and exit code applies to a job exactly as to typed flags; the job is stored in BatchContext.
     * Returns 0 (also when there is no --job), or 2 for a job file that cannot be read, a second --job, or a --job
     * given with any spelling the parser reads as --input / --output. The one-argument form parses with the batch
     * option shapes (addBatchOptionShapes). */
    static int expandJobArguments(QStringList *args);
    /* r4 B1: the same, deciding from a parse by the caller's parser (main.cpp passes the batch parser), so an option's
     * VALUE shaped like a flag (--log -out.log, --log --job=x.json) is never read as a flag. */
    static int expandJobArguments(QStringList *args, QCommandLineParser *parser);
    /* r3 B1: true when args ask for --progress-json as an option (never as another option's value). */
    static bool progressJsonRequested(const QStringList &args);
    static bool progressJsonRequested(const QStringList &args, QCommandLineParser *parser);
    /* r3 B1: the batch options main.cpp registers, by name and whether each takes a value (no help text). */
    static void addBatchOptionShapes(QCommandLineParser *parser);

    /* adversary e542ecc0 A1: the output a rendered run is planned against. A job's output is a destination folder (the
     * job declares it so), and so is an existing directory: either is given a trailing separator, so a folder named
     * "out.v1" is never read as an explicit output file with the extension "v1". Any other path is returned as given
     * (the plain CLI keeps master's rule: a non-existent path with a suffix is an explicit output file). */
    static QString renderedPlanningOutput(const QString &outputPath, bool jobMode);

    /* sol r5 A1: the rendered partial file for finalPath, <name>.mlvapp-partial-<pid>-<n>.<ext>, new on every
     * call, so no partial name is ever another clip's output. sol r6 A1: the file is created (empty) by this
     * call, skipping every name that already exists, so it belongs to the caller, who removes or renames it.
     * sol r6 A3: <name> is shortened so the leaf fits 255. Empty when finalPath is, or no file can be created. */
    static QString renderedPartialPathFor( const QString &finalPath );
    /* sol r6 A1/A3: the same with the process id and counter given, so a test can replay a fixed pid and
     * counter. renderedPartialCandidate is the name for one (pid, n), with no file-system access. */
    static QString renderedPartialPathFor( const QString &finalPath, qint64 pid, QAtomicInt &counter );
    static QString renderedPartialCandidate( const QString &finalPath, qint64 pid, int n );
    /* adversary e542ecc0 A2: the same with the whole-path limit given (UTF-8 bytes without the NUL; 0 = none).
     * renderedPartialCandidate passes renderedPartialPathMaxBytes of the platform's limit on POSIX and 0 on Windows. */
    static QString renderedPartialCandidateWithin( const QString &finalPath, qint64 pid, int n, int pathMaxBytes );
    /* r3 B2: the whole-path cap for a platform limit counted WITH its NUL (pathconf(dir, _PC_PATH_MAX), else PATH_MAX:
     * 4096 on Linux, 1024 on macOS): that limit less one. */
    static int renderedPartialPathMaxBytes( long platformPathMax );
    /* sol r6 A3: true when leaf (a file in clip baseName's CDNG folder) is a partial a stopped run of that clip
     * left: <clip>_*.partial, or that name shortened to 255 by dngPartialFilenameFor. */
    static bool isResumePartialOf( const QString &leaf, const QString &baseName );
    /* adversary b8c1326a A1: true when leaf carries a .<pid>-<n>.partial token whose process may still be writing it
     * (dngPartialWriterIsAlive); a resume sweep leaves such a partial alone. */
    static bool resumePartialWriterIsAlive( const QString &leaf );
    /* adversary 6689da93 A1: a partial's .<pid>-<n> token names a process on the host that wrote it. On network storage
     * another host may be that writer, and this host's process table cannot see it, so a resume sweep there removes no
     * tokened partial. True for a UNC path (\\server\share, \\?\UNC\...), a drive Windows reports as remote, or a
     * network file system type (nfs*, cifs, smb*, afpfs, webdav, 9p, ceph, fuse.*, ...). Pure; the sweep passes
     * QStorageInfo's type and the drive answer. */
    static bool resumeFolderIsNetworkStorage( const QString &folder, const QByteArray &fileSystemType, bool remoteDrive );
    /* adversary 6689da93 A1: true when leaf carries a writer's .<pid>-<n>.partial token (any pid). */
    static bool resumePartialHasWriterToken( const QString &leaf );
    /* adversary 86382f40 A1: a CDNG clip's FAIL record. Its error text can carry a path in another form than the one
     * registered (the absolute clip path inside an open error), so the text is registered (F5) before it is printed. */
    static void logClipFailure( const QString &clip, const ProcessResult &res );
    /* LOOK-ASSIST-WORKER-THROW-GUARDS-1 r14 (sol r13 1): writes the FAIL record of a clip that is counted already, on both routes. No
     * exception comes out of it, so the next clip has its turn. When build throws, a fixed line stands for the record, which takes no
     * memory. The line is written once: a writer that throws can have put it on stderr before, and a second one would be a second record. */
    template <typename Build>
    static void reportFailedClip( const Build &build )
    {
        QString line;
        try { line = build(); }
        catch( ... ) { line = failRecordWithoutClip(); }
        writeFailRecord( line );
    }
    /* adversary 86382f40 A4: publish a verified rendered partial under its final name in one atomic replace; an
     * existing final is never removed first, so a stop or a failed rename leaves the old final whole. */
    static bool publishRenderedOutput( const QString &partialPath, const QString &finalPath );
    /* RENDER-DEBAYER-FAILURE-BLACK-FRAME-1: the clock of the partial's removal (removeRenderedPartial), and a way to call
     * that removal alone, for tests. nowMs is read once before the first try, once after every failed try and once after
     * every wait. A null clock is the real one again; the caller keeps the clock alive while it is set. */
    struct PartialRemovalClock { qint64 (*nowMs)(); void (*sleepMs)( int ms ); };
    static void setPartialRemovalClockForTests( const PartialRemovalClock *clock );
    static QString removeRenderedPartialForTests( const QString &partialPath );

    /* r17b (adversary 9d33bd0c A1-A3): folder lock path, properties-file digest, and stale-record withdrawal helpers. */
    static QString clipFolderLockPath(const QString &outputRoot, const QString &baseName);
    static QString clipFolderLockPathForFolder(const QString &folder);
    static std::string dngPropertiesDigestForPath(const QString &path);
    static int withdrawStaleLevelsRecord(const QString &clipRoot,
                                         const QString &baseName,
                                         const QString &levelsRecordPath,
                                         const QStringList &rangeFramePaths,
                                         QString *errorOut);

    /* r19 (Codex K6 delta): fail-closed post-export DNG level check & deterministic export-loop hooks for tests.
     * BATCH-SCALE-POOL-HOIST-1 r5: the rendered export calls the mutator with -1 right before its frame loop, and with the
     * frames written so far right before it makes a scaled clip's pool, vars and resizer; a throw there is a failed start. */
    using ExportLoopMlvMutatorForTests = void (*)(mlvObject_t *mlvObject, int framesDone);
    static void setExportLoopMlvMutatorForTests(ExportLoopMlvMutatorForTests fn);
    /* LOOK-ASSIST-WORKER-THROW-GUARDS-1: runs in a DNG export directly before the Look Assist analysis of the clip. */
    using LookAssistHookForTests = void (*)(const QString &mlvPath);
    static void setLookAssistHookForTests(LookAssistHookForTests fn);
    static void setExporterCaptureOverrideForTests(bool enabled, int frozenBlack = -1, int frozenWhite = -1);
    static bool postExportDngLevelsOk(const QString &clipRoot,
                                      const QString &baseName,
                                      mlvObject_t *mlvObject,
                                      uint32_t cutIn,
                                      uint32_t cutOut,
                                      bool haveFrozenExpectedLevels,
                                      int expectedBlack,
                                      int expectedWhite,
                                      int maxAllowedMissing = 0);

    /* IN-APP-BATCH-GPU-EXPORT-GATE-1: when MLVAPP_GPU_EXPORT is enabled and
     * MLVAPP_GPU_EXPORT_EXPECTED_DLL_SHA256 is set, verify the exact SHA-256 of the resolved CUDA
     * backend DLL before any clip export loads it. On missing/mismatched/malformed hash, unset
     * MLVAPP_GPU_EXPORT and MLVAPP_GPU_EXPORT_TRUSTED so the worker fails closed safely to CPU
     * without loading an unverified or swapped DLL. Returns true if GPU remains allowed (or was not
     * requested / no expected hash pinned), false if refused and disabled. */
    static bool verifyPinnedGpuExportDllBeforeRun( QString *reasonOut = nullptr )
    { return batch_job::verifyPinnedGpuExportDllBeforeRun( reasonOut ); }

    /* Compatibility forwards for existing console callers; implementation lives in the GUI-free exporter. */
    static uint32_t lookAssistAnalysisFrameIndex(uint32_t cutIn, uint32_t effectiveCutIn)
    { return CdngSequenceExport::lookAssistAnalysisFrameIndex(cutIn, effectiveCutIn); }
    static uint32_t cutOutClampedForMaxFrames(uint32_t cutIn, uint32_t cutOut, uint32_t maxFrames)
    { return CdngSequenceExport::cutOutClampedForMaxFrames(cutIn, cutOut, maxFrames); }
    static double effectiveStretchFactorX(double x)
    { return CdngSequenceExport::effectiveStretchFactorX(x); }
    static double effectiveStretchFactorY(double y, float aspect)
    { return CdngSequenceExport::effectiveStretchFactorY(y, aspect); }
    static void effectiveStretchFactors(double x, double y, float aspect, double *outX, double *outY)
    { CdngSequenceExport::effectiveStretchFactors(x, y, aspect, outX, outY); }
    static BatchRenderedVideoSourceMetadata renderedVideoSourceMetadataFromClipState(int width, int height, double frameRate, double x, double y, int frameCount = 0)
    { return CdngSequenceExport::renderedVideoSourceMetadataFromClipState(width, height, frameRate, x, y, frameCount); }

private:
    BatchRunner() = delete; /* Pure static */

    static QString failRecordWithoutClip();
    static void writeFailRecord( const QString &line );

    /* Export a single MLV file.  receipt may be default-constructed
     * (no receipt loaded) or populated from .marxml parsing.
     * Returns ProcessResult. */
    static ProcessResult exportSingleFile(const QString &mlvPath,
                                          const QString &outputRoot,
                                          ReceiptSettings *receipt,
                                          const QString &outputName = QString());

    /* Export ONE clip to ONE rendered-video file (E4-1, H.264 first).
     *
     * Opens the clip, applies the receipt through the same ReceiptApplier the CDNG
     * runner uses, completes the rendered job plan against the clip's real geometry,
     * pipes RGB48 frames into ffmpeg through export_process::StreamingPipeline, writes
     * atomically via batchRenderedVideoPartialOutputPath, then verifies the result with
     * the planned media probe. Emits no dialog and pumps no event loop.
     *
     * Returns a process exit code from the CLAUDE.md table: 0 success, 2 usage/plan
     * refusal, 3 input unreadable, 4 export failure.
     * DEBAYER-ADVISOR-1: adviceOut (optional) receives the clip's debayer advice (seeded with status=not-reached
     * once the clip opens so early exits preserve CURV facts; left untouched if the clip fails to open). */

    static int exportRenderedVideoFile(
        const QString &mlvPath,
        ReceiptSettings *receipt,
        const BatchRenderedVideoJobPlan &preflightPlan,
        const BatchRenderedVideoRenderSettings &renderSettings,
        debayeradvisor::Verdict *adviceOut = nullptr);
};

#endif // BATCHRUNNER_H
