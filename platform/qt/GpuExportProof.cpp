#include "GpuExportProof.h"

#include "AtomicFileReplace.h"

#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonParseError>
#include <QProcess>
#include <QSet>

namespace {

constexpr int kListCap = 20;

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

GpuExportIdentity identityFromJson( const QJsonObject &o )
{
    GpuExportIdentity id;
    id.appSha256 = o.value( QStringLiteral("appSha256") ).toString();
    id.reconDllPath = o.value( QStringLiteral("reconDllPath") ).toString();
    id.reconDllSha256 = o.value( QStringLiteral("reconDllSha256") ).toString();
    id.gpuName = o.value( QStringLiteral("gpuName") ).toString();
    id.driverVersion = o.value( QStringLiteral("driverVersion") ).toString();
    return id;
}

QStringList relativeFiles( const QString &root )
{
    QStringList files;
    const QDir base( root );
    QDirIterator it( root, QDir::Files | QDir::Hidden | QDir::NoDotAndDotDot, QDirIterator::Subdirectories );
    while( it.hasNext() ) files << base.relativeFilePath( it.next() );
    files.sort();
    return files;
}

/* Byte-for-byte, in chunks, so a long sequence never loads whole files twice. */
bool sameBytes( const QString &a, const QString &b, bool *same )
{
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
    return !appSha256.isEmpty() && !reconDllSha256.isEmpty() && !gpuName.isEmpty() && !driverVersion.isEmpty();
}

bool GpuExportIdentity::operator==( const GpuExportIdentity &other ) const
{
    /* The DLL's path is informational: its bytes are what count. */
    return appSha256 == other.appSha256 && reconDllSha256 == other.reconDllSha256
        && gpuName == other.gpuName && driverVersion == other.driverVersion;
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
    if( cpuExitCode != 0 ) return fail( QStringLiteral("the CPU reference export failed (exit %1)").arg( cpuExitCode ) );
    if( gpuExitCode != 0 ) return fail( QStringLiteral("the GPU export failed (exit %1)").arg( gpuExitCode ) );
    if( filesCompared <= 0 ) return fail( QStringLiteral("no files were compared") );
    if( mismatchedCount != 0 )
        return fail( mismatchedCount > 0
                         ? QStringLiteral("%1 file(s) differ from the CPU export, first %2").arg( mismatchedCount ).arg( mismatched.value( 0 ) )
                         : QStringLiteral("proof file has invalid mismatch counter") );
    if( missingCount != 0 )
        return fail( missingCount > 0
                         ? QStringLiteral("%1 file(s) exist on one side only, first %2").arg( missingCount ).arg( missing.value( 0 ) )
                         : QStringLiteral("proof file has invalid missing-file counter") );
    if( gpuFramesTotal() <= 0 )
        return fail( QStringLiteral("the GPU produced no frames (not a Dual ISO clip, a setting outside the GPU's scope, or no CUDA backend)") );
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
            if( identity.appSha256 != current.appSha256 ) *why = QStringLiteral("MLV App was updated since the GPU export was verified");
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
    o.insert( QStringLiteral("mismatchedCount"), static_cast<double>( mismatchedCount ) );
    o.insert( QStringLiteral("missingCount"), static_cast<double>( missingCount ) );
    o.insert( QStringLiteral("mismatched"), QJsonArray::fromStringList( mismatched ) );
    o.insert( QStringLiteral("missing"), QJsonArray::fromStringList( missing ) );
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
    if( o.value( QStringLiteral("schema") ).toString() != QLatin1String( kSchema ) )
    {
        if( error ) *error = QStringLiteral("unsupported proof schema '%1'").arg( o.value( QStringLiteral("schema") ).toString() );
        return false;
    }
    GpuExportProof p;
    p.identity = identityFromJson( o.value( QStringLiteral("identity") ).toObject() );
    p.createdUtc = o.value( QStringLiteral("createdUtc") ).toString();
    p.jobName = o.value( QStringLiteral("jobName") ).toString();
    p.cpuExitCode = o.value( QStringLiteral("cpuExitCode") ).toInt( -1 );
    p.gpuExitCode = o.value( QStringLiteral("gpuExitCode") ).toInt( -1 );
    p.filesCompared = static_cast<qint64>( o.value( QStringLiteral("filesCompared") ).toDouble() );
    /* A proof file without its counters is a failed proof, never a clean one. */
    p.mismatchedCount = static_cast<qint64>( o.value( QStringLiteral("mismatchedCount") ).toDouble( 1 ) );
    p.missingCount = static_cast<qint64>( o.value( QStringLiteral("missingCount") ).toDouble( 1 ) );
    for( const QJsonValue &v : o.value( QStringLiteral("mismatched") ).toArray() ) p.mismatched << v.toString();
    for( const QJsonValue &v : o.value( QStringLiteral("missing") ).toArray() ) p.missing << v.toString();
    for( const QJsonValue &v : o.value( QStringLiteral("clips") ).toArray() )
    {
        const QJsonObject co = v.toObject();
        GpuExportProofClip c;
        c.clip = co.value( QStringLiteral("clip") ).toString();
        c.frames = static_cast<qint64>( co.value( QStringLiteral("frames") ).toDouble() );
        c.gpuFrames = static_cast<qint64>( co.value( QStringLiteral("gpuFrames") ).toDouble() );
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
    mismatchedCount = 0;
    missingCount = 0;
    mismatched.clear();
    missing.clear();

    const QStringList cpuFiles = relativeFiles( cpuRoot );
    const QStringList gpuFiles = relativeFiles( gpuRoot );
    const QSet<QString> gpuSet( gpuFiles.cbegin(), gpuFiles.cend() );
    const QSet<QString> cpuSet( cpuFiles.cbegin(), cpuFiles.cend() );
    for( const QString &rel : cpuFiles )
    {
        if( !gpuSet.contains( rel ) )
        {
            ++missingCount;
            if( missing.size() < kListCap ) missing << rel;
            continue;
        }
        bool same = false;
        if( !sameBytes( QDir( cpuRoot ).filePath( rel ), QDir( gpuRoot ).filePath( rel ), &same ) )
        {
            if( error ) *error = QStringLiteral("cannot read %1").arg( rel );
            return false;
        }
        ++filesCompared;
        if( !same )
        {
            ++mismatchedCount;
            if( mismatched.size() < kListCap ) mismatched << rel;
        }
    }
    for( const QString &rel : gpuFiles )
    {
        if( cpuSet.contains( rel ) ) continue;
        ++missingCount;
        if( missing.size() < kListCap ) missing << rel;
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
    QString path = qEnvironmentVariable( "MLVAPP_GPU_EXPORT_DLL" );
    if( path.isEmpty() ) path = qEnvironmentVariable( "MLVAPP_GPU_RECON_DLL" );
    if( path.isEmpty() ) path = QDir( QFileInfo( appPath ).absolutePath() ).filePath( QStringLiteral("igpu_recon_cuda.dll") );
    return QFileInfo( path ).absoluteFilePath();
}

QString fileSha256( const QString &path )
{
    QFile file( path );
    if( !file.open( QIODevice::ReadOnly ) ) return QString();
    QCryptographicHash hash( QCryptographicHash::Sha256 );
    if( !hash.addData( &file ) ) return QString();
    return QString::fromLatin1( hash.result().toHex() );
}

GpuExportIdentity currentIdentity( const QString &appPath )
{
    GpuExportIdentity id;
    id.appSha256 = fileSha256( appPath );
    id.reconDllPath = reconDllPath( appPath );
    id.reconDllSha256 = fileSha256( id.reconDllPath );

    QProcess smi;
#ifdef Q_OS_WIN
    smi.setCreateProcessArgumentsModifier( []( QProcess::CreateProcessArguments *args ) {
        args->flags |= 0x08000000; /* CREATE_NO_WINDOW */
    } );
#endif
    smi.start( QStringLiteral("nvidia-smi"),
               { QStringLiteral("--query-gpu=name,driver_version"), QStringLiteral("--format=csv,noheader") } );
    if( smi.waitForFinished( 10000 ) && smi.exitStatus() == QProcess::NormalExit && smi.exitCode() == 0 )
    {
        parseNvidiaSmi( smi.readAllStandardOutput(), &id.gpuName, &id.driverVersion );
    }
    else
    {
        smi.kill();
        smi.waitForFinished( 1000 );
    }
    return id;
}

} // namespace gpu_export_proof
