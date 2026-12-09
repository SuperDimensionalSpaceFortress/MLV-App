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
 * byte for byte. It passes only when both runs succeeded, every file matches, nothing is missing on either
 * side, and the GPU really produced frames (a run where the backend never loaded proves nothing).
 *
 * A proof is bound to what produced it: the MLVApp executable, the CUDA backend DLL (both by SHA-256), the
 * GPU model and its driver version. Change any of them and the proof no longer counts, so the option locks
 * again until the new combination is verified. The latest verification is the only one kept, so a failed
 * one locks the option too.
 *
 * QtCore only (no widgets), so the console suite tests the rules without a window or a GPU. */

#include <QByteArray>
#include <QJsonObject>
#include <QList>
#include <QString>
#include <QStringList>

struct GpuExportIdentity
{
    QString appSha256;
    QString reconDllPath;
    QString reconDllSha256;
    QString gpuName;
    QString driverVersion;

    /* Every field is known (an empty one means "no GPU", "no backend" or "could not hash"). */
    bool complete() const;
    bool operator==( const GpuExportIdentity &other ) const;
    bool operator!=( const GpuExportIdentity &other ) const { return !( *this == other ); }
};

struct GpuExportProofClip
{
    QString clip;
    qint64 frames = 0;     /* frames the GPU run exported */
    qint64 gpuFrames = 0;  /* of those, frames whose reconstruction came from the trusted GPU path */
};

struct GpuExportProof
{
    static constexpr const char *kSchema = "mlvapp.gpu-export-proof/1";

    GpuExportIdentity identity;
    QString createdUtc;
    QString jobName;
    int cpuExitCode = -1;
    int gpuExitCode = -1;
    qint64 filesCompared = 0;
    QStringList mismatched;     /* relative paths whose bytes differ (capped) */
    QStringList missing;        /* relative paths present on one side only (capped) */
    qint64 mismatchedCount = 0;
    qint64 missingCount = 0;
    QList<GpuExportProofClip> clips;

    qint64 gpuFramesTotal() const;
    /* The run itself proved bit-exact GPU output (independent of the machine it is checked on). */
    bool passed( QString *why = nullptr ) const;
    /* passed() and produced by exactly this identity. */
    bool validFor( const GpuExportIdentity &current, QString *why = nullptr ) const;

    QJsonObject toJson() const;
    static bool fromJson( const QJsonObject &o, GpuExportProof *out, QString *error );
    bool save( const QString &path, QString *error ) const;
    static bool load( const QString &path, GpuExportProof *out, QString *error );

    /* Compare two output trees file by file (relative paths, raw bytes) into this proof's counters. */
    bool compareTrees( const QString &cpuRoot, const QString &gpuRoot, QString *error );
    /* Fold one --progress-json "gpu" event of the GPU run into clips. */
    void addGpuEvent( const QJsonObject &event );
};

namespace gpu_export_proof {

/* Name and driver of the first GPU in `nvidia-smi --query-gpu=name,driver_version --format=csv,noheader`. */
bool parseNvidiaSmi( const QByteArray &output, QString *name, QString *driver );
/* The backend DLL a child export loads: MLVAPP_GPU_EXPORT_DLL, then MLVAPP_GPU_RECON_DLL, else
 * igpu_recon_cuda.dll next to the executable (the loader's own order, llrawproc.c). */
QString reconDllPath( const QString &appPath );
QString fileSha256( const QString &path );
/* The identity of this machine and build. Runs nvidia-smi (a few hundred ms); callers cache it. */
GpuExportIdentity currentIdentity( const QString &appPath );

} // namespace gpu_export_proof

#endif // GPUEXPORTPROOF_H
