#include "BatchJob.h"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QHash>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QMutex>
#include <QMutexLocker>
#include <QRegularExpression>

#include <cmath>
#include <vector>

#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace batch_job {

/* INAPP-BATCH-SPLIT-A-ENGINE-1 r2 (adversary a423ff7f A2): the folder Windows makes of an output name. Win32 drops
 * the trailing dots and spaces of a path's last part and compares names without case, so "A", "A." and "a . ."
 * are one folder. Two names with the same key export into one folder; an empty key is the destination itself.
 * INAPP-BATCH-SPLIT-C-GUI-1 r4 B2: declared in BatchJob.h, so the queue compares jobs with this same key. */
QString windowsFolderKey( const QString &name )
{
    QString n = name;
    while( !n.isEmpty() && ( n.endsWith( QLatin1Char('.') ) || n.endsWith( QLatin1Char(' ') ) ) ) n.chop( 1 );
    return n.toCaseFolded();
}

/* INAPP-BATCH-SPLIT-A-ENGINE-1 r5 (adversary r4b A1, BATCH-JOB-NULL-FIELD-REFUSE-1): a JSON null is a value of the
 * wrong type, never "absent": "skipErrors":null used to export with the default. It refuses the job naming the field;
 * a field left out still takes its default. toJson never writes a null. */
static bool refuseNull( const QJsonValue &v, const char *key, QString *error, const char *prefix )
{
    if( !v.isNull() ) return false;
    if( error ) *error = QStringLiteral("job field '%1%2' is null; leave it out to take the default")
                             .arg( QLatin1String( prefix ), QLatin1String( key ) );
    return true;
}

/* fable key3 B2: a job field is validated like the typed flag it stands for. A field of the wrong JSON type
 * or out of range refuses the job (exit 2, naming the field) instead of falling back to a default. */
static bool readString( const QJsonObject &o, const char *key, const QString &fallback, QString *out, QString *error,
                        const char *prefix = "" )
{
    const QJsonValue v = o.value( QLatin1String( key ) );
    if( refuseNull( v, key, error, prefix ) ) return false;
    if( v.isUndefined() ) { *out = fallback; return true; }
    if( !v.isString() )
    {
        if( error ) *error = QStringLiteral("job field '%1%2' must be a string").arg( QLatin1String( prefix ), QLatin1String( key ) );
        return false;
    }
    *out = v.toString();
    return true;
}

static bool readBool( const QJsonObject &o, const char *key, bool *out, QString *error, const char *prefix = "" )
{
    const QJsonValue v = o.value( QLatin1String( key ) );
    if( refuseNull( v, key, error, prefix ) ) return false;
    if( v.isUndefined() ) { *out = false; return true; }
    if( !v.isBool() )
    {
        if( error ) *error = QStringLiteral("job field '%1%2' must be true or false").arg( QLatin1String( prefix ), QLatin1String( key ) );
        return false;
    }
    *out = v.toBool();
    return true;
}

/* A whole number in [0, max]; absent reads as 0 (unset), null is refused (r5, adversary r4b A1). Checked before any
 * cast, so 1e20 never reaches an out-of-range double-to-integer conversion. */
static bool readCount( const QJsonObject &o, const char *key, double max, uint32_t *out, QString *error,
                       const char *prefix = "" )
{
    const QJsonValue v = o.value( QLatin1String( key ) );
    if( refuseNull( v, key, error, prefix ) ) return false;
    if( v.isUndefined() ) { *out = 0u; return true; }
    const double d = v.isDouble() ? v.toDouble() : -1.0;
    if( !v.isDouble() || !std::isfinite( d ) || d < 0.0 || d > max || std::floor( d ) != d )
    {
        if( error ) *error = QStringLiteral("job field '%1%2' must be a whole number from 0 to %3")
                                 .arg( QLatin1String( prefix ), QLatin1String( key ) ).arg( static_cast<qulonglong>( max ) );
        return false;
    }
    *out = static_cast<uint32_t>( d );
    return true;
}

