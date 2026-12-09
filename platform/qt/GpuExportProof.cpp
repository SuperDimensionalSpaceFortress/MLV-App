#include "GpuExportProof.h"

#include "AtomicFileReplace.h"

#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonParseError>
#include <QProcess>
#include <QSet>

#include <cmath>

#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <cerrno>
#include <sys/stat.h>
#endif

namespace {

constexpr int kListCap = 20;

#ifdef Q_OS_WIN
std::wstring extendedWinPath( const QString &path )
{
    std::wstring native = QDir::toNativeSeparators( QDir::cleanPath( QFileInfo( path ).absoluteFilePath() ) ).toStdWString();
    if( native.compare( 0, 4, L"\\\\?\\" ) != 0 )
        native = native.compare( 0, 2, L"\\\\" ) == 0 ? L"\\\\?\\UNC\\" + native.substr( 2 ) : L"\\\\?\\" + native;
    return native;
}
#endif

bool readExactInt64( const QJsonObject &o, const QString &key, qint64 *out )
{
    const QJsonValue v = o.value( key );
    if( !v.isDouble() ) return false;
    const double d = v.toDouble();
    if( !std::isfinite( d ) || std::floor( d ) != d ) return false;
    if( d < -9007199254740992.0 || d > 9007199254740992.0 ) return false;
    *out = static_cast<qint64>( d );
    return true;
}

bool readExactInt( const QJsonObject &o, const QString &key, int *out )
{
    qint64 v = 0;
    if( !readExactInt64( o, key, &v ) ) return false;
    if( v < -2147483647LL - 1LL || v > 2147483647LL ) return false;
    *out = static_cast<int>( v );
    return true;
}

QJsonObject identityToJson( const GpuExportIdentity &id )
{
    QJsonObject o;
    o.insert( QStringLiteral("appSha256"), id.appSha256 );
    o.insert( QStringLiteral("reconDllPath"), id.reconDllPath );
    o.insert( QStringLiteral("reconDllSha256"), id.reconDllSha256 );
    o.insert( QStringLiteral("gpuName"), id.gpuName );
    o.insert( QStringLiteral("driverVersion"), id.driverVersion );
    return o;
}

bool identityFromJson( const QJsonObject &o, GpuExportIdentity *out )
{
    const QJsonValue app = o.value( QStringLiteral("appSha256") );
    const QJsonValue dll = o.value( QStringLiteral("reconDllSha256") );
    const QJsonValue gpu = o.value( QStringLiteral("gpuName") );
    const QJsonValue drv = o.value( QStringLiteral("driverVersion") );
    if( !app.isString() || !dll.isString() || !gpu.isString() || !drv.isString() ) return false;
    GpuExportIdentity id;
    id.appSha256 = app.toString();
    id.reconDllPath = o.value( QStringLiteral("reconDllPath") ).toString();
    id.reconDllSha256 = dll.toString();
    id.gpuName = gpu.toString();
    id.driverVersion = drv.toString();
    *out = id;
    return true;
}

/* Recursively collect all regular files under root, explicitly refusing any symlink, NTFS junction
 * or reparse point at the root or anywhere beneath it. */
bool collectTreeFiles( const QString &dirPath, const QString &relPrefix, QStringList *filesOut, QString *error )
{
    if( gpu_export_proof::isLinkOrReparsePoint( dirPath ) )
    {
        if( error )
            *error = QStringLiteral("refused symlink or reparse point in export tree: %1")
                         .arg( relPrefix.isEmpty() ? dirPath : relPrefix );
        return false;
    }
    const QFileInfo rootInfo( dirPath );
    if( !rootInfo.exists() || !rootInfo.isDir() )
    {
        if( error ) *error = QStringLiteral("export directory does not exist: %1").arg( dirPath );
        return false;
    }
    const QFileInfoList entries = QDir( dirPath ).entryInfoList(
        QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot, QDir::Name );
    for( const QFileInfo &entry : entries )
    {
        const QString entryPath = entry.filePath();
        const QString rel = relPrefix.isEmpty() ? entry.fileName() : ( relPrefix + QLatin1Char('/') + entry.fileName() );
        if( gpu_export_proof::isLinkOrReparsePoint( entryPath ) )
        {
            if( error ) *error = QStringLiteral("refused symlink or reparse point in export tree: %1").arg( rel );
            return false;
        }
        if( entry.isDir() )
        {
            if( !collectTreeFiles( entryPath, rel, filesOut, error ) ) return false;
        }
        else if( entry.isFile() )
        {
            filesOut->append( rel );
        }
        else
        {
            if( error ) *error = QStringLiteral("refused non-regular entry in export tree: %1").arg( rel );
            return false;
        }
    }
    return true;
}

/* Byte-for-byte, in chunks, so a long sequence never loads whole files twice. */
bool sameBytes( const QString &a, const QString &b, bool *same )
{
    if( gpu_export_proof::isLinkOrReparsePoint( a ) || gpu_export_proof::isLinkOrReparsePoint( b ) ) return false;
    QFile fa( a ), fb( b );
    if( !fa.open( QIODevice::ReadOnly ) || !fb.open( QIODevice::ReadOnly ) ) return false;
    if( fa.size() != fb.size() )
    {
        *same = false;
        return true;
    }
    constexpr qint64 kChunk = 1 << 20;
    for( ;; )
    {
        const QByteArray ca = fa.read( kChunk );
        const QByteArray cb = fb.read( kChunk );
        if( fa.error() != QFileDevice::NoError || fb.error() != QFileDevice::NoError ) return false;
        if( ca != cb )
        {
            *same = false;
            return true;
        }
        if( ca.isEmpty() ) break;
    }
    *same = true;
    return true;
}

} // namespace

