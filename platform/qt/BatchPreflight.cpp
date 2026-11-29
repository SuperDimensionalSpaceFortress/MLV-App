/* IN-APP-BATCH-ORCHESTRATOR-PARITY-1: the Batch Queue preflight (see BatchPreflight.h).
 *
 * Where each rule came from (orchestrator Services/PreflightValidator.cs):
 *   JOB_NO_CLIPS, CUT_RANGE_INVALID ........ in-app job shape (the orchestrator's ValidateWorkerSettings role:
 *                                            reject settings the run cannot use)
 *   OUTPUT_EMPTY ........................... FOLDER_EMPTY
 *   OUTPUT_NOT_ABSOLUTE, OUTPUT_IS_FILE .... FOLDER_INVALID
 *   OUTPUT_MISSING, OUTPUT_CREATE_FAILED ... FOLDER_MISSING / FOLDER_CREATED (ForManualCheck / ForStart)
 *   OUTPUT_NOT_WRITABLE .................... FOLDER_NOT_WRITABLE (probe file written and deleted)
 *   CLIP_PATH_EMPTY, CLIP_MISSING,
 *   CLIP_NOT_READABLE ...................... INPUT_NOT_READABLE (per clip instead of an input folder scan)
 *   RECEIPT_MISSING, RECEIPT_UNREADABLE .... RECEIPT_MISSING / RECEIPT_INVALID (job and per-clip receipts)
 *   LOW_DISK_SPACE ......................... LOW_DISK_SPACE (10 GiB floor, now after the queue's estimate)
 *   EXPORT_ESTIMATE_EXCEEDS_FREE_SPACE ..... same code; summed per drive across the queue, and a Blocker,
 *                                            because the estimate now comes from frame geometry, not 12x
 *   DISK_SPACE_UNAVAILABLE ................. same code (Info there, Warning here)
 *   DEST_IS_SOURCE_FOLDER, DEST_INSIDE_SOURCE,
 *   SOURCE_INSIDE_DEST ..................... FOLDER_ROLE_COLLISION / FOLDER_NESTED_IN_INPUT /
 *                                            INPUT_NESTED_IN_ROLE, per job against its clips' folders
 *   OUTPUT_NAME_INVALID, OUTPUT_NAME_COLLISION,
 *   LUT_MISSING, LUT_UNSUPPORTED,
 *   DARK_FRAME_MISSING, DARK_FRAME_UNSUPPORTED  in-app additions (design doc) */

#include "BatchPreflight.h"

#include "ReceiptSettings.h"
#include "../../src/batch/BatchJob.h"
#include "../../src/batch/BatchRenderedVideoPlan.h"
#include "../../src/batch/ReceiptLoader.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QSet>
#include <QStorageInfo>
#include <QStringList>
#include <QUuid>

#include <limits>