bool fromJson( const QByteArray &json, BatchJob *job, QString *error )
{
    if( !job ) return false;
    QJsonParseError parseError;
    const QJsonDocument doc = QJsonDocument::fromJson( json, &parseError );
    if( parseError.error != QJsonParseError::NoError || !doc.isObject() )
    {
        if( error ) *error = QStringLiteral("job file is not a JSON object (%1)").arg( parseError.errorString() );
        return false;
    }
    const QJsonObject o = doc.object();
    /* sol r3 A4: schema is read like every other field, so schema=17, true, [] or {} is refused (exit 2)
     * instead of reading as an absent schema. */
    QString schema;
    if( !readString( o, "schema", QString(), &schema, error ) ) return false;
    if( !schema.isEmpty() && schema != QLatin1String( kSchema ) )
    {
        if( error ) *error = QStringLiteral("unsupported job schema '%1' (expected %2)").arg( schema, QLatin1String( kSchema ) );
        return false;
    }

    BatchJob j;
    const QJsonValue renderedValue = o.value( QStringLiteral("rendered") );
    if( refuseNull( renderedValue, "rendered", error, "" ) ) return false;
    if( !renderedValue.isUndefined() && !renderedValue.isObject() )
    {
        if( error ) *error = QStringLiteral("job field 'rendered' must be an object");
        return false;
    }
    const QJsonObject r = renderedValue.toObject();
    uint32_t resizeWidth = 0, resizeHeight = 0;
    if( !readString( o, "id", QString(), &j.id, error )
     || !readString( o, "name", QString(), &j.name, error )
     || !readString( o, "receipt", QString(), &j.receiptPath, error )
     || !readString( o, "output", QString(), &j.outputPath, error )
     || !readString( o, "format", QStringLiteral("cdng"), &j.exportFormat, error )
     || !readString( o, "cdngCodec", QString(), &j.cdngCodec, error )
     || !readString( r, "codec", QString(), &j.renderedCodec, error, "rendered." )
     || !readString( r, "container", QString(), &j.renderedContainer, error, "rendered." )
     || !readCount( r, "resizeWidth", 65535.0, &resizeWidth, error, "rendered." )
     || !readCount( r, "resizeHeight", 65535.0, &resizeHeight, error, "rendered." )
     || !readBool( r, "resizeHeightLocked", &j.renderedResizeHeightLocked, error, "rendered." )
     || !readString( r, "ffmpeg", QString(), &j.renderedFfmpeg, error, "rendered." )
     || !readCount( o, "cutIn", 4294967295.0, &j.cutIn, error )
     || !readCount( o, "cutOut", 4294967295.0, &j.cutOut, error )
     || !readString( o, "naming", QStringLiteral("{clip}"), &j.namingRule, error )
     || !readBool( o, "skipErrors", &j.skipErrors, error )
     || !readBool( o, "resume", &j.resume, error )
     || !readCount( o, "maxFrames", 4294967295.0, &j.maxFrames, error ) )
        return false;
    j.renderedResizeWidth = static_cast<int>( resizeWidth );
    j.renderedResizeHeight = static_cast<int>( resizeHeight );
    if( j.namingRule.trimmed().isEmpty() ) j.namingRule = QStringLiteral("{clip}");
    const QJsonValue clipsValue = o.value( QStringLiteral("clips") );
    if( !clipsValue.isUndefined() && !clipsValue.isArray() )
    {
        if( error ) *error = QStringLiteral("job field 'clips' must be an array");
        return false;
    }

    const QJsonArray clips = o.value( QStringLiteral("clips") ).toArray();
    for( const QJsonValue &v : clips )
    {
        BatchJobClip c;
        if( v.isString() )
        {
            c.path = v.toString();
        }
        else if( v.isObject() )
        {
            const QJsonObject co = v.toObject();
            if( !readString( co, "path", QString(), &c.path, error, "clips[]." )
             || !readString( co, "receipt", QString(), &c.receiptPath, error, "clips[]." )
             || !readString( co, "outputName", QString(), &c.outputName, error, "clips[]." ) )
                return false;
        }
        else
        {
            if( error ) *error = QStringLiteral("job clip %1 must be a path string or an object").arg( j.clips.size() + 1 );
            return false;
        }
        if( c.path.trimmed().isEmpty() )
        {
            if( error ) *error = QStringLiteral("job clip %1 has no path").arg( j.clips.size() + 1 );
            return false;
        }
        j.clips.append( c );
    }
    if( j.clips.isEmpty() )
    {
        if( error ) *error = QStringLiteral("job has no clips");
        return false;
    }
    if( j.outputPath.trimmed().isEmpty() )
    {
        if( error ) *error = QStringLiteral("job has no output directory");
        return false;
    }
    /* fable key3 B1: two clips whose names expand to the same output would write into one folder or file, the
     * second replacing the first (or, with resume, being reported already complete). Refuse the job before any
     * export, naming both clips. Compared as Windows names its folders (r2, adversary a423ff7f A2): without case, and
     * without trailing dots and spaces, so A001, a001 and "A001." are the same folder. */
    QHash<QString, int> seen;
    for( int i = 0; i < j.clips.size(); ++i )
    {
        QString nameError;
        const QString name = outputNameFor( j, i, &nameError );
        if( name.isEmpty() )
        {
            if( error ) *error = nameError;
            return false;
        }
        const QString key = windowsFolderKey( name );
        const auto it = seen.constFind( key );
        if( it != seen.constEnd() )
        {
            if( error ) *error = QStringLiteral("clips %1 (%2) and %3 (%4) both export to '%5'; give one an outputName or use {index} in naming")
                                     .arg( it.value() + 1 ).arg( j.clips.at( it.value() ).path )
                                     .arg( i + 1 ).arg( j.clips.at( i ).path ).arg( name );
            return false;
        }
        seen.insert( key, i );
    }
    j.loaded = true;
    *job = j;
    return true;
}