bool GpuExportIdentity::complete() const
{
    return gpu_export_proof::isValidSha256Hex( appSha256 )
        && gpu_export_proof::isValidSha256Hex( reconDllSha256 )
        && !gpuName.trimmed().isEmpty()
        && !driverVersion.trimmed().isEmpty();
}

bool GpuExportIdentity::operator==( const GpuExportIdentity &other ) const
{
    /* The DLL's path is informational: its bytes are what count. */
    return appSha256 == other.appSha256 && reconDllSha256 == other.reconDllSha256
        && gpuName == other.gpuName && driverVersion == other.driverVersion;
}

qint64 GpuExportProof::framesTotal() const
{
    qint64 n = 0;
    for( const GpuExportProofClip &c : clips )
        if( c.frames > 0 ) n += c.frames;
    return n;
}

qint64 GpuExportProof::gpuFramesTotal() const
{
    qint64 n = 0;
    for( const GpuExportProofClip &c : clips )
        if( c.gpuFrames > 0 ) n += c.gpuFrames;
    return n;
}

bool GpuExportProof::passed( QString *why ) const
{
    auto fail = [why]( const QString &reason ) {
        if( why ) *why = reason;
        return false;
    };
    if( !comparisonError.isEmpty() ) return fail( comparisonError );
    if( cpuExitCode != 0 ) return fail( QStringLiteral("the CPU reference export failed (exit %1)").arg( cpuExitCode ) );
    if( gpuExitCode != 0 ) return fail( QStringLiteral("the GPU export failed (exit %1)").arg( gpuExitCode ) );
    if( filesCompared <= 0 ) return fail( QStringLiteral("no files were compared") );
    if( dngFilesCompared <= 0 ) return fail( QStringLiteral("no CinemaDNG (.dng) files were compared") );
    if( filesCompared < dngFilesCompared ) return fail( QStringLiteral("proof file has inconsistent file counts") );
    if( mismatchedCount != 0 )
        return fail( mismatchedCount > 0
                         ? QStringLiteral("%1 file(s) differ from the CPU export, first %2").arg( mismatchedCount ).arg( mismatched.value( 0 ) )
                         : QStringLiteral("proof file has invalid mismatch counter") );
    if( missingInGpuCount != 0 )
        return fail( missingInGpuCount > 0
                         ? QStringLiteral("%1 file(s) missing from the GPU export, first %2").arg( missingInGpuCount ).arg( missingInGpu.value( 0 ) )
                         : QStringLiteral("proof file has invalid missing-file counter") );
    if( extraInGpuCount != 0 )
        return fail( extraInGpuCount > 0
                         ? QStringLiteral("%1 extra file(s) exist only in the GPU export, first %2").arg( extraInGpuCount ).arg( extraInGpu.value( 0 ) )
                         : QStringLiteral("proof file has invalid extra-file counter") );
    if( clips.isEmpty() )
        return fail( QStringLiteral("the GPU produced no frames (not a Dual ISO clip, a setting outside the GPU's scope, or no CUDA backend)") );

    qint64 sumFrames = 0;
    qint64 sumGpuFrames = 0;
    for( const GpuExportProofClip &c : clips )
    {
        if( c.clip.trimmed().isEmpty() )
            return fail( QStringLiteral("proof clip entry has an empty clip name") );
        if( c.frames <= 0 )
            return fail( QStringLiteral("clip '%1' exported no frames").arg( c.clip ) );
        if( c.gpuFrames <= 0 )
            return fail( QStringLiteral("the GPU produced no frames for clip '%1' (not a Dual ISO clip, a setting outside the GPU's scope, or no CUDA backend)").arg( c.clip ) );
        if( c.gpuFrames > c.frames )
            return fail( QStringLiteral("proof clip '%1' reports more GPU frames (%2) than exported frames (%3)")
                             .arg( c.clip ).arg( c.gpuFrames ).arg( c.frames ) );
        sumFrames += c.frames;
        sumGpuFrames += c.gpuFrames;
    }
    if( sumGpuFrames <= 0 )
        return fail( QStringLiteral("the GPU produced no frames (not a Dual ISO clip, a setting outside the GPU's scope, or no CUDA backend)") );
    if( dngFilesCompared < sumGpuFrames )
        return fail( QStringLiteral("compared %1 CinemaDNG file(s), fewer than the %2 GPU frames reported")
                         .arg( dngFilesCompared ).arg( sumGpuFrames ) );
    if( dngFilesCompared < sumFrames )
        return fail( QStringLiteral("compared %1 CinemaDNG file(s), fewer than the %2 exported frames reported")
                         .arg( dngFilesCompared ).arg( sumFrames ) );
    if( why ) why->clear();
    return true;
}

