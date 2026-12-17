#include "GpuExportProof.h"

#include "AtomicFileReplace.h"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonParseError>
#include <QProcess>
#include <QSet>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <vector>

#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <cerrno>
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace {

constexpr int kListCap = 20;
constexpr qint64 kCompareChunkBytes = 64 * 1024; /* 64 KiB: fast cancellation responsiveness */

bool isCancelled( const std::atomic<bool> *cancelFlag )
{
    return cancelFlag && cancelFlag->load( std::memory_order_acquire );
}

bool checkedAddInt64( qint64 a, qint64 b, qint64 *out )
{
    if( a < 0 || b < 0 ) return false;
    if( a > std::numeric_limits<qint64>::max() - b ) return false;
    *out = a + b;
    return true;
}

void appendError( QString *dst, const QString &msg )
{
    if( !dst || msg.isEmpty() ) return;
    if( dst->isEmpty() ) *dst = msg;
    else if( !dst->contains( msg ) ) *dst += QStringLiteral("; ") + msg;
}

#ifdef Q_OS_WIN
std::wstring extendedWinPath( const QString &path )
{
    std::wstring native = QDir::toNativeSeparators( QDir::cleanPath( QFileInfo( path ).absoluteFilePath() ) ).toStdWString();
    if( native.compare( 0, 4, L"\\\\?\\" ) != 0 )
        native = native.compare( 0, 2, L"\\\\" ) == 0 ? L"\\\\?\\UNC\\" + native.substr( 2 ) : L"\\\\?\\" + native;
    return native;
}

QString finalPathOfHandle( HANDLE h )
{
    const DWORD needed = GetFinalPathNameByHandleW( h, nullptr, 0, FILE_NAME_NORMALIZED );
    if( needed == 0 ) return QString();
    std::vector<wchar_t> buf( needed + 1, L'\0' );
    const DWORD written = GetFinalPathNameByHandleW( h, buf.data(), needed, FILE_NAME_NORMALIZED );
    if( written == 0 || written >= needed ) return QString();
    return QString::fromWCharArray( buf.data(), static_cast<int>( written ) );
}

struct ScopedWinHandle
{
    HANDLE h = INVALID_HANDLE_VALUE;
    explicit ScopedWinHandle( HANDLE handle ) : h( handle ) {}
    ~ScopedWinHandle() { if( h != INVALID_HANDLE_VALUE ) CloseHandle( h ); }
    ScopedWinHandle( const ScopedWinHandle & ) = delete;
    ScopedWinHandle &operator=( const ScopedWinHandle & ) = delete;
};

/* Anchor an export root directory for the entire duration of compareTrees (no FILE_SHARE_DELETE,
 * non-reparse directory verified on handle, canonical final path captured). */
HANDLE openAnchoredRootDir( const QString &dirPath, QString *finalPathOut )
{
    HANDLE h = CreateFileW( extendedWinPath( dirPath ).c_str(), FILE_READ_ATTRIBUTES,
                            FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                            FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr );
    if( h == INVALID_HANDLE_VALUE ) return INVALID_HANDLE_VALUE;
    BY_HANDLE_FILE_INFORMATION info;
    if( !GetFileInformationByHandle( h, &info )
     || ( info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY ) == 0
     || ( info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT ) != 0 )
    {
        CloseHandle( h );
        return INVALID_HANDLE_VALUE;
    }
    const QString fp = finalPathOfHandle( h );
    if( fp.isEmpty() )
    {
        CloseHandle( h );
        return INVALID_HANDLE_VALUE;
    }
    if( finalPathOut ) *finalPathOut = fp;
    return h;
}
#else
struct ScopedFd
{
    int fd = -1;
    explicit ScopedFd( int f ) : fd( f ) {}
    ~ScopedFd() { if( fd >= 0 ) ::close( fd ); }
    ScopedFd( const ScopedFd & ) = delete;
    ScopedFd &operator=( const ScopedFd & ) = delete;
};

/* Walk subdirectories relative to an opened root dirfd using O_NOFOLLOW at every component. */
bool collectTreeFilesPosix( int dirFd, const QString &relPrefix, QStringList *filesOut,
                            QString *error, const std::atomic<bool> *cancelFlag, bool *cancelledOut )
{
    if( isCancelled( cancelFlag ) )
    {
        if( cancelledOut ) *cancelledOut = true;
        if( error ) *error = QStringLiteral("verification cancelled");
        return false;
    }
    int dupFd = ::dup( dirFd );
    if( dupFd < 0 )
    {
        if( error ) *error = QStringLiteral("cannot duplicate directory descriptor");
        return false;
    }
    DIR *dir = ::fdopendir( dupFd );
    if( !dir )
    {
        ::close( dupFd );
        if( error ) *error = QStringLiteral("cannot enumerate directory descriptor");
        return false;
    }
    bool ok = true;
    for( ;; )
    {
        if( isCancelled( cancelFlag ) )
        {
            if( cancelledOut ) *cancelledOut = true;
            if( error ) *error = QStringLiteral("verification cancelled");
            ok = false;
            break;
        }
        errno = 0;
        struct dirent *ent = ::readdir( dir );
        if( !ent )
        {
            if( errno != 0 )
            {
                if( error ) *error = QStringLiteral("directory read error");
                ok = false;
            }
            break;
        }
        if( std::strcmp( ent->d_name, "." ) == 0 || std::strcmp( ent->d_name, ".." ) == 0 ) continue;
        const QByteArray rawName( ent->d_name );
        QString name;
        if( !gpu_export_proof::roundTripFilenameBytes( rawName, &name ) )
        {
            if( error )
                *error = QStringLiteral("refused non-round-trippable filename bytes in export tree under: %1")
                             .arg( relPrefix.isEmpty() ? QStringLiteral(".") : relPrefix );
            ok = false;
            break;
        }
        const QString rel = relPrefix.isEmpty() ? name : ( relPrefix + QLatin1Char('/') + name );
        struct stat st;
        if( ::fstatat( dirFd, ent->d_name, &st, AT_SYMLINK_NOFOLLOW ) != 0 )
        {
            if( error ) *error = QStringLiteral("cannot stat entry in export tree: %1").arg( rel );
            ok = false;
            break;
        }
        if( S_ISLNK( st.st_mode ) )
        {
            if( error ) *error = QStringLiteral("refused symlink in export tree: %1").arg( rel );
            ok = false;
            break;
        }
        if( S_ISDIR( st.st_mode ) )
        {
            ScopedFd subFd( ::openat( dirFd, ent->d_name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW ) );
            if( subFd.fd < 0 )
            {
                if( error ) *error = QStringLiteral("refused symlink or unreadable directory in export tree: %1").arg( rel );
                ok = false;
                break;
            }
            if( !collectTreeFilesPosix( subFd.fd, rel, filesOut, error, cancelFlag, cancelledOut ) )
            {
                ok = false;
                break;
            }
        }
        else if( S_ISREG( st.st_mode ) )
        {
            filesOut->append( rel );
        }
        else
        {
            if( error ) *error = QStringLiteral("refused non-regular entry in export tree: %1").arg( rel );
            ok = false;
            break;
        }
    }
    ::closedir( dir );
    return ok;
}

/* Open a relative path strictly beneath an anchored root dirfd, stepping component-by-component with O_NOFOLLOW. */
int openRelativeNoFollowPosix( int rootFd, const QString &relPath, qint64 *sizeOut )
{
    const QStringList parts = relPath.split( QLatin1Char('/') );
    if( parts.isEmpty() ) return -1;
    int curFd = rootFd;
    ScopedFd ownedDir( -1 );
    for( int i = 0; i + 1 < parts.size(); ++i )
    {
        const QByteArray comp = QFile::encodeName( parts.at( i ) );
        if( comp.isEmpty() || comp == "." || comp == ".." || QFile::decodeName( comp ) != parts.at( i ) ) return -1;
        int nextFd = ::openat( curFd, comp.constData(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW );
        if( nextFd < 0 ) return -1;
        if( ownedDir.fd >= 0 ) ::close( ownedDir.fd );
        ownedDir.fd = nextFd;
        curFd = nextFd;
    }
    const QByteArray leaf = QFile::encodeName( parts.last() );
    if( leaf.isEmpty() || leaf == "." || leaf == ".." || QFile::decodeName( leaf ) != parts.last() ) return -1;
    int fd = ::openat( curFd, leaf.constData(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK );
    if( fd < 0 ) return -1;
    struct stat st;
    if( ::fstat( fd, &st ) != 0 || !S_ISREG( st.st_mode ) )
    {
        ::close( fd );
        return -1;
    }
    *sizeOut = static_cast<qint64>( st.st_size );
    return fd;
}
#endif

bool readExactInt64( const QJsonObject &o, const QString &key, qint64 *out )
{
    return gpu_export_proof::exactJsonInteger( o.value( key ), out );
}

bool readExactInt( const QJsonObject &o, const QString &key, int *out )
{
    qint64 v = 0;
    if( !readExactInt64( o, key, &v ) ) return false;
    if( v < -2147483647LL - 1LL || v > 2147483647LL ) return false;
    *out = static_cast<int>( v );
    return true;
}

bool readBoolStrict( const QJsonObject &o, const QString &key, bool *out )
{
    const QJsonValue v = o.value( key );
    if( !v.isBool() ) return false;
    *out = v.toBool();
    return true;
}

bool readStringArrayStrict( const QJsonObject &o, const QString &key, QStringList *out )
{
    const QJsonValue v = o.value( key );
    if( !v.isArray() ) return false;
    QStringList list;
    const QJsonArray arr = v.toArray();
    for( const QJsonValue &item : arr )
    {
        if( !item.isString() ) return false;
        list << item.toString();
    }
    *out = list;
    return true;
}

bool diagnosticConsistent( qint64 count, const QStringList &list )
{
    if( count < 0 ) return false;
    if( list.size() > kListCap ) return false;
    if( count == 0 ) return list.isEmpty();
    const qint64 expected = count < kListCap ? count : kListCap;
    return static_cast<qint64>( list.size() ) == expected;
}

bool isValidSingleGpuUuid( const QString &uuid )
{
    const QString t = uuid.trimmed();
    if( t.isEmpty() ) return false;
    if( !t.startsWith( QLatin1String("GPU-"), Qt::CaseInsensitive )
     && !t.startsWith( QLatin1String("MIG-"), Qt::CaseInsensitive ) )
        return false;
    for( const QChar c : t )
    {
        const ushort u = c.unicode();
        const bool ok = ( u >= '0' && u <= '9' ) || ( u >= 'a' && u <= 'z' )
                     || ( u >= 'A' && u <= 'Z' ) || u == '-' || u == '_';
        if( !ok ) return false;
    }
    return true;
}

QJsonObject identityToJson( const GpuExportIdentity &id )
{
    QJsonObject o;
    o.insert( QStringLiteral("appSha256"), id.appSha256 );
    o.insert( QStringLiteral("reconDllPath"), id.reconDllPath );
    o.insert( QStringLiteral("reconDllSha256"), id.reconDllSha256 );
    o.insert( QStringLiteral("gpuUuid"), id.gpuUuid );
    o.insert( QStringLiteral("gpuName"), id.gpuName );
    o.insert( QStringLiteral("driverVersion"), id.driverVersion );
    o.insert( QStringLiteral("cudaVisibleDevices"), id.cudaVisibleDevices );
    o.insert( QStringLiteral("cudaDeviceOrder"), id.cudaDeviceOrder );
    return o;
}

bool identityFromJson( const QJsonObject &o, GpuExportIdentity *out )
{
    const QJsonValue app = o.value( QStringLiteral("appSha256") );
    const QJsonValue dll = o.value( QStringLiteral("reconDllSha256") );
    const QJsonValue uuid = o.value( QStringLiteral("gpuUuid") );
    const QJsonValue gpu = o.value( QStringLiteral("gpuName") );
    const QJsonValue drv = o.value( QStringLiteral("driverVersion") );
    const QJsonValue cvd = o.value( QStringLiteral("cudaVisibleDevices") );
    const QJsonValue order = o.value( QStringLiteral("cudaDeviceOrder") );
    if( !app.isString() || !dll.isString() || !uuid.isString() || !gpu.isString()
     || !drv.isString() || !cvd.isString() || !order.isString() )
        return false;
    GpuExportIdentity id;
    id.appSha256 = app.toString();
    id.reconDllPath = o.value( QStringLiteral("reconDllPath") ).toString();
    id.reconDllSha256 = dll.toString();
    id.gpuUuid = uuid.toString();
    id.gpuName = gpu.toString();
    id.driverVersion = drv.toString();
    id.cudaVisibleDevices = cvd.toString();
    id.cudaDeviceOrder = order.toString();
    *out = id;
    return true;
}

#ifdef Q_OS_WIN
/* Recursively collect all regular files under root on Windows, explicitly refusing any symlink, NTFS junction
 * or reparse point at the root or anywhere beneath it, and checking cancelFlag on every entry. */
bool collectTreeFilesWin( const QString &dirPath, const QString &relPrefix, QStringList *filesOut,
                          QString *error, const std::atomic<bool> *cancelFlag, bool *cancelledOut )
{
    if( isCancelled( cancelFlag ) )
    {
        if( cancelledOut ) *cancelledOut = true;
        if( error ) *error = QStringLiteral("verification cancelled");
        return false;
    }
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
        if( isCancelled( cancelFlag ) )
        {
            if( cancelledOut ) *cancelledOut = true;
            if( error ) *error = QStringLiteral("verification cancelled");
            return false;
        }
        const QString entryPath = entry.filePath();
        const QString rel = relPrefix.isEmpty() ? entry.fileName() : ( relPrefix + QLatin1Char('/') + entry.fileName() );
        if( gpu_export_proof::isLinkOrReparsePoint( entryPath ) )
        {
            if( error ) *error = QStringLiteral("refused symlink or reparse point in export tree: %1").arg( rel );
            return false;
        }
        if( entry.isDir() )
        {
            if( !collectTreeFilesWin( entryPath, rel, filesOut, error, cancelFlag, cancelledOut ) ) return false;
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

bool sameBytesWin( const QString &a, HANDLE rootHandleA, const QString &expectedRootFinalA,
                   const QString &b, HANDLE rootHandleB, const QString &expectedRootFinalB,
                   bool *same, QString *error, const std::atomic<bool> *cancelFlag, bool *cancelledOut )
{
    if( isCancelled( cancelFlag ) )
    {
        if( cancelledOut ) *cancelledOut = true;
        if( error ) *error = QStringLiteral("verification cancelled");
        return false;
    }
    if( gpu_export_proof::hasLinkedAncestorOrSelf( a ) || gpu_export_proof::hasLinkedAncestorOrSelf( b ) )
    {
        if( error ) *error = QStringLiteral("refused symlink or reparse point while opening export file");
        return false;
    }
    if( finalPathOfHandle( rootHandleA ).compare( expectedRootFinalA, Qt::CaseInsensitive ) != 0
     || finalPathOfHandle( rootHandleB ).compare( expectedRootFinalB, Qt::CaseInsensitive ) != 0 )
    {
        if( error ) *error = QStringLiteral("verification root directory moved or changed during comparison");
        return false;
    }
    auto openVerified = [&]( const QString &path, const QString &rootFinal, qint64 *sizeOut ) -> HANDLE {
        HANDLE h = CreateFileW( extendedWinPath( path ).c_str(), GENERIC_READ, FILE_SHARE_READ,
                                nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN, nullptr );
        if( h == INVALID_HANDLE_VALUE ) return INVALID_HANDLE_VALUE;
        BY_HANDLE_FILE_INFORMATION info;
        if( !GetFileInformationByHandle( h, &info )
         || ( info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT ) != 0
         || ( info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY ) != 0 )
        {
            CloseHandle( h );
            if( error ) *error = QStringLiteral("refused symlink or reparse point on opened file handle");
            return INVALID_HANDLE_VALUE;
        }
        const QString openedFinal = finalPathOfHandle( h );
        const QString prefix = rootFinal.endsWith( QLatin1Char('\\') ) ? rootFinal : ( rootFinal + QLatin1Char('\\') );
        if( openedFinal.isEmpty() || rootFinal.isEmpty()
         || !openedFinal.startsWith( prefix, Qt::CaseInsensitive ) )
        {
            CloseHandle( h );
            if( error ) *error = QStringLiteral("opened export file resolved outside expected verification root");
            return INVALID_HANDLE_VALUE;
        }
        LARGE_INTEGER sz;
        if( !GetFileSizeEx( h, &sz ) )
        {
            CloseHandle( h );
            return INVALID_HANDLE_VALUE;
        }
        *sizeOut = static_cast<qint64>( sz.QuadPart );
        return h;
    };

    qint64 sizeA = 0, sizeB = 0;
    ScopedWinHandle ha( openVerified( a, expectedRootFinalA, &sizeA ) );
    if( ha.h == INVALID_HANDLE_VALUE )
    {
        if( error && error->isEmpty() ) *error = QStringLiteral("cannot open CPU export file for byte comparison");
        return false;
    }
    ScopedWinHandle hb( openVerified( b, expectedRootFinalB, &sizeB ) );
    if( hb.h == INVALID_HANDLE_VALUE )
    {
        if( error && error->isEmpty() ) *error = QStringLiteral("cannot open GPU export file for byte comparison");
        return false;
    }
    if( sizeA != sizeB )
    {
        *same = false;
        return true;
    }
    std::vector<char> bufA( static_cast<size_t>( kCompareChunkBytes ) );
    std::vector<char> bufB( static_cast<size_t>( kCompareChunkBytes ) );
    qint64 remaining = sizeA;
    while( remaining > 0 )
    {
        if( isCancelled( cancelFlag ) )
        {
            if( cancelledOut ) *cancelledOut = true;
            if( error ) *error = QStringLiteral("verification cancelled");
            return false;
        }
        const DWORD want = static_cast<DWORD>( remaining < kCompareChunkBytes ? remaining : kCompareChunkBytes );
        DWORD gotA = 0, gotB = 0;
        if( !ReadFile( ha.h, bufA.data(), want, &gotA, nullptr )
         || !ReadFile( hb.h, bufB.data(), want, &gotB, nullptr )
         || gotA != want || gotB != want )
        {
            if( error ) *error = QStringLiteral("read error while comparing export files");
            return false;
        }
        if( std::memcmp( bufA.data(), bufB.data(), want ) != 0 )
        {
            *same = false;
            return true;
        }
        remaining -= want;
    }
    *same = true;
    return true;
}
#else
bool sameBytesPosix( int cpuRootFd, int gpuRootFd, const QString &rel,
                     bool *same, QString *error, const std::atomic<bool> *cancelFlag, bool *cancelledOut )
{
    if( isCancelled( cancelFlag ) )
    {
        if( cancelledOut ) *cancelledOut = true;
        if( error ) *error = QStringLiteral("verification cancelled");
        return false;
    }
    qint64 sizeA = 0, sizeB = 0;
    ScopedFd fa( openRelativeNoFollowPosix( cpuRootFd, rel, &sizeA ) );
    ScopedFd fb( openRelativeNoFollowPosix( gpuRootFd, rel, &sizeB ) );
    if( fa.fd < 0 || fb.fd < 0 )
    {
        if( error ) *error = QStringLiteral("cannot open export file safely beneath anchored root: %1").arg( rel );
        return false;
    }
    if( sizeA != sizeB )
    {
        *same = false;
        return true;
    }
    std::vector<char> bufA( static_cast<size_t>( kCompareChunkBytes ) );
    std::vector<char> bufB( static_cast<size_t>( kCompareChunkBytes ) );
    qint64 remaining = sizeA;
    while( remaining > 0 )
    {
        if( isCancelled( cancelFlag ) )
        {
            if( cancelledOut ) *cancelledOut = true;
            if( error ) *error = QStringLiteral("verification cancelled");
            return false;
        }
        const size_t want = static_cast<size_t>( remaining < kCompareChunkBytes ? remaining : kCompareChunkBytes );
        const ssize_t gotA = ::read( fa.fd, bufA.data(), want );
        const ssize_t gotB = ::read( fb.fd, bufB.data(), want );
        if( gotA <= 0 || gotB <= 0 || gotA != gotB )
        {
            if( error ) *error = QStringLiteral("read error while comparing export files");
            return false;
        }
        if( std::memcmp( bufA.data(), bufB.data(), static_cast<size_t>( gotA ) ) != 0 )
        {
            *same = false;
            return true;
        }
        remaining -= gotA;
    }
    *same = true;
    return true;
}
#endif

GpuExportProofClip *findOrAppendClip( QList<GpuExportProofClip> *clips, const QString &clipName )
{
    for( int i = 0; i < clips->size(); ++i )
        if( clips->at( i ).clip == clipName ) return &( *clips )[i];
    GpuExportProofClip c;
    c.clip = clipName;
    clips->append( c );
    return &clips->last();
}

} // namespace

bool GpuExportIdentity::complete() const
{
    return gpu_export_proof::isValidSha256Hex( appSha256 )
        && gpu_export_proof::isValidSha256Hex( reconDllSha256 )
        && isValidSingleGpuUuid( gpuUuid )
        && !gpuName.trimmed().isEmpty()
        && !driverVersion.trimmed().isEmpty();
}

bool GpuExportIdentity::backendUsable( QString *why ) const
{
    auto fail = [why]( const QString &reason ) {
        if( why ) *why = reason;
        return false;
    };
    if( reconDllPath.trimmed().isEmpty() || !QFileInfo( reconDllPath ).isFile() )
        return fail( QStringLiteral("CUDA backend igpu_recon_cuda.dll not found (%1)")
                         .arg( QDir::toNativeSeparators( reconDllPath ) ) );
    if( !gpu_export_proof::isValidSha256Hex( reconDllSha256 ) )
        return fail( QStringLiteral("CUDA backend %1 could not be read").arg( QDir::toNativeSeparators( reconDllPath ) ) );
#ifdef Q_OS_WIN
    /* adversary 14b07074 A6: a file LoadLibraryExW cannot load is no backend; the child would then reconstruct every
     * frame on the CPU with the trusted switches set. "MZ" at 0, e_lfanew at 0x3C, "PE\0\0" at e_lfanew. */
    {
        QFile dll( reconDllPath );
        bool pe = false;
        if( dll.open( QIODevice::ReadOnly ) )
        {
            const QByteArray dos = dll.read( 0x40 );
            if( dos.size() == 0x40 && dos.startsWith( "MZ" ) )
            {
                const quint32 lfanew = static_cast<quint8>( dos.at( 0x3C ) )
                                     | ( static_cast<quint32>( static_cast<quint8>( dos.at( 0x3D ) ) ) << 8 )
                                     | ( static_cast<quint32>( static_cast<quint8>( dos.at( 0x3E ) ) ) << 16 )
                                     | ( static_cast<quint32>( static_cast<quint8>( dos.at( 0x3F ) ) ) << 24 );
                if( lfanew >= 0x40 && static_cast<qint64>( lfanew ) + 24 <= dll.size() && dll.seek( lfanew ) )
                {
                    const QByteArray nt = dll.read( 6 );
                    pe = nt.size() == 6 && nt.startsWith( QByteArray( "PE\0\0", 4 ) );
#if defined( Q_PROCESSOR_X86_64 )
                    /* adversary ad126a4c A5: built for this process (IMAGE_FILE_MACHINE_AMD64) */
                    pe = pe && static_cast<quint8>( nt.at( 4 ) ) == 0x64 && static_cast<quint8>( nt.at( 5 ) ) == 0x86;
#endif
                }
            }
        }
        dll.close();
        if( pe )
        {
            /* adversary ad126a4c A5: right signatures are not enough; Windows must map it as an image. Mapped as an image
             * resource: no code runs and no dependency loads. */
            const HMODULE mapped = LoadLibraryExW( reinterpret_cast<LPCWSTR>( QDir::toNativeSeparators( reconDllPath ).utf16() ),
                                                   nullptr, LOAD_LIBRARY_AS_IMAGE_RESOURCE );
            pe = mapped != nullptr;
            if( mapped ) FreeLibrary( mapped );
        }
        if( !pe )
            return fail( QStringLiteral("CUDA backend %1 is not a Windows DLL (no PE image header)")
                             .arg( QDir::toNativeSeparators( reconDllPath ) ) );
    }
#endif
    if( singlePinnedGpuUuid().isEmpty() )
    {
        /* The probe's own reason (selectGpuIdentityFromDevices / queryNvidiaSmiIdentity) when it gave one. */
        if( !gpuError.trimmed().isEmpty() ) return fail( gpuError.trimmed() );
        if( gpuUuid.trimmed().isEmpty() && gpuName.trimmed().isEmpty() )
            return fail( QStringLiteral("no NVIDIA GPU found") );
        return fail( QStringLiteral("no single NVIDIA GPU to pin (several GPUs and no CUDA_DEVICE_ORDER=PCI_BUS_ID / "
                                    "CUDA_VISIBLE_DEVICES=<GPU-UUID>, or an invalid GPU UUID)") );
    }
    if( gpuName.trimmed().isEmpty() )
        return fail( QStringLiteral("no NVIDIA GPU name reported by nvidia-smi") );
    if( driverVersion.trimmed().isEmpty() )
        return fail( QStringLiteral("no NVIDIA driver version reported by nvidia-smi") );
    if( why ) why->clear();
    return true;
}

QString GpuExportIdentity::singlePinnedGpuUuid() const
{
    const QString t = gpuUuid.trimmed();
    if( t.contains( QLatin1Char(',') ) ) return QString();
    return isValidSingleGpuUuid( t ) ? t : QString();
}

bool GpuExportIdentity::operator==( const GpuExportIdentity &other ) const
{
    /* The DLL's path is informational: its bytes, app hash, GPU UUID(s)/name, driver, and CUDA device env count. */
    return appSha256 == other.appSha256
        && reconDllSha256 == other.reconDllSha256
        && gpuUuid == other.gpuUuid
        && gpuName == other.gpuName
        && driverVersion == other.driverVersion
        && cudaVisibleDevices == other.cudaVisibleDevices
        && cudaDeviceOrder == other.cudaDeviceOrder;
}

qint64 GpuExportProof::framesTotal() const
{
    qint64 n = 0;
    for( const GpuExportProofClip &c : clips )
    {
        if( c.frames <= 0 ) continue;
        if( !checkedAddInt64( n, c.frames, &n ) ) return std::numeric_limits<qint64>::max();
    }
    return n;
}

qint64 GpuExportProof::gpuFramesTotal() const
{
    qint64 n = 0;
    for( const GpuExportProofClip &c : clips )
    {
        if( c.gpuFrames <= 0 ) continue;
        if( !checkedAddInt64( n, c.gpuFrames, &n ) ) return std::numeric_limits<qint64>::max();
    }
    return n;
}

qint64 GpuExportProof::missingTotal() const
{
    qint64 total = 0;
    if( !checkedAddInt64( missingInGpuCount, extraInGpuCount, &total ) )
        return std::numeric_limits<qint64>::max();
    return total;
}

bool GpuExportProof::passed( QString *why ) const
{
    auto fail = [why]( const QString &reason ) {
        if( why ) *why = reason;
        return false;
    };
    if( !comparisonError.isEmpty() ) return fail( comparisonError );
    if( partial ) return fail( partialReason ); /* adversary ad126a4c A10: an incomplete comparison never passes */
    if( cpuExitCode != 0 ) return fail( QStringLiteral("the CPU reference export failed (exit %1)").arg( cpuExitCode ) );
    if( gpuExitCode != 0 ) return fail( QStringLiteral("the GPU export failed (exit %1)").arg( gpuExitCode ) );
    if( filesCompared <= 0 ) return fail( QStringLiteral("no files were compared") );
    if( dngFilesCompared <= 0 ) return fail( QStringLiteral("no CinemaDNG (.dng) files were compared") );
    if( filesCompared < dngFilesCompared ) return fail( QStringLiteral("proof file has inconsistent file counts") );

    if( !diagnosticConsistent( mismatchedCount, mismatched )
     || !diagnosticConsistent( missingInGpuCount, missingInGpu )
     || !diagnosticConsistent( extraInGpuCount, extraInGpu ) )
        return fail( QStringLiteral("proof file has inconsistent diagnostic arrays and counters") );

    if( mismatchedCount != 0 || !mismatched.isEmpty() )
        return fail( QStringLiteral("%1 file(s) differ from the CPU export, first %2").arg( mismatchedCount ).arg( mismatched.value( 0 ) ) );
    if( missingInGpuCount != 0 || !missingInGpu.isEmpty() )
        return fail( QStringLiteral("%1 file(s) missing from the GPU export, first %2").arg( missingInGpuCount ).arg( missingInGpu.value( 0 ) ) );
    if( extraInGpuCount != 0 || !extraInGpu.isEmpty() )
        return fail( QStringLiteral("%1 extra file(s) exist only in the GPU export, first %2").arg( extraInGpuCount ).arg( extraInGpu.value( 0 ) ) );

    if( expectedClips.isEmpty() )
        return fail( QStringLiteral("proof file has no expected clip list") );
    QSet<QString> expectedSet;
    for( const QString &ec : expectedClips )
    {
        if( ec.trimmed().isEmpty() )
            return fail( QStringLiteral("proof expected clip list contains an empty clip name") );
        if( expectedSet.contains( ec ) )
            return fail( QStringLiteral("proof expected clip list contains duplicate clip '%1'").arg( ec ) );
        expectedSet.insert( ec );
    }

    if( clips.isEmpty() )
        return fail( QStringLiteral("the GPU produced no frames (not a Dual ISO clip, a setting outside the GPU's scope, or no CUDA backend)") );
    if( clips.size() != expectedClips.size() )
        return fail( QStringLiteral("proof clip count (%1) does not match expected clip count (%2)")
                         .arg( clips.size() ).arg( expectedClips.size() ) );

    QSet<QString> seenClips;
    qint64 sumCpuFrames = 0;
    qint64 sumFrames = 0;
    qint64 sumGpuFrames = 0;
    qint64 sumClipDngs = 0;
    for( const GpuExportProofClip &c : clips )
    {
        if( c.clip.trimmed().isEmpty() )
            return fail( QStringLiteral("proof clip entry has an empty clip name") );
        if( seenClips.contains( c.clip ) )
            return fail( QStringLiteral("proof contains duplicate receipt for clip '%1'").arg( c.clip ) );
        if( !expectedSet.contains( c.clip ) )
            return fail( QStringLiteral("proof contains unexpected clip '%1'").arg( c.clip ) );
        seenClips.insert( c.clip );

        if( !c.hasCpuDone )
            return fail( QStringLiteral("missing CPU done receipt for clip '%1'").arg( c.clip ) );
        if( !c.hasGpuDone )
            return fail( QStringLiteral("missing GPU done receipt for clip '%1'").arg( c.clip ) );
        if( !c.hasGpuTelemetry )
            return fail( QStringLiteral("missing GPU telemetry receipt for clip '%1'").arg( c.clip ) );

        if( c.cpuFrames <= 0 )
            return fail( QStringLiteral("CPU reference exported no frames for clip '%1'").arg( c.clip ) );
        if( c.frames <= 0 || c.gpuTelemetryFrames <= 0 )
            return fail( QStringLiteral("GPU run exported no frames for clip '%1'").arg( c.clip ) );
        if( c.cpuFrames != c.frames )
            return fail( QStringLiteral("clip '%1' exported %2 CPU frames vs %3 GPU frames")
                             .arg( c.clip ).arg( c.cpuFrames ).arg( c.frames ) );
        if( c.frames != c.gpuTelemetryFrames )
            return fail( QStringLiteral("clip '%1' GPU done frames (%2) differ from GPU telemetry frames (%3)")
                             .arg( c.clip ).arg( c.frames ).arg( c.gpuTelemetryFrames ) );
        if( c.gpuFrames <= 0 )
            return fail( QStringLiteral("the GPU produced no frames for clip '%1' (not a Dual ISO clip, a setting outside the GPU's scope, or no CUDA backend)").arg( c.clip ) );
        if( c.gpuFrames > c.frames )
            return fail( QStringLiteral("proof clip '%1' reports more GPU frames (%2) than exported frames (%3)")
                             .arg( c.clip ).arg( c.gpuFrames ).arg( c.frames ) );
        if( c.dngFiles != c.frames )
            return fail( QStringLiteral("clip '%1' compared %2 CinemaDNG file(s), expected %3")
                             .arg( c.clip ).arg( c.dngFiles ).arg( c.frames ) );

        if( !checkedAddInt64( sumCpuFrames, c.cpuFrames, &sumCpuFrames )
         || !checkedAddInt64( sumFrames, c.frames, &sumFrames )
         || !checkedAddInt64( sumGpuFrames, c.gpuFrames, &sumGpuFrames )
         || !checkedAddInt64( sumClipDngs, c.dngFiles, &sumClipDngs ) )
            return fail( QStringLiteral("proof frame counts overflow") );
    }
    if( seenClips != expectedSet )
        return fail( QStringLiteral("proof clip set does not match expected clips") );
    if( sumGpuFrames <= 0 )
        return fail( QStringLiteral("the GPU produced no frames (not a Dual ISO clip, a setting outside the GPU's scope, or no CUDA backend)") );
    if( dngFilesCompared != sumFrames || sumClipDngs != dngFilesCompared )
        return fail( QStringLiteral("compared %1 CinemaDNG file(s), expected exactly %2 exported frames")
                         .arg( dngFilesCompared ).arg( sumFrames ) );
    if( why ) why->clear();
    return true;
}

namespace {

/* "M16-1327/M16-1327_000086.dng" -> clip "M16-1327", frame 86; false when no frame number can be parsed. */
bool parseFrameFromRelativeDng( const QString &rel, QString *clipOut, qint64 *frameOut )
{
    const int slash = rel.indexOf( QLatin1Char('/') );
    if( clipOut ) *clipOut = slash > 0 ? rel.left( slash ) : QString();
    if( !rel.endsWith( QLatin1String(".dng"), Qt::CaseInsensitive ) ) return false;
    const QString base = QFileInfo( rel ).completeBaseName();
    int end = base.size();
    int start = end;
    while( start > 0 && base.at( start - 1 ).isDigit() ) --start;
    if( start == end || end - start > 12 ) return false;
    bool ok = false;
    const qint64 frame = base.mid( start, end - start ).toLongLong( &ok );
    if( !ok ) return false;
    if( frameOut ) *frameOut = frame;
    return true;
}

QString appVersionText()
{
    const QString v = QCoreApplication::applicationVersion();
    if( !v.isEmpty() ) return v;
#if defined( VERSION_MAJOR ) && defined( VERSION_MINOR )
    return QStringLiteral("%1.%2").arg( VERSION_MAJOR ).arg( VERSION_MINOR );
#else
    return QStringLiteral("unknown");
#endif
}

QString orUnknown( const QString &s )
{
    return s.trimmed().isEmpty() ? QStringLiteral("unknown") : s;
}

} // namespace

QString GpuExportProof::defectReport() const
{
    /* Group every listed path by its clip folder, keeping the clip order of the job (then any other folder). */
    struct ClipLines
    {
        QList<qint64> frames;
        QStringList differing;
        QStringList unparsed;
        QStringList missing;
        QStringList extra;
    };
    QStringList order;
    QHash<QString, ClipLines> byClip;
    auto clipOf = [&]( const QString &rel ) {
        const int slash = rel.indexOf( QLatin1Char('/') );
        const QString clip = slash > 0 ? rel.left( slash ) : QStringLiteral("(job folder)");
        if( !order.contains( clip ) ) order << clip;
        return clip;
    };
    for( const QString &c : expectedClips )
        if( !order.contains( c ) ) order << c;
    for( const QString &rel : mismatched )
    {
        ClipLines &l = byClip[clipOf( rel )];
        l.differing << rel;
        qint64 frame = 0;
        if( parseFrameFromRelativeDng( rel, nullptr, &frame ) ) l.frames << frame;
        else l.unparsed << rel;
    }
    for( const QString &rel : missingInGpu ) byClip[clipOf( rel )].missing << rel;
    for( const QString &rel : extraInGpu ) byClip[clipOf( rel )].extra << rel;

    QStringList out;
    out << QStringLiteral("MLV App GPU/CPU CinemaDNG export compare");
    out << QStringLiteral("Job: %1").arg( orUnknown( jobName ) );
    out << QStringLiteral("Created: %1").arg( orUnknown( createdUtc ) );
    out << QStringLiteral("Files compared: %1 (%2 CinemaDNG), GPU frames: %3")
               .arg( filesCompared ).arg( dngFilesCompared ).arg( gpuFramesTotal() );
    out << QStringLiteral("Differing files: %1").arg( mismatchedCount );
    out << QStringLiteral("Missing in GPU export: %1").arg( missingInGpuCount );
    out << QStringLiteral("Only in GPU export: %1").arg( extraInGpuCount );
    if( partial ) out << QStringLiteral("PARTIAL: %1").arg( partialReason ); /* adversary 14b07074 A3 */
    if( !comparisonError.isEmpty() ) out << QStringLiteral("Note: %1").arg( comparisonError );
    for( const QString &clip : order )
    {
        if( !byClip.contains( clip ) ) continue;
        ClipLines l = byClip.value( clip );
        std::sort( l.frames.begin(), l.frames.end() );
        out << QString();
        out << QStringLiteral("Clip %1").arg( clip );
        if( !l.frames.isEmpty() )
        {
            QStringList nums;
            for( qint64 f : l.frames ) nums << QString::number( f );
            out << QStringLiteral("  frames: %1").arg( nums.join( QStringLiteral(", ") ) );
        }
        for( const QString &rel : l.differing ) out << QStringLiteral("  differs: %1").arg( rel );
        for( const QString &rel : l.missing ) out << QStringLiteral("  missing in GPU export: %1").arg( rel );
        for( const QString &rel : l.extra ) out << QStringLiteral("  only in GPU export: %1").arg( rel );
    }
    const qint64 unlisted = ( mismatchedCount - mismatched.size() ) + ( missingInGpuCount - missingInGpu.size() )
                          + ( extraInGpuCount - extraInGpu.size() );
    if( unlisted > 0 ) out << QString() << QStringLiteral("(%1 more not listed)").arg( unlisted );
    out << QString();
    out << QStringLiteral("GPU: %1 (%2)").arg( orUnknown( identity.gpuName ), orUnknown( identity.gpuUuid ) );
    out << QStringLiteral("Driver: %1").arg( orUnknown( identity.driverVersion ) );
    out << QStringLiteral("App version: %1").arg( appVersionText() );
    out << QStringLiteral("App SHA-256: %1").arg( orUnknown( identity.appSha256 ) );
    out << QStringLiteral("CUDA backend: %1").arg( orUnknown( identity.reconDllPath ) );
    out << QStringLiteral("CUDA backend SHA-256: %1").arg( orUnknown( identity.reconDllSha256 ) );
    if( !identity.cudaVisibleDevices.isEmpty() )
        out << QStringLiteral("CUDA_VISIBLE_DEVICES: %1").arg( identity.cudaVisibleDevices );
    if( !identity.cudaDeviceOrder.isEmpty() )
        out << QStringLiteral("CUDA_DEVICE_ORDER: %1").arg( identity.cudaDeviceOrder );
    return out.join( QLatin1Char('\n') ) + QLatin1Char('\n');
}

QString GpuExportProof::deltaSummary() const
{
    QStringList order;
    QHash<QString, QList<qint64>> frames;
    for( const QStringList *list : { &mismatched, &missingInGpu, &extraInGpu } )
    {
        for( const QString &rel : *list )
        {
            QString clip;
            qint64 frame = 0;
            const bool hasFrame = parseFrameFromRelativeDng( rel, &clip, &frame );
            if( clip.isEmpty() ) clip = QStringLiteral("(job folder)");
            if( !order.contains( clip ) ) order << clip;
            QList<qint64> &f = frames[clip];
            if( hasFrame && !f.contains( frame ) ) f << frame;
        }
    }
    QStringList parts;
    for( const QString &clip : order )
    {
        QList<qint64> f = frames.value( clip );
        std::sort( f.begin(), f.end() );
        QStringList nums;
        for( qint64 n : f ) nums << QString::number( n );
        parts << ( nums.isEmpty() ? QStringLiteral("clip %1").arg( clip )
                                  : QStringLiteral("clip %1, frames %2").arg( clip, nums.join( QStringLiteral(", ") ) ) );
    }
    return parts.join( QStringLiteral("; ") );
}

QJsonObject GpuExportProof::toJson() const
{
    QJsonObject o;
    o.insert( QStringLiteral("schema"), QLatin1String( kSchema ) );
    o.insert( QStringLiteral("identity"), identityToJson( identity ) );
    o.insert( QStringLiteral("createdUtc"), createdUtc );
    o.insert( QStringLiteral("jobName"), jobName );
    o.insert( QStringLiteral("expectedClips"), QJsonArray::fromStringList( expectedClips ) );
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
    if( partial )
    {
        o.insert( QStringLiteral("partial"), true );
        o.insert( QStringLiteral("partialReason"), partialReason );
    }
    QJsonArray clipArray;
    for( const GpuExportProofClip &c : clips )
    {
        QJsonObject co;
        co.insert( QStringLiteral("clip"), c.clip );
        co.insert( QStringLiteral("cpuFrames"), static_cast<double>( c.cpuFrames ) );
        co.insert( QStringLiteral("frames"), static_cast<double>( c.frames ) );
        co.insert( QStringLiteral("gpuTelemetryFrames"), static_cast<double>( c.gpuTelemetryFrames ) );
        co.insert( QStringLiteral("gpuFrames"), static_cast<double>( c.gpuFrames ) );
        co.insert( QStringLiteral("dngFiles"), static_cast<double>( c.dngFiles ) );
        co.insert( QStringLiteral("hasCpuDone"), c.hasCpuDone );
        co.insert( QStringLiteral("hasGpuDone"), c.hasGpuDone );
        co.insert( QStringLiteral("hasGpuTelemetry"), c.hasGpuTelemetry );
        clipArray.append( co );
    }
    o.insert( QStringLiteral("clips"), clipArray );
    o.insert( QStringLiteral("passed"), passed() );
    return o;
}

bool GpuExportProof::fromJson( const QJsonObject &o, GpuExportProof *out, QString *error )
{
    /* A compare report read back from the user-owned batch directory (it gates nothing).
     * Every required structural field, counter, diagnostic array, and clip count must be strictly valid. */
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
    if( !readStringArrayStrict( o, QStringLiteral("expectedClips"), &p.expectedClips ) )
    {
        if( error ) *error = QStringLiteral("proof file is missing expectedClips array");
        return false;
    }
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
    /* adversary 14b07074 A3: optional; when present "partial" is a bool and a true one carries its reason. */
    if( o.contains( QStringLiteral("partial") ) )
    {
        const QJsonValue reasonVal = o.value( QStringLiteral("partialReason") );
        if( !readBoolStrict( o, QStringLiteral("partial"), &p.partial )
         || ( p.partial && ( !reasonVal.isString() || reasonVal.toString().trimmed().isEmpty() ) ) )
        {
            if( error ) *error = QStringLiteral("proof file has a malformed partial flag or no partialReason");
            return false;
        }
        p.partialReason = reasonVal.toString();
    }
    if( !readStringArrayStrict( o, QStringLiteral("mismatched"), &p.mismatched )
     || !readStringArrayStrict( o, QStringLiteral("missingInGpu"), &p.missingInGpu )
     || !readStringArrayStrict( o, QStringLiteral("extraInGpu"), &p.extraInGpu ) )
    {
        if( error ) *error = QStringLiteral("proof file has malformed diagnostic arrays");
        return false;
    }
    if( !diagnosticConsistent( p.mismatchedCount, p.mismatched )
     || !diagnosticConsistent( p.missingInGpuCount, p.missingInGpu )
     || !diagnosticConsistent( p.extraInGpuCount, p.extraInGpu ) )
    {
        if( error ) *error = QStringLiteral("proof file has contradictory diagnostic arrays and counters");
        return false;
    }

    const QJsonValue clipsVal = o.value( QStringLiteral("clips") );
    if( !clipsVal.isArray() )
    {
        if( error ) *error = QStringLiteral("proof file is missing clips array");
        return false;
    }
    qint64 sumCpu = 0;
    qint64 sumFrames = 0;
    qint64 sumGpu = 0;
    qint64 sumDng = 0;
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
         || !readExactInt64( co, QStringLiteral("cpuFrames"), &c.cpuFrames )
         || !readExactInt64( co, QStringLiteral("frames"), &c.frames )
         || !readExactInt64( co, QStringLiteral("gpuTelemetryFrames"), &c.gpuTelemetryFrames )
         || !readExactInt64( co, QStringLiteral("gpuFrames"), &c.gpuFrames )
         || !readExactInt64( co, QStringLiteral("dngFiles"), &c.dngFiles )
         || !readBoolStrict( co, QStringLiteral("hasCpuDone"), &c.hasCpuDone )
         || !readBoolStrict( co, QStringLiteral("hasGpuDone"), &c.hasGpuDone )
         || !readBoolStrict( co, QStringLiteral("hasGpuTelemetry"), &c.hasGpuTelemetry ) )
        {
            if( error ) *error = QStringLiteral("proof file has malformed clip entry");
            return false;
        }
        if( c.cpuFrames < 0 || c.frames < 0 || c.gpuTelemetryFrames < 0 || c.gpuFrames < 0 || c.dngFiles < 0
         || !checkedAddInt64( sumCpu, c.cpuFrames, &sumCpu )
         || !checkedAddInt64( sumFrames, c.frames, &sumFrames )
         || !checkedAddInt64( sumGpu, c.gpuFrames, &sumGpu )
         || !checkedAddInt64( sumDng, c.dngFiles, &sumDng ) )
        {
            if( error ) *error = QStringLiteral("proof file has negative or overflowing clip counts");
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
    if( gpu_export_proof::hasLinkedAncestorOrSelf( path ) )
    {
        if( error ) *error = QStringLiteral("proof path %1 crosses a symlink or reparse point").arg( path );
        return false;
    }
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
    if( gpu_export_proof::hasLinkedAncestorOrSelf( path ) )
    {
        if( error ) *error = QStringLiteral("proof file %1 crosses a symlink or reparse point").arg( path );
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

bool GpuExportProof::compareTrees( const QString &cpuRoot, const QString &gpuRoot, QString *error,
                                   const std::atomic<bool> *cancelFlag, bool *cancelledOut )
{
    if( cancelledOut ) *cancelledOut = false;
    /* Never clear an already-recorded receipt error; preserve it across comparison. */
    const QString priorError = comparisonError;
    filesCompared = 0;
    dngFilesCompared = 0;
    mismatchedCount = 0;
    missingInGpuCount = 0;
    extraInGpuCount = 0;
    mismatched.clear();
    missingInGpu.clear();
    extraInGpu.clear();
    for( int i = 0; i < clips.size(); ++i ) clips[i].dngFiles = 0;

    auto failCompare = [&]( const QString &msg, bool wasCancelled = false ) {
        if( wasCancelled && cancelledOut ) *cancelledOut = true;
        comparisonError = priorError;
        appendError( &comparisonError, msg );
        if( error ) *error = msg;
        return false;
    };

    if( isCancelled( cancelFlag ) )
        return failCompare( QStringLiteral("verification cancelled"), true );
    if( gpu_export_proof::hasLinkedAncestorOrSelf( cpuRoot ) || gpu_export_proof::hasLinkedAncestorOrSelf( gpuRoot ) )
        return failCompare( QStringLiteral("refused symlink or reparse point in export root or ancestor") );

    QStringList cpuFiles;
    QStringList gpuFiles;
    QString walkError;
    bool subCancelled = false;
#ifdef Q_OS_WIN
    QString cpuFinalRoot;
    QString gpuFinalRoot;
    ScopedWinHandle cpuRootHandle( openAnchoredRootDir( cpuRoot, &cpuFinalRoot ) );
    ScopedWinHandle gpuRootHandle( openAnchoredRootDir( gpuRoot, &gpuFinalRoot ) );
    if( cpuRootHandle.h == INVALID_HANDLE_VALUE || gpuRootHandle.h == INVALID_HANDLE_VALUE )
        return failCompare( QStringLiteral("export root directory cannot be anchored safely") );
    if( !collectTreeFilesWin( cpuRoot, QString(), &cpuFiles, &walkError, cancelFlag, &subCancelled )
     || !collectTreeFilesWin( gpuRoot, QString(), &gpuFiles, &walkError, cancelFlag, &subCancelled ) )
        return failCompare( walkError, subCancelled );
#else
    ScopedFd cpuRootFd( ::open( QFile::encodeName( cpuRoot ).constData(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW ) );
    ScopedFd gpuRootFd( ::open( QFile::encodeName( gpuRoot ).constData(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW ) );
    if( cpuRootFd.fd < 0 || gpuRootFd.fd < 0 )
        return failCompare( QStringLiteral("export root directory cannot be anchored safely") );
    if( !collectTreeFilesPosix( cpuRootFd.fd, QString(), &cpuFiles, &walkError, cancelFlag, &subCancelled )
     || !collectTreeFilesPosix( gpuRootFd.fd, QString(), &gpuFiles, &walkError, cancelFlag, &subCancelled ) )
        return failCompare( walkError, subCancelled );
#endif

    cpuFiles.sort();
    gpuFiles.sort();

    /* Explicit loops (not QSet(iter, iter)) for Qt 5.13.2 compatibility. */
    QSet<QString> gpuSet;
    for( const QString &f : gpuFiles ) gpuSet.insert( f );
    QSet<QString> cpuSet;
    for( const QString &f : cpuFiles ) cpuSet.insert( f );

    QHash<QString, qint64> dngByClipDir;
    for( const QString &rel : cpuFiles )
    {
        if( isCancelled( cancelFlag ) )
            return failCompare( QStringLiteral("verification cancelled"), true );
        if( !gpuSet.contains( rel ) )
        {
            ++missingInGpuCount;
            if( missingInGpu.size() < kListCap ) missingInGpu << rel;
            continue;
        }
        bool same = false;
        QString readError;
        bool readCancelled = false;
#ifdef Q_OS_WIN
        const bool readOk = sameBytesWin( QDir( cpuRoot ).filePath( rel ), cpuRootHandle.h, cpuFinalRoot,
                                          QDir( gpuRoot ).filePath( rel ), gpuRootHandle.h, gpuFinalRoot,
                                          &same, &readError, cancelFlag, &readCancelled );
#else
        const bool readOk = sameBytesPosix( cpuRootFd.fd, gpuRootFd.fd, rel, &same, &readError, cancelFlag, &readCancelled );
#endif
        if( !readOk )
            return failCompare( readError.isEmpty() ? QStringLiteral("cannot read %1").arg( rel ) : readError,
                                readCancelled );

        ++filesCompared;
        if( rel.endsWith( QLatin1String(".dng"), Qt::CaseInsensitive ) )
        {
            ++dngFilesCompared;
            const int slash = rel.indexOf( QLatin1Char('/') );
            if( slash > 0 )
            {
                const QString topDir = rel.left( slash );
                dngByClipDir[topDir] = dngByClipDir.value( topDir, 0 ) + 1;
            }
        }
        if( !same )
        {
            ++mismatchedCount;
            if( mismatched.size() < kListCap ) mismatched << rel;
        }
    }
    for( const QString &rel : gpuFiles )
    {
        if( isCancelled( cancelFlag ) )
            return failCompare( QStringLiteral("verification cancelled"), true );
        if( cpuSet.contains( rel ) ) continue;
        ++extraInGpuCount;
        if( extraInGpu.size() < kListCap ) extraInGpu << rel;
    }

    for( int i = 0; i < clips.size(); ++i )
    {
        const QString &name = clips.at( i ).clip;
        qint64 count = dngByClipDir.value( name, -1 );
#ifdef Q_OS_WIN
        if( count < 0 )
        {
            for( auto it = dngByClipDir.constBegin(); it != dngByClipDir.constEnd(); ++it )
            {
                if( it.key().compare( name, Qt::CaseInsensitive ) == 0 )
                {
                    count = it.value();
                    break;
                }
            }
        }
#endif
        clips[i].dngFiles = count > 0 ? count : 0;
    }
    comparisonError = priorError;
    return true;
}

void GpuExportProof::addCpuEvent( const QJsonObject &event )
{
    if( event.value( QStringLiteral("event") ).toString() != QLatin1String("done") ) return;
    const QString clip = event.value( QStringLiteral("clip") ).toString();
    qint64 exported = 0;
    qint64 skipped = 0;
    if( clip.trimmed().isEmpty()
     || !readExactInt64( event, QStringLiteral("exported"), &exported )
     || !readExactInt64( event, QStringLiteral("skipped"), &skipped )
     || exported < 0 || skipped < 0 )
    {
        appendError( &comparisonError, QStringLiteral("CPU verification emitted malformed done event") );
        return;
    }
    if( skipped > 0 )
    {
        appendError( &comparisonError, QStringLiteral("CPU verification skipped %1 frame(s) for clip '%2'").arg( skipped ).arg( clip ) );
        return;
    }
    GpuExportProofClip *c = findOrAppendClip( &clips, clip );
    if( c->hasCpuDone )
    {
        appendError( &comparisonError, QStringLiteral("CPU verification emitted duplicate receipt for clip '%1'").arg( clip ) );
        return;
    }
    c->hasCpuDone = true;
    c->cpuFrames = exported;
    if( exported <= 0 )
        appendError( &comparisonError, QStringLiteral("CPU verification exported 0 frames for clip '%1'").arg( clip ) );
    if( c->hasGpuDone && c->cpuFrames != c->frames )
        appendError( &comparisonError, QStringLiteral("CPU done exported=%1 disagrees with GPU done exported=%2 for clip '%3'")
                                           .arg( exported ).arg( c->frames ).arg( clip ) );
    if( c->hasGpuTelemetry && c->cpuFrames != c->gpuTelemetryFrames )
        appendError( &comparisonError, QStringLiteral("CPU done exported=%1 disagrees with GPU_EXPORT frames=%2 for clip '%3'")
                                           .arg( exported ).arg( c->gpuTelemetryFrames ).arg( clip ) );
}

void GpuExportProof::addGpuEvent( const QJsonObject &event )
{
    const QString kind = event.value( QStringLiteral("event") ).toString();
    if( kind == QLatin1String("done") )
    {
        const QString clip = event.value( QStringLiteral("clip") ).toString();
        qint64 exported = 0;
        qint64 skipped = 0;
        if( clip.trimmed().isEmpty()
         || !readExactInt64( event, QStringLiteral("exported"), &exported )
         || !readExactInt64( event, QStringLiteral("skipped"), &skipped )
         || exported < 0 || skipped < 0 )
        {
            appendError( &comparisonError, QStringLiteral("GPU verification emitted malformed done event") );
            return;
        }
        if( skipped > 0 )
        {
            appendError( &comparisonError, QStringLiteral("GPU verification skipped %1 frame(s) for clip '%2'").arg( skipped ).arg( clip ) );
            return;
        }
        GpuExportProofClip *c = findOrAppendClip( &clips, clip );
        if( c->hasGpuDone )
        {
            appendError( &comparisonError, QStringLiteral("GPU verification emitted duplicate done receipt for clip '%1'").arg( clip ) );
            return;
        }
        c->hasGpuDone = true;
        c->frames = exported;
        if( exported <= 0 )
            appendError( &comparisonError, QStringLiteral("GPU verification exported 0 frames for clip '%1'").arg( clip ) );
        if( c->hasCpuDone && c->cpuFrames != exported )
            appendError( &comparisonError, QStringLiteral("GPU done exported=%1 disagrees with CPU done exported=%2 for clip '%3'")
                                               .arg( exported ).arg( c->cpuFrames ).arg( clip ) );
        if( c->hasGpuTelemetry && c->gpuTelemetryFrames != exported )
            appendError( &comparisonError, QStringLiteral("GPU done exported=%1 disagrees with GPU_EXPORT frames=%2 for clip '%3'")
                                               .arg( exported ).arg( c->gpuTelemetryFrames ).arg( clip ) );
        return;
    }
    if( kind != QLatin1String("gpu") ) return;

    const QString clip = event.value( QStringLiteral("clip") ).toString();
    qint64 frames = 0;
    qint64 gpuFrames = 0;
    if( clip.trimmed().isEmpty()
     || !readExactInt64( event, QStringLiteral("frames"), &frames )
     || !readExactInt64( event, QStringLiteral("gpuFrames"), &gpuFrames )
     || frames < 0 || gpuFrames < 0 )
    {
        appendError( &comparisonError, QStringLiteral("GPU verification emitted malformed gpu telemetry event") );
        return;
    }
    GpuExportProofClip *c = findOrAppendClip( &clips, clip );
    if( c->hasGpuTelemetry )
    {
        appendError( &comparisonError, QStringLiteral("GPU verification emitted duplicate gpu receipt for clip '%1'").arg( clip ) );
        return;
    }
    c->hasGpuTelemetry = true;
    c->gpuTelemetryFrames = frames;
    c->gpuFrames = gpuFrames;
    if( frames <= 0 )
        appendError( &comparisonError, QStringLiteral("GPU verification reported 0 frames for clip '%1'").arg( clip ) );
    if( gpuFrames <= 0 )
        appendError( &comparisonError, QStringLiteral("GPU verification processed 0 frames on the GPU for clip '%1'").arg( clip ) );
    if( gpuFrames > frames )
        appendError( &comparisonError, QStringLiteral("GPU verification reported gpuFrames=%1 > frames=%2 for clip '%3'")
                                           .arg( gpuFrames ).arg( frames ).arg( clip ) );
    if( c->hasCpuDone && c->cpuFrames != frames )
        appendError( &comparisonError, QStringLiteral("GPU_EXPORT frames=%1 disagrees with CPU done exported=%2 for clip '%3'")
                                           .arg( frames ).arg( c->cpuFrames ).arg( clip ) );
    if( c->hasGpuDone && c->frames != frames )
        appendError( &comparisonError, QStringLiteral("GPU_EXPORT frames=%1 disagrees with GPU done exported=%2 for clip '%3'")
                                           .arg( frames ).arg( c->frames ).arg( clip ) );
}

namespace gpu_export_proof {

bool exactJsonInteger( const QJsonValue &value, qint64 *out )
{
    if( !value.isDouble() ) return false;
    const double d = value.toDouble();
    /* Strict bounds: 2^53 + 1 already reads back as 2^53, so +-2^53 does not name one integer. Also refuses NaN. */
    if( !( d > -9007199254740992.0 && d < 9007199254740992.0 ) || std::floor( d ) != d ) return false;
    if( out ) *out = static_cast<qint64>( d );
    return true;
}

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

bool hasLinkedAncestorOrSelf( const QString &path )
{
    if( path.isEmpty() ) return true;
    const QString cleaned = QDir::cleanPath( QFileInfo( path ).absoluteFilePath() );
    if( cleaned.isEmpty() ) return true;

    const QStringList parts = cleaned.split( QLatin1Char('/') );
    QString prefix;
    int startIdx = 0;
#ifdef Q_OS_WIN
    if( cleaned.startsWith( QStringLiteral("//") ) )
    {
        if( parts.size() < 4 ) return true;
        prefix = QStringLiteral("//") + parts.at( 2 ) + QLatin1Char('/') + parts.at( 3 );
        startIdx = 4;
    }
    else if( parts.size() >= 1 && parts.at( 0 ).endsWith( QLatin1Char(':') ) )
    {
        prefix = parts.at( 0 );
        startIdx = 1;
    }
    else
    {
        return true;
    }
#else
    prefix = QString();
    startIdx = 1;
#endif
    for( int i = startIdx; i < parts.size(); ++i )
    {
        if( parts.at( i ).isEmpty() ) continue;
        prefix += QLatin1Char('/') + parts.at( i );
        if( isLinkOrReparsePoint( prefix ) ) return true;
    }
    return isLinkOrReparsePoint( cleaned );
}

bool resolveCudaVisibleDevice( bool isSet, const QString &rawValue,
                               QString *firstDeviceOut, QString *normalizedSelectorOut )
{
    if( !isSet )
    {
        if( firstDeviceOut ) firstDeviceOut->clear();
        if( normalizedSelectorOut ) normalizedSelectorOut->clear();
        return true;
    }
    const QString trimmed = rawValue.trimmed();
    if( trimmed.isEmpty() ) return false;
    const QStringList tokens = trimmed.split( QLatin1Char(',') );
    const QString first = tokens.isEmpty() ? QString() : tokens.at( 0 ).trimmed();
    if( first.isEmpty() || first.startsWith( QLatin1Char('-') )
     || first.compare( QLatin1String("NoDevFiles"), Qt::CaseInsensitive ) == 0 )
        return false;

    bool allDigits = true;
    for( const QChar c : first )
    {
        const ushort u = c.unicode();
        if( u < '0' || u > '9' ) allDigits = false;
        const bool okChar = ( u >= '0' && u <= '9' ) || ( u >= 'a' && u <= 'z' )
                         || ( u >= 'A' && u <= 'Z' ) || u == '-' || u == '_';
        if( !okChar ) return false;
    }
    if( !allDigits
     && !first.startsWith( QLatin1String("GPU-"), Qt::CaseInsensitive )
     && !first.startsWith( QLatin1String("MIG-"), Qt::CaseInsensitive ) )
        return false;

    if( firstDeviceOut ) *firstDeviceOut = first;
    if( normalizedSelectorOut ) *normalizedSelectorOut = trimmed;
    return true;
}

bool parseNvidiaSmiDevices( const QByteArray &output, QList<GpuSmiDevice> *devicesOut )
{
    QList<GpuSmiDevice> list;
    const QList<QByteArray> lines = output.split( '\n' );
    for( const QByteArray &raw : lines )
    {
        const QString line = QString::fromUtf8( raw ).trimmed();
        if( line.isEmpty() ) continue;
        /* Format: index, pci.bus_id, uuid, name (may contain commas), driver_version */
        const int c1 = line.indexOf( QLatin1Char(',') );
        if( c1 <= 0 ) return false;
        const int c2 = line.indexOf( QLatin1Char(','), c1 + 1 );
        if( c2 <= c1 ) return false;
        const int c3 = line.indexOf( QLatin1Char(','), c2 + 1 );
        if( c3 <= c2 ) return false;
        const int cLast = line.lastIndexOf( QLatin1Char(',') );
        if( cLast <= c3 ) return false;

        bool idxOk = false;
        const int idx = line.left( c1 ).trimmed().toInt( &idxOk );
        const QString busId = line.mid( c1 + 1, c2 - c1 - 1 ).trimmed();
        const QString uuid = line.mid( c2 + 1, c3 - c2 - 1 ).trimmed();
        const QString name = line.mid( c3 + 1, cLast - c3 - 1 ).trimmed();
        const QString driver = line.mid( cLast + 1 ).trimmed();
        if( !idxOk || idx < 0 || busId.isEmpty() || !isValidSingleGpuUuid( uuid ) || name.isEmpty() || driver.isEmpty() )
            return false;
        GpuSmiDevice d;
        d.index = idx;
        d.pciBusId = busId;
        d.uuid = uuid;
        d.name = name;
        d.driverVersion = driver;
        list.append( d );
    }
    if( list.isEmpty() ) return false;
    if( devicesOut ) *devicesOut = list;
    return true;
}

bool roundTripFilenameBytes( const QByteArray &rawName, QString *decodedOut )
{
    if( rawName.isEmpty() || rawName == "." || rawName == ".."
     || rawName.contains( '\0' ) || rawName.contains( '/' ) )
        return false;
    const QString decoded = QFile::decodeName( rawName );
    if( decoded.isEmpty() || QFile::encodeName( decoded ) != rawName )
        return false;
    if( decodedOut ) *decodedOut = decoded;
    return true;
}

bool selectGpuIdentityFromDevices( const QList<GpuSmiDevice> &devices,
                                   bool cvdSet, const QString &cvdRaw,
                                   const QString &deviceOrder,
                                   GpuExportIdentity *idOut,
                                   QString *errorOut )
{
    if( !idOut || devices.isEmpty() )
    {
        if( errorOut ) *errorOut = QStringLiteral("No NVIDIA GPU found (nvidia-smi did not answer).");
        return false;
    }
    auto failClosed = [idOut, errorOut]( const QString &reason ) {
        idOut->gpuUuid.clear();
        idOut->gpuName.clear();
        idOut->driverVersion.clear();
        if( errorOut ) *errorOut = reason;
        return false;
    };

    QString firstToken;
    QString normalizedCvd;
    if( !resolveCudaVisibleDevice( cvdSet, cvdRaw, &firstToken, &normalizedCvd ) )
        return failClosed( QStringLiteral("CUDA_VISIBLE_DEVICES hides all GPUs or is invalid.") );

    const QString normOrder = deviceOrder.trimmed();
    idOut->cudaVisibleDevices = normalizedCvd;
    idOut->cudaDeviceOrder = normOrder;

    /* Helper to stamp a single unambiguously selected device (pinnable via singlePinnedGpuUuid()). */
    auto stampSingle = [idOut]( const GpuSmiDevice &d ) {
        idOut->gpuUuid = d.uuid;
        idOut->gpuName = d.name;
        idOut->driverVersion = d.driverVersion;
        return true;
    };

    /* Case 1: Explicit GPU-/MIG- UUID token in CUDA_VISIBLE_DEVICES -> unambiguous on any GPU count. */
    if( cvdSet && ( firstToken.startsWith( QLatin1String("GPU-"), Qt::CaseInsensitive )
                 || firstToken.startsWith( QLatin1String("MIG-"), Qt::CaseInsensitive ) ) )
    {
        int matchIdx = -1;
        for( int i = 0; i < devices.size(); ++i )
        {
            if( devices.at( i ).uuid.startsWith( firstToken, Qt::CaseInsensitive ) )
            {
                if( matchIdx >= 0 )
                    return failClosed( QStringLiteral("CUDA_VISIBLE_DEVICES UUID prefix matches multiple GPUs.") );
                matchIdx = i;
            }
        }
        return matchIdx >= 0
            ? stampSingle( devices.at( matchIdx ) )
            : failClosed( QStringLiteral("CUDA_VISIBLE_DEVICES UUID does not match any detected NVIDIA GPU.") );
    }

    /* Numeric selector (or unset -> 0). */
    bool idxOk = true;
    const int numericIdx = cvdSet ? firstToken.toInt( &idxOk ) : 0;
    if( !idxOk || numericIdx < 0 || numericIdx >= devices.size() )
        return failClosed( QStringLiteral("CUDA_VISIBLE_DEVICES index is out of range for detected NVIDIA GPUs.") );

    /* Case 2: Single-GPU system -> index 0 is unambiguous regardless of CUDA_DEVICE_ORDER. */
    if( devices.size() == 1 )
        return stampSingle( devices.at( 0 ) );

    /* Case 3: Multi-GPU with CUDA_DEVICE_ORDER=PCI_BUS_ID -> sort by pciBusId ascending (exact CUDA order). */
    if( normOrder.compare( QLatin1String("PCI_BUS_ID"), Qt::CaseInsensitive ) == 0 )
    {
        QList<GpuSmiDevice> sorted = devices;
        std::sort( sorted.begin(), sorted.end(), []( const GpuSmiDevice &a, const GpuSmiDevice &b ) {
            return a.pciBusId.compare( b.pciBusId, Qt::CaseInsensitive ) < 0;
        } );
        return stampSingle( sorted.at( numericIdx ) );
    }

    /* Case 4: Multi-GPU without an explicit GPU-/MIG- UUID and without CUDA_DEVICE_ORDER=PCI_BUS_ID.
     * Default FASTEST_FIRST numeric ordering cannot be mapped reliably from nvidia-smi alone, so fail
     * closed until the user selects one unambiguous GPU via UUID or PCI_BUS_ID. */
    return failClosed( QStringLiteral(
        "Multiple GPUs detected with ambiguous CUDA ordering; set CUDA_VISIBLE_DEVICES=<GPU-UUID> "
        "or CUDA_DEVICE_ORDER=PCI_BUS_ID to verify GPU export." ) );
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

QString trustedNvidiaSmiPath()
{
#ifdef Q_OS_WIN
    /* Resolve nvidia-smi strictly via Win32 system APIs / admin-owned HKLM registry (zero environment
     * variable lookups such as SystemRoot or ProgramFiles, and never CWD/PATH). */
    QStringList candidates;
    wchar_t sysDir[MAX_PATH + 1];
    const UINT sysLen = GetSystemDirectoryW( sysDir, MAX_PATH );
    if( sysLen > 0 && sysLen < MAX_PATH )
        candidates << QDir( QString::fromWCharArray( sysDir, static_cast<int>( sysLen ) ) )
                          .filePath( QStringLiteral("nvidia-smi.exe") );
    wchar_t winDir[MAX_PATH + 1];
    const UINT winLen = GetSystemWindowsDirectoryW( winDir, MAX_PATH );
    if( winLen > 0 && winLen < MAX_PATH )
    {
        const QString winSys32 = QDir( QString::fromWCharArray( winDir, static_cast<int>( winLen ) ) )
                                     .filePath( QStringLiteral("System32/nvidia-smi.exe") );
        if( !candidates.contains( winSys32, Qt::CaseInsensitive ) )
            candidates << winSys32;
    }
    wchar_t pfDir[MAX_PATH + 1];
    DWORD pfBytes = sizeof( pfDir ) - sizeof( wchar_t );
    if( RegGetValueW( HKEY_LOCAL_MACHINE,
                      L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion",
                      L"ProgramFilesDir",
                      RRF_RT_REG_SZ, nullptr, pfDir, &pfBytes ) == ERROR_SUCCESS )
    {
        pfDir[MAX_PATH] = L'\0';
        const QString pf = QString::fromWCharArray( pfDir ).trimmed();
        if( !pf.isEmpty() )
            candidates << QDir( pf ).filePath( QStringLiteral("NVIDIA Corporation/NVSMI/nvidia-smi.exe") );
    }
    for( const QString &cand : candidates )
    {
        const QFileInfo fi( cand );
        if( fi.isFile() && !hasLinkedAncestorOrSelf( cand ) )
            return QDir::toNativeSeparators( QDir::cleanPath( fi.absoluteFilePath() ) );
    }
    return QString();
#else
    for( const char *p : { "/usr/bin/nvidia-smi", "/usr/local/bin/nvidia-smi", "/bin/nvidia-smi" } )
    {
        const QString cand = QString::fromLatin1( p );
        if( QFileInfo( cand ).isFile() && !hasLinkedAncestorOrSelf( cand ) )
            return cand;
    }
    return QString();
#endif
}

bool queryNvidiaSmiIdentity( GpuExportIdentity *idOut, QString *errorOut )
{
    if( !idOut ) return false;
    const QString smiExe = trustedNvidiaSmiPath();
    if( smiExe.isEmpty() )
    {
        if( errorOut ) *errorOut = QStringLiteral("No trusted nvidia-smi executable found in system directory.");
        return false;
    }
    QProcess smi;
#ifdef Q_OS_WIN
    smi.setCreateProcessArgumentsModifier( []( QProcess::CreateProcessArguments *args ) {
        args->flags |= 0x08000000; /* CREATE_NO_WINDOW */
    } );
#endif
    QStringList args;
    args << QStringLiteral("--query-gpu=index,pci.bus_id,uuid,name,driver_version")
         << QStringLiteral("--format=csv,noheader");
    smi.start( smiExe, args );
    if( !( smi.waitForFinished( 10000 ) && smi.exitStatus() == QProcess::NormalExit && smi.exitCode() == 0 ) )
    {
        smi.kill();
        smi.waitForFinished( 1000 );
        if( errorOut ) *errorOut = QStringLiteral("No NVIDIA GPU found (nvidia-smi did not answer).");
        return false;
    }
    QList<GpuSmiDevice> devices;
    if( !parseNvidiaSmiDevices( smi.readAllStandardOutput(), &devices ) )
    {
        if( errorOut ) *errorOut = QStringLiteral("No NVIDIA GPU found (nvidia-smi returned no valid GPU entries).");
        return false;
    }
    return selectGpuIdentityFromDevices( devices,
                                         qEnvironmentVariableIsSet( "CUDA_VISIBLE_DEVICES" ),
                                         qEnvironmentVariable( "CUDA_VISIBLE_DEVICES" ),
                                         qEnvironmentVariable( "CUDA_DEVICE_ORDER" ),
                                         idOut, errorOut );
}

GpuExportIdentity currentIdentity( const QString &appPath )
{
    GpuExportIdentity id;
    id.appSha256 = fileSha256( appPath );
    id.reconDllPath = reconDllPath( appPath );
    id.reconDllSha256 = fileSha256( id.reconDllPath );
    if( !queryNvidiaSmiIdentity( &id, &id.gpuError ) )
    {
        id.gpuUuid.clear();
        id.gpuName.clear();
        id.driverVersion.clear();
    }
    return id;
}

} // namespace gpu_export_proof

namespace gpu_export_dev_proof {

/* Flip to true ONLY in the commit that records a passing docs/receipts/gpu-export-dev-proof.json
 * ("status":"passed"); DevProofReceiptIsRecordedAndPassing fails if the two disagree. */
constexpr bool kRecorded = false;
/* adversary 14b07074 A4: flipped together with kRecorded: the recorded receipt's sourceCommit and evidencePacketSha256.
 * Empty while the receipt is pending, so no receipt validates against this build. */
constexpr const char *kRecordedSourceCommit = "";
constexpr const char *kRecordedEvidencePacketSha256 = "";

bool recorded()
{
    return kRecorded;
}

const char *receiptPath()
{
    return "docs/receipts/gpu-export-dev-proof.json";
}

QStringList requiredDevTests()
{
    /* The GPU byte-exact tests (they skip without MLVAPP_GPU_EXPORT_TEST_DLL, so a skip proves nothing). */
    return QStringList()
        << QStringLiteral("DualIsoPipeline.GpuExportCudaBackendIsByteExactForCompressedAndUncompressedDng")
        << QStringLiteral("DualIsoPipeline.GpuExportTrustedCudaBackendIsByteExactForCompressedAndUncompressedDng")
        << QStringLiteral("DualIsoPipeline.GpuExportParityMatrixIsByteExactAcrossEligibleConfigs")
        << QStringLiteral("DualIsoGpuAmazeExport.GpuExportAmazeParityMatrixIsByteExact");
}

ReceiptBinding compiledBinding()
{
    ReceiptBinding b;
    b.sourceCommit = QString::fromLatin1( kRecordedSourceCommit );
    b.evidencePacketSha256 = QString::fromLatin1( kRecordedEvidencePacketSha256 );
    b.requiredTests = requiredDevTests();
    return b;
}

bool validateReceipt( const QJsonObject &o, QString *why )
{
    return validateReceiptAgainst( o, compiledBinding(), why );
}

bool validateReceiptAgainst( const QJsonObject &o, const ReceiptBinding &binding, QString *why )
{
    auto fail = [why]( const QString &reason ) {
        if( why ) *why = reason;
        return false;
    };
    auto text = [&o]( const char *key ) { return o.value( QLatin1String( key ) ).toString().trimmed(); };
    auto isText = [&o]( const char *key ) {
        const QJsonValue v = o.value( QLatin1String( key ) );
        return v.isString() && !v.toString().trimmed().isEmpty();
    };
    auto nonZeroSha = [&o]( const char *key ) {
        const QString h = o.value( QLatin1String( key ) ).toString();
        return gpu_export_proof::isValidSha256Hex( h ) && h != QString( 64, QLatin1Char('0') );
    };
    auto count = []( const QJsonObject &from, const char *key, qint64 *out ) {
        return readExactInt64( from, QString::fromLatin1( key ), out );
    };

    if( o.value( QStringLiteral("schema") ).toString() != QLatin1String("mlvapp.gpu-export-dev-proof/1") )
        return fail( QStringLiteral("unsupported dev proof schema") );
    if( o.value( QStringLiteral("status") ).toString() != QLatin1String("passed") )
        return fail( QStringLiteral("dev proof status is '%1', not passed").arg( text( "status" ) ) );
    for( const char *key : { "host", "gpuName", "driverVersion", "evidencePacket" } )
        if( !isText( key ) ) return fail( QStringLiteral("dev proof field %1 is missing or blank").arg( QLatin1String( key ) ) );
    const QString commit = o.value( QStringLiteral("sourceCommit") ).toString();
    bool commitHex = commit.size() == 40;
    for( const QChar c : commit )
        if( !( ( c >= QLatin1Char('0') && c <= QLatin1Char('9') ) || ( c >= QLatin1Char('a') && c <= QLatin1Char('f') ) ) ) commitHex = false;
    if( !commitHex ) return fail( QStringLiteral("dev proof sourceCommit is not a 40-hex commit") );
    for( const char *key : { "appSha256", "reconDllSha256", "evidencePacketSha256" } )
        if( !nonZeroSha( key ) ) return fail( QStringLiteral("dev proof field %1 is not a SHA-256").arg( QLatin1String( key ) ) );
    /* adversary 14b07074 A4: bound to the build. An empty binding (a pending receipt) admits no receipt. */
    if( binding.sourceCommit.isEmpty() || binding.evidencePacketSha256.isEmpty() || binding.requiredTests.isEmpty() )
        return fail( QStringLiteral("this build binds no dev proof receipt (kRecorded is false)") );
    if( commit != binding.sourceCommit )
        return fail( QStringLiteral("dev proof sourceCommit %1 is not the commit this build records (%2)")
                         .arg( commit, binding.sourceCommit ) );
    if( o.value( QStringLiteral("evidencePacketSha256") ).toString() != binding.evidencePacketSha256 )
        return fail( QStringLiteral("dev proof evidencePacketSha256 is not the packet this build records") );
    {
        /* adversary ad126a4c A4: the packet is committed beside the receipt (docs/receipts/...), so the activation test
         * (DevProofReceiptIsRecordedAndPassing) opens it and matches its SHA-256; an absolute, parent-relative or
         * out-of-repo path is evidence nothing can open. */
        const QString packet = o.value( QStringLiteral("evidencePacket") ).toString().trimmed();
        if( !packet.startsWith( QLatin1String("docs/receipts/") ) || packet.contains( QLatin1Char('\\') )
         || packet.contains( QLatin1Char(':') ) || packet.split( QLatin1Char('/') ).contains( QStringLiteral("..") )
         || QDir::cleanPath( packet ) != packet )
            return fail( QStringLiteral("dev proof evidencePacket %1 is not a repo path under docs/receipts/").arg( packet ) );
    }
    {
        /* A UTC time with its zone: "Z" or "+hh:mm" / "-hh:mm". A bare local time means nothing on another machine. */
        const QString created = o.value( QStringLiteral("createdUtc") ).toString().trimmed();
        const QDateTime when = QDateTime::fromString( created, Qt::ISODate );
        const bool zoned = created.endsWith( QLatin1Char('Z') )
                        || ( created.size() > 6 && ( created.at( created.size() - 6 ) == QLatin1Char('+')
                                                  || created.at( created.size() - 6 ) == QLatin1Char('-') )
                             && created.at( created.size() - 3 ) == QLatin1Char(':') );
        if( !when.isValid() || !zoned || when.timeSpec() == Qt::LocalTime )
            return fail( QStringLiteral("dev proof createdUtc is not an ISO date with a time zone (Z or +hh:mm)") );
    }

    const QJsonValue testsVal = o.value( QStringLiteral("tests") );
    if( !testsVal.isArray() || testsVal.toArray().isEmpty() ) return fail( QStringLiteral("dev proof lists no tests") );
    qint64 passedTotal = 0;
    QSet<QString> provenTests;
    for( const QJsonValue &t : testsVal.toArray() )
    {
        const QJsonObject to = t.toObject();
        qint64 passed = -1, skipped = -1, failed = -1;
        /* adversary 14b07074 A4: the failed counter is required (missing = invalid), like passed and skipped. */
        if( !t.isObject() || to.value( QStringLiteral("name") ).toString().trimmed().isEmpty()
         || !count( to, "passed", &passed ) || !count( to, "skipped", &skipped ) || !count( to, "failed", &failed )
         || passed < 0 || skipped < 0 || failed != 0 )
            return fail( QStringLiteral("dev proof test entry is malformed, lacks a failed counter, or has failures") );
        if( !checkedAddInt64( passedTotal, passed, &passedTotal ) ) return fail( QStringLiteral("dev proof test counts overflow") );
        if( passed > 0 && skipped == 0 ) provenTests.insert( to.value( QStringLiteral("name") ).toString().trimmed() );
    }
    if( passedTotal <= 0 ) return fail( QStringLiteral("dev proof tests passed nothing") );
    for( const QString &name : binding.requiredTests )
        if( !provenTests.contains( name ) )
            return fail( QStringLiteral("dev proof does not show %1 passed with nothing skipped").arg( name ) );

    qint64 files = 0, pairs = 0, gpuFrames = 0, mismatched = -1;
    if( !count( o, "filesCompared", &files ) || !count( o, "dngPairsMatched", &pairs )
     || !count( o, "gpuReplacedFrames", &gpuFrames ) || !count( o, "mismatched", &mismatched ) )
        return fail( QStringLiteral("dev proof counts are missing or not whole numbers") );
    if( mismatched != 0 ) return fail( QStringLiteral("dev proof has %1 mismatched file(s)").arg( mismatched ) );
    if( files <= 0 || pairs <= 0 || gpuFrames <= 0 ) return fail( QStringLiteral("dev proof compared nothing on the GPU") );
    if( pairs > files || gpuFrames > pairs )
        return fail( QStringLiteral("dev proof counts contradict (files %1, DNG pairs %2, GPU frames %3)")
                         .arg( files ).arg( pairs ).arg( gpuFrames ) );
    if( why ) why->clear();
    return true;
}

} // namespace gpu_export_dev_proof

namespace gpu_export_proof {

bool exportBackendSelectorUsable( QString *why )
{
    const char *names[] = { "MLVAPP_GPU_EXPORT_BACKEND", "MLVAPP_GPU_RECON_BACKEND" };
    for( const char *name : names )
    {
        const QByteArray value = qgetenv( name );
        if( value.isEmpty() ) continue; /* the loader skips an unset or empty variable */
        if( value == "cuda" ) break;
        if( why )
            *why = QStringLiteral("%1=%2 selects a backend the CUDA DLL does not accept (it takes exactly \"cuda\")")
                       .arg( QLatin1String( name ), QString::fromLocal8Bit( value ) );
        return false;
    }
    if( why ) why->clear();
    return true;
}

} // namespace gpu_export_proof