bool loadFile( const QString &path, BatchJob *job, QString *error )
{
    QFile f( path );
    if( !f.open( QIODevice::ReadOnly ) )
    {
        if( error ) *error = QStringLiteral("cannot read job file: %1").arg( path );
        return false;
    }
    return fromJson( f.readAll(), job, error );
}

QJsonObject toJsonObject( const BatchJob &job )
{
    QJsonObject o;
    o.insert( QStringLiteral("schema"), QLatin1String( kSchema ) );
    o.insert( QStringLiteral("id"), job.id );
    o.insert( QStringLiteral("name"), job.name );
    QJsonArray clips;
    for( const BatchJobClip &c : job.clips )
    {
        QJsonObject co;
        co.insert( QStringLiteral("path"), c.path );
        if( !c.receiptPath.isEmpty() ) co.insert( QStringLiteral("receipt"), c.receiptPath );
        if( !c.outputName.isEmpty() ) co.insert( QStringLiteral("outputName"), c.outputName );
        clips.append( co );
    }
    o.insert( QStringLiteral("clips"), clips );
    o.insert( QStringLiteral("receipt"), job.receiptPath );
    o.insert( QStringLiteral("output"), job.outputPath );
    o.insert( QStringLiteral("format"), job.exportFormat );
    if( !job.cdngCodec.isEmpty() ) o.insert( QStringLiteral("cdngCodec"), job.cdngCodec );
    QJsonObject r;
    if( !job.renderedCodec.isEmpty() ) r.insert( QStringLiteral("codec"), job.renderedCodec );
    if( !job.renderedContainer.isEmpty() ) r.insert( QStringLiteral("container"), job.renderedContainer );
    if( job.renderedResizeWidth > 0 ) r.insert( QStringLiteral("resizeWidth"), job.renderedResizeWidth );
    if( job.renderedResizeHeight > 0 ) r.insert( QStringLiteral("resizeHeight"), job.renderedResizeHeight );
    if( job.renderedResizeHeightLocked ) r.insert( QStringLiteral("resizeHeightLocked"), true );
    if( !job.renderedFfmpeg.isEmpty() ) r.insert( QStringLiteral("ffmpeg"), job.renderedFfmpeg );
    if( !r.isEmpty() ) o.insert( QStringLiteral("rendered"), r );
    o.insert( QStringLiteral("cutIn"), static_cast<double>( job.cutIn ) );
    o.insert( QStringLiteral("cutOut"), static_cast<double>( job.cutOut ) );
    o.insert( QStringLiteral("naming"), job.namingRule );
    o.insert( QStringLiteral("skipErrors"), job.skipErrors );
    o.insert( QStringLiteral("resume"), job.resume );
    o.insert( QStringLiteral("maxFrames"), static_cast<double>( job.maxFrames ) );
    return o;
}

QByteArray toJson( const BatchJob &job )
{
    return QJsonDocument( toJsonObject( job ) ).toJson( QJsonDocument::Indented );
}

