#ifndef GPUEXPORTPROOF_H
#define GPUEXPORTPROOF_H

/* IN-APP-BATCH-GPU-EXPORT-GATE-1: the proof that unlocks GPU CDNG export in the batch queue.
 *
 * The queue's "Use GPU" option runs a CDNG job with MLVAPP_GPU_EXPORT=1 and MLVAPP_GPU_EXPORT_TRUSTED=1:
 * the Dual ISO reconstruction comes from the CUDA backend and the CPU oracle is skipped. That is only
 * allowed on a machine where it has been shown to produce the same files as the CPU, byte for byte.
 *
 * A proof is one verification run: the same job exported twice, once with the GPU switches removed
 * from the child's environment (the reference) and once with them set, then every output file compared
 * byte for byte (refusing any symlink, NTFS junction or reparse point at any ancestor or leaf, verified
 * against the opened file handle on Windows). It passes only when both runs succeeded, every file matches,
 * nothing is missing or extra on either side, expected clips match all three receipts (CPU done, GPU done,
 * GPU telemetry) 1-to-1 with CPU frames == GPU done frames == GPU telemetry frames, actual CinemaDNG (.dng)
 * files reconcile exactly with per-clip and total exported frames, and the GPU really produced frames.
 *
 * A proof is bound to what produced it: the MLVApp executable, the CUDA backend DLL (both by 64-char
 * lowercase SHA-256 hex), the GPU UUID, GPU model, driver version, CUDA_VISIBLE_DEVICES, and
 * CUDA_DEVICE_ORDER. Verified GPU workers are pinned to CUDA_VISIBLE_DEVICES=<gpuUuid> and
 * MLVAPP_GPU_EXPORT_DLL=<canonicalDllPath>. Change any of them and the proof no longer counts.
 *
 * Trust boundary: gpu-export-proof.json is an accidental-mismatch / staleness gate stored in the
 * user-owned batch directory (the same trust boundary as QSettings and MLVAPP_GPU_EXPORT_TRUSTED), while
 * enforcing strict structural, SHA-256 format, diagnostic-list consistency, overflow-checked arithmetic,
 * and frame/DNG count invariants so malformed or incomplete records are always rejected.
 *
 * QtCore only (no widgets), so the console suite tests the rules without a window or a GPU. */

#include <QByteArray>
#include <QJsonObject>
#include <QList>
#include <QSet>
#include <QString>
#include <QStringList>

#include <atomic>

struct GpuExportIdentity
{
    QString appSha256;
    QString reconDllPath;
    QString reconDllSha256;
    QString gpuUuid;            /* NVIDIA GPU UUID (e.g. GPU-...) used to pin worker device selection */
    QString gpuName;
    QString driverVersion;
    QString cudaVisibleDevices; /* empty when CUDA_VISIBLE_DEVICES is unset; trimmed value when set */
    QString cudaDeviceOrder;    /* empty when CUDA_DEVICE_ORDER is unset; trimmed value when set */

    /* Every field is valid (64-char lowercase hex SHA-256 for app & DLL, non-empty GPU UUID/name/driver). */
    bool complete() const;
    bool operator==( const GpuExportIdentity &other ) const;
    bool operator!=( const GpuExportIdentity &other ) const { return !( *this == other ); }
};

struct GpuExportProofClip
{
    QString clip;
    qint64 cpuFrames = 0;          /* frames the CPU reference run exported for this clip */
    qint64 frames = 0;             /* frames the GPU run's DONE event reported exported */
    qint64 gpuTelemetryFrames = 0; /* frames the GPU run's GPU_EXPORT telemetry event reported */
    qint64 gpuFrames = 0;          /* of those, frames whose reconstruction came from the trusted GPU path */
    qint64 dngFiles = 0;           /* actual .dng files compared for this clip */
    bool hasCpuDone = false;
    bool hasGpuDone = false;
    bool hasGpuTelemetry = false;
};

struct GpuExportProof
{
    static constexpr const char *kSchema = "mlvapp.gpu-export-proof/1";