bool GpuExportProof::validFor( const GpuExportIdentity &current, QString *why ) const
{
    if( !passed( why ) ) return false;
    if( !current.complete() )
    {
        if( why ) *why = QStringLiteral("this machine has no usable NVIDIA GPU and CUDA backend");
        return false;
    }
    if( !identity.complete() || identity != current )
    {
        if( why )
        {
            if( !identity.complete() ) *why = QStringLiteral("the saved GPU export proof has an invalid or incomplete machine identity");
            else if( identity.appSha256 != current.appSha256 ) *why = QStringLiteral("MLV App was updated since the GPU export was verified");
            else if( identity.reconDllSha256 != current.reconDllSha256 ) *why = QStringLiteral("the CUDA backend changed since the GPU export was verified");
            else if( identity.gpuName != current.gpuName ) *why = QStringLiteral("the GPU changed since the GPU export was verified");
            else *why = QStringLiteral("the GPU driver changed since the GPU export was verified");
        }
        return false;
    }
    if( why ) why->clear();
    return true;
}

QJsonObject GpuExportProof::toJson() const
{
    QJsonObject o;
    o.insert( QStringLiteral("schema"), QLatin1String( kSchema ) );
    o.insert( QStringLiteral("identity"), identityToJson( identity ) );
    o.insert( QStringLiteral("createdUtc"), createdUtc );
    o.insert( QStringLiteral("jobName"), jobName );
    o.insert( QStringLiteral("cpuExitCode"), cpuExitCode );
    o.insert( QStringLiteral("gpuExitCode"), gpuExitCode );
    o.insert( QStringLiteral("filesCompared"), static_cast<double>( filesCompared ) );
    o.insert( QStringLiteral("dngFilesCompared"), static_cast<double>( dngFilesCompared ) );
    o.insert( QStringLiteral("mismatchedCount"), static_cast<double>( mismatchedCount ) );
    o.insert( QStringLiteral("missingInGpuCount"), static_cast<double>( missingInGpuCount ) );
    o.insert( QStringLiteral("extraInGpuCount"), static_cast<double>( extraInGpuCount ) );
    o.insert( QStringLiteral("mismatched"), QJsonArray::fromStringList( mismatched ) );
    o.insert( QStringLiteral("missingInGpu"), QJsonArray::fromStringList( missingInGpu ) );
    o.insert( QStringLiteral("extraInGpu"), QJsonArray::fromStringList( extraInGpu ) );
    if( !comparisonError.isEmpty() )
        o.insert( QStringLiteral("comparisonError"), comparisonError );
    QJsonArray clipArray;
    for( const GpuExportProofClip &c : clips )
    {
        QJsonObject co;
        co.insert( QStringLiteral("clip"), c.clip );
        co.insert( QStringLiteral("frames"), static_cast<double>( c.frames ) );
        co.insert( QStringLiteral("gpuFrames"), static_cast<double>( c.gpuFrames ) );
        clipArray.append( co );
    }
    o.insert( QStringLiteral("clips"), clipArray );
    o.insert( QStringLiteral("passed"), passed() );
    return o;
}

