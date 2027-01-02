#ifndef GPUEXPORTPROOF_H
#define GPUEXPORTPROOF_H

/* IN-APP-BATCH-GPU-EXPORT-GATE-1: GPU CDNG export in the batch queue, and the GPU/CPU compare tool.
 *
 * The queue's "Use GPU" option runs a CDNG job with MLVAPP_GPU_EXPORT=1 and MLVAPP_GPU_EXPORT_TRUSTED=1:
 * the Dual ISO reconstruction comes from the CUDA backend and the CPU oracle is skipped.
 *
 * Owner ruling 2026-11-29: every CUDA flow is taken to write the same bytes. ONE dev proof, recorded in the
 * repo (gpu_export_dev_proof, docs/receipts/gpu-export-dev-proof.json), ungates the option on every machine
 * whose CUDA backend is usable (GpuExportIdentity::backendUsable). There is no per-machine proof, and no
 * app, DLL or driver change re-locks it. A gpu-export-proof.json or .revoked file an older build left in the
 * batch directory is never read.
 *
 * GpuExportProof is now the record of one opt-in "Compare GPU and CPU export" run: the same job exported
 * twice, once with the GPU switches removed from the child's environment (the reference) and once with them
 * set, then every output file compared
 * byte for byte (anchored to opened root handles/fds on Windows and POSIX, refusing any symlink, NTFS
 * junction or reparse point at any ancestor or leaf). It passes only when both runs succeeded, every file
 * matches, nothing is missing or extra on either side, expected clips match all three receipts (CPU done,
 * GPU done, GPU telemetry) 1-to-1 with CPU frames == GPU done frames == GPU telemetry frames, actual
 * CinemaDNG (.dng) files reconcile exactly with per-clip and total exported frames, and the GPU really
 * produced frames. A run that passes says the two exports are identical; one with differing, missing or
 * extra files is a DELTA, reported with defectReport() so the user can raise a defect. It never locks.
 * Anything else (a failed child, no GPU frames, the backend changing mid-run) is inconclusive.
 *
 * The identity records what produced a compare (for the report) and what a GPU job is pinned to: the CUDA
 * backend DLL path and SHA-256 and one GPU UUID. Single-GPU systems, explicit GPU-/MIG- UUIDs in
 * CUDA_VISIBLE_DEVICES, and multi-GPU systems with CUDA_DEVICE_ORDER=PCI_BUS_ID resolve to one unambiguous
 * GPU UUID that BatchWorkerPool pins via CUDA_VISIBLE_DEVICES=<gpuUuid>; multi-GPU systems with ambiguous
 * FASTEST_FIRST numeric ordering are not usable until CUDA_VISIBLE_DEVICES=<GPU-UUID> or
 * CUDA_DEVICE_ORDER=PCI_BUS_ID is set.
 *
 * Compare reports (<batch dir>/gpu-compare-reports/<stamp>.json) keep the strict structural, SHA-256
 * format, diagnostic-list consistency, overflow-checked arithmetic and frame/DNG count invariants, so a
 * malformed or incomplete record is rejected when read back.
 *
 * QtCore only (no widgets), so the console suite tests the rules without a window or a GPU. */

#include <QByteArray>
#include <QJsonObject>
#include <QList>
#include <QSet>
#include <QString>
#include <QStringList>

#include <atomic>

struct GpuSmiDevice
{
    int index = -1;
    QString pciBusId;
    QString uuid;
    QString name;
    QString driverVersion;
};

struct GpuExportIdentity
{
    QString appSha256;
    QString reconDllPath;
    QString reconDllSha256;
    QString gpuUuid;            /* single unambiguous GPU UUID (GPU-... / MIG-...) pinned via CUDA_VISIBLE_DEVICES */
    QString gpuName;
    QString driverVersion;
    QString cudaVisibleDevices; /* empty when CUDA_VISIBLE_DEVICES is unset; trimmed value when set */
    QString cudaDeviceOrder;    /* empty when CUDA_DEVICE_ORDER is unset; trimmed value when set */
    QString gpuError;           /* why the GPU fields are empty, from the probe (never saved, never compared) */