    GpuExportIdentity identity;
    QString createdUtc;
    QString jobName;
    QStringList expectedClips;  /* requested clip output names that must be reconciled 1-to-1 */
    int cpuExitCode = -1;
    int gpuExitCode = -1;
    qint64 filesCompared = 0;
    qint64 dngFilesCompared = 0;
    QStringList mismatched;     /* relative paths whose bytes differ (capped) */
    QStringList missingInGpu;   /* relative paths present only in CPU export (capped) */
    QStringList extraInGpu;     /* relative paths present only in GPU export (capped) */
    qint64 mismatchedCount = 0;
    qint64 missingInGpuCount = 0;
    qint64 extraInGpuCount = 0;
    QString comparisonError;    /* non-empty when receipts failed, compareTrees refused a link, cancelled, or failed */
    QList<GpuExportProofClip> clips;

    qint64 framesTotal() const;
    qint64 gpuFramesTotal() const;
    qint64 missingTotal() const;
    /* The run itself proved bit-exact GPU output (independent of the machine it is checked on). */
    bool passed( QString *why = nullptr ) const;
    /* passed() and produced by exactly this identity. */
    bool validFor( const GpuExportIdentity &current, QString *why = nullptr ) const;

    QJsonObject toJson() const;
    static bool fromJson( const QJsonObject &o, GpuExportProof *out, QString *error );
    bool save( const QString &path, QString *error ) const;
    static bool load( const QString &path, GpuExportProof *out, QString *error );

    /* Compare two output trees file by file (relative paths, raw bytes) into this proof's counters.
     * Refuses any symlink, NTFS junction or reparse point at any ancestor or leaf in either tree.
     * Preserves any pre-existing receipt/comparison error. Aborts promptly when cancelFlag becomes true. */
    bool compareTrees( const QString &cpuRoot, const QString &gpuRoot, QString *error,
                       const std::atomic<bool> *cancelFlag = nullptr );
    /* Fold one --progress-json event of the CPU reference run ("done") into clips. */
    void addCpuEvent( const QJsonObject &event );
    /* Fold one --progress-json event of the GPU run ("done" or "gpu") into clips. */
    void addGpuEvent( const QJsonObject &event );
};

namespace gpu_export_proof {

bool isValidSha256Hex( const QString &hex );
/* True if path itself is a symlink, NTFS junction/reparse point, or cannot be stat'd safely (missing path = false). */
bool isLinkOrReparsePoint( const QString &path );
/* True if path OR ANY ancestor directory component from filesystem root down to path is a symlink,
 * NTFS junction, or reparse point (or cannot be stat'd safely). */
bool hasLinkedAncestorOrSelf( const QString &path );
/* Parse CUDA_VISIBLE_DEVICES: unset -> ok with empty selector (default GPU 0); set & valid -> ok with
 * first visible device token for `nvidia-smi -i <token>` and normalized selector string; set & empty/
 * "-1"/"NoDevFiles"/invalid -> false (fail closed). */
bool resolveCudaVisibleDevice( bool isSet, const QString &rawValue,
                               QString *firstDeviceOut, QString *normalizedSelectorOut );
/* UUID, name and driver of the first GPU in
 * `nvidia-smi --query-gpu=uuid,name,driver_version --format=csv,noheader`. */
bool parseNvidiaSmi( const QByteArray &output, QString *uuid, QString *name, QString *driver );
/* The backend DLL a child export loads: MLVAPP_GPU_EXPORT_DLL, then MLVAPP_GPU_RECON_DLL, else
 * igpu_recon_cuda.dll next to the executable (the loader's own order, llrawproc.c).
 * Relative override paths resolve against the executable's directory (matching BatchWorkerPool's child CWD). */
QString reconDllPath( const QString &appPath );
QString fileSha256( const QString &path );
/* Query GPU UUID, name and driver via nvidia-smi (CREATE_NO_WINDOW on Windows), passing `-i <deviceSelector>`
 * when deviceSelector is non-empty. */
bool queryNvidiaSmi( QString *gpuUuid, QString *gpuName, QString *driverVersion,
                     const QString &deviceSelector = QString() );
/* The identity of this machine and build (respecting CUDA_VISIBLE_DEVICES and CUDA_DEVICE_ORDER). */
GpuExportIdentity currentIdentity( const QString &appPath );

} // namespace gpu_export_proof

#endif // GPUEXPORTPROOF_H