bool GpuExportProof::fromJson( const QJsonObject &o, GpuExportProof *out, QString *error )
{
    /* Trust boundary: gpu-export-proof.json is an accidental-mismatch / staleness gate stored in the
     * user-owned batch directory (same trust boundary as QSettings / MLVAPP_GPU_EXPORT_TRUSTED).
     * Every required structural field and counter must be present with exact expected types. */
    const QJsonValue schemaVal = o.value( QStringLiteral("schema") );
    if( !schemaVal.isString() || schemaVal.toString() != QLatin1String( kSchema ) )
    {
        if( error ) *error = QStringLiteral("unsupported proof schema '%1'").arg( schemaVal.toString() );
        return false;
    }
    const QJsonValue idVal = o.value( QStringLiteral("identity") );
    if( !idVal.isObject() )
    {
        if( error ) *error = QStringLiteral("proof file is missing identity object");
        return false;
    }
    GpuExportProof p;
    if( !identityFromJson( idVal.toObject(), &p.identity ) )
    {
        if( error ) *error = QStringLiteral("proof file has malformed identity fields");
        return false;
    }
    p.createdUtc = o.value( QStringLiteral("createdUtc") ).toString();
    p.jobName = o.value( QStringLiteral("jobName") ).toString();
    if( !readExactInt( o, QStringLiteral("cpuExitCode"), &p.cpuExitCode )
     || !readExactInt( o, QStringLiteral("gpuExitCode"), &p.gpuExitCode )
     || !readExactInt64( o, QStringLiteral("filesCompared"), &p.filesCompared )
     || !readExactInt64( o, QStringLiteral("dngFilesCompared"), &p.dngFilesCompared )
     || !readExactInt64( o, QStringLiteral("mismatchedCount"), &p.mismatchedCount )
     || !readExactInt64( o, QStringLiteral("missingInGpuCount"), &p.missingInGpuCount )
     || !readExactInt64( o, QStringLiteral("extraInGpuCount"), &p.extraInGpuCount ) )
    {
        if( error ) *error = QStringLiteral("proof file is missing required integer counters");
        return false;
    }
    const QJsonValue errVal = o.value( QStringLiteral("comparisonError") );
    if( !errVal.isUndefined() && !errVal.isNull() )
    {
        if( !errVal.isString() )
        {
            if( error ) *error = QStringLiteral("proof file has non-string comparisonError");
            return false;
        }
        p.comparisonError = errVal.toString();
    }
    for( const QJsonValue &v : o.value( QStringLiteral("mismatched") ).toArray() )
        if( v.isString() ) p.mismatched << v.toString();
    for( const QJsonValue &v : o.value( QStringLiteral("missingInGpu") ).toArray() )
        if( v.isString() ) p.missingInGpu << v.toString();
    for( const QJsonValue &v : o.value( QStringLiteral("extraInGpu") ).toArray() )
        if( v.isString() ) p.extraInGpu << v.toString();

    const QJsonValue clipsVal = o.value( QStringLiteral("clips") );
    if( !clipsVal.isArray() )
    {
        if( error ) *error = QStringLiteral("proof file is missing clips array");
        return false;
    }
    for( const QJsonValue &v : clipsVal.toArray() )
    {
        if( !v.isObject() )
        {
            if( error ) *error = QStringLiteral("proof file has non-object clip entry");
            return false;
        }
        const QJsonObject co = v.toObject();
        const QJsonValue clipName = co.value( QStringLiteral("clip") );
        GpuExportProofClip c;
        if( !clipName.isString()
         || !readExactInt64( co, QStringLiteral("frames"), &c.frames )
         || !readExactInt64( co, QStringLiteral("gpuFrames"), &c.gpuFrames ) )
        {
            if( error ) *error = QStringLiteral("proof file has malformed clip entry");
            return false;
        }
        c.clip = clipName.toString();
        p.clips.append( c );
    }
    *out = p;
    return true;
}