    /* Every field is valid (64-char lowercase hex SHA-256 for app & DLL, valid single GPU UUID, non-empty name & driver). */
    bool complete() const;
    /* The GPU export gate's machine half: the CUDA backend DLL exists and hashed (on Windows it must be a PE image:
     * "MZ" and "PE\0\0" at e_lfanew, adversary 14b07074 A6), one GPU UUID is pinnable, and nvidia-smi gave its name
     * and driver. appSha256 is not required. *why says what is missing. */
    bool backendUsable( QString *why = nullptr ) const;
    /* Returns gpuUuid if it names a single unambiguous GPU suitable for CUDA_VISIBLE_DEVICES pinning, else empty. */
    QString singlePinnedGpuUuid() const;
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
    /* adversary 14b07074 A3: a delta kept through a late cancel. The counts cover only the files compared before the
     * cancel ("at least N differ"); partialReason says so. Written as "partial"/"partialReason" in the json. */
    bool partial = false;
    QString partialReason;
    QList<GpuExportProofClip> clips;

    qint64 framesTotal() const;
    qint64 gpuFramesTotal() const;
    qint64 missingTotal() const;
    /* The run itself showed bit-exact GPU output (independent of the machine it is checked on). */
    bool passed( QString *why = nullptr ) const;
    /* True when the trees were compared and differ (differing, missing or extra files): a defect, not a lock. */
    bool hasDelta() const { return mismatchedCount > 0 || missingInGpuCount > 0 || extraInGpuCount > 0; }
    /* Plain text for a defect: the job, each clip's differing files and frame numbers, missing and extra
     * files, counts, GPU name and UUID, driver, app version and SHA-256, CUDA DLL path and SHA-256, createdUtc. */
    QString defectReport() const;
    /* One line for a status bar: "clip X, frames 2, 7; clip Y" (differing files, from the listed paths). */
    QString deltaSummary() const;

    QJsonObject toJson() const;
    static bool fromJson( const QJsonObject &o, GpuExportProof *out, QString *error );
    bool save( const QString &path, QString *error ) const;
    static bool load( const QString &path, GpuExportProof *out, QString *error );

    /* Compare two output trees file by file (relative paths, raw bytes) into this proof's counters.
     * Holds anchored root handles/fds for the duration, refusing any symlink, NTFS junction or reparse
     * point at any ancestor or leaf. Preserves any pre-existing receipt/comparison error. */
    bool compareTrees( const QString &cpuRoot, const QString &gpuRoot, QString *error,
                       const std::atomic<bool> *cancelFlag = nullptr,
                       bool *cancelledOut = nullptr );
    /* Fold one --progress-json event of the CPU reference run ("done") into clips. */
    void addCpuEvent( const QJsonObject &event );
    /* Fold one --progress-json event of the GPU run ("done" or "gpu") into clips. */
    void addGpuEvent( const QJsonObject &event );
};

namespace gpu_export_proof {

bool isValidSha256Hex( const QString &hex );
/* A JSON number that is a whole value strictly inside (-2^53, 2^53), where each double is exactly one integer: true and
 * *out set; false for anything else (fraction, NaN, infinity, +-2^53 and beyond, non-number). adversary 14b07074 A9 and
 * ad126a4c A12: every count read from a report or child telemetry goes through this one check. */
bool exactJsonInteger( const QJsonValue &value, qint64 *out );
/* True if path itself is a symlink, NTFS junction/reparse point, or cannot be stat'd safely (missing path = false). */
bool isLinkOrReparsePoint( const QString &path );
/* True if path OR ANY ancestor directory component from filesystem root down to path is a symlink,
 * NTFS junction, or reparse point (or cannot be stat'd safely). */
bool hasLinkedAncestorOrSelf( const QString &path );
/* Parse CUDA_VISIBLE_DEVICES: unset -> ok with empty selector (default GPU 0); set & valid -> ok with
 * first visible device token and normalized selector string; set & empty/"-1"/"NoDevFiles"/invalid -> false. */
bool resolveCudaVisibleDevice( bool isSet, const QString &rawValue,
                               QString *firstDeviceOut, QString *normalizedSelectorOut );
/* Parse all rows of `nvidia-smi --query-gpu=index,pci.bus_id,uuid,name,driver_version --format=csv,noheader`. */
bool parseNvidiaSmiDevices( const QByteArray &output, QList<GpuSmiDevice> *devicesOut );
/* Resolve GPU identity fields (gpuUuid, gpuName, driverVersion, cudaVisibleDevices, cudaDeviceOrder)
 * from the enumerated nvidia-smi device list and CUDA environment. Single GPU, explicit UUID, or
 * CUDA_DEVICE_ORDER=PCI_BUS_ID resolves to a single pinnable UUID; multi-GPU hosts with ambiguous
 * FASTEST_FIRST ordering fail closed with a clear reason in *errorOut. */
bool selectGpuIdentityFromDevices( const QList<GpuSmiDevice> &devices,
                                   bool cvdSet, const QString &cvdRaw,
                                   const QString &deviceOrder,
                                   GpuExportIdentity *idOut,
                                   QString *errorOut = nullptr );
/* Verify raw POSIX directory entry bytes round-trip losslessly through QFile::decodeName/encodeName. */
bool roundTripFilenameBytes( const QByteArray &rawName, QString *decodedOut = nullptr );

/* The backend DLL a child export loads: MLVAPP_GPU_EXPORT_DLL, then MLVAPP_GPU_RECON_DLL, else
 * igpu_recon_cuda.dll next to the executable (the loader's own order, llrawproc.c).
 * Relative override paths resolve against the executable's directory (matching BatchWorkerPool's child CWD). */
QString reconDllPath( const QString &appPath );
QString fileSha256( const QString &path );
/* Resolve nvidia-smi from a trusted system installation directory (never CWD or arbitrary PATH). */
QString trustedNvidiaSmiPath();
/* Query nvidia-smi (CREATE_NO_WINDOW on Windows) for all GPUs and resolve against CUDA_VISIBLE_DEVICES
 * and CUDA_DEVICE_ORDER into idOut (gpuUuid, gpuName, driverVersion, cudaVisibleDevices, cudaDeviceOrder). */
bool queryNvidiaSmiIdentity( GpuExportIdentity *idOut, QString *errorOut = nullptr );
/* The identity of this machine and build (respecting CUDA_VISIBLE_DEVICES and CUDA_DEVICE_ORDER). */
GpuExportIdentity currentIdentity( const QString &appPath );

} // namespace gpu_export_proof