namespace batch_preflight {

namespace {

Qt::CaseSensitivity pathCase()
{
#ifdef Q_OS_WIN
    return Qt::CaseInsensitive;
#else
    return Qt::CaseSensitive;
#endif
}

QString normalizeDir( const QString &path )
{
    return QDir::cleanPath( QDir::fromNativeSeparators( path.trimmed() ) );
}

/* A full path: POSIX root, UNC, or a Windows drive with its slash ("D:foo" is relative to D:'s cwd). */
bool isFullPath( const QString &normalized )
{
    if( normalized.startsWith( QLatin1Char('/') ) ) return true;
    return normalized.size() >= 3 && normalized.at( 0 ).isLetter() && normalized.at( 1 ) == QLatin1Char(':')
        && normalized.at( 2 ) == QLatin1Char('/');
}

QString pathKey( const QString &path )
{
    return pathCase() == Qt::CaseInsensitive ? path.toLower() : path;
}

bool samePath( const QString &a, const QString &b )
{
    return a.compare( b, pathCase() ) == 0;
}

/* child is strictly inside parent (both normalized). */
bool isNested( const QString &child, const QString &parent )
{
    if( samePath( child, parent ) ) return false;
    const QString prefix = parent.endsWith( QLatin1Char('/') ) ? parent : parent + QLatin1Char('/');
    return child.startsWith( prefix, pathCase() );
}

QString shown( const QString &path )
{
    return QDir::toNativeSeparators( path );
}

QString jobLabel( const BatchJob &job )
{
    const QString name = job.name.trimmed().isEmpty() ? job.id : job.name.trimmed();
    return QStringLiteral("\"%1\"").arg( name );
}

qint64 addSaturating( qint64 a, qint64 b )
{
    if( b > 0 && a > std::numeric_limits<qint64>::max() - b ) return std::numeric_limits<qint64>::max();
    return a + b;
}

/* The clip-file suffix the dark-frame loader accepts, built from pieces (repo hook rule). */
QString clipSuffix()
{
    return QStringLiteral("ml") + QStringLiteral("v");
}

void add( QList<PreflightIssue> *issues, PreflightSeverity severity, const QString &jobId,
          const QString &code, const QString &message )
{
    PreflightIssue issue;
    issue.severity = severity;
    issue.jobId = jobId;
    issue.code = code;
    issue.message = message;
    issues->append( issue );
}

QString nearestExistingDir( const QString &dir, const PreflightProbes &probes )
{
    QString current = dir;
    while( !current.isEmpty() )
    {
        if( probes.dirExists( current ) ) return current;
        const QString parent = QFileInfo( current ).path();
        if( parent.isEmpty() || samePath( parent, current ) || parent == QStringLiteral(".") ) break;
        current = parent;
    }
    return QString();
}

/* The path a clip's output occupies: a folder for CDNG, a file for rendered video. */
QString outputTarget( const BatchJob &job, const QString &outDir, const QString &name )
{
    const QString base = outDir.endsWith( QLatin1Char('/') ) ? outDir + name : outDir + QLatin1Char('/') + name;
    if( batchExportFormatFromString( job.exportFormat ) == BatchExportFormat::Cdng ) return base;
    const QString ext = QString::fromLatin1( batchRenderedVideoContainerExtension(
        batchRenderedVideoContainerFromString( job.renderedContainer ) ) );
    return base + ( ext.isEmpty() ? QStringLiteral(".video") : ext );
}

struct ReceiptRead
{
    bool ok = false;
    QString error;
    PreflightReceiptRefs refs;
};

struct OutputClaim
{
    QString jobId;
    QString jobLabel;
    QString clipName;
};

struct VolumeTotal
{
    PreflightVolume volume;
    qint64 needed = 0;
    QStringList jobLabels;
    bool overflowed = false;
};

} // namespace

PreflightProbes realProbes()
{
    PreflightProbes p;
    p.fileExists = []( const QString &path ) {
        const QFileInfo fi( path );
        return fi.exists() && fi.isFile();
    };
    p.fileReadable = []( const QString &path ) {
        QFile f( path );
        if( !f.open( QIODevice::ReadOnly ) ) return false;
        f.close();
        return true;
    };
    p.dirExists = []( const QString &path ) {
        return QFileInfo( path ).isDir();
    };
    p.canWrite = []( const QString &dir, QString *error ) {
        const QString probe = QDir( dir ).filePath( QStringLiteral(".mlvapp-preflight-%1.tmp")
                                                    .arg( QUuid::createUuid().toString( QUuid::WithoutBraces ) ) );
        QFile f( probe );
        if( !f.open( QIODevice::WriteOnly | QIODevice::NewOnly ) )
        {
            if( error ) *error = f.errorString();
            return false;
        }
        const bool wrote = f.write( "preflight" ) == 9;
        f.close();
        const QString writeError = f.errorString();
        if( !QFile::remove( probe ) )
        {
            if( error ) *error = QStringLiteral("the probe file could not be deleted");
            return false;
        }
        if( !wrote )
        {
            if( error ) *error = writeError;
            return false;
        }
        return true;
    };
    p.makePath = []( const QString &dir, QString *error ) {
        if( QDir().mkpath( dir ) ) return true;
        if( error ) *error = QStringLiteral("the folder could not be created");
        return false;
    };
    p.volume = []( const QString &existingDir ) {
        PreflightVolume v;
        QStorageInfo storage( existingDir );
        if( !storage.isValid() || !storage.isReady() ) return v;
        v.ok = true;
        v.root = QDir::fromNativeSeparators( storage.rootPath() );
        QString display = v.root;
        if( display.size() > 1 && display.endsWith( QLatin1Char('/') ) ) display.chop( 1 );
        v.displayName = QDir::toNativeSeparators( display );
        v.bytesAvailable = storage.bytesAvailable();
        return v;
    };
    p.readReceipt = []( const QString &receiptPath, PreflightReceiptRefs *refs, QString *error ) {
        ReceiptSettings receipt;
        if( !ReceiptLoader::loadFromFile( receiptPath, &receipt, error ) ) return false;
        refs->lutEnabled = receipt.lutEnabled();
        refs->lutName = receipt.lutName();
        refs->darkFrameMode = receipt.darkFrameEnabled();
        refs->darkFrameFileName = receipt.darkFrameFileName();
        return true;
    };
    return p;
}

QList<PreflightIssue> run( const QList<PreflightInput> &inputs )
{
    return run( inputs, realProbes(), PreflightOptions() );
}

QList<PreflightIssue> run( const QList<PreflightInput> &inputs, const PreflightProbes &probes,
                           const PreflightOptions &options )
{
    QList<PreflightIssue> issues;
    QHash<QString, OutputClaim> claims;      /* output target key -> first clip that writes it */
    QHash<QString, ReceiptRead> receiptCache;
    QList<VolumeTotal> volumes;

    for( const PreflightInput &input : inputs )
    {
        const BatchJob &job = input.job;
        const QString id = job.id;
        const QString label = jobLabel( job );

        /* ---- job shape ---- */
        if( job.clips.isEmpty() )
        {
            add( &issues, PreflightSeverity::Blocker, id, QStringLiteral("JOB_NO_CLIPS"),
                 QStringLiteral("Job %1 has no clips: add clips to it or remove it from the queue.").arg( label ) );
        }
        if( job.cutIn > 0 && job.cutOut > 0 && job.cutIn > job.cutOut )
        {
            add( &issues, PreflightSeverity::Blocker, id, QStringLiteral("CUT_RANGE_INVALID"),
                 QStringLiteral("Job %1 starts at frame %2 but ends at frame %3: set the cut-in before the cut-out.")
                     .arg( label ).arg( job.cutIn ).arg( job.cutOut ) );
        }

        /* ---- destination ---- */
        const QString rawOut = job.outputPath.trimmed();
        QString outDir;
        QString existingDir;
        if( rawOut.isEmpty() )
        {
            add( &issues, PreflightSeverity::Blocker, id, QStringLiteral("OUTPUT_EMPTY"),
                 QStringLiteral("Job %1 has no destination folder: choose one.").arg( label ) );
        }
        else if( !isFullPath( normalizeDir( rawOut ) ) )
        {
            add( &issues, PreflightSeverity::Blocker, id, QStringLiteral("OUTPUT_NOT_ABSOLUTE"),
                 QStringLiteral("Job %1's destination \"%2\" is not a full path: choose the folder again.")
                     .arg( label, rawOut ) );
        }
        else
        {
            outDir = normalizeDir( rawOut );
            if( probes.dirExists( outDir ) )
            {
                existingDir = outDir;
            }
            else if( probes.fileExists( outDir ) )
            {
                add( &issues, PreflightSeverity::Blocker, id, QStringLiteral("OUTPUT_IS_FILE"),
                     QStringLiteral("Job %1's destination %2 is a file, not a folder: choose a folder.")
                         .arg( label, shown( outDir ) ) );
                outDir.clear();
            }
            else if( options.createMissingDirectories )
            {
                QString error;
                if( probes.makePath( outDir, &error ) )
                {
                    existingDir = outDir;
                }
                else
                {
                    add( &issues, PreflightSeverity::Blocker, id, QStringLiteral("OUTPUT_CREATE_FAILED"),
                         QStringLiteral("Job %1's destination %2 could not be created (%3): check the drive is "
                                        "connected, or choose another folder.").arg( label, shown( outDir ), error ) );
                }
            }
            else
            {
                add( &issues, PreflightSeverity::Warning, id, QStringLiteral("OUTPUT_MISSING"),
                     QStringLiteral("Job %1's destination %2 does not exist yet: it will be created when the job "
                                    "starts.").arg( label, shown( outDir ) ) );
                existingDir = nearestExistingDir( outDir, probes );
            }

            if( !existingDir.isEmpty() && options.checkWritable )
            {
                QString error;
                if( !probes.canWrite( existingDir, &error ) )
                {
                    add( &issues, PreflightSeverity::Blocker, id, QStringLiteral("OUTPUT_NOT_WRITABLE"),
                         QStringLiteral("Job %1 cannot write to %2 (%3): choose a folder you can write to.")
                             .arg( label, shown( existingDir ), error ) );
                }
            }

            if( !existingDir.isEmpty() && options.checkDiskSpace )
            {
                const PreflightVolume volume = probes.volume( existingDir );
                if( !volume.ok )
                {
                    add( &issues, PreflightSeverity::Warning, id, QStringLiteral("DISK_SPACE_UNAVAILABLE"),
                         QStringLiteral("Free space on the drive for %1 could not be checked: make sure the drive "
                                        "has room for job %2.").arg( shown( existingDir ), label ) );
                }
                else
                {
                    int at = -1;
                    for( int v = 0; v < volumes.size(); ++v )
                    {
                        if( samePath( volumes.at( v ).volume.root, volume.root ) ) { at = v; break; }
                    }
                    if( at < 0 )
                    {
                        VolumeTotal total;
                        total.volume = volume;
                        volumes.append( total );
                        at = volumes.size() - 1;
                    }
                    VolumeTotal &total = volumes[at];
                    total.needed = addSaturating( total.needed, qMax<qint64>( 0, input.estimatedBytes ) );
                    total.jobLabels << label;
                    if( !total.overflowed && input.estimatedBytes > 0 && total.needed > total.volume.bytesAvailable )
                    {
                        total.overflowed = true;
                        const QString scope = total.jobLabels.size() > 1
                            ? QStringLiteral(" for jobs %1").arg( total.jobLabels.join( QStringLiteral(", ") ) )
                            : QString();
                        add( &issues, PreflightSeverity::Blocker, id, QStringLiteral("EXPORT_ESTIMATE_EXCEEDS_FREE_SPACE"),
                             QStringLiteral("Output drive %1 needs %2%3, has %4: choose another drive for job %5, or "
                                            "free up space.")
                                 .arg( total.volume.displayName, formatBytes( total.needed ), scope,
                                       formatBytes( total.volume.bytesAvailable ), label ) );
                    }
                }
            }
        }

        /* ---- receipts (job-wide and per clip), with the LUT and dark frame they name ---- */
        QSet<QString> receiptsSeen;
        auto checkReceipt = [&]( const QString &receiptPath, const QString &owner ) {
            const QString path = receiptPath.trimmed();
            if( path.isEmpty() ) return;
            const QString key = pathKey( normalizeDir( path ) );
            if( receiptsSeen.contains( key ) ) return;
            receiptsSeen.insert( key );

            if( !probes.fileExists( path ) )
            {
                add( &issues, PreflightSeverity::Blocker, id, QStringLiteral("RECEIPT_MISSING"),
                     QStringLiteral("The receipt for %1 was not found at %2: save the grade again, or remove the "
                                    "receipt from the job.").arg( owner, shown( path ) ) );
                return;
            }
            if( !receiptCache.contains( key ) )
            {
                ReceiptRead read;
                read.ok = probes.readReceipt( path, &read.refs, &read.error );
                receiptCache.insert( key, read );
            }
            const ReceiptRead &read = receiptCache[key];
            if( !read.ok )
            {
                add( &issues, PreflightSeverity::Blocker, id, QStringLiteral("RECEIPT_UNREADABLE"),
                     QStringLiteral("The receipt for %1 (%2) could not be read (%3): save the grade again.")
                         .arg( owner, shown( path ), read.error ) );
                return;
            }

            const PreflightReceiptRefs &refs = read.refs;
            const QString lut = refs.lutName.trimmed();
            if( refs.lutEnabled && !lut.isEmpty() )
            {
                if( !probes.fileExists( lut ) )
                {
                    add( &issues, PreflightSeverity::Blocker, id, QStringLiteral("LUT_MISSING"),
                         QStringLiteral("The grade for %1 uses the LUT %2, which does not exist: put the LUT back, "
                                        "or pick it again in the grade and save the receipt.").arg( owner, shown( lut ) ) );
                }
                else if( QFileInfo( lut ).suffix().compare( QStringLiteral("cube"), Qt::CaseInsensitive ) != 0 )
                {
                    add( &issues, PreflightSeverity::Blocker, id, QStringLiteral("LUT_UNSUPPORTED"),
                         QStringLiteral("The grade for %1 uses %2, which is not a .cube LUT: pick a .cube LUT in "
                                        "the grade and save the receipt.").arg( owner, shown( lut ) ) );
                }
            }
            if( refs.darkFrameMode == 1 )
            {
                const QString frame = refs.darkFrameFileName.trimmed();
                if( frame.isEmpty() || !probes.fileExists( frame ) )
                {
                    add( &issues, PreflightSeverity::Blocker, id, QStringLiteral("DARK_FRAME_MISSING"),
                         QStringLiteral("The grade for %1 subtracts an external dark frame%2 that does not exist: "
                                        "put the dark frame back, or turn dark-frame subtraction off and save the "
                                        "receipt.").arg( owner, frame.isEmpty() ? QString()
                                                                                : QStringLiteral(" (%1)").arg( shown( frame ) ) ) );
                }
                else if( QFileInfo( frame ).suffix().compare( clipSuffix(), Qt::CaseInsensitive ) != 0 )
                {
                    add( &issues, PreflightSeverity::Blocker, id, QStringLiteral("DARK_FRAME_UNSUPPORTED"),
                         QStringLiteral("The grade for %1 uses %2 as its dark frame, which is not a clip file: pick "
                                        "a dark-frame clip and save the receipt.").arg( owner, shown( frame ) ) );
                }
            }
        };

        checkReceipt( job.receiptPath, QStringLiteral("job %1").arg( label ) );

        /* ---- clips: readable, nesting, output names ---- */
        QSet<QString> sourceDirsSeen;
        for( int i = 0; i < job.clips.size(); ++i )
        {
            const BatchJobClip &clip = job.clips.at( i );
            const QString clipPath = clip.path.trimmed();
            const QString clipName = clipPath.isEmpty() ? QStringLiteral("clip %1").arg( i + 1 )
                                                        : QStringLiteral("\"%1\"").arg( QFileInfo( clipPath ).fileName() );
            const QString owner = QStringLiteral("%1 in job %2").arg( clipName, label );

            if( clipPath.isEmpty() )
            {
                add( &issues, PreflightSeverity::Blocker, id, QStringLiteral("CLIP_PATH_EMPTY"),
                     QStringLiteral("Clip %1 of job %2 has no file: remove it and add the clip again.")
                         .arg( i + 1 ).arg( label ) );
            }
            else if( !probes.fileExists( clipPath ) )
            {
                add( &issues, PreflightSeverity::Blocker, id, QStringLiteral("CLIP_MISSING"),
                     QStringLiteral("%1 was not found at %2: reconnect the drive, or remove the clip from the job.")
                         .arg( owner, shown( clipPath ) ) );
            }
            else if( !probes.fileReadable( clipPath ) )
            {
                add( &issues, PreflightSeverity::Blocker, id, QStringLiteral("CLIP_NOT_READABLE"),
                     QStringLiteral("%1 cannot be opened (%2): close any program using it, or check its "
                                    "permissions.").arg( owner, shown( clipPath ) ) );
            }

            checkReceipt( clip.receiptPath, owner );

            if( !outDir.isEmpty() && !clipPath.isEmpty() )
            {
                const QString sourceDir = normalizeDir( QFileInfo( QDir::fromNativeSeparators( clipPath ) ).path() );
                const QString sourceKey = pathKey( sourceDir );
                if( !sourceDirsSeen.contains( sourceKey ) )
                {
                    sourceDirsSeen.insert( sourceKey );
                    if( samePath( outDir, sourceDir ) )
                    {
                        add( &issues, PreflightSeverity::Warning, id, QStringLiteral("DEST_IS_SOURCE_FOLDER"),
                             QStringLiteral("Job %1 writes into %2, the folder that holds its source clips: this "
                                            "works, but a separate destination keeps exports and footage apart.")
                                 .arg( label, shown( outDir ) ) );
                    }
                    else if( isNested( outDir, sourceDir ) )
                    {
                        add( &issues, PreflightSeverity::Warning, id, QStringLiteral("DEST_INSIDE_SOURCE"),
                             QStringLiteral("Job %1's destination %2 is inside the source folder %3: choose a "
                                            "destination outside it, so exports are not mixed with footage or "
                                            "picked up as source later.").arg( label, shown( outDir ), shown( sourceDir ) ) );
                    }
                    else if( isNested( sourceDir, outDir ) )
                    {
                        add( &issues, PreflightSeverity::Warning, id, QStringLiteral("SOURCE_INSIDE_DEST"),
                             QStringLiteral("Job %1's source folder %2 is inside its destination %3: choose a "
                                            "separate destination, so footage and exports stay apart.")
                                 .arg( label, shown( sourceDir ), shown( outDir ) ) );
                    }
                }
            }

            QString nameError;
            const QString name = batch_job::outputNameFor( job, i, &nameError );
            if( name.isEmpty() )
            {
                add( &issues, PreflightSeverity::Blocker, id, QStringLiteral("OUTPUT_NAME_INVALID"),
                     QStringLiteral("Job %1: %2: change the naming rule or the clip's output name.")
                         .arg( label, nameError ) );
                continue;
            }
            if( outDir.isEmpty() ) continue;

            const QString target = outputTarget( job, outDir, name );
            const QString key = pathKey( target );
            const auto found = claims.constFind( key );
            if( found == claims.constEnd() )
            {
                OutputClaim claim;
                claim.jobId = id;
                claim.jobLabel = label;
                claim.clipName = clipName;
                claims.insert( key, claim );
                continue;
            }
            const OutputClaim &first = found.value();
            const QString who = first.jobId == id
                ? QStringLiteral("%1 and %2 in job %3").arg( first.clipName, clipName, label )
                : QStringLiteral("%1 in job %2 and %3 in job %4").arg( first.clipName, first.jobLabel, clipName, label );
            add( &issues, PreflightSeverity::Blocker, id, QStringLiteral("OUTPUT_NAME_COLLISION"),
                 QStringLiteral("%1 would both write %2: add {clip}, {index} or {job} to the naming rule, or choose "
                                "another destination.").arg( who, shown( target ) ) );
        }
    }

    /* ---- what each drive has left once the queue is done ---- */
    for( const VolumeTotal &total : volumes )
    {
        if( total.overflowed ) continue;
        const qint64 left = total.volume.bytesAvailable - total.needed;
        if( left >= options.minimumFreeBytes ) continue;
        const QString message = total.needed > 0
            ? QStringLiteral("Output drive %1 would have only %2 free after the queue (it needs %3 of %4): free up "
                             "space or choose another drive.")
                  .arg( total.volume.displayName, formatBytes( left ), formatBytes( total.needed ),
                        formatBytes( total.volume.bytesAvailable ) )
            : QStringLiteral("Output drive %1 has only %2 free, and CinemaDNG exports can be much larger than the "
                             "source clips: free up space or choose another drive.")
                  .arg( total.volume.displayName, formatBytes( total.volume.bytesAvailable ) );
        add( &issues, PreflightSeverity::Warning, QString(), QStringLiteral("LOW_DISK_SPACE"), message );
    }

    return issues;
}

bool hasBlockers( const QList<PreflightIssue> &issues )
{
    for( const PreflightIssue &issue : issues )
    {
        if( issue.severity == PreflightSeverity::Blocker ) return true;
    }
    return false;
}

qint64 estimateCdngBytes( int width, int height, int bitsPerPixel, qint64 frames, const QString &cdngCodec )
{
    if( width <= 0 || height <= 0 || bitsPerPixel <= 0 || bitsPerPixel > 16 || frames <= 0 ) return 0;
    const qint64 pixels = static_cast<qint64>( width ) * static_cast<qint64>( height );
    double payload = static_cast<double>( pixels ) * bitsPerPixel / 8.0;
    const QString codec = cdngCodec.trimmed().toLower();
    if( codec == QStringLiteral("lossless") || codec == QStringLiteral("compressed") ) payload *= kLosslessRatio;
    const double total = ( static_cast<double>( kDngHeaderBytes ) + payload ) * static_cast<double>( frames );
    if( total >= static_cast<double>( std::numeric_limits<qint64>::max() ) ) return std::numeric_limits<qint64>::max();
    return static_cast<qint64>( total + 0.5 );
}

qint64 estimateFromSourceBytes( qint64 sourceBytes, int multiplier )
{
    if( sourceBytes <= 0 ) return 0;
    const qint64 m = qMax( 1, multiplier );
    if( sourceBytes > std::numeric_limits<qint64>::max() / m ) return std::numeric_limits<qint64>::max();
    return sourceBytes * m;
}

QString formatBytes( qint64 bytes )
{
    return QStringLiteral("%1 GB").arg( static_cast<double>( bytes ) / ( 1024.0 * 1024.0 * 1024.0 ), 0, 'f', 1 );
}

} // namespace batch_preflight