bool GpuExportProof::save( const QString &path, QString *error ) const
{
    QDir().mkpath( QFileInfo( path ).absolutePath() );
    if( !writeAtomically( path, QJsonDocument( toJson() ).toJson( QJsonDocument::Indented ) ) )
    {
        if( error ) *error = QStringLiteral("cannot write %1").arg( path );
        return false;
    }
    return true;
}

bool GpuExportProof::load( const QString &path, GpuExportProof *out, QString *error )
{
    if( gpu_export_proof::isLinkOrReparsePoint( path ) )
    {
        if( error ) *error = QStringLiteral("proof file %1 is a symlink or reparse point").arg( path );
        return false;
    }
    QFile file( path );
    if( !file.open( QIODevice::ReadOnly ) )
    {
        if( error ) *error = QStringLiteral("no proof at %1").arg( path );
        return false;
    }
    QJsonParseError parseError;
    const QJsonDocument doc = QJsonDocument::fromJson( file.readAll(), &parseError );
    if( !doc.isObject() )
    {
        if( error ) *error = QStringLiteral("proof file is not JSON (%1)").arg( parseError.errorString() );
        return false;
    }
    return fromJson( doc.object(), out, error );
}

bool GpuExportProof::compareTrees( const QString &cpuRoot, const QString &gpuRoot, QString *error )
{
    filesCompared = 0;
    dngFilesCompared = 0;
    mismatchedCount = 0;
    missingInGpuCount = 0;
    extraInGpuCount = 0;
    mismatched.clear();
    missingInGpu.clear();
    extraInGpu.clear();
    comparisonError.clear();

    QStringList cpuFiles;
    QStringList gpuFiles;
    QString walkError;
    if( !collectTreeFiles( cpuRoot, QString(), &cpuFiles, &walkError )
     || !collectTreeFiles( gpuRoot, QString(), &gpuFiles, &walkError ) )
    {
        comparisonError = walkError;
        if( error ) *error = walkError;
        return false;
    }
    cpuFiles.sort();
    gpuFiles.sort();

    const QSet<QString> gpuSet( gpuFiles.cbegin(), gpuFiles.cend() );
    const QSet<QString> cpuSet( cpuFiles.cbegin(), cpuFiles.cend() );
    for( const QString &rel : cpuFiles )
    {
        if( !gpuSet.contains( rel ) )
        {
            ++missingInGpuCount;
            if( missingInGpu.size() < kListCap ) missingInGpu << rel;
            continue;
        }
        bool same = false;
        if( !sameBytes( QDir( cpuRoot ).filePath( rel ), QDir( gpuRoot ).filePath( rel ), &same ) )
        {
            comparisonError = QStringLiteral("cannot read %1").arg( rel );
            if( error ) *error = comparisonError;
            return false;
        }
        ++filesCompared;
        if( rel.endsWith( QLatin1String(".dng"), Qt::CaseInsensitive ) )
            ++dngFilesCompared;
        if( !same )
        {
            ++mismatchedCount;
            if( mismatched.size() < kListCap ) mismatched << rel;
        }
    }
    for( const QString &rel : gpuFiles )
    {
        if( cpuSet.contains( rel ) ) continue;
        ++extraInGpuCount;
        if( extraInGpu.size() < kListCap ) extraInGpu << rel;
    }
    return true;
}

void GpuExportProof::addGpuEvent( const QJsonObject &event )
{
    if( event.value( QStringLiteral("event") ).toString() != QLatin1String("gpu") ) return;
    GpuExportProofClip c;
    c.clip = event.value( QStringLiteral("clip") ).toString();
    c.frames = static_cast<qint64>( event.value( QStringLiteral("frames") ).toDouble() );
    c.gpuFrames = static_cast<qint64>( event.value( QStringLiteral("gpuFrames") ).toDouble() );
    clips.append( c );
}