/* The developers' one GPU export proof (owner ruling 2026-11-29): the dev GPU tests, run on a CUDA machine, showed
 * GPU and CPU CDNG export byte-identical, and the receipt is committed in the repo. recorded() is a compile-time
 * constant flipped in the same commit that records a passing receipt; the console test
 * DevProofReceiptIsRecordedAndPassing pins the two together. */
namespace gpu_export_dev_proof {

bool recorded();
const char *receiptPath();

/* adversary 14b07074 A4: what a build binds its receipt to. The commit that records a passing receipt compiles in the
 * receipt's source commit and evidence packet SHA-256 (next to kRecorded); requiredTests are the GPU byte-exact dev
 * tests the receipt must list. An empty commit or packet hash binds nothing, and no receipt is valid against it. */
struct ReceiptBinding
{
    QString sourceCommit;
    QString evidencePacketSha256;
    QStringList requiredTests;
};
/* The GPU byte-exact dev tests (Suite.Name) a receipt must list, each passed >= 1, skipped == 0 and failed == 0. */
QStringList requiredDevTests();
/* This build's binding (empty while the receipt is pending). */
ReceiptBinding compiledBinding();
/* adversary 6e788946 A5 + 14b07074 A4: true only for a measured, passing receipt: schema, status "passed", non-blank
 * host, GPU name and driver, sourceCommit and evidencePacketSha256 equal to the binding's, non-zero app/DLL SHA-256s, a
 * createdUtc with a time zone (Z or +hh:mm), every test entry with integral passed, skipped AND failed counters and no
 * failure, each required test present with passed > 0 and skipped == 0, integral counts with
 * 0 < gpuReplacedFrames <= dngPairsMatched <= filesCompared and mismatched == 0. */
bool validateReceiptAgainst( const QJsonObject &receipt, const ReceiptBinding &binding, QString *why = nullptr );
/* validateReceiptAgainst( receipt, compiledBinding() ). */
bool validateReceipt( const QJsonObject &receipt, QString *why = nullptr );

} // namespace gpu_export_dev_proof

namespace gpu_export_proof {

/* adversary 6e788946 A6: the backend name a GPU export child asks the DLL for (MLVAPP_GPU_EXPORT_BACKEND, else
 * MLVAPP_GPU_RECON_BACKEND, else "cuda", the loader's order in llrawproc.c). The CUDA DLL accepts exactly "cuda";
 * anything else makes GPU export unavailable, with *why naming the variable. */
bool exportBackendSelectorUsable( QString *why = nullptr );

} // namespace gpu_export_proof

#endif // GPUEXPORTPROOF_H