QString expandNamingRule( const QString &rule, const QString &clipBaseName, int index1, const QString &jobName )
{
    /* sol r7b A2: one pass over the RULE only. A token's replacement text (a clip or job name that itself
     * reads "{index}") is copied as it is and never scanned again as a naming rule. */
    static const QRegularExpression token( QStringLiteral("\\{(?:(clip)|(job)|(index)(?::(\\d{1,2}))?)\\}") );
    QString out;
    out.reserve( rule.size() + clipBaseName.size() + jobName.size() );
    int pos = 0;
    QRegularExpressionMatchIterator it = token.globalMatch( rule );
    while( it.hasNext() )
    {
        const QRegularExpressionMatch m = it.next();
        out += rule.mid( pos, m.capturedStart() - pos );
        if( m.capturedLength( 1 ) > 0 ) out += clipBaseName;
        else if( m.capturedLength( 2 ) > 0 ) out += jobName;
        else if( m.capturedLength( 4 ) > 0 )
            out += QStringLiteral("%1").arg( index1, m.captured( 4 ).toInt(), 10, QLatin1Char('0') );
        else out += QString::number( index1 );
        pos = m.capturedEnd();
    }
    out += rule.mid( pos );
    return out;
}

QString outputNameFor( const BatchJob &job, int index, QString *error )
{
    if( index < 0 || index >= job.clips.size() )
    {
        if( error ) *error = QStringLiteral("clip index out of range");
        return QString();
    }
    const BatchJobClip &clip = job.clips.at( index );
    QString name = clip.outputName.trimmed();
    if( name.isEmpty() )
    {
        name = expandNamingRule( job.namingRule, QFileInfo( clip.path ).completeBaseName(), index + 1, job.name ).trimmed();
    }
    /* r2 (adversary a423ff7f A2): a name of only dots and spaces ("...", ". .") is the destination folder itself on
     * Windows, like "." and "..", so it leaves no folder of its own: refused with them. */
    if( name.isEmpty() || windowsFolderKey( name ).isEmpty()
     || name.contains( QLatin1Char('/') ) || name.contains( QLatin1Char('\\') ) || name.contains( QLatin1Char(':') ) )
    {
        if( error ) *error = QStringLiteral("output name '%1' for clip %2 is empty or leaves the destination folder").arg( name, QString::number( index + 1 ) ); /* adversary 4c5834af A1: one pass */
        return QString();
    }
    return name;
}

QStringList toBatchArguments( const BatchJob &job )
{
    QStringList a;
    /* INAPP-BATCH-SPLIT-A-ENGINE-1 r1 (adversary 8f704e5d A6): fromJson refuses a job without clips; one built
     * by hand has no runner arguments (never an access past the end of the clip list). */
    if( job.clips.isEmpty() ) return a;
    a << QStringLiteral("--input") << job.clips.first().path
      << QStringLiteral("--output") << job.outputPath
      << QStringLiteral("--export-format") << job.exportFormat;
    if( !job.receiptPath.isEmpty() ) a << QStringLiteral("--receipt") << job.receiptPath;
    if( !job.cdngCodec.isEmpty() ) a << QStringLiteral("--cdng-codec") << job.cdngCodec;
    if( !job.renderedCodec.isEmpty() ) a << QStringLiteral("--rendered-codec") << job.renderedCodec;
    if( !job.renderedContainer.isEmpty() ) a << QStringLiteral("--rendered-container") << job.renderedContainer;
    if( job.renderedResizeWidth > 0 ) a << QStringLiteral("--rendered-resize-width") << QString::number( job.renderedResizeWidth );
    if( job.renderedResizeHeight > 0 ) a << QStringLiteral("--rendered-resize-height") << QString::number( job.renderedResizeHeight );
    if( job.renderedResizeHeightLocked ) a << QStringLiteral("--rendered-resize-height-locked");
    if( !job.renderedFfmpeg.isEmpty() ) a << QStringLiteral("--rendered-ffmpeg") << job.renderedFfmpeg;
    if( job.skipErrors ) a << QStringLiteral("--skip-errors");
    if( job.resume ) a << QStringLiteral("--resume");
    if( job.maxFrames > 0 ) a << QStringLiteral("--max-frames") << QString::number( job.maxFrames );
    return a;
}

QString folderOutputClash(const QStringList &clipPaths)
{
    QHash<QString, QString> seen;
    for( const QString &path : clipPaths )
    {
        /* r2 (adversary a423ff7f A2): base names "A" and "A." (from "A..<ext>") are one output folder too */
        const QString key = windowsFolderKey( QFileInfo( path ).completeBaseName() );
        const auto it = seen.constFind( key );
        if( it != seen.constEnd() ) return QStringLiteral("%1 and %2").arg( it.value(), path );
        seen.insert( key, path );
    }
    return QString();
}