namespace gpu_export_proof {

bool isValidSha256Hex( const QString &hex )
{
    if( hex.size() != 64 ) return false;
    for( const QChar c : hex )
    {
        const ushort u = c.unicode();
        const bool ok = ( u >= '0' && u <= '9' ) || ( u >= 'a' && u <= 'f' );
        if( !ok ) return false;
    }
    return true;
}

bool isLinkOrReparsePoint( const QString &path )
{
    if( path.isEmpty() ) return true;
#ifdef Q_OS_WIN
    const std::wstring native = extendedWinPath( path );
    const DWORD attributes = GetFileAttributesW( native.c_str() );
    if( attributes == INVALID_FILE_ATTRIBUTES )
    {
        const DWORD err = GetLastError();
        if( err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND ) return false;
        return true;
    }
    if( ( attributes & FILE_ATTRIBUTE_REPARSE_POINT ) != 0 ) return true;
    return QFileInfo( path ).isSymLink();
#else
    struct stat st;
    const QByteArray encoded = QFile::encodeName( path );
    if( ::lstat( encoded.constData(), &st ) != 0 )
    {
        if( errno == ENOENT || errno == ENOTDIR ) return false;
        return true;
    }
    return S_ISLNK( st.st_mode ) || QFileInfo( path ).isSymLink();
#endif
}

bool parseNvidiaSmi( const QByteArray &output, QString *name, QString *driver )
{
    const QList<QByteArray> lines = output.split( '\n' );
    for( const QByteArray &raw : lines )
    {
        const QString line = QString::fromUtf8( raw ).trimmed();
        if( line.isEmpty() ) continue;
        const int comma = line.lastIndexOf( QLatin1Char(',') );
        if( comma <= 0 ) return false;
        const QString n = line.left( comma ).trimmed();
        const QString d = line.mid( comma + 1 ).trimmed();
        if( n.isEmpty() || d.isEmpty() ) return false;
        if( name ) *name = n;
        if( driver ) *driver = d;
        return true;
    }
    return false;
}

QString reconDllPath( const QString &appPath )
{
    /* Relative override paths resolve against the executable's directory, matching BatchWorkerPool's
     * child working directory (never the GUI process's arbitrary CWD). */
    const QString appDir = QFileInfo( appPath ).absolutePath();
    QString path = qEnvironmentVariable( "MLVAPP_GPU_EXPORT_DLL" ).trimmed();
    if( path.isEmpty() ) path = qEnvironmentVariable( "MLVAPP_GPU_RECON_DLL" ).trimmed();
    if( path.isEmpty() )
        path = QDir( appDir ).filePath( QStringLiteral("igpu_recon_cuda.dll") );
    else if( QFileInfo( path ).isRelative() )
        path = QDir( appDir ).absoluteFilePath( path );
    const QFileInfo fi( path );
    const QString canonical = fi.canonicalFilePath();
    return canonical.isEmpty() ? QDir::cleanPath( fi.absoluteFilePath() ) : canonical;
}

QString fileSha256( const QString &path )
{
    QFile file( path );
    if( !file.open( QIODevice::ReadOnly ) ) return QString();
    QCryptographicHash hash( QCryptographicHash::Sha256 );
    if( !hash.addData( &file ) ) return QString();
    return QString::fromLatin1( hash.result().toHex() );
}

bool queryNvidiaSmi( QString *gpuName, QString *driverVersion )
{
    QProcess smi;
#ifdef Q_OS_WIN
    smi.setCreateProcessArgumentsModifier( []( QProcess::CreateProcessArguments *args ) {
        args->flags |= 0x08000000; /* CREATE_NO_WINDOW */
    } );
#endif
    smi.start( QStringLiteral("nvidia-smi"),
               { QStringLiteral("--query-gpu=name,driver_version"), QStringLiteral("--format=csv,noheader") } );
    if( smi.waitForFinished( 10000 ) && smi.exitStatus() == QProcess::NormalExit && smi.exitCode() == 0 )
        return parseNvidiaSmi( smi.readAllStandardOutput(), gpuName, driverVersion );
    smi.kill();
    smi.waitForFinished( 1000 );
    return false;
}

GpuExportIdentity currentIdentity( const QString &appPath )
{
    GpuExportIdentity id;
    id.appSha256 = fileSha256( appPath );
    id.reconDllPath = reconDllPath( appPath );
    id.reconDllSha256 = fileSha256( id.reconDllPath );
    queryNvidiaSmi( &id.gpuName, &id.driverVersion );
    return id;
}

} // namespace gpu_export_proof