namespace {

struct PinnedGpuDllGuard
{
    QMutex mutex;
#ifdef Q_OS_WIN
    HANDLE handle = INVALID_HANDLE_VALUE;
    void resetLocked( HANDLE next = INVALID_HANDLE_VALUE )
    {
        if( handle != INVALID_HANDLE_VALUE ) CloseHandle( handle );
        handle = next;
    }
    ~PinnedGpuDllGuard() { resetLocked(); }
#else
    int fd = -1;
    void resetLocked( int next = -1 )
    {
        if( fd >= 0 ) ::close( fd );
        fd = next;
    }
    ~PinnedGpuDllGuard() { resetLocked(); }
#endif
};

PinnedGpuDllGuard &pinnedGpuDllGuard()
{
    static PinnedGpuDllGuard guard;
    return guard;
}

} // namespace

void releasePinnedGpuExportDllForTests()
{
    PinnedGpuDllGuard &guard = pinnedGpuDllGuard();
    QMutexLocker locker( &guard.mutex );
    guard.resetLocked();
}

bool verifyPinnedGpuExportDllBeforeRun( QString *reasonOut )
{
    const QString gpuSwitch = qEnvironmentVariable( "MLVAPP_GPU_EXPORT" ).trimmed();
    if( gpuSwitch.isEmpty() || gpuSwitch == QLatin1String("0")
     || gpuSwitch.compare( QLatin1String("false"), Qt::CaseInsensitive ) == 0 )
        return true;

    const QString expected = qEnvironmentVariable( "MLVAPP_GPU_EXPORT_EXPECTED_DLL_SHA256" ).trimmed().toLower();
    if( expected.isEmpty() )
        return true;

    auto disableGpu = [&]( const QString &reason ) {
        qunsetenv( "MLVAPP_GPU_EXPORT" );
        qunsetenv( "MLVAPP_GPU_EXPORT_TRUSTED" );
        if( reasonOut ) *reasonOut = reason;
        return false;
    };

    if( expected.size() != 64 )
        return disableGpu( QStringLiteral("expected CUDA backend SHA-256 is malformed") );
    for( const QChar c : expected )
    {
        const ushort u = c.unicode();
        if( !( ( u >= '0' && u <= '9' ) || ( u >= 'a' && u <= 'f' ) ) )
            return disableGpu( QStringLiteral("expected CUDA backend SHA-256 is malformed") );
    }

    /* Match llrawproc_gpu_recon_backend_dll_env(0): MLVAPP_GPU_EXPORT_DLL, then MLVAPP_GPU_RECON_DLL,
     * else igpu_recon_cuda.dll next to the executable. */
    const QString appDir = QCoreApplication::applicationDirPath();
    QString dllPath = qEnvironmentVariable( "MLVAPP_GPU_EXPORT_DLL" ).trimmed();
    if( dllPath.isEmpty() ) dllPath = qEnvironmentVariable( "MLVAPP_GPU_RECON_DLL" ).trimmed();
    if( dllPath.isEmpty() )
        dllPath = QDir( appDir ).filePath( QStringLiteral("igpu_recon_cuda.dll") );
    else if( QFileInfo( dllPath ).isRelative() )
        dllPath = QDir( appDir ).absoluteFilePath( dllPath );

    QCryptographicHash hash( QCryptographicHash::Sha256 );
    std::vector<char> buf( 64 * 1024 );

#ifdef Q_OS_WIN
    /* Open with FILE_SHARE_READ ONLY (no FILE_SHARE_WRITE, no FILE_SHARE_DELETE) and keep the handle open
     * for the worker's lifetime so nothing can modify, rename, or replace the DLL between hash verification
     * and LoadLibraryW! */
    const std::wstring wpath = QDir::toNativeSeparators( QDir::cleanPath( dllPath ) ).toStdWString();
    HANDLE h = CreateFileW( wpath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr );
    if( h == INVALID_HANDLE_VALUE )
        return disableGpu( QStringLiteral("pinned CUDA backend DLL could not be opened safely: %1").arg( dllPath ) );
    BY_HANDLE_FILE_INFORMATION info;
    if( !GetFileInformationByHandle( h, &info )
     || ( info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY ) != 0
     || ( info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT ) != 0 )
    {
        CloseHandle( h );
        return disableGpu( QStringLiteral("pinned CUDA backend DLL is a directory or reparse point: %1").arg( dllPath ) );
    }
    for( ;; )
    {
        DWORD got = 0;
        if( !ReadFile( h, buf.data(), static_cast<DWORD>( buf.size() ), &got, nullptr ) )
        {
            CloseHandle( h );
            return disableGpu( QStringLiteral("pinned CUDA backend DLL could not be read: %1").arg( dllPath ) );
        }
        if( got == 0 ) break;
        hash.addData( QByteArray::fromRawData( buf.data(), static_cast<int>( got ) ) );
    }
    const QString actual = QString::fromLatin1( hash.result().toHex() );
    if( actual != expected )
    {
        CloseHandle( h );
        return disableGpu( QStringLiteral("CUDA backend DLL SHA-256 mismatch at %1 (expected %2, got %3)")
                               .arg( dllPath, expected, actual ) );
    }
    /* Normalize MLVAPP_GPU_EXPORT_DLL to the pinned handle's exact canonical absolute UTF-8 Windows path
     * so llrawproc.c LoadLibraryExW loads the exact verified DLL we hold open. */
    QString pinnedPath = QDir::toNativeSeparators( QDir::cleanPath( QFileInfo( dllPath ).absoluteFilePath() ) );
    const DWORD needed = GetFinalPathNameByHandleW( h, nullptr, 0, FILE_NAME_NORMALIZED );
    if( needed > 0 && needed < 4096 )
    {
        std::vector<wchar_t> finalBuf( needed + 1, L'\0' );
        const DWORD written = GetFinalPathNameByHandleW( h, finalBuf.data(), needed, FILE_NAME_NORMALIZED );
        if( written > 0 && written < needed )
        {
            QString fp = QString::fromWCharArray( finalBuf.data(), static_cast<int>( written ) );
            if( fp.startsWith( QStringLiteral("\\\\?\\") ) && !fp.startsWith( QStringLiteral("\\\\?\\UNC\\") ) )
                fp = fp.mid( 4 );
            if( !fp.isEmpty() ) pinnedPath = fp;
        }
    }
    qputenv( "MLVAPP_GPU_EXPORT_DLL", pinnedPath.toUtf8() );
    qunsetenv( "MLVAPP_GPU_RECON_DLL" );
    {
        PinnedGpuDllGuard &guard = pinnedGpuDllGuard();
        QMutexLocker locker( &guard.mutex );
        guard.resetLocked( h );
    }
    return true;
#else
    const QByteArray encPath = QFile::encodeName( QDir::cleanPath( dllPath ) );
    int fd = ::open( encPath.constData(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK );
    if( fd < 0 )
        return disableGpu( QStringLiteral("pinned CUDA backend DLL could not be opened safely: %1").arg( dllPath ) );
    struct stat st;
    if( ::fstat( fd, &st ) != 0 || !S_ISREG( st.st_mode ) )
    {
        ::close( fd );
        return disableGpu( QStringLiteral("pinned CUDA backend DLL is not a regular file: %1").arg( dllPath ) );
    }
    for( ;; )
    {
        const ssize_t got = ::read( fd, buf.data(), buf.size() );
        if( got < 0 )
        {
            ::close( fd );
            return disableGpu( QStringLiteral("pinned CUDA backend DLL could not be read: %1").arg( dllPath ) );
        }
        if( got == 0 ) break;
        hash.addData( QByteArray::fromRawData( buf.data(), static_cast<int>( got ) ) );
    }
    struct stat pathSt;
    if( ::lstat( encPath.constData(), &pathSt ) != 0
     || !S_ISREG( pathSt.st_mode )
     || pathSt.st_dev != st.st_dev || pathSt.st_ino != st.st_ino )
    {
        ::close( fd );
        return disableGpu( QStringLiteral("pinned CUDA backend DLL changed during verification: %1").arg( dllPath ) );
    }
    const QString actual = QString::fromLatin1( hash.result().toHex() );
    if( actual != expected )
    {
        ::close( fd );
        return disableGpu( QStringLiteral("CUDA backend DLL SHA-256 mismatch at %1 (expected %2, got %3)")
                               .arg( dllPath, expected, actual ) );
    }
    {
        PinnedGpuDllGuard &guard = pinnedGpuDllGuard();
        QMutexLocker locker( &guard.mutex );
        guard.resetLocked( fd );
    }
    return true;
#endif
}

} // namespace batch_job
