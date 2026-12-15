#include "BatchManager.h"

#include "AtomicFileReplace.h"
#include "AutomationSettings.h"
#include "../../src/batch/BatchJob.h"
#include "../../src/batch/BatchRenderedVideoPlan.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDebug>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QCryptographicHash>
#include <QHash>
#include <QJsonDocument>
#include <QSet>
#include <QSettings>
#include <QStandardPaths>
#include <QStorageInfo>
#include <QThread>
#include <QUuid>
#include <QXmlStreamReader>

#include <vector>

#include "OutputDirIdentity.h" /* last: it pulls in <windows.h> */

#ifndef Q_OS_WIN
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace {

/* r7 (adversary ef38a20a A1): which folder a destination is, whether or not it exists yet. The deepest part that
 * exists is identified by the file system (links, 8.3 names, subst drives); the missing rest is kept as Windows
 * makes folders of it (windowsFolderKey: case folded, trailing dots and spaces dropped). */
struct OutputFolder
{
    output_dir_identity::detail::DirIdentity existing;
    QStringList missing; /* keys of the folders below `existing` that do not exist yet */
    QString spelled;     /* key of the whole path as given */
    QString resolved;    /* key of the whole path as the file system spells it; empty when nothing exists */
};

QString folderPathKey( const QString &path )
{
    QStringList parts = QDir::fromNativeSeparators( path ).split( QLatin1Char('/'), Qt::SkipEmptyParts );
    for( QString &part : parts ) part = batch_job::windowsFolderKey( part );
    return parts.join( QLatin1Char('/') );
}

/* The target of a folder link, or empty. Followed by hand only when the target does not exist yet. */
QString linkTarget( const QFileInfo &info )
{
    if( info.isSymLink() ) return info.symLinkTarget();
#if QT_VERSION >= QT_VERSION_CHECK(6, 2, 0)
    if( info.isJunction() ) return info.junctionTarget();
#endif
    return QString();
}

OutputFolder outputFolderOf( const QString &absolute )
{
    OutputFolder folder;
    folder.spelled = folderPathKey( absolute );
    QString cursor = absolute;
    int links = 0;
    while( true )
    {
        folder.existing = output_dir_identity::detail::identityOf( cursor );
        if( folder.existing.ok ) break;
        const QFileInfo info( cursor );
        const QString target = linkTarget( info );
        if( !target.isEmpty() && links++ < 32 )
        {
            cursor = QDir::cleanPath( QFileInfo( target ).absoluteFilePath() );
            continue;
        }
        const QString parent = info.absolutePath();
        if( parent.size() >= cursor.size() ) break;
        folder.missing.prepend( batch_job::windowsFolderKey( info.fileName() ) );
        cursor = parent;
    }
    const auto &id = folder.existing;
    if( id.ok )
    {
        folder.resolved = folderPathKey( id.volumeName.isEmpty() ? id.finalPath : id.identityPath );
        for( const QString &part : folder.missing ) folder.resolved += QLatin1Char('/') + part;
    }
    return folder;
}

bool sameOutputFolder( const OutputFolder &a, const OutputFolder &b )
{
    namespace identity = output_dir_identity::detail;
    if( a.spelled == b.spelled ) return true;
    if( !a.existing.ok || !b.existing.ok ) return false;
    /* equal even if a running job creates the folder between the two look-ups */
    if( a.resolved == b.resolved ) return true;
    return a.missing == b.missing
        && identity::relationOf( a.existing, b.existing, identity::hostPathRules() ) == output_dir_identity::DirRelation::Same;
}

#ifdef Q_OS_WIN
/* The \\?\ form of a path, so a long one is not cut at 260 characters. */
std::wstring extendedPath( const QString &path )
{
    std::wstring native = QDir::toNativeSeparators( QDir::cleanPath( QFileInfo( path ).absoluteFilePath() ) ).toStdWString();
    if( native.compare( 0, 4, L"\\\\?\\" ) != 0 )
        native = native.compare( 0, 2, L"\\\\" ) == 0 ? L"\\\\?\\UNC\\" + native.substr( 2 ) : L"\\\\?\\" + native;
    return native;
}

QString handleFinalPath( HANDLE h )
{
    if( !h || h == INVALID_HANDLE_VALUE ) return QString();
    const DWORD needed = GetFinalPathNameByHandleW( h, nullptr, 0, FILE_NAME_NORMALIZED );
    if( needed == 0 ) return QString();
    std::vector<wchar_t> buf( needed + 1, L'\0' );
    const DWORD written = GetFinalPathNameByHandleW( h, buf.data(), needed, FILE_NAME_NORMALIZED );
    if( written == 0 || written >= needed ) return QString();
    return QString::fromWCharArray( buf.data(), static_cast<int>( written ) );
}
#else
bool removeChildrenPosixFd( int dirFd, const QString &relPrefix, QString *refused )
{
    int dupFd = ::dup( dirFd );
    if( dupFd < 0 )
    {
        if( refused && refused->isEmpty() ) *refused = relPrefix;
        return false;
    }
    DIR *dir = ::fdopendir( dupFd );
    if( !dir )
    {
        ::close( dupFd );
        if( refused && refused->isEmpty() ) *refused = relPrefix;
        return false;
    }
    bool whole = true;
    for( ;; )
    {
        errno = 0;
        struct dirent *ent = ::readdir( dir );
        if( !ent )
        {
            if( errno != 0 ) whole = false;
            break;
        }
        if( std::strcmp( ent->d_name, "." ) == 0 || std::strcmp( ent->d_name, ".." ) == 0 ) continue;
        const QString name = QFile::decodeName( ent->d_name );
        const QString rel = relPrefix.isEmpty() ? name : ( relPrefix + QLatin1Char('/') + name );
        struct stat st;
        if( ::fstatat( dirFd, ent->d_name, &st, AT_SYMLINK_NOFOLLOW ) != 0 || S_ISLNK( st.st_mode ) )
        {
            if( refused && refused->isEmpty() ) *refused = rel;
            whole = false;
            continue;
        }
        if( S_ISDIR( st.st_mode ) )
        {
            int subFd = ::openat( dirFd, ent->d_name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW );
            if( subFd < 0 )
            {
                if( refused && refused->isEmpty() ) *refused = rel;
                whole = false;
                continue;
            }
            const bool subOk = removeChildrenPosixFd( subFd, rel, refused );
            ::close( subFd );
            if( !subOk || ::unlinkat( dirFd, ent->d_name, AT_REMOVEDIR ) != 0 )
            {
                if( refused && refused->isEmpty() ) *refused = rel;
                whole = false;
            }
        }
        else if( ::unlinkat( dirFd, ent->d_name, 0 ) != 0 )
        {
            if( refused && refused->isEmpty() ) *refused = rel;
            whole = false;
        }
    }
    ::closedir( dir );
    return whole;
}
#endif

/* r12 (adversary 43d3a7f3 A2): a folder held while its entries are listed and deleted, so it cannot become a link
 * between a check and the walk. ONLY WINDOWS PINS THE FOLDER: the folder itself is opened (FILE_FLAG_OPEN_REPARSE_POINT:
 * a link is opened as itself, never followed) with read access and shared for reading only, so while it is held nobody
 * can rename or delete it, put a link in its place, or open it for writing to make it a link. held is false for a link,
 * a file, a missing path or a folder another process has open for writing; then nothing in it is deleted.
 * r14 (CoS G3 on PR 970, hub ruling 2026-12-05): on Linux and macOS this is a one-time lstat check (a symlink or anything
 * but a folder is refused), NOT a pin: a folder swapped for a symlink after the check is not stopped there. That gap is
 * OPEN under card=BATCH-POSIX-FOLDER-WALK-BY-FD-1 (a descriptor walk, with POSIX compile and run proof this Windows-built
 * PR cannot give). */
class FolderPin
{
public:
    explicit FolderPin( const QString &path )
    {
#ifdef Q_OS_WIN
        m_handle = CreateFileW( extendedPath( path ).c_str(), FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES, FILE_SHARE_READ,
                                nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr );
        BY_HANDLE_FILE_INFORMATION info;
        held = m_handle != INVALID_HANDLE_VALUE && GetFileInformationByHandle( m_handle, &info )
            && ( info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY ) != 0
            && ( info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT ) == 0;
#else
        const QFileInfo info( path );
        held = !info.isSymLink() && info.isDir();
#endif
    }
    ~FolderPin()
    {
#ifdef Q_OS_WIN
        if( m_handle != INVALID_HANDLE_VALUE ) CloseHandle( m_handle );
#endif
    }
    FolderPin( const FolderPin & ) = delete;
    FolderPin &operator=( const FolderPin & ) = delete;
    bool held = false;

private:
#ifdef Q_OS_WIN
    HANDLE m_handle = INVALID_HANDLE_VALUE;
#endif
};

/* r13 (CoS G4 on PR 970, adversary 87c40814 A2): a path a delete kept is never silent. It is logged, the first one
 * is named in *refused, and the result is false. */
bool keptPath( const QString &path, QString *refused, const char *why )
{
    qWarning().noquote() << QStringLiteral( "BatchManager: not deleted (%1): %2" )
                                .arg( QString::fromLatin1( why ), QDir::toNativeSeparators( path ) );
    if( refused && refused->isEmpty() ) *refused = path;
    return false;
}

/* r8 (adversary 15437f24 A1): a link of any kind (any reparse point on Windows) or an unreadable path; not a missing one */
bool isLinkOrUnknown( const QString &path )
{
#ifdef Q_OS_WIN
    const std::wstring native = extendedPath( path );
    const DWORD attributes = GetFileAttributesW( native.c_str() );
    if( attributes == INVALID_FILE_ATTRIBUTES )
    {
        const DWORD error = GetLastError();
        return error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND;
    }
    return ( attributes & FILE_ATTRIBUTE_REPARSE_POINT ) != 0;
#else
    return QFileInfo( path ).isSymLink();
#endif
}

/* r10 (adversary 27cc02ae A1): a job's files are jobs/<id>.json and jobs/<id>/ in the store. A link at jobs itself,
 * at the job's folder or at its document puts them behind it, so a delete there would land outside the store. The
 * store folder is the queue's own root (queue.json lives there) and is not asked. */
bool jobFilesCrossALink( const QString &storeDirectory, const QString &id )
{
    const QDir store( storeDirectory );
    for( const QString &part : { QStringLiteral("jobs"), QStringLiteral("jobs/%1").arg( id ), QStringLiteral("jobs/%1.json").arg( id ) } )
        if( isLinkOrUnknown( store.filePath( part ) ) ) return true;
    return false;
}

/* The CLI's own --export-format parser decides, so the queue and the child never disagree. */
bool isRenderedFormat( const QString &format )
{
    return batchExportFormatRequestFromString( format ).format != BatchExportFormat::Cdng;
}

} // namespace

struct BatchManager::ProofRunPin
{
#ifdef Q_OS_WIN
    HANDLE handle = INVALID_HANDLE_VALUE;
    QString finalPath;
    bool open( const QString &path )
    {
        close();
        handle = CreateFileW( extendedPath( path ).c_str(), FILE_READ_ATTRIBUTES,
                              FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                              FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr );
        if( handle == INVALID_HANDLE_VALUE ) return false;
        BY_HANDLE_FILE_INFORMATION info;
        if( !GetFileInformationByHandle( handle, &info )
         || ( info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY ) == 0
         || ( info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT ) != 0 )
        {
            close();
            return false;
        }
        finalPath = handleFinalPath( handle );
        if( finalPath.isEmpty() )
        {
            close();
            return false;
        }
        return true;
    }
    bool stillMatches( const QString & /*path*/ ) const
    {
        return handle != INVALID_HANDLE_VALUE
            && handleFinalPath( handle ).compare( finalPath, Qt::CaseInsensitive ) == 0;
    }
    void close()
    {
        if( handle != INVALID_HANDLE_VALUE )
        {
            CloseHandle( handle );
            handle = INVALID_HANDLE_VALUE;
        }
    }
    ~ProofRunPin() { close(); }
#else
    int fd = -1;
    dev_t dev = 0;
    ino_t ino = 0;
    bool open( const QString &path )
    {
        close();
        fd = ::open( QFile::encodeName( path ).constData(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW );
        if( fd < 0 ) return false;
        struct stat st;
        if( ::fstat( fd, &st ) != 0 || !S_ISDIR( st.st_mode )
         || st.st_uid != ::geteuid() || ( st.st_mode & 0777 ) != 0700 )
        {
            close();
            return false;
        }
        dev = st.st_dev;
        ino = st.st_ino;
        return true;
    }
    bool stillMatches( const QString &path ) const
    {
        if( fd < 0 ) return false;
        struct stat fst, lst;
        return ::fstat( fd, &fst ) == 0 && ::lstat( QFile::encodeName( path ).constData(), &lst ) == 0
            && fst.st_dev == dev && fst.st_ino == ino && lst.st_dev == dev && lst.st_ino == ino
            && !S_ISLNK( lst.st_mode );
    }
    void close()
    {
        if( fd >= 0 )
        {
            ::close( fd );
            fd = -1;
        }
    }
    ~ProofRunPin() { close(); }
#endif
};

BatchManager::ProofRun::ProofRun() = default;
BatchManager::ProofRun::~ProofRun() = default;
BatchManager::ProofRun::ProofRun( ProofRun && ) noexcept = default;
BatchManager::ProofRun &BatchManager::ProofRun::operator=( ProofRun && ) noexcept = default;

bool BatchManager::isLocalWindowsDriveType( unsigned int driveType )
{
#ifdef Q_OS_WIN
    static_assert( DRIVE_UNKNOWN == 0u && DRIVE_NO_ROOT_DIR == 1u && DRIVE_REMOVABLE == 2u
                && DRIVE_FIXED == 3u && DRIVE_REMOTE == 4u && DRIVE_CDROM == 5u && DRIVE_RAMDISK == 6u,
                   "Windows GetDriveTypeW constants mismatch" );
#endif
    return driveType == 2u /* DRIVE_REMOVABLE */
        || driveType == 3u /* DRIVE_FIXED */
        || driveType == 6u /* DRIVE_RAMDISK */;
}

bool BatchManager::isLocalPosixFilesystemType( const QByteArray &fsType )
{
    const QByteArray lower = fsType.trimmed().toLower();
    if( lower.isEmpty() ) return false;
    /* Fail-closed allowlist of known local POSIX filesystems so unknown or FUSE network mounts
     * (e.g. fuse.s3fs, fuse.gcsfuse, fuse.sshfs, fuse.rclone, nfs, cifs, 9p) are always rejected. */
    static const char *const kLocalFs[] = {
        "ext2", "ext3", "ext4", "xfs", "btrfs", "zfs",
        "apfs", "hfs", "hfs+", "tmpfs", "ramfs",
        "f2fs", "jfs", "reiserfs", "ufs", "ffs",
        "vfat", "exfat", "msdos", "ntfs", "ntfs3",
        "overlay", "overlayfs"
    };
    for( const char *local : kLocalFs )
        if( lower == local ) return true;
    return false;
}

bool BatchManager::isLocalNonNetworkPath( const QString &path )
{
    const QString trimmed = path.trimmed();
    if( trimmed.isEmpty() ) return false;
    /* Reject UNC paths (//server/share, \\server\share, //?/UNC/...) unconditionally on ALL platforms
     * (on POSIX QDir::fromNativeSeparators() preserves backslashes). */
    if( trimmed.startsWith( QStringLiteral("//") ) || trimmed.startsWith( QStringLiteral("\\\\") ) )
        return false;
    const QString cleaned = QDir::fromNativeSeparators( trimmed );
    if( cleaned.startsWith( QStringLiteral("//") ) ) return false;
#ifdef Q_OS_WIN
    const QString native = QDir::toNativeSeparators( QDir::cleanPath( QFileInfo( trimmed ).absoluteFilePath() ) );
    if( native.startsWith( QStringLiteral("\\\\") ) ) return false;
    /* Walk up to an existing ancestor if path does not yet exist so GetVolumePathNameW succeeds. */
    QString probe = native;
    while( !probe.isEmpty() && !QFileInfo::exists( probe ) )
    {
        const QString parent = QFileInfo( probe ).path();
        if( parent == probe ) break;
        probe = parent;
    }
    const std::wstring probeW = QDir::toNativeSeparators( probe.isEmpty() ? native : probe ).toStdWString();
    std::vector<wchar_t> volBuf( probeW.size() + MAX_PATH + 16, L'\0' );
    const wchar_t *rootPtr = nullptr;
    std::wstring driveRoot;
    if( GetVolumePathNameW( probeW.c_str(), volBuf.data(), static_cast<DWORD>( volBuf.size() ) ) )
    {
        rootPtr = volBuf.data();
    }
    else if( probe.size() >= 2 && probe.at( 1 ) == QLatin1Char(':') )
    {
        driveRoot = ( probe.left( 2 ) + QLatin1Char('\\') ).toStdWString();
        rootPtr = driveRoot.c_str();
    }
    else
    {
        return false;
    }
    return isLocalWindowsDriveType( static_cast<unsigned int>( GetDriveTypeW( rootPtr ) ) );
#else
    /* On POSIX, resolve the mount via QStorageInfo and reject network filesystems (nfs/cifs/smb/sshfs/9p/etc.). */
    QString probe = QDir::cleanPath( QFileInfo( trimmed ).absoluteFilePath() );
    while( !probe.isEmpty() && !QFileInfo::exists( probe ) )
    {
        const QString parent = QFileInfo( probe ).path();
        if( parent == probe ) break;
        probe = parent;
    }
    const QStorageInfo storage( probe );
    if( !storage.isValid() ) return false;
    return isLocalPosixFilesystemType( storage.fileSystemType() );
#endif
}

BatchManager::BatchManager( const QString &storeDirectory, QObject *parent )
    : QObject( parent )
    , m_store( storeDirectory )
{
    connect( &m_pool, &BatchWorkerPool::jobEvent, this, &BatchManager::onJobEvent );
    connect( &m_pool, &BatchWorkerPool::jobFinished, this, &BatchManager::onJobFinished );
    connect( &m_pool, &BatchWorkerPool::jobLog, this, [this]( const QString &id, const QString &line ) {
        m_lastLog.insert( id, line );
        emit jobLog( id, line );
    } );
}

/* Delete ONLY the contents of our exclusive runDir while holding its exclusive pin, then release the pin
 * and remove the now-empty runDir itself. Only removes `.mlvapp-gpu-proof` if WE created it and it is empty. */
void BatchManager::cleanupExclusiveProofRunDir( const QString &base, const QString &runRoot,
                                                std::unique_ptr<ProofRunPin> pin,
                                                bool createdScratchParent, QString *refusedOut )
{
    if( runRoot.isEmpty() ) return;
    if( !pin || !pin->stillMatches( runRoot )
     || gpu_export_proof::hasLinkedAncestorOrSelf( base )
     || gpu_export_proof::hasLinkedAncestorOrSelf( runRoot ) )
    {
        if( refusedOut ) *refusedOut = gpu_export_proof::hasLinkedAncestorOrSelf( base ) ? base : runRoot;
        if( pin ) pin->close();
        return;
    }

    QString refused;
    bool childrenRemoved = true;
#ifdef Q_OS_WIN
    /* Delete all children inside runRoot WHILE pin->handle stays open (preventing runRoot rename/replace). */
    const QFileInfoList entries = QDir( runRoot ).entryInfoList(
        QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot );
    for( const QFileInfo &entry : entries )
    {
        const QString ep = entry.filePath();
        if( gpu_export_proof::isLinkOrReparsePoint( ep ) )
        {
            if( refused.isEmpty() ) refused = ep;
            childrenRemoved = false;
        }
        else if( entry.isDir() )
        {
            if( !BatchManager::removeFolderKeepingLinks( ep, &refused ) ) childrenRemoved = false;
        }
        else if( !DeleteFileW( extendedPath( ep ).c_str() ) && QFileInfo::exists( ep ) )
        {
            if( refused.isEmpty() ) refused = ep;
            childrenRemoved = false;
        }
    }
    const bool stillAnchored = pin->stillMatches( runRoot );
    pin->close();
    if( childrenRemoved && stillAnchored && !gpu_export_proof::hasLinkedAncestorOrSelf( runRoot ) )
    {
        if( !RemoveDirectoryW( extendedPath( runRoot ).c_str() ) && QFileInfo::exists( runRoot ) )
        {
            if( refused.isEmpty() ) refused = runRoot;
            childrenRemoved = false;
        }
    }
    else if( !stillAnchored )
    {
        if( refused.isEmpty() ) refused = runRoot;
        childrenRemoved = false;
    }
#else
    childrenRemoved = removeChildrenPosixFd( pin->fd, runRoot, &refused );
    const bool stillAnchored = pin->stillMatches( runRoot );
    pin->close();
    if( childrenRemoved && stillAnchored && !gpu_export_proof::hasLinkedAncestorOrSelf( runRoot ) )
    {
        if( ::rmdir( QFile::encodeName( runRoot ).constData() ) != 0 && QFileInfo::exists( runRoot ) )
        {
            if( refused.isEmpty() ) refused = runRoot;
            childrenRemoved = false;
        }
    }
    else if( !stillAnchored )
    {
        if( refused.isEmpty() ) refused = runRoot;
        childrenRemoved = false;
    }
#endif

    if( childrenRemoved && createdScratchParent && !base.isEmpty()
     && !gpu_export_proof::hasLinkedAncestorOrSelf( base ) )
        QDir().rmdir( base ); /* only succeeds if empty and only when we created it */

    if( refusedOut && !refused.isEmpty() ) *refusedOut = refused;
}

void BatchManager::cleanupExclusiveProofRunDirAsync( const QString &base, const QString &runRoot,
                                                     std::unique_ptr<ProofRunPin> pin,
                                                     bool createdScratchParent )
{
    if( runRoot.isEmpty() || !pin ) return;
    /* Never run recursive scratch deletion synchronously on the GUI/main thread: if destroyed unclaimed
     * on the UI thread, offload to a short-lived self-deleting background thread owning pin exclusively. */
    QCoreApplication *app = QCoreApplication::instance();
    const bool onGuiThread = app && QThread::currentThread() == app->thread();
    if( !onGuiThread )
    {
        cleanupExclusiveProofRunDir( base, runRoot, std::move( pin ), createdScratchParent, nullptr );
        return;
    }
    struct DetachedCleanup { std::unique_ptr<ProofRunPin> pin; };
    auto state = std::make_shared<DetachedCleanup>();
    state->pin = std::move( pin );
    QThread *t = QThread::create( [base, runRoot, createdScratchParent, state]() {
        cleanupExclusiveProofRunDir( base, runRoot, std::move( state->pin ), createdScratchParent, nullptr );
    } );
    QObject::connect( t, &QThread::finished, t, &QObject::deleteLater );
    t->start();
}

BatchManager::~BatchManager()
{
    if( m_verifyCancelled ) m_verifyCancelled->store( true, std::memory_order_release );
    /* Stop all children (including any running verification CPU/GPU child) FIRST and confirm every
     * process & process tree exited before unlinking our exclusive runDir. */
    m_pool.disconnect( this );
    const bool allChildrenStopped = m_pool.stopAndWaitAll( 3000 );
    if( m_gateRefreshThread )
    {
        QThread *gt = m_gateRefreshThread;
        m_gateRefreshThread = nullptr;
        gt->disconnect( this );
        connect( gt, &QThread::finished, gt, &QObject::deleteLater );
        if( gt->wait( 3000 ) ) delete gt;
    }
    if( m_proofRun.workerThread )
    {
        QThread *thread = m_proofRun.workerThread;
        m_proofRun.workerThread = nullptr;
        thread->disconnect( this );
        /* Bound wait so a stalled I/O syscall or nvidia-smi never deadlocks window shutdown; the worker
         * exclusively owns any ProofRunPin (m_proofRun.runDirPin is null while a worker runs), its result
         * RAII destructor cleans up any unclaimed runDir when dropped, and the thread self-deletes via
         * deleteLater if it outlives the 3 s bound. */
        connect( thread, &QThread::finished, thread, &QObject::deleteLater );
        if( thread->wait( 3000 ) ) delete thread;
    }
    /* Only clean up runDir if every child process confirmed exit; if a child survived timeout, preserve
     * scratch so we never unlink under a live process. */
    if( allChildrenStopped && !m_proofRun.cleaned && !m_proofRun.root.isEmpty() && m_proofRun.runDirPin )
    {
        const QString base = m_proofRun.base;
        const QString root = m_proofRun.root;
        const bool createdParent = m_proofRun.createdScratchParent;
        struct ShutdownCleanup { std::unique_ptr<ProofRunPin> pin; };
        auto state = std::make_shared<ShutdownCleanup>();
        state->pin = std::move( m_proofRun.runDirPin );
        QThread *cleanup = QThread::create( [base, root, createdParent, state]() {
            cleanupExclusiveProofRunDir( base, root, std::move( state->pin ), createdParent, nullptr );
        } );
        connect( cleanup, &QThread::finished, cleanup, &QObject::deleteLater );
        cleanup->start();
        if( cleanup->wait( 3000 ) ) delete cleanup;
    }
    else if( !allChildrenStopped && !m_proofRun.cleaned && !m_proofRun.root.isEmpty() )
    {
        qWarning().noquote() << "BatchManager: preserving GPU verification scratch folder on shutdown because a child process did not confirm exit:"
                             << QDir::toNativeSeparators( m_proofRun.root );
    }
}

/* Deletes a folder and its contents but never through a link: a link inside stays, and so does its folder.
 * r12 (adversary 43d3a7f3 A2): on Windows each folder is pinned before it is listed and stays pinned while its entries
 * go, so a folder swapped for a link after the caller's check is refused, not walked. Its parent is still pinned while
 * it is removed (the recursion), and a folder is removed only after its own pin is released. On Linux and macOS each
 * folder gets only FolderPin's one-time lstat check (r14: the descriptor walk is OPEN, card=BATCH-POSIX-FOLDER-WALK-BY-FD-1).
 * r13 (CoS G4, adversary 87c40814 A2): nothing kept is silent. A refused folder, a link kept inside, a file that cannot
 * be deleted and a folder that cannot be removed are each logged, *refused names the first, and the result is false;
 * a missing folder is nothing to delete, not a refusal. */
bool BatchManager::removeFolderKeepingLinks( const QString &folder, QString *refused )
{
    bool whole = true;
    {
        const FolderPin pin( folder );
        if( !pin.held )
        {
            if( !isLinkOrUnknown( folder ) && !QFileInfo::exists( folder ) ) return true;
            return keptPath( folder, refused, "a link, not a folder, or open in another program" );
        }
        const QFileInfoList entries = QDir( folder ).entryInfoList( QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot );
        for( const QFileInfo &entry : entries )
        {
            if( isLinkOrUnknown( entry.filePath() ) )
                whole = keptPath( entry.filePath(), refused, "a link or unreadable, kept with its folder" ) && whole;
            else if( entry.isDir() ) whole = removeFolderKeepingLinks( entry.filePath(), refused ) && whole;
            else if( !QFile::remove( entry.filePath() ) && QFileInfo::exists( entry.filePath() ) )
                whole = keptPath( entry.filePath(), refused, "in use or read-only" ) && whole;
        }
    }
    if( !QDir().rmdir( folder ) && whole && QFileInfo::exists( folder ) )
        whole = keptPath( folder, refused, "the folder could not be removed" );
    return whole;
}

QString BatchManager::defaultStoreDirectory()
{
    return QDir( QStandardPaths::writableLocation( QStandardPaths::AppDataLocation ) ).filePath( QStringLiteral("batch-queue") );
}

bool BatchManager::renderedJobsAllowed()
{
    auto store = automation_settings::openAppSettings();
    return store->value( QStringLiteral("batchQueue/renderedJobsAllowed"), false ).toBool();
}

void BatchManager::setRenderedJobsAllowed( bool allowed )
{
    auto store = automation_settings::openAppSettings();
    store->setValue( QStringLiteral("batchQueue/renderedJobsAllowed"), allowed );
}

bool BatchManager::loadQueue( QString *error )
{
    /* sol A5: queue.json is rewritten whole on every change, so two windows that both loaded it would each save
     * their own stale list and drop the other's jobs. The first window to open the queue owns it; QLockFile
     * clears a lock whose process has died, so a crash does not lock the queue for good. */
    QDir().mkpath( m_store.directory() );
    m_lock = std::make_unique<QLockFile>( QDir( m_store.directory() ).filePath( QStringLiteral("queue.lock") ) );
    m_lock->setStaleLockTime( 0 );
    m_readOnly = !m_lock->tryLock( 0 );
    QString loadError;
    const bool ok = m_store.load( &loadError );
    emit queueChanged();
    if( m_readOnly )
    {
        if( error ) *error = tr( "The batch queue is open in another MLV App window. This window shows it read-only; "
                                 "add, start and change jobs in the other window." );
        return false;
    }
    if( !ok )
    {
        /* sol r4b A4: a queue file that exists but cannot be read still holds jobs. Saving this window's empty
         * list would erase them, so the window changes nothing until the file is readable again. */
        m_readOnly = true;
        m_loadFailed = true;
        if( error ) *error = tr( "%1. This window will not change the batch queue, so the saved queue stays as it "
                                 "is; fix or move %2 and reopen MLV App." ).arg( loadError, m_store.queueFilePath() );
    }
    return ok;
}

bool BatchManager::refuseIfReadOnly( QString *error ) const
{
    if( !m_readOnly ) return false;
    if( error ) *error = m_loadFailed
        ? tr( "The saved batch queue could not be read, so this window does not change it." )
        : tr( "The batch queue is open in another MLV App window; change it there." );
    return true;
}

QString BatchManager::absoluteDestination( const QString &outputPath ) const
{
    /* sol r3 A2: the child runs in its program's directory (BatchWorkerPool::start), so a relative destination
     * means that directory, not this process's. outputFolderOf then decides which folder it is on disk. */
    const QString base = QFileInfo( m_pool.program() ).absolutePath();
    return QDir::cleanPath( QDir( base ).absoluteFilePath( QDir::fromNativeSeparators( outputPath ) ) );
}

bool BatchManager::hasClaimedOutput( const QueuedJob &q )
{
    /* INAPP-BATCH-SPLIT-C-GUI-1 (sol r8b A3): a job that has started keeps its claim when it is resumed (Queued
     * again) or retried (its run progress cleared): its frames are still on disk. */
    if( q.outputClaimed ) return true;
    switch( q.state )
    {
    case QueuedJobState::Running:
    case QueuedJobState::Done:
        return true;
    /* r17 (opus key3 B1): a job paused while still Queued never launched and wrote nothing. A Paused job owns its output
     * only once it launched (outputClaimed, set before the child starts; a saved running entry reloads with it) or
     * has frames done. */
    case QueuedJobState::Paused:
    case QueuedJobState::Failed:
    case QueuedJobState::Cancelled:
        return q.framesDone > 0;
    case QueuedJobState::Queued:
        return false;
    }
    return true;
}

QString BatchManager::outputCollision( const BatchJob &job, QString *otherJobName, bool atLaunch ) const
{
    /* INAPP-BATCH-SPLIT-C-GUI-1 r4 B2 (adversary r2 A1): names and destinations compare as Windows makes folders of
     * them, with the engine's own key (trailing dots and spaces dropped, case folded), so "shot", "shot." and
     * "SHOT. ." in "D:/out" or "D:/out." are one folder.
     * r7 (adversary ef38a20a A1): destinations compare as folders on disk (sameOutputFolder). Add and launch both
     * come through here, so jobs read from queue.json do too. The disk is asked only when a name matches. */
    /* r10 (adversary 3f4120a7 A1): a clip writes into <destination>/<output name>, and a link there (B/shot -> A/shot)
     * joins two clips' folders even when the destinations differ. So the clips' own folders are compared too. */
    /* r12 (adversary 43d3a7f3 A1): the key only says which names may be one folder. The disk is asked by the names the
     * children really write (<destination>/<output name>), so a link the folded key does not spell (CLIP on a
     * case-sensitive volume, KELVIN SIGN on NTFS) is still found. */
    QHash<QString, bool> sameFolder; /* "<other destination>\n<my name>\n<other name>" -> does it write this job's folder? */
    auto writesHere = [&]( const QString &otherPath, const QString &myName, const QString &otherName ) {
        const QString other = absoluteDestination( otherPath );
        const QString cacheKey = other + QLatin1Char('\n') + myName + QLatin1Char('\n') + otherName;
        const auto known = sameFolder.constFind( cacheKey );
        if( known != sameFolder.constEnd() ) return known.value();
        const QString mine = absoluteDestination( job.outputPath );
        const bool same = sameOutputFolder( outputFolderOf( mine ), outputFolderOf( other ) )
            || sameOutputFolder( outputFolderOf( mine + QLatin1Char('/') + myName ), outputFolderOf( other + QLatin1Char('/') + otherName ) );
        sameFolder.insert( cacheKey, same );
        return same;
    };
    QHash<QString, QString> names; /* key -> this job's own output name (fromJson refuses two clips with one key) */
    for( int i = 0; i < job.clips.size(); ++i )
    {
        const QString name = batch_job::outputNameFor( job, i, nullptr );
        names.insert( batch_job::windowsFolderKey( name ), name );
    }
    /* r17 (sol S2, pass17-A2): a launching job that already owns its output (it wrote there before) is blocked only by
     * other owners; a job that never wrote, earlier in the queue or not, is refused at its own launch instead. */
    bool selfClaimed = false;
    if( atLaunch )
        for( const QueuedJob &q : m_store.jobs() )
            if( BatchJobStore::sameJobId( q.job.id, job.id ) ) selfClaimed = hasClaimedOutput( q );
    bool pastSelf = false;
    for( const QueuedJob &q : m_store.jobs() )
    {
        if( BatchJobStore::sameJobId( q.job.id, job.id ) ) /* r5 A3 sibling */
        {
            pastSelf = true;
            continue;
        }
        /* sol r6 A2: at launch a later job counts once it has written (it was moved behind this one, or ran
         * before it); a later job still waiting is refused at its own launch instead. */
        if( atLaunch && !hasClaimedOutput( q ) && ( pastSelf || selfClaimed ) ) continue;
        for( int i = 0; i < q.job.clips.size(); ++i )
        {
            const QString name = batch_job::outputNameFor( q.job, i, nullptr );
            const QString key = name.isEmpty() ? QString() : batch_job::windowsFolderKey( name );
            if( !name.isEmpty() && names.contains( key ) )
            {
                if( !writesHere( q.job.outputPath, names.value( key ), name ) ) continue; /* r10 A1: each name is its own folder */
                if( otherJobName ) *otherJobName = q.job.name.isEmpty() ? q.job.id : q.job.name;
                return name;
            }
        }
    }
    return QString();
}

QString BatchManager::occupiedClipFolder( const BatchJob &job ) const
{
    const QString destination = absoluteDestination( job.outputPath );
    for( int i = 0; i < job.clips.size(); ++i )
    {
        const QString name = batch_job::outputNameFor( job, i, nullptr );
        if( name.isEmpty() ) continue; /* the child refuses it before it writes */
        const QString folder = QDir( destination ).filePath( name );
        const QFileInfo info( folder ); /* a link is followed: the child writes where it points */
        if( !info.exists() ) continue;
        /* a file where the folder goes, or a folder with any entry, hidden ones included */
        if( !info.isDir() || !QDir( folder ).entryList( QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot ).isEmpty() )
            return folder;
    }
    return QString();
}

bool BatchManager::addJob( const BatchJob &job, qint64 estimatedFrames, QString *error, bool gpuExport )
{
    /* sol r4b A10: the window writes a new job's receipts under jobs/<id> before it asks. A refused job takes
     * them back out, so no refusal (read-only, validation, collision) leaves files the queue does not list.
     * Only a new id: the files of a job the queue holds are never touched. */
    /* r5 A3: "known" ignores case and counts entries kept verbatim, whose files share the folder on Windows */
    const bool knownId = job.id.isEmpty() || m_store.idInUse( job.id );
    if( addJobChecked( job, estimatedFrames, error, gpuExport ) ) return true;
    if( !knownId ) discardJobFiles( job.id );
    return false;
}

bool BatchManager::addJobChecked( const BatchJob &job, qint64 estimatedFrames, QString *error, bool gpuExport )
{
    if( refuseIfReadOnly( error ) ) return false;
    if( isRenderedFormat( job.exportFormat ) && !renderedJobsAllowed() )
    {
        if( error ) *error = tr( "Rendered-video jobs are not enabled in the batch queue yet: they wait for the "
                                 "receipt parity check (MLVApp --receipt-parity) to pass. Use the Export dialog "
                                 "for rendered video, or queue CinemaDNG." );
        return false;
    }
    if( job.outputPath.isEmpty() )
    {
        if( error ) *error = tr( "Choose a destination folder first." );
        return false;
    }
    /* The child reads the job back through batch_job::fromJson, so refuse here what it would refuse there
     * (two clips with one output name, a bad field) instead of queueing a job that can only fail. */
    {
        BatchJob checked;
        if( !batch_job::fromJson( batch_job::toJson( job ), &checked, error ) ) return false;
    }
    QString otherJob;
    const QString clash = outputCollision( job, &otherJob );
    if( !clash.isEmpty() )
    {
        if( error ) *error = tr( "'%1' is already the output of queued job '%2' in %3; pick another name rule "
                                 "(for example with {index}) or destination." ).arg( clash, otherJob, job.outputPath );
        return false;
    }
    if( !m_store.add( job, estimatedFrames, error ) ) return false;
    QueuedJob *q = m_store.find( job.id );
    q->gpuExport = gpuExport && !isRenderedFormat( job.exportFormat );
    if( !m_store.writeJobFile( *q, error ) )
    {
        m_store.remove( job.id );
        discardJobFiles( job.id );
        return false;
    }
    /* sol A4: an accepted job must survive a restart. If queue.json cannot be written, take the job back out
     * and say so instead of reporting success for a job that disappears on reopen.
     * INAPP-BATCH-SPLIT-C-GUI-1 r4 B1 (adversary r2 A3): the save is tried without telling anyone, and the job is
     * taken back out before persistFailed goes out. A listener (the window's warning runs an event loop, where a
     * finishing job calls schedule()) so never sees, and never launches, a job that was not accepted. */
    QString saveError;
    if( !trySave( &saveError ) )
    {
        m_store.remove( job.id );
        discardJobFiles( job.id );
        trySave( nullptr );
        if( error ) *error = saveError;
        emit persistFailed( saveError );
        return false;
    }
    emit queueChanged();
    schedule();
    return true;
}

void BatchManager::removeJob( const QString &id )
{
    if( m_readOnly ) return;
    if( m_pool.isRunning( id ) ) return; /* stop it first */
    const int index = m_store.indexOf( id );
    if( index < 0 ) return;
    /* r8 (adversary 15437f24 A1): a job whose folder is a link stays listed, and its row says why.
     * r10 (adversary 27cc02ae A1): so does one whose jobs folder or document is a link. */
    const QString folder = QDir( m_store.directory() ).filePath( QStringLiteral("jobs/%1").arg( m_store.at( index ).job.id ) );
    if( jobFilesCrossALink( m_store.directory(), m_store.at( index ).job.id ) )
    {
        const QString message = tr( "Not removed: %1, its folder or its jobs folder is a link or cannot be read. "
                                    "Remove the link, then the job." )
                                    .arg( QDir::toNativeSeparators( folder ) );
        m_store.find( id )->message = message;
        persist();
        emit jobChanged( id );
        /* r14 (adversary 734e7bc0 A4, CoS G4 on PR 970): logged and announced like every other refused delete */
        qWarning().noquote() << "BatchManager:" << message;
        emit jobFilesKept( id, message );
        return;
    }
    /* sol r3 A3: queue.json is saved without the job first; only then are its job document and receipts
     * deleted. If the save fails the job stays in the queue with its files, so a restart never reloads a row
     * whose receipt is gone. */
    const QueuedJob removed = m_store.at( index );
    m_store.remove( id );
    /* r4 B1 sibling: the job is back in place before anyone hears the save failed, so nobody sees the queue
     * without it (a scheduler run from the warning would otherwise drop its output claim). */
    QString saveError;
    if( !trySave( &saveError ) )
    {
        m_store.insert( index, removed );
        emit persistFailed( saveError );
        emit queueChanged();
        return;
    }
    discardJobFiles( id );
    emit queueChanged();
}

void BatchManager::discardJobFiles( const QString &id )
{
    /* r6 (adversary b5b3d699 A4): an id that is not one plain name ("." or "..") names a folder other jobs share. */
    if( !BatchJobStore::isSafeJobId( id ) ) return;
    /* r4 B1: never delete a job document or receipts a running child reads. */
    if( m_pool.isRunning( id ) ) return;
    /* r5 A3 (adversary 09c50a6c A3): nor files another entry still names. jobs/a and jobs/A are one folder on
     * Windows, so an id still in use, ignoring case (a listed job, or an entry kept verbatim), keeps them. */
    if( m_store.idInUse( id ) ) return;
    /* r13 (CoS G4 on PR 970): every refusal below is logged and announced (jobFilesKept), never silent. */
    const QDir storeFolder( m_store.directory() );
    const QString jobsFolder = storeFolder.filePath( QStringLiteral("jobs") );
    const QString jobFolder = storeFolder.filePath( QStringLiteral("jobs/%1").arg( id ) );
    QString refused;
    /* r8 (adversary 15437f24 A1): never through a link, at the job's folder or anywhere below it.
     * r10 (adversary 27cc02ae A1): nor at jobs itself or the job document; then nothing is deleted. */
    if( jobFilesCrossALink( m_store.directory(), id ) ) refused = jobFolder;
    else
    {
        const QString document = m_store.jobFilePath( id );
        /* r12 (adversary 43d3a7f3 A2): on Windows jobs is pinned while the job's files go, so it cannot become a link
         * after that check; the job's folder is pinned by removeFolderKeepingLinks itself. On Windows the store folder
         * above it cannot be renamed or replaced while this window holds queue.lock open inside it (QLockFile keeps its
         * handle). On Linux and macOS jobs, the job's folder and the store get only one-time checks (r14: OPEN,
         * card=BATCH-POSIX-FOLDER-WALK-BY-FD-1). A missing jobs folder holds nothing to delete. */
        const FolderPin jobs( jobsFolder );
        if( jobs.held )
        {
            if( !QFile::remove( document ) && QFileInfo::exists( document ) ) keptPath( document, &refused, "in use or read-only" );
            removeFolderKeepingLinks( jobFolder, &refused );
        }
        else if( isLinkOrUnknown( jobsFolder ) || QFileInfo::exists( jobsFolder ) )
            keptPath( jobsFolder, &refused, "a link, not a folder, or open in another program" );
    }
    if( refused.isEmpty() ) return;
    const QString message = tr( "The files of job %1 were kept: %2 could not be deleted (a link, not a folder, or in use "
                                "by another program). Delete it by hand once nothing uses it." )
                                .arg( id, QDir::toNativeSeparators( refused ) );
    qWarning().noquote() << "BatchManager:" << message;
    emit jobFilesKept( id, message );
}

void BatchManager::moveJob( const QString &id, int delta )
{
    if( m_readOnly ) return;
    if( !m_store.move( id, delta ) ) return;
    /* r4 B1 sibling: queue order decides launch order and who claims an output first (outputCollision), so a move
     * that cannot be saved is undone before the warning, never left live in this window only. */
    QString saveError;
    if( !trySave( &saveError ) )
    {
        m_store.move( id, -delta );
        emit persistFailed( saveError );
    }
    emit queueChanged();
}

void BatchManager::pauseJob( const QString &id )
{
    if( m_readOnly ) return;
    QueuedJob *q = m_store.find( id );
    if( !q ) return;
    if( q->state == QueuedJobState::Running )
    {
        m_stopIntent.insert( id, StopIntent::Pause );
        m_pool.stop( id );
        return; /* onJobFinished settles the state */
    }
    if( q->state == QueuedJobState::Queued )
    {
        q->state = QueuedJobState::Paused;
        persist();
        emit jobChanged( id );
    }
}

void BatchManager::resumeJob( const QString &id )
{
    if( m_readOnly ) return;
    QueuedJob *q = m_store.find( id );
    if( !q || q->state != QueuedJobState::Paused ) return;
    /* A CDNG job picks up from the frames already written. sol A9: frame progress is not persisted, so a job
     * that was running when the window closed comes back Paused with framesDone 0; resume regardless, since
     * --resume with nothing on disk simply exports from the start, and it re-exports the frames a stop may
     * have left half-written (BatchRunner's resume tail).
     * r17 (opus key3 B1): only a job that launched resumes. The runner's resume counts every frame file name already
     * in the folder as done, so a job that never launched (paused while Queued) would take frames an earlier export
     * left there as its own; it starts from the first frame, and its first launch refuses a folder that holds files. */
    const bool claimed = hasClaimedOutput( *q );
    if( !isRenderedFormat( q->job.exportFormat ) && q->job.resume != claimed )
    {
        q->job.resume = claimed;
        QString error;
        m_store.writeJobFile( *q, &error );
    }
    if( claimed ) q->outputClaimed = true; /* sol r8b A3: Queued again, still the owner */
    q->state = QueuedJobState::Queued;
    persist();
    emit jobChanged( id );
    schedule();
}

void BatchManager::cancelJob( const QString &id )
{
    if( m_readOnly ) return;
    QueuedJob *q = m_store.find( id );
    if( !q || BatchJobStore::isFinished( q->state ) ) return;
    if( q->state == QueuedJobState::Running )
    {
        m_stopIntent.insert( id, StopIntent::Cancel );
        m_pool.stop( id );
        return;
    }
    q->state = QueuedJobState::Cancelled;
    persist();
    emit jobChanged( id );
}

void BatchManager::retryJob( const QString &id )
{
    if( m_readOnly ) return;
    QueuedJob *q = m_store.find( id );
    if( !q || !( q->state == QueuedJobState::Failed || q->state == QueuedJobState::Cancelled ) ) return;
    if( hasClaimedOutput( *q ) ) q->outputClaimed = true; /* sol r8b A3: resetRun clears framesDone, not the claim */
    BatchJobStore::resetRun( q );
    q->state = QueuedJobState::Queued;
    persist();
    emit jobChanged( id );
    schedule();
}

void BatchManager::startQueue()
{
    if( m_readOnly || m_proofRun.active ) return;
    m_gpuLaunchRefreshGen = 0; /* every queue start must get a fresh off-thread launch check */
    m_queueRunning = true;
    emit queueChanged();
    schedule();
}

void BatchManager::pauseQueue()
{
    m_queueRunning = false;
    m_gpuLaunchRefreshPending = false;
    for( const QueuedJob &q : m_store.jobs() )
        if( q.state == QueuedJobState::Running ) pauseJob( q.job.id );
    emit queueChanged();
}

void BatchManager::cancelAll()
{
    m_queueRunning = false;
    m_gpuLaunchRefreshPending = false;
    QStringList ids;
    for( const QueuedJob &q : m_store.jobs() ) ids << q.job.id;
    for( const QString &id : ids ) cancelJob( id );
    emit queueChanged();
}

void BatchManager::clearFinished()
{
    QStringList ids;
    /* r15 (adversary c169d8ed A10): "finished" is the queue's one classifier, so a Failed row goes too. */
    for( const QueuedJob &q : m_store.jobs() )
        if( BatchJobStore::isFinished( q.state ) ) ids << q.job.id;
    for( const QString &id : ids ) removeJob( id );
}

void BatchManager::schedule()
{
    if( !m_queueRunning || m_proofRun.active ) return;
    while( m_pool.hasFreeSlot() )
    {
        /* IN-APP-BATCH-GPU-EXPORT-GATE-1: at most one GPU export job runs at a time, and ZERO
         * synchronous nvidia-smi or binary hashing ever runs on the GUI thread. If a queued job
         * requests GPU and no fresh off-thread refresh has completed for this launch pass, let any
         * eligible non-GPU job use free slots while triggering refreshGpuGateAsync(true); once it
         * finishes, schedule() re-enters and passes that single resolved decision straight into launch(). */
        QString id;
        bool needGpuGateRefresh = false;
        bool resolvedAllowGpu = false;
        QString resolvedFallbackReason;
        QString resolvedPinnedDll;
        QString resolvedPinnedDllSha256;
        QString resolvedPinnedGpuUuid;
        const bool gpuBusy = m_pool.hasRunningGpuJob();
        const bool hasFreshLaunchGate = m_gateSnapshot.ready
                                     && m_gpuLaunchRefreshGen == m_gpuGateRefreshGen
                                     && m_gpuGateRefreshGen > 0;
        for( const QueuedJob &q : m_store.jobs() )
        {
            if( q.state != QueuedJobState::Queued ) continue;
            const bool wantsGpu = q.gpuExport && !isRenderedFormat( q.job.exportFormat );
            if( wantsGpu )
            {
                if( gpuBusy && cachedGpuGateSnapshot().allowed )
                    continue; /* at most 1 GPU job at a time; wait until the running GPU job finishes before probing */
                if( !hasFreshLaunchGate )
                {
                    needGpuGateRefresh = true;
                    continue;
                }
                const GpuGateSnapshot snap = cachedGpuGateSnapshot();
                if( gpuBusy && snap.allowed )
                    continue;
                resolvedAllowGpu = snap.allowed && !gpuBusy;
                resolvedFallbackReason = snap.reason;
                resolvedPinnedDll = resolvedAllowGpu ? snap.pinnedDllPath : QString();
                resolvedPinnedDllSha256 = resolvedAllowGpu ? snap.pinnedDllSha256 : QString();
                resolvedPinnedGpuUuid = resolvedAllowGpu ? snap.pinnedGpuUuid : QString();
            }
            id = q.job.id;
            break;
        }
        if( id.isEmpty() )
        {
            if( needGpuGateRefresh )
            {
                m_gpuLaunchRefreshPending = true;
                refreshGpuGateAsync( true );
            }
            break;
        }
        QueuedJob *q = m_store.find( id );
        const bool launchedWantsGpu = q->gpuExport && !isRenderedFormat( q->job.exportFormat );
        if( launchedWantsGpu )
            m_gpuLaunchRefreshGen = 0; /* consume per GPU launch so next GPU job gets a fresh off-thread check */
        if( !launch( q, resolvedAllowGpu, resolvedFallbackReason,
                     resolvedPinnedDll, resolvedPinnedGpuUuid, resolvedPinnedDllSha256 ) )
            continue; /* launch marked it Failed; try the next one */
    }
    bool anyActive = false;
    for( const QueuedJob &q : m_store.jobs() )
        if( q.state == QueuedJobState::Queued || q.state == QueuedJobState::Running ) anyActive = true;
    if( !anyActive && m_pool.runningCount() == 0 && !m_gpuLaunchRefreshPending )
    {
        m_queueRunning = false; /* the queue ran dry */
        emit queueChanged();
    }
}

bool BatchManager::launch( QueuedJob *job, bool allowGpu, const QString &gpuFallbackReason,
                           const QString &pinnedDll, const QString &pinnedGpuUuid,
                           const QString &pinnedDllSha256 )
{
    if( hasClaimedOutput( *job ) ) job->outputClaimed = true; /* sol r8b A3 */
    BatchJobStore::resetRun( job );
    QString error;
    /* sol A10: addJob is not the only way in; a queue.json written by hand or by an older build can hold a
     * rendered job. Refuse it at launch too, while rendered jobs are off. */
    if( isRenderedFormat( job->job.exportFormat ) && !renderedJobsAllowed() )
    {
        job->state = QueuedJobState::Failed;
        job->message = tr( "Rendered-video jobs are not enabled in the batch queue yet (receipt parity check)." );
        persist();
        emit jobChanged( job->job.id );
        return false;
    }
    /* sol r3 A2: addJob is not the only way in either; two jobs read from queue.json can share an output.
     * Refuse the later one at launch, before it writes over the earlier one's frames. */
    QString otherJob;
    const QString clash = outputCollision( job->job, &otherJob, true );
    if( !clash.isEmpty() )
    {
        job->state = QueuedJobState::Failed;
        job->message = tr( "'%1' is also the output of queued job '%2' in %3; remove one of them or change its "
                           "destination." ).arg( clash, otherJob, job->job.outputPath );
        persist();
        emit jobChanged( job->job.id );
        return false;
    }
    const bool claimedBefore = job->outputClaimed;
    auto fail = [&]( const QString &message ) {
        job->state = QueuedJobState::Failed;
        job->outputClaimed = claimedBefore;
        job->message = message;
        persist();
        emit jobChanged( job->job.id );
        return false;
    };
    /* r17 (opus key3 B1): a CDNG job's first launch never writes into a clip folder that already holds files. They are
     * not this job's (an earlier export of the same name, kept after Clear finished or Remove), and a resume or an
     * export over them would end Done with old frames, or old and new mixed. Nothing is deleted; the user moves them. */
    if( !claimedBefore && !isRenderedFormat( job->job.exportFormat ) )
    {
        const QString occupied = occupiedClipFolder( job->job );
        if( !occupied.isEmpty() )
            return fail( tr( "%1 already holds files this job did not write (an earlier export?). Move or delete them, "
                             "or pick another destination or name rule, then Retry." ).arg( QDir::toNativeSeparators( occupied ) ) );
    }
    if( !m_store.writeJobFile( *job, &error ) ) return fail( error );
    /* IN-APP-BATCH-GPU-EXPORT-GATE-1: use the single off-thread resolved gate decision from schedule()
     * (never re-probing nvidia-smi or re-hashing binaries on the GUI thread, and never racing into a busy GPU slot). */
    m_jobsWithGpuFrames.remove( job->job.id ); /* adversary ad126a4c A7: per run */
    const bool wantsGpu = job->gpuExport && !isRenderedFormat( job->job.exportFormat );
    const bool gpu = wantsGpu && allowGpu && !m_pool.hasRunningGpuJob();
    const QString useDll = gpu ? pinnedDll : QString();
    const QString useDllSha256 = gpu ? pinnedDllSha256 : QString();
    const QString useGpuUuid = gpu ? pinnedGpuUuid : QString();
    if( wantsGpu && !gpu )
    {
        const QString reason = gpuFallbackReason.isEmpty()
            ? tr( "another GPU export job is running" ) : gpuFallbackReason;
        job->gpuFallbackReason = reason;
        job->message = tr( "GPU export unavailable (%1); running on the CPU" ).arg( reason );
    }
    /* r12 (adversary 43d3a7f3 A3): Running and the output claim are saved BEFORE the child starts. A window killed after
     * the start then reopens the job Paused (BatchJobStore::load maps running to paused) and Resume adds --resume; it
     * never reopens Queued without resume. If the save fails, the child is not started. trySave tells nobody, so no
     * listener sees the tentative Running state. */
    job->state = QueuedJobState::Running;
    job->outputClaimed = true;
    QString saveError;
    if( !trySave( &saveError ) ) return fail( saveError );
    const QString jobFile = m_store.jobFilePath( job->job.id );
    if( gpu_export_proof::hasLinkedAncestorOrSelf( jobFile ) )
        return fail( tr( "Job document %1 crosses a link or reparse point; not started." )
                         .arg( QDir::toNativeSeparators( jobFile ) ) );
    if( !m_pool.start( job->job.id, jobFile, gpu, useDll, useGpuUuid, useDllSha256, &error ) ) return fail( error );
    /* sol r8b A3: the child started, so it may have written into its output; from here on it owns that name. */
    /* fable key3 B3: never record Running for a child the pool no longer holds (it already finished; onJobFinished has
     * set its final state). */
    if( !m_pool.isRunning( job->job.id ) )
    {
        if( job->state == QueuedJobState::Running ) job->state = QueuedJobState::Queued; /* no finish arrived: as before r12 */
        persist();
        return false;
    }
    emit jobChanged( job->job.id );
    return true;
}

void BatchManager::onJobEvent( const QString &id, const QJsonObject &event )
{
    if( m_proofRun.active && ( id == QLatin1String( kProofCpuId ) || id == QLatin1String( kProofGpuId ) ) )
    {
        QueuedJob *run = id == QLatin1String( kProofCpuId ) ? &m_proofRun.cpuJob : &m_proofRun.gpuJob;
        const bool hadReceiptError = !m_proofRun.proof.comparisonError.isEmpty();
        if( id == QLatin1String( kProofCpuId ) ) m_proofRun.proof.addCpuEvent( event );
        else m_proofRun.proof.addGpuEvent( event );
        if( !hadReceiptError && !m_proofRun.proof.comparisonError.isEmpty()
         && !( m_verifyCancelled && m_verifyCancelled->load( std::memory_order_acquire ) ) )
        {
            /* A non-cancelled worker receipt recorded a definitive result (e.g. skipped frames or no GPU
             * frames): the compare is inconclusive whatever a late cancel or exit says. It locks nothing. */
            m_proofRun.confirmedReceiptFailure = true;
        }
        if( BatchJobStore::applyEvent( run, event ) )
            emit gpuProofStatus( tr( "Comparing GPU and CPU export: %1 run, %2/%3 frames" )
                                 .arg( id == QLatin1String( kProofCpuId ) ? tr( "CPU" ) : tr( "GPU" ) )
                                 .arg( run->framesDone ).arg( qMax( run->framesTotal, run->framesDone ) ) );
        return;
    }
    QueuedJob *q = m_store.find( id );
    if( !q ) return;
    /* adversary ad126a4c A7: remember that some clip of this run reconstructed frames on the GPU (A12: a whole count only). */
    if( event.value( QStringLiteral("event") ).toString() == QLatin1String("gpu")
     && BatchJobStore::telemetryCount( event.value( QStringLiteral("gpuFrames") ) ) >= 1 )
        m_jobsWithGpuFrames.insert( id );
    if( BatchJobStore::applyEvent( q, event ) ) emit jobChanged( id );
}

void BatchManager::onJobFinished( const QString &id, int exitCode, bool stopped )
{
    if( m_proofRun.active && ( id == QLatin1String( kProofCpuId ) || id == QLatin1String( kProofGpuId ) ) )
    {
        onProofStageFinished( id, exitCode, stopped );
        return;
    }
    const StopIntent intent = m_stopIntent.take( id );
    QueuedJob *q = m_store.find( id );
    if( q )
    {
        q->exitCode = exitCode;
        q->fps = 0.0;
        q->etaMs = -1;
        /* r4 B4 (adversary r2 A4): a child that crashed, exited non-zero or was stopped (pause, cancel) may have
         * reported frames it never wrote. Every clip no DONE/FAIL exported= settled drops back to what is committed,
         * so the row and the cumulative bar never show provisional frames as done. */
        if( stopped || exitCode != 0 ) BatchJobStore::settleUncommitted( q );
        if( stopped && intent == StopIntent::Pause ) q->state = QueuedJobState::Paused;
        else if( stopped ) q->state = QueuedJobState::Cancelled;
        else if( exitCode == 0 )
        {
            q->state = QueuedJobState::Done;
            q->framesTotal = qMax( q->framesTotal, q->framesDone );
            q->framesDone = q->framesTotal;
            if( !q->gpuFallbackReason.isEmpty() && m_jobsWithGpuFrames.contains( id ) )
                q->message = tr( "Ran partly on the CPU (%1; the other clips ran on the GPU)" ).arg( q->gpuFallbackReason );
            else if( !q->gpuFallbackReason.isEmpty() )
                q->message = tr( "Ran on CPU (GPU export unavailable: %1)" ).arg( q->gpuFallbackReason );
            else
                q->message.clear();
        }
        else
        {
            q->state = QueuedJobState::Failed;
            const QString reason = q->message.isEmpty() ? m_lastLog.value( id ) : q->message;
            q->message = exitCode < 0 ? tr( "crashed: %1" ).arg( reason ) : tr( "exit %1: %2" ).arg( exitCode ).arg( reason );
        }
        persist();
        emit jobChanged( id );
    }
    /* Bump refresh generation and clear launch refresh so any in-flight probe started before this
     * worker exited is discarded and the next waiting GPU job runs a fresh off-thread launch probe. */
    ++m_gpuGateRefreshGen;
    m_gpuLaunchRefreshGen = 0;
    schedule();
}

bool BatchManager::trySave( QString *message )
{
    if( m_readOnly ) return false; /* never overwrite the owning window's queue.json */
    QString saveError;
    if( m_store.save( &saveError ) ) return true;
    if( message ) *message = tr( "The batch queue could not be saved (%1); changes will not survive a restart." ).arg( saveError );
    return false;
}

bool BatchManager::persist( QString *error )
{
    if( m_readOnly ) return false;
    QString message;
    if( trySave( &message ) ) return true;
    if( error ) *error = message;
    emit persistFailed( message );
    return false;
}

/* ---- GPU export gate (IN-APP-BATCH-GPU-EXPORT-GATE-1) ---- */

namespace {

/* What changed between two probes of the backend that make a compare inconclusive, or empty when nothing did. */
QString describeIdentityChange( const GpuExportIdentity &before, const GpuExportIdentity &now )
{
    QString unusable;
    if( !now.backendUsable( &unusable ) ) return QStringLiteral("the GPU backend became unusable (%1)").arg( unusable );
    if( now.reconDllSha256 != before.reconDllSha256 ) return QStringLiteral("the CUDA backend changed");
    if( now.gpuUuid != before.gpuUuid || now.gpuName != before.gpuName ) return QStringLiteral("the GPU changed");
    if( now.driverVersion != before.driverVersion ) return QStringLiteral("the GPU driver changed");
    if( now.appSha256 != before.appSha256 ) return QStringLiteral("MLV App changed");
    if( now.cudaVisibleDevices != before.cudaVisibleDevices ) return QStringLiteral("CUDA_VISIBLE_DEVICES changed");
    if( now.cudaDeviceOrder != before.cudaDeviceOrder ) return QStringLiteral("CUDA_DEVICE_ORDER changed");
    return QString();
}

} // namespace

QString BatchManager::gpuProofPath() const
{
    return QDir( m_store.directory() ).filePath( QStringLiteral("gpu-export-proof.json") );
}

const GpuExportIdentity &BatchManager::gpuIdentity( bool forceHardwareProbe )
{
    if( m_identityOverriddenForTest ) return m_identity;

    /* Always re-hash the executable and resolved CUDA backend DLL, and re-evaluate CUDA_VISIBLE_DEVICES and
     * CUDA_DEVICE_ORDER, so an on-disk replacement or device selection change immediately invalidates any proof. */
    const QString appSha = gpu_export_proof::fileSha256( m_pool.program() );
    const QString dllPath = gpu_export_proof::reconDllPath( m_pool.program() );
    const QString dllSha = gpu_export_proof::fileSha256( dllPath );
    const QString deviceOrder = qEnvironmentVariable( "CUDA_DEVICE_ORDER" ).trimmed();

    QString firstDevice;
    QString normalizedCvd;
    const bool cvdOk = gpu_export_proof::resolveCudaVisibleDevice(
        qEnvironmentVariableIsSet( "CUDA_VISIBLE_DEVICES" ),
        qEnvironmentVariable( "CUDA_VISIBLE_DEVICES" ),
        &firstDevice, &normalizedCvd );

    const bool changed = !m_identityKnown
        || appSha != m_identity.appSha256
        || dllPath != m_identity.reconDllPath
        || dllSha != m_identity.reconDllSha256
        || normalizedCvd != m_identity.cudaVisibleDevices
        || deviceOrder != m_identity.cudaDeviceOrder;

    m_identity.appSha256 = appSha;
    m_identity.reconDllPath = dllPath;
    m_identity.reconDllSha256 = dllSha;
    m_identity.cudaVisibleDevices = normalizedCvd;
    m_identity.cudaDeviceOrder = deviceOrder;

    if( !cvdOk )
    {
        /* Fail closed when CUDA_VISIBLE_DEVICES hides all devices or is invalid. */
        m_identity.gpuUuid.clear();
        m_identity.gpuName.clear();
        m_identity.driverVersion.clear();
        m_identity.gpuError = tr( "CUDA_VISIBLE_DEVICES hides all GPUs or is invalid." );
    }
    else if( m_gpuHardwareOverriddenForTest )
    {
        m_identity.gpuUuid = m_testGpuUuid;
        m_identity.gpuName = m_testGpuName;
        m_identity.driverVersion = m_testDriverVersion;
        m_identity.gpuError.clear();
    }
    else if( forceHardwareProbe || changed
          || m_identity.gpuUuid.isEmpty() || m_identity.gpuName.isEmpty() || m_identity.driverVersion.isEmpty() )
    {
        m_identity.gpuUuid.clear();
        m_identity.gpuName.clear();
        m_identity.driverVersion.clear();
        m_identity.gpuError.clear();
        gpu_export_proof::queryNvidiaSmiIdentity( &m_identity, &m_identity.gpuError );
    }
    m_identityKnown = true;
    return m_identity;
}

BatchManager::ProofProbeConfig BatchManager::currentProbeConfig() const
{
    ProofProbeConfig cfg;
    cfg.programPath = m_pool.program();
    cfg.identityOverridden = m_identityOverriddenForTest;
    cfg.fixedIdentity = m_identity;
    cfg.hardwareOverridden = m_gpuHardwareOverriddenForTest;
    cfg.testGpuName = m_testGpuName;
    cfg.testDriverVersion = m_testDriverVersion;
    cfg.testGpuUuid = m_testGpuUuid;
    return cfg;
}

GpuExportIdentity BatchManager::probeGpuIdentityOffThread( const ProofProbeConfig &cfg, QString *errorOut )
{
    if( cfg.identityOverridden )
    {
        cfg.fixedIdentity.backendUsable( errorOut );
        return cfg.fixedIdentity;
    }

    GpuExportIdentity id;
    id.appSha256 = gpu_export_proof::fileSha256( cfg.programPath );
    id.reconDllPath = gpu_export_proof::reconDllPath( cfg.programPath );
    id.reconDllSha256 = gpu_export_proof::fileSha256( id.reconDllPath );
    id.cudaDeviceOrder = qEnvironmentVariable( "CUDA_DEVICE_ORDER" ).trimmed();

    QString firstDevice;
    QString normalizedCvd;
    const bool cvdOk = gpu_export_proof::resolveCudaVisibleDevice(
        qEnvironmentVariableIsSet( "CUDA_VISIBLE_DEVICES" ),
        qEnvironmentVariable( "CUDA_VISIBLE_DEVICES" ),
        &firstDevice, &normalizedCvd );
    id.cudaVisibleDevices = normalizedCvd;

    if( id.reconDllSha256.isEmpty() )
    {
        if( errorOut ) *errorOut = tr( "No CUDA backend at %1." ).arg( id.reconDllPath );
        return id;
    }
    if( !cvdOk )
    {
        id.gpuError = tr( "CUDA_VISIBLE_DEVICES hides all GPUs or is invalid." );
        if( errorOut ) *errorOut = id.gpuError;
        return id;
    }
    if( cfg.hardwareOverridden )
    {
        id.gpuUuid = cfg.testGpuUuid;
        id.gpuName = cfg.testGpuName;
        id.driverVersion = cfg.testDriverVersion;
        id.backendUsable( errorOut );
        return id;
    }
    QString smiError;
    if( !gpu_export_proof::queryNvidiaSmiIdentity( &id, &smiError ) )
    {
        id.gpuUuid.clear();
        id.gpuName.clear();
        id.driverVersion.clear();
        id.gpuError = smiError.isEmpty() ? tr( "No NVIDIA GPU found (nvidia-smi did not answer)." ) : smiError;
        if( errorOut ) *errorOut = id.gpuError;
        return id;
    }
    return id;
}

QString BatchManager::chooseGpuProofScratchParent( const QString &scratchParentForTest,
                                                   const QString &storeDir, QString *error )
{
    if( !scratchParentForTest.isEmpty() )
    {
        if( !isLocalNonNetworkPath( scratchParentForTest )
         || gpu_export_proof::hasLinkedAncestorOrSelf( scratchParentForTest ) )
        {
            if( error )
                *error = tr( "Scratch parent directory (%1) is a network path, non-local drive, link, or reparse point." )
                             .arg( QDir::toNativeSeparators( scratchParentForTest ) );
            return QString();
        }
        return scratchParentForTest;
    }
#ifdef Q_OS_WIN
    /* Prefer local per-user QDir::tempPath() (refusing UNC paths and mapped network drives),
     * falling back to m_store.directory() only when local. */
    const QString tempDir = QDir::cleanPath( QDir::tempPath() );
    if( !tempDir.isEmpty() && isLocalNonNetworkPath( tempDir )
     && !gpu_export_proof::hasLinkedAncestorOrSelf( tempDir )
     && QFileInfo( tempDir ).isDir() )
        return tempDir;
    if( !storeDir.isEmpty() && isLocalNonNetworkPath( storeDir )
     && !gpu_export_proof::hasLinkedAncestorOrSelf( storeDir ) )
        return storeDir;
#else
    /* On POSIX, prefer user-private CacheLocation or storeDir (never world-shared /tmp when a
     * user-owned directory is available), and require owner-matching uid + 0700 run dir mode. */
    auto isUserOwnedLocalDir = []( const QString &dir ) {
        if( dir.isEmpty() || !isLocalNonNetworkPath( dir ) || gpu_export_proof::hasLinkedAncestorOrSelf( dir ) )
            return false;
        struct stat st;
        return ::lstat( QFile::encodeName( dir ).constData(), &st ) == 0
            && S_ISDIR( st.st_mode ) && st.st_uid == ::geteuid();
    };
    const QString cacheDir = QDir::cleanPath( QStandardPaths::writableLocation( QStandardPaths::CacheLocation ) );
    if( !cacheDir.isEmpty() && isLocalNonNetworkPath( cacheDir )
     && !gpu_export_proof::hasLinkedAncestorOrSelf( cacheDir ) )
    {
        if( !QFileInfo::exists( cacheDir ) )
        {
            QDir().mkpath( cacheDir );
            ::chmod( QFile::encodeName( cacheDir ).constData(), 0700 );
        }
        if( isUserOwnedLocalDir( cacheDir ) ) return cacheDir;
    }
    if( isUserOwnedLocalDir( storeDir ) ) return storeDir;
    const QString tempDir = QDir::cleanPath( QDir::tempPath() );
    if( !tempDir.isEmpty() && isLocalNonNetworkPath( tempDir )
     && !gpu_export_proof::hasLinkedAncestorOrSelf( tempDir )
     && QFileInfo( tempDir ).isDir() )
        return tempDir;
#endif
    if( error )
        *error = tr( "No local non-network scratch directory is available for the GPU/CPU compare." );
    return QString();
}

void BatchManager::setGpuIdentityForTest( const GpuExportIdentity &identity )
{
    m_identity = identity;
    m_identityKnown = true;
    m_identityOverriddenForTest = true;
    m_gpuHardwareOverriddenForTest = false;
    ++m_gpuGateRefreshGen;
    m_gpuLaunchRefreshGen = 0;
    m_gateSnapshot.ready = false;
}

void BatchManager::setGpuHardwareProbeForTest( const QString &gpuName, const QString &driverVersion,
                                              const QString &gpuUuid )
{
    m_identityOverriddenForTest = false;
    m_gpuHardwareOverriddenForTest = true;
    m_testGpuUuid = gpuUuid;
    m_testGpuName = gpuName;
    m_testDriverVersion = driverVersion;
    m_identityKnown = false;
    ++m_gpuGateRefreshGen;
    m_gpuLaunchRefreshGen = 0;
    m_gateSnapshot.ready = false;
}

void BatchManager::setDevProofRecordedForTest( bool recorded )
{
    m_devProofRecorded = recorded;
    ++m_gpuGateRefreshGen;
    m_gpuLaunchRefreshGen = 0;
    m_gateSnapshot.ready = false;
}

BatchManager::GpuGateSnapshot BatchManager::cachedGpuGateSnapshot() const
{
    GpuGateSnapshot snap = m_gateSnapshot;
    if( !snap.ready )
    {
        snap.allowed = false;
        snap.pinnedDllPath.clear();
        snap.pinnedDllSha256.clear();
        snap.pinnedGpuUuid.clear();
        snap.reason = tr( "checking the GPU and CUDA backend..." );
    }
    return snap;
}

void BatchManager::updateGateSnapshotFromState( const GpuExportIdentity &id )
{
    /* Owner ruling 2026-11-29: the dev proof in the repo AND a usable CUDA backend. No proof file, no compare
     * result, and no app, DLL or driver change enters this decision. */
    ++m_gpuGateRefreshGen;
    m_gateSnapshot = GpuGateSnapshot();
    m_gateSnapshot.ready = true;
    QString why;
    if( !m_devProofRecorded )
    {
        m_gateSnapshot.reason = tr( "no developer GPU export proof is recorded in this build (%1)" )
                                    .arg( QString::fromLatin1( gpu_export_dev_proof::receiptPath() ) );
    }
    else if( !id.backendUsable( &why ) || !gpu_export_proof::exportBackendSelectorUsable( &why ) )
    {
        m_gateSnapshot.reason = why; /* adversary 6e788946 A6: the child inherits the selector; the DLL takes only "cuda" */
    }
    else
    {
        m_gateSnapshot.allowed = true;
        m_gateSnapshot.pinnedDllPath = id.reconDllPath;
        m_gateSnapshot.pinnedDllSha256 = id.reconDllSha256;
        m_gateSnapshot.pinnedGpuUuid = id.singlePinnedGpuUuid();
    }
}

void BatchManager::refreshGpuGateAsync( bool forLaunch )
{
    if( m_proofRun.active )
    {
        m_gateRefreshOwedAfterCompare = true; /* adversary 14b07074 A5: redone in finalizeProofCleanupDone */
        return;
    }
    if( m_gateRefreshThread )
    {
        if( forLaunch )
        {
            m_gateRefreshQueued = true;
            m_gateRefreshQueuedForLaunch = true;
        }
        return;
    }
    const uint64_t startGen = m_gpuGateRefreshGen;
    const bool thisRefreshForLaunch = forLaunch;
    const ProofProbeConfig probeCfg = currentProbeConfig();

    struct GateRefreshResult
    {
        GpuExportIdentity identity;
    };
    auto res = std::make_shared<GateRefreshResult>();
    QThread *thread = QThread::create( [res, probeCfg]() {
        res->identity = probeGpuIdentityOffThread( probeCfg, nullptr );
    } );
    m_gateRefreshThread = thread;
    connect( thread, &QThread::finished, this, [this, res, startGen, thisRefreshForLaunch, thread]() {
        m_gateRefreshThread = nullptr;
        thread->deleteLater();
        /* Guard with monotonic generation: never let an older/slower async refresh overwrite a newer
         * snapshot or verification result. Only a launch-requested refresh completing while no GPU job
         * is occupying the GPU slot may populate m_gpuLaunchRefreshGen. */
        if( m_gpuGateRefreshGen == startGen && !m_proofRun.active )
        {
            if( !m_identityOverriddenForTest )
            {
                m_identity = res->identity;
                m_identityKnown = true;
            }
            updateGateSnapshotFromState( m_identityOverriddenForTest ? m_identity : res->identity );
            if( thisRefreshForLaunch && ( !m_pool.hasRunningGpuJob() || !m_gateSnapshot.allowed ) )
                m_gpuLaunchRefreshGen = m_gpuGateRefreshGen;
            emit gpuProofChanged();
        }
        else if( m_proofRun.active )
        {
            m_gateRefreshOwedAfterCompare = true; /* adversary 14b07074 A5: the result is dropped; redo it afterwards */
        }
        if( m_gateRefreshQueued )
        {
            const bool queuedForLaunch = m_gateRefreshQueuedForLaunch;
            m_gateRefreshQueued = false;
            m_gateRefreshQueuedForLaunch = false;
            if( !m_proofRun.active )
            {
                refreshGpuGateAsync( queuedForLaunch );
                return;
            }
            m_gateRefreshOwedAfterCompare = true;
        }
        if( m_gpuLaunchRefreshPending )
        {
            m_gpuLaunchRefreshPending = false;
            schedule();
        }
    } );
    thread->start();
}

bool BatchManager::gpuExportAllowed( QString *why, bool forceHardwareProbe )
{
    /* No dev proof: nothing to probe (no binary hashing, no nvidia-smi). */
    updateGateSnapshotFromState( m_devProofRecorded ? gpuIdentity( forceHardwareProbe ) : m_identity );
    if( why ) *why = m_gateSnapshot.reason;
    return m_gateSnapshot.allowed;
}

bool BatchManager::verifyGpuExport( const QString &jobId, QString *error )
{
    if( refuseIfReadOnly( error ) ) return false;
    if( m_proofRun.active )
    {
        if( error ) *error = tr( "A GPU/CPU compare is already running." );
        return false;
    }
    if( m_queueRunning || m_pool.runningCount() > 0 )
    {
        if( error ) *error = tr( "Pause the queue and wait for running jobs to stop before comparing." );
        return false;
    }
    const QueuedJob *q = m_store.find( jobId );
    if( !q || isRenderedFormat( q->job.exportFormat ) )
    {
        if( error ) *error = tr( "Select a CinemaDNG job with a Dual ISO clip to compare with." );
        return false;
    }

    QStringList expectedClips;
    QSet<QString> expectedSet;
    for( int i = 0; i < q->job.clips.size(); ++i )
    {
        const QString outName = batch_job::outputNameFor( q->job, i, nullptr );
        if( outName.trimmed().isEmpty() || expectedSet.contains( outName ) )
        {
            if( error ) *error = tr( "Job clip output names must be non-empty and unique to compare GPU and CPU export." );
            return false;
        }
        expectedSet.insert( outName );
        expectedClips << outName;
    }
    if( expectedClips.isEmpty() )
    {
        if( error ) *error = tr( "Select a CinemaDNG job with at least one clip to compare with." );
        return false;
    }

    /* Mark active immediately so cancellation and queue exclusion cover the entire async setup stage.
     * Identity probing (nvidia-smi + binary hashing), scratch creation, and job-doc writes all run
     * off the GUI thread so the window never stalls. */
    m_verifyCancelled = std::make_shared<std::atomic<bool>>( false );
    m_proofRun = ProofRun();
    m_proofRun.active = true;
    m_proofRun.settingUp = true;

    const BatchJob sourceJob = q->job;
    const qint64 framesTotal = q->estimateTotal > 0 ? q->estimateTotal : q->framesTotal;
    const ProofProbeConfig probeCfg = currentProbeConfig();
    const QString scratchParentForTest = m_scratchParentForTest;
    const QString storeDir = m_store.directory();
    std::shared_ptr<std::atomic<bool>> cancelFlag = m_verifyCancelled;

    struct SetupResult
    {
        bool ok = false;
        bool cancelled = false;
        bool claimed = false;
        bool hasProbedIdentity = false;
        GpuExportIdentity identity;
        QStringList inputFingerprint;
        QString error;
        QString base;
        QString root;
        QString cpuJobFile;
        QString gpuJobFile;
        QString jobName;
        QString createdUtc;
        bool createdScratchParent = false;
        std::unique_ptr<ProofRunPin> runDirPin;
        QueuedJob cpuJob;
        QueuedJob gpuJob;
        QString cleanupRefused;
        ~SetupResult()
        {
            /* If BatchManager was destroyed before the queued finished slot claimed runDirPin,
             * offload cleanup off the GUI thread via our held pin so nothing is orphaned or blocked. */
            if( !claimed && runDirPin && !root.isEmpty() )
                BatchManager::cleanupExclusiveProofRunDirAsync( base, root, std::move( runDirPin ),
                                                                createdScratchParent );
        }
    };
    auto res = std::make_shared<SetupResult>();
    std::function<void()> setupDoneHook = m_setupDoneHookForTest;

    QThread *thread = QThread::create( [res, sourceJob, framesTotal, probeCfg, scratchParentForTest, storeDir, cancelFlag, setupDoneHook]() {
        auto failSetup = [&]( const QString &errMsg ) {
            res->error = errMsg;
        };

        if( cancelFlag && cancelFlag->load( std::memory_order_acquire ) )
        {
            res->cancelled = true;
            return;
        }

        res->identity = probeGpuIdentityOffThread( probeCfg, nullptr );
        res->hasProbedIdentity = true;
        QString unusable;
        if( !res->identity.backendUsable( &unusable ) || !gpu_export_proof::exportBackendSelectorUsable( &unusable ) )
        {
            failSetup( unusable );
            return;
        }
        res->inputFingerprint = exportInputsFingerprint( sourceJob, QFileInfo( probeCfg.programPath ).absolutePath(),
                                                         cancelFlag.get() );
        if( cancelFlag && cancelFlag->load( std::memory_order_acquire ) )
        {
            res->cancelled = true;
            return;
        }

        /* Scratch lives under local temp (falling back to local store dir if needed, refusing UNC paths and
         * Windows mapped network drives). Never recursively delete a pre-existing .mlvapp-gpu-proof directory,
         * and never remove it on exit unless WE created it. Proof job JSON files live inside our exclusive
         * run-<ts>-<uuid> directory so setup/cleanup never collides with jobs/. */
        QString scratchErr;
        const QString scratchParent = chooseGpuProofScratchParent( scratchParentForTest, storeDir, &scratchErr );
        if( scratchParent.isEmpty() )
        {
            failSetup( scratchErr );
            return;
        }

        bool createdScratchParent = false;
        QString base;
#ifdef Q_OS_WIN
        const QString baseName = QStringLiteral(".mlvapp-gpu-proof");
        base = QDir( scratchParent ).filePath( baseName );
        if( gpu_export_proof::hasLinkedAncestorOrSelf( base ) )
        {
            failSetup( QStringLiteral("The scratch directory (%1) or an ancestor is a link or reparse point.")
                           .arg( QDir::toNativeSeparators( base ) ) );
            return;
        }
        if( !QFileInfo::exists( base ) )
        {
            if( !QDir( scratchParent ).mkdir( baseName ) )
            {
                failSetup( QStringLiteral("Could not create scratch folder %1.")
                               .arg( QDir::toNativeSeparators( base ) ) );
                return;
            }
            createdScratchParent = true;
        }
#else
        /* On POSIX, treat scratchParent as private only when owned by geteuid() and NOT group/world-writable;
         * otherwise create a randomized 0700 directory via mkdtemp() so another local user cannot squat on it. */
        struct stat parentSt;
        const bool parentPrivateToMe = ::lstat( QFile::encodeName( scratchParent ).constData(), &parentSt ) == 0
                                    && S_ISDIR( parentSt.st_mode )
                                    && parentSt.st_uid == ::geteuid()
                                    && ( parentSt.st_mode & 0022 ) == 0;
        if( parentPrivateToMe )
        {
            base = QDir( scratchParent ).filePath( QStringLiteral(".mlvapp-gpu-proof") );
            if( gpu_export_proof::hasLinkedAncestorOrSelf( base ) )
            {
                failSetup( QStringLiteral("The scratch directory (%1) or an ancestor is a link or reparse point.")
                               .arg( QDir::toNativeSeparators( base ) ) );
                return;
            }
            if( !QFileInfo::exists( base ) )
            {
                if( ::mkdir( QFile::encodeName( base ).constData(), 0700 ) != 0 )
                {
                    failSetup( QStringLiteral("Could not create scratch folder %1.")
                                   .arg( QDir::toNativeSeparators( base ) ) );
                    return;
                }
                createdScratchParent = true;
            }
        }
        else
        {
            QByteArray tmpl = QFile::encodeName( QDir( scratchParent ).filePath( QStringLiteral("mlvapp-gpu-proof-XXXXXX") ) );
            char *made = ::mkdtemp( tmpl.data() );
            if( !made )
            {
                failSetup( QStringLiteral("Could not create randomized 0700 scratch folder under %1.")
                               .arg( QDir::toNativeSeparators( scratchParent ) ) );
                return;
            }
            base = QFile::decodeName( made );
            createdScratchParent = true;
        }
#endif
        if( gpu_export_proof::hasLinkedAncestorOrSelf( base ) || !QFileInfo( base ).isDir() )
        {
            failSetup( QStringLiteral("Scratch path %1 (or an ancestor folder) is a link, reparse point, or not a directory.")
                           .arg( QDir::toNativeSeparators( base ) ) );
            return;
        }

        const QString runName = QStringLiteral("run-%1-%2")
                                    .arg( QDateTime::currentDateTimeUtc().toString( QStringLiteral("yyyyMMddTHHmmssZ") ),
                                          QUuid::createUuid().toString( QUuid::Id128 ).left( 8 ) );
        const QString runRoot = QDir( base ).filePath( runName );
#ifdef Q_OS_WIN
        const bool madeRun = !QFileInfo::exists( runRoot ) && QDir( base ).mkdir( runName );
#else
        /* Validate base directory owner (geteuid) and exact 0700 mode on an O_NOFOLLOW fd,
         * and create runName anchored directly to baseFd via mkdirat(baseFd, ..., 0700). */
        int baseFd = ::open( QFile::encodeName( base ).constData(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW );
        struct stat baseSt;
        if( baseFd < 0 || ::fstat( baseFd, &baseSt ) != 0 || !S_ISDIR( baseSt.st_mode )
         || baseSt.st_uid != ::geteuid() || ( baseSt.st_mode & 0777 ) != 0700 )
        {
            if( baseFd >= 0 ) ::close( baseFd );
            failSetup( QStringLiteral("Scratch base directory %1 must be owned by the current user with exact mode 0700.")
                           .arg( QDir::toNativeSeparators( base ) ) );
            if( createdScratchParent && !gpu_export_proof::hasLinkedAncestorOrSelf( base ) ) QDir().rmdir( base );
            return;
        }
        const bool madeRun = ::mkdirat( baseFd, QFile::encodeName( runName ).constData(), 0700 ) == 0;
        ::close( baseFd );
#endif
        if( !madeRun || gpu_export_proof::hasLinkedAncestorOrSelf( runRoot ) )
        {
            failSetup( QStringLiteral("Could not create exclusive verification folder %1.")
                           .arg( QDir::toNativeSeparators( runRoot ) ) );
            if( createdScratchParent && !gpu_export_proof::hasLinkedAncestorOrSelf( base ) ) QDir().rmdir( base );
            return;
        }

        std::unique_ptr<ProofRunPin> pin( new ProofRunPin() );
        if( !pin->open( runRoot ) )
        {
            failSetup( QStringLiteral("Could not pin exclusive verification folder %1 safely.")
                           .arg( QDir::toNativeSeparators( runRoot ) ) );
            if( !gpu_export_proof::hasLinkedAncestorOrSelf( runRoot ) ) QDir().rmdir( runRoot );
            if( createdScratchParent && !gpu_export_proof::hasLinkedAncestorOrSelf( base ) ) QDir().rmdir( base );
            return;
        }

        auto abortAndClean = [&]( const QString &errMsg, bool wasCancelled ) {
            if( !wasCancelled )
            {
                res->error = errMsg;
            }
            else
            {
                res->cancelled = true;
            }
            cleanupExclusiveProofRunDir( base, runRoot, std::move( pin ), createdScratchParent, &res->cleanupRefused );
        };

        if( cancelFlag && cancelFlag->load( std::memory_order_acquire ) )
        {
            abortAndClean( QString(), true );
            return;
        }

        const QString cpuJobFile = QDir( runRoot ).filePath( QStringLiteral("proof-cpu.job.json") );
        const QString gpuJobFile = QDir( runRoot ).filePath( QStringLiteral("proof-gpu.job.json") );
        QueuedJob cpuJob, gpuJob;
        for( int side = 0; side < 2; ++side )
        {
            const QString subName = side == 0 ? QStringLiteral("cpu") : QStringLiteral("gpu");
            const QString sideDir = QDir( runRoot ).filePath( subName );
#ifdef Q_OS_WIN
            const bool madeSide = QDir( runRoot ).mkdir( subName );
#else
            const bool madeSide = ::mkdir( QFile::encodeName( sideDir ).constData(), 0700 ) == 0;
#endif
            if( !madeSide || gpu_export_proof::hasLinkedAncestorOrSelf( sideDir ) )
            {
                abortAndClean( QStringLiteral("Could not create verification output directory %1.")
                                   .arg( QDir::toNativeSeparators( sideDir ) ), false );
                return;
            }
            QueuedJob &run = side == 0 ? cpuJob : gpuJob;
            run = QueuedJob();
            run.job = sourceJob;
            run.job.id = QLatin1String( side == 0 ? kProofCpuId : kProofGpuId );
            run.job.outputPath = sideDir;
            run.job.resume = false;
            run.job.skipErrors = false; /* a skipped frame would hide a failure */
            run.framesTotal = framesTotal;
            const QString &jobPath = side == 0 ? cpuJobFile : gpuJobFile;
            if( gpu_export_proof::hasLinkedAncestorOrSelf( jobPath )
             || !writeAtomically( jobPath, batch_job::toJson( run.job ) ) )
            {
                abortAndClean( QStringLiteral("Could not write verification job file %1.")
                                   .arg( QDir::toNativeSeparators( jobPath ) ), false );
                return;
            }
        }

        if( cancelFlag && cancelFlag->load( std::memory_order_acquire ) )
        {
            abortAndClean( QString(), true );
            return;
        }

        if( !pin->stillMatches( runRoot )
         || gpu_export_proof::hasLinkedAncestorOrSelf( base )
         || gpu_export_proof::hasLinkedAncestorOrSelf( runRoot )
         || gpu_export_proof::hasLinkedAncestorOrSelf( cpuJob.job.outputPath )
         || gpu_export_proof::hasLinkedAncestorOrSelf( cpuJobFile ) )
        {
            abortAndClean( QStringLiteral("Scratch or job document path (%1) became a link or reparse point before CPU launch.")
                               .arg( QDir::toNativeSeparators( runRoot ) ), false );
            return;
        }

        QStringList names;
        for( const BatchJobClip &clip : sourceJob.clips ) names << QFileInfo( clip.path ).completeBaseName();
        res->base = base;
        res->root = runRoot;
        res->createdScratchParent = createdScratchParent;
        res->runDirPin = std::move( pin );
        res->cpuJobFile = cpuJobFile;
        res->gpuJobFile = gpuJobFile;
        res->cpuJob = cpuJob;
        res->gpuJob = gpuJob;
        res->jobName = names.join( QStringLiteral(", ") );
        res->createdUtc = QDateTime::currentDateTimeUtc().toString( Qt::ISODate );
        res->ok = true;
        if( setupDoneHook ) setupDoneHook();
    } );

    m_proofRun.workerThread = thread;
    connect( thread, &QThread::finished, this, [this, res, expectedClips, thread]() {
        m_proofRun.workerThread = nullptr;
        m_proofRun.settingUp = false;
        thread->deleteLater();

        if( !m_identityOverriddenForTest && res->hasProbedIdentity )
        {
            m_identity = res->identity;
            m_identityKnown = true;
        }

        if( !res->ok && !res->cancelled )
        {
            /* A setup failure strictly beats a late cancellation arriving while setup exited: inconclusive. */
            m_proofRun.cleanupRefused = res->cleanupRefused;
            reportCompareInconclusive( res->error );
            finalizeProofCleanupDone();
            return;
        }

        if( res->cancelled || ( m_verifyCancelled && m_verifyCancelled->load( std::memory_order_acquire ) ) )
        {
            if( res->runDirPin && !res->root.isEmpty() )
            {
                res->claimed = true;
                m_proofRun.base = res->base;
                m_proofRun.root = res->root;
                m_proofRun.createdScratchParent = res->createdScratchParent;
                m_proofRun.runDirPin = std::move( res->runDirPin );
                endCompareStatus( tr( "GPU/CPU compare cancelled" ) );
                finishProof( false );
                return;
            }
            m_proofRun.cleanupRefused = res->cleanupRefused;
            endCompareStatus( tr( "GPU/CPU compare cancelled" ) );
            finalizeProofCleanupDone();
            return;
        }

        res->claimed = true;
        m_proofRun.base = res->base;
        m_proofRun.root = res->root;
        m_proofRun.createdScratchParent = res->createdScratchParent;
        m_proofRun.runDirPin = std::move( res->runDirPin );
        m_proofRun.cpuJobFile = res->cpuJobFile;
        m_proofRun.gpuJobFile = res->gpuJobFile;
        m_proofRun.cpuJob = res->cpuJob;
        m_proofRun.gpuJob = res->gpuJob;
        m_proofRun.proof.identity = res->identity;
        m_proofRun.inputFingerprint = res->inputFingerprint;
        m_proofRun.proof.expectedClips = expectedClips;
        m_proofRun.proof.createdUtc = res->createdUtc;
        m_proofRun.proof.jobName = res->jobName;

        QString startError;
        if( !m_pool.start( QLatin1String( kProofCpuId ), m_proofRun.cpuJobFile, false, QString(), QString(), &startError ) )
        {
            reportCompareInconclusive( startError );
            finishProof( false );
            return;
        }
        emit gpuProofStatus( tr( "Comparing GPU and CPU export: CPU run" ) );
    } );

    emit gpuProofChanged();
    emit gpuProofStatus( tr( "Comparing GPU and CPU export: probing GPU and preparing scratch folder..." ) );
    thread->start();
    return true;
}

void BatchManager::cancelGpuVerification()
{
    if( !m_proofRun.active ) return;
    /* Latch cancellation across every compare sub-state (Setup, RunningCpu, ProbingGpu, RunningGpu, Comparing). */
    if( m_verifyCancelled ) m_verifyCancelled->store( true, std::memory_order_release );
    emit gpuProofStatus( tr( "Cancelling GPU/CPU compare..." ) );
    m_pool.stop( QLatin1String( kProofCpuId ) );
    m_pool.stop( QLatin1String( kProofGpuId ) );
    emit gpuProofChanged();
}

void BatchManager::onProofStageFinished( const QString &id, int exitCode, bool stopped )
{
    const bool childFailedOnOwn = !stopped && exitCode != 0;
    if( m_proofRun.confirmedReceiptFailure || childFailedOnOwn )
    {
        if( id == QLatin1String( kProofCpuId ) ) m_proofRun.proof.cpuExitCode = exitCode;
        else m_proofRun.proof.gpuExitCode = exitCode;
        finishProof( true, true );
        return;
    }
    if( stopped || ( m_verifyCancelled && m_verifyCancelled->load( std::memory_order_acquire ) ) )
    {
        /* A cancelled compare shows nothing and reports nothing. */
        endCompareStatus( tr( "GPU/CPU compare cancelled" ) );
        finishProof( false );
        return;
    }
    if( id == QLatin1String( kProofCpuId ) )
    {
        m_proofRun.proof.cpuExitCode = exitCode;
        if( exitCode != 0 )
        {
            finishProof( true );
            return;
        }

        /* Run the CPU->GPU hardware/binary re-probe and ancestor link checks OFF the GUI thread,
         * transferring exclusive ProofRunPin ownership to the worker while it runs. */
        m_proofRun.probingGpu = true;
        emit gpuProofStatus( tr( "Comparing GPU and CPU export: re-checking GPU identity before GPU run..." ) );

        const ProofProbeConfig probeCfg = currentProbeConfig();
        const GpuExportIdentity expectedId = m_proofRun.proof.identity;
        const QString base = m_proofRun.base;
        const QString root = m_proofRun.root;
        const QString gpuOutputPath = m_proofRun.gpuJob.job.outputPath;
        const QString gpuJobFile = m_proofRun.gpuJobFile;
        const bool createdParent = m_proofRun.createdScratchParent;
        const QStringList inputFingerprint = m_proofRun.inputFingerprint;
        const BatchJob sourceJob = m_proofRun.cpuJob.job;
        std::shared_ptr<std::atomic<bool>> cancelFlag = m_verifyCancelled;

        struct GpuProbeResult
        {
            bool ok = false;
            bool cancelled = false;
            bool confirmedFailure = false;
            bool cleaned = false;
            bool claimed = false;
            bool hasProbedIdentity = false;
            QString base;
            QString root;
            bool createdScratchParent = false;
            GpuExportIdentity nowIdentity;
            QString error;
            QString cleanupRefused;
            std::unique_ptr<ProofRunPin> runDirPin;
            ~GpuProbeResult()
            {
                /* If BatchManager was destroyed before the queued finished slot claimed runDirPin,
                 * offload cleanup off the GUI thread via our held pin so nothing is orphaned or blocked. */
                if( !claimed && !cleaned && runDirPin && !root.isEmpty() )
                    BatchManager::cleanupExclusiveProofRunDirAsync( base, root, std::move( runDirPin ),
                                                                    createdScratchParent );
            }
        };
        auto res = std::make_shared<GpuProbeResult>();
        res->base = base;
        res->root = root;
        res->createdScratchParent = createdParent;
        res->runDirPin = std::move( m_proofRun.runDirPin );

        QThread *thread = QThread::create(
            [res, probeCfg, expectedId, base, root, gpuOutputPath, gpuJobFile, createdParent, inputFingerprint, sourceJob, cancelFlag]() {
            auto cleanAndFail = [&]( const QString &errMsg, bool wasCancelled ) {
                if( !wasCancelled )
                {
                    /* A definitive result strictly beats any late cancel: inconclusive, decided before cleanup. */
                    res->confirmedFailure = true;
                    res->error = errMsg;
                }
                else
                {
                    res->cancelled = true;
                }
                cleanupExclusiveProofRunDir( base, root, std::move( res->runDirPin ), createdParent, &res->cleanupRefused );
                res->cleaned = true;
            };

            if( cancelFlag && cancelFlag->load( std::memory_order_acquire ) )
            {
                cleanAndFail( QString(), true );
                return;
            }
            res->nowIdentity = probeGpuIdentityOffThread( probeCfg, nullptr );
            res->hasProbedIdentity = true;
            /* Evaluate the completed hardware/binary identity probe BEFORE checking late cancel so a
             * detected GPU/driver/DLL swap always makes the compare inconclusive. */
            QString changed = describeIdentityChange( expectedId, res->nowIdentity );
            if( changed.isEmpty() )
            {
                /* A cancel cuts the hashing short; that incomplete fingerprint is never reported as a changed input. */
                const QStringList nowInputs = exportInputsFingerprint( sourceJob, QFileInfo( probeCfg.programPath ).absolutePath(),
                                                                       cancelFlag.get() );
                if( !( cancelFlag && cancelFlag->load( std::memory_order_acquire ) ) )
                    changed = describeExportInputChange( inputFingerprint, nowInputs );
            }
            if( changed.isEmpty() && !gpu_export_proof::exportBackendSelectorUsable( &changed ) )
                changed = QStringLiteral("the GPU backend became unusable (%1)").arg( changed );
            if( !changed.isEmpty() )
            {
                cleanAndFail( QStringLiteral("%1 before the GPU stage launched").arg( changed ), false );
                return;
            }
            if( cancelFlag && cancelFlag->load( std::memory_order_acquire ) )
            {
                cleanAndFail( QString(), true );
                return;
            }
            if( !res->runDirPin || !res->runDirPin->stillMatches( root )
             || gpu_export_proof::hasLinkedAncestorOrSelf( base )
             || gpu_export_proof::hasLinkedAncestorOrSelf( root )
             || gpu_export_proof::hasLinkedAncestorOrSelf( gpuOutputPath )
             || gpu_export_proof::hasLinkedAncestorOrSelf( gpuJobFile ) )
            {
                cleanAndFail( QStringLiteral("verification scratch or job document path became a link or reparse point before GPU launch"), false );
                return;
            }
            if( !probeCfg.identityOverridden
             && ( gpu_export_proof::fileSha256( probeCfg.programPath ) != expectedId.appSha256
               || gpu_export_proof::fileSha256( expectedId.reconDllPath ) != expectedId.reconDllSha256 ) )
            {
                cleanAndFail( QStringLiteral("the app or CUDA backend changed just before the GPU stage launched"), false );
                return;
            }
            if( cancelFlag && cancelFlag->load( std::memory_order_acquire ) )
            {
                cleanAndFail( QString(), true );
                return;
            }
            res->ok = true;
        } );

        m_proofRun.workerThread = thread;
        connect( thread, &QThread::finished, this, [this, res, thread]() {
            m_proofRun.workerThread = nullptr;
            m_proofRun.probingGpu = false;
            thread->deleteLater();

            if( !m_identityOverriddenForTest && res->hasProbedIdentity )
            {
                m_identity = res->nowIdentity;
                m_identityKnown = true;
            }
            if( res->cleaned )
            {
                m_proofRun.cleaned = true;
                m_proofRun.cleanupRefused = res->cleanupRefused;
            }
            else
            {
                res->claimed = true;
                m_proofRun.runDirPin = std::move( res->runDirPin );
            }

            if( res->confirmedFailure )
            {
                /* A pre-GPU result strictly beats any late cancel arriving during cleanup: inconclusive. */
                m_proofRun.proof.comparisonError = res->error;
                reportCompareInconclusive( res->error );
                finalizeProofCleanupDone();
                return;
            }
            if( res->cancelled || ( m_verifyCancelled && m_verifyCancelled->load( std::memory_order_acquire ) ) )
            {
                endCompareStatus( tr( "GPU/CPU compare cancelled" ) );
                finishProof( false );
                return;
            }
            if( !res->ok )
            {
                m_proofRun.proof.comparisonError = res->error;
                reportCompareInconclusive( res->error );
                finalizeProofCleanupDone();
                return;
            }
            QString error;
            if( !m_pool.start( QLatin1String( kProofGpuId ), m_proofRun.gpuJobFile, true,
                               m_proofRun.proof.identity.reconDllPath,
                               m_proofRun.proof.identity.singlePinnedGpuUuid(),
                               m_proofRun.proof.identity.reconDllSha256, &error ) )
            {
                m_proofRun.proof.gpuExitCode = -1;
                finishProof( true );
                return;
            }
            emit gpuProofStatus( tr( "Comparing GPU and CPU export: GPU run" ) );
        } );
        thread->start();
        return;
    }
    m_proofRun.proof.gpuExitCode = exitCode;
    if( exitCode != 0 )
    {
        finishProof( true );
        return;
    }
    compareProof();
}

void BatchManager::compareProof()
{
    if( !m_proofRun.confirmedReceiptFailure
     && m_verifyCancelled && m_verifyCancelled->load( std::memory_order_acquire ) )
    {
        endCompareStatus( tr( "GPU/CPU compare cancelled" ) );
        finishProof( false );
        return;
    }
    /* Preflight link checks, byte-for-byte comparison, final identity re-probe, the report files AND recursive
     * cleanup of our exclusive runDir all execute OFF the GUI thread with exclusive ProofRunPin ownership so
     * the UI never blocks and shutdown can detach safely without handle races. */
    m_proofRun.comparing = true;
    emit gpuProofStatus( tr( "Comparing GPU and CPU export: comparing every file byte for byte" ) );
    if( m_verifyCancelled && m_verifyCancelled->load( std::memory_order_acquire ) )
    {
        m_proofRun.comparing = false;
        endCompareStatus( tr( "GPU/CPU compare cancelled" ) );
        finishProof( false );
        return;
    }
    const QString base = m_proofRun.base;
    const QString root = m_proofRun.root;
    const QString cpuRoot = m_proofRun.cpuJob.job.outputPath;
    const QString gpuRoot = m_proofRun.gpuJob.job.outputPath;
    const QString storeDir = m_store.directory();
    const bool createdParent = m_proofRun.createdScratchParent;
    const ProofProbeConfig probeCfg = currentProbeConfig();
    const QStringList inputFingerprint = m_proofRun.inputFingerprint;
    const BatchJob sourceJob = m_proofRun.cpuJob.job;
    std::shared_ptr<std::atomic<bool>> cancelFlag = m_verifyCancelled;

    struct CompareState
    {
        GpuExportProof work;
        std::unique_ptr<ProofRunPin> runDirPin;
        bool hasProbedIdentity = false;
        GpuExportIdentity nowIdentity;
        bool decided = false;   /* a result exists that no late cancel may discard */
        bool compared = false;  /* compareTrees ran to completion: a report is written */
        QString reportPath;
        QString reportError;
        QString cleanupRefused;
    };
    auto state = std::make_shared<CompareState>();
    state->work = m_proofRun.proof;
    state->runDirPin = std::move( m_proofRun.runDirPin );

    QThread *thread = QThread::create( [state, base, root, cpuRoot, gpuRoot, storeDir, createdParent, probeCfg,
                                        inputFingerprint, sourceJob, cancelFlag]() {
        auto isCancelledNow = [&]() {
            return cancelFlag && cancelFlag->load( std::memory_order_acquire );
        };
        if( !state->work.comparisonError.isEmpty() )
        {
            state->decided = true; /* a receipt already decided it: inconclusive */
        }
        else if( !isCancelledNow() )
        {
            if( !state->runDirPin || !state->runDirPin->stillMatches( root )
             || gpu_export_proof::hasLinkedAncestorOrSelf( base )
             || gpu_export_proof::hasLinkedAncestorOrSelf( root )
             || gpu_export_proof::hasLinkedAncestorOrSelf( cpuRoot )
             || gpu_export_proof::hasLinkedAncestorOrSelf( gpuRoot ) )
            {
                state->work.comparisonError = QStringLiteral("compare scratch folder or an ancestor became a link or reparse point");
                state->decided = true;
            }
            else
            {
                QString error;
                bool compareCancelled = false;
                const bool compareOk = state->work.compareTrees( cpuRoot, gpuRoot, &error, cancelFlag.get(), &compareCancelled );
                if( !compareOk && !compareCancelled && state->work.comparisonError.isEmpty() )
                    state->work.comparisonError = error.isEmpty() ? QStringLiteral("comparison failed") : error;
                const CompareSettlement settled = settleComparison( &state->work, compareOk, compareCancelled );
                state->decided = settled.decided;
                state->compared = settled.compared;
                if( state->compared )
                {
                    /* Re-check binaries/GPU identity and the export inputs off the GUI thread: a change mid-run makes
                     * the result inconclusive (a delta could come from the change, not the GPU path). */
                    state->nowIdentity = probeGpuIdentityOffThread( probeCfg, nullptr );
                    state->hasProbedIdentity = true;
                    QString changed = describeIdentityChange( state->work.identity, state->nowIdentity );
                    /* No cancel flag: the result is decided, and a late cancel never cuts this re-check short. */
                    if( changed.isEmpty() )
                        changed = describeExportInputChange( inputFingerprint,
                                                             exportInputsFingerprint( sourceJob, QFileInfo( probeCfg.programPath ).absolutePath() ) );
                    if( !changed.isEmpty() )
                        state->work.comparisonError = QStringLiteral("%1 during the compare").arg( changed );
                }
            }
        }
        /* Every completed comparison leaves a report (json + defect text); a failed save is a status message only. */
        if( state->compared )
            state->reportPath = saveCompareReport( storeDir, state->work, &state->reportError );
        cleanupExclusiveProofRunDir( base, root, std::move( state->runDirPin ), createdParent, &state->cleanupRefused );
    } );
    m_proofRun.workerThread = thread;
    connect( thread, &QThread::finished, this, [this, state, thread]() {
        m_proofRun.workerThread = nullptr;
        if( !m_identityOverriddenForTest && state->hasProbedIdentity )
        {
            m_identity = state->nowIdentity;
            m_identityKnown = true;
        }
        m_proofRun.proof = state->work;
        m_proofRun.cleaned = true;
        m_proofRun.cleanupRefused = state->cleanupRefused;
        thread->deleteLater();
        m_proofRun.comparing = false;
        if( state->decided )
        {
            /* Decided before cleanup; a late cancel during cleanup never masks it. */
            if( state->compared ) m_lastCompareReportPath = state->reportPath;
            publishCompareResult( state->reportPath, state->compared ? state->reportError : QString() );
            finalizeProofCleanupDone();
            return;
        }
        if( m_verifyCancelled && m_verifyCancelled->load( std::memory_order_acquire ) )
        {
            endCompareStatus( tr( "GPU/CPU compare cancelled" ) );
            finishProof( false );
            return;
        }
        finishProof( true );
    } );
    thread->start();
}

namespace {

/* adversary 14b07074 A2: move a finished temporary file to its final name only if that name is free (never replacing a
 * file, with no check-then-write race): MoveFileExW without MOVEFILE_REPLACE_EXISTING, or link() + unlink() on POSIX.
 * QFile::rename is not used: when its rename fails it falls back to copying over the target. adversary ad126a4c A9
 * sibling: a temporary name the POSIX route cannot unlink after the link is added to *kept. */
bool publishWithoutReplacing( const QString &from, const QString &to, QStringList *kept )
{
#ifdef Q_OS_WIN
    Q_UNUSED( kept );
    return MoveFileExW( reinterpret_cast<LPCWSTR>( QDir::toNativeSeparators( from ).utf16() ),
                        reinterpret_cast<LPCWSTR>( QDir::toNativeSeparators( to ).utf16() ),
                        MOVEFILE_WRITE_THROUGH ) != 0;
#else
    const QByteArray f = QFile::encodeName( from );
    if( ::link( f.constData(), QFile::encodeName( to ).constData() ) != 0 ) return false;
    if( ::unlink( f.constData() ) != 0 && kept ) *kept << QDir::toNativeSeparators( from );
    return true;
#endif
}

/* True when path is a regular file holding exactly bytes. */
bool fileHoldsExactly( const QString &path, const QByteArray &bytes )
{
    QFile f( path );
    if( !QFileInfo( path ).isFile() || f.size() != bytes.size() || !f.open( QIODevice::ReadOnly ) ) return false;
    return f.readAll() == bytes;
}

/* A new file under a name of its own (".<stem>.<uuid>.tmp" in dir), holding bytes; empty on failure. adversary ad126a4c A9:
 * a failed write's file that cannot be removed is added to *kept. */
QString writeTemporarySibling( const QString &dir, const QString &stem, const QByteArray &bytes, QStringList *kept )
{
    const QString path = QDir( dir ).filePath( QStringLiteral(".%1.%2.tmp")
                                                   .arg( stem, QUuid::createUuid().toString( QUuid::WithoutBraces ) ) );
    QFile f( path );
    if( !f.open( QIODevice::WriteOnly | QIODevice::NewOnly ) ) return QString();
    const bool ok = f.write( bytes ) == bytes.size() && f.flush();
    f.close();
    if( !ok || f.error() != QFileDevice::NoError )
    {
        if( QFileInfo::exists( path ) && !QFile::remove( path ) && kept ) *kept << QDir::toNativeSeparators( path );
        return QString();
    }
    return path;
}

} // namespace

QString BatchManager::saveCompareReport( const QString &storeDir, const GpuExportProof &proof, QString *error,
                                        const QString &stemIn, bool failTextForTest,
                                        const std::function<void( const QString &, const QString & )> &afterTextPublishedForTest )
{
    const QString dir = QDir( storeDir ).filePath( QStringLiteral("gpu-compare-reports") );
    const QString stem = stemIn.isEmpty()
        ? QDateTime::currentDateTimeUtc().toString( QStringLiteral("yyyyMMddTHHmmsszzzZ") ) : stemIn;
    /* adversary 14b07074 A11: a stem is a file name, never a path out of gpu-compare-reports. */
    if( stem.contains( QLatin1Char('/') ) || stem.contains( QLatin1Char('\\') ) || stem.startsWith( QLatin1Char('.') ) )
    {
        if( error ) *error = tr( "report name %1 is not a plain file name" ).arg( stem );
        return QString();
    }
    if( gpu_export_proof::hasLinkedAncestorOrSelf( dir ) )
    {
        if( error ) *error = tr( "%1 crosses a link or reparse point" ).arg( QDir::toNativeSeparators( dir ) );
        return QString();
    }
    if( !QDir().mkpath( dir ) || !QFileInfo( dir ).isDir() )
    {
        if( error ) *error = tr( "cannot create %1" ).arg( QDir::toNativeSeparators( dir ) );
        return QString();
    }
    /* adversary 14b07074 A2: no empty reservations under final names. Both files are written in full to temporary
     * siblings, then published without replacing anything: the .txt first, the .json last (the .json marks a complete
     * pair, so no reader ever finds a .json without its finished .txt; an abrupt exit in between leaves only a .txt).
     * Every removal is checked, and the error names what could not be removed. */
    QStringList kept;
    auto removeOrKeep = [&kept]( const QString &path ) {
        if( !path.isEmpty() && QFileInfo::exists( path ) && !QFile::remove( path ) )
            kept << QDir::toNativeSeparators( path );
    };
    auto keptNote = [&kept]() {
        return kept.isEmpty() ? tr( "nothing was kept" ) : tr( "kept: %1" ).arg( kept.join( QStringLiteral(", ") ) );
    };
    const QByteArray text = proof.defectReport().toUtf8();
    const QString txtTmp = failTextForTest ? QString() : writeTemporarySibling( dir, stem, text, &kept );
    if( txtTmp.isEmpty() )
    {
        if( error ) *error = tr( "cannot write the defect text for %1 in %2; %3" )
                                 .arg( stem + QStringLiteral(".txt"), QDir::toNativeSeparators( dir ), keptNote() );
        if( !kept.isEmpty() ) qWarning().noquote() << "BatchManager: GPU compare report" << keptNote();
        return QString();
    }
    const QString jsonTmp = writeTemporarySibling( dir, stem, QJsonDocument( proof.toJson() ).toJson( QJsonDocument::Indented ), &kept );
    if( jsonTmp.isEmpty() )
    {
        removeOrKeep( txtTmp );
        if( error ) *error = tr( "cannot write %1 in %2; %3" ).arg( stem + QStringLiteral(".json"), QDir::toNativeSeparators( dir ), keptNote() );
        if( !kept.isEmpty() ) qWarning().noquote() << "BatchManager: GPU compare report" << keptNote();
        return QString();
    }
    for( int n = 0; n < 100; ++n )
    {
        const QString name = n == 0 ? stem : QStringLiteral("%1-%2").arg( stem ).arg( n );
        const QString j = QDir( dir ).filePath( name + QStringLiteral(".json") );
        const QString t = QDir( dir ).filePath( name + QStringLiteral(".txt") );
        if( QFileInfo::exists( j ) || QFileInfo::exists( t ) ) continue;
        if( gpu_export_proof::hasLinkedAncestorOrSelf( j ) || gpu_export_proof::hasLinkedAncestorOrSelf( t ) ) continue;
        if( !publishWithoutReplacing( txtTmp, t, &kept ) ) continue; /* taken meanwhile: try the next name */
        if( afterTextPublishedForTest ) afterTextPublishedForTest( t, j );
        if( publishWithoutReplacing( jsonTmp, j, &kept ) )
        {
            /* adversary ad126a4c A8: the .json is advertised only while the .txt beside it holds exactly the text this
             * report wrote; if something moved, cut or replaced it in between, the .json is taken back, the .txt (no longer
             * this report's) is left alone, and nothing is reported as saved. */
            if( fileHoldsExactly( t, text ) )
            {
                if( !kept.isEmpty() ) qWarning().noquote() << "BatchManager: GPU compare report" << keptNote();
                return j;
            }
            removeOrKeep( j );
            if( error ) *error = tr( "%1 disappeared or changed before %2 was published; %3" )
                                     .arg( QDir::toNativeSeparators( t ), QDir::toNativeSeparators( j ), keptNote() );
            if( !kept.isEmpty() ) qWarning().noquote() << "BatchManager: GPU compare report" << keptNote();
            return QString();
        }
        /* The .json could not be published: take the .txt back so no half pair is left, and say what stayed. */
        removeOrKeep( t );
        removeOrKeep( jsonTmp );
        if( error ) *error = tr( "cannot publish %1; %2" ).arg( QDir::toNativeSeparators( j ), keptNote() );
        if( !kept.isEmpty() ) qWarning().noquote() << "BatchManager: GPU compare report" << keptNote();
        return QString();
    }
    removeOrKeep( txtTmp );
    removeOrKeep( jsonTmp );
    if( error ) *error = tr( "no free report name for %1 in %2; %3" ).arg( stem, QDir::toNativeSeparators( dir ), keptNote() );
    if( !kept.isEmpty() ) qWarning().noquote() << "BatchManager: GPU compare report" << keptNote();
    return QString();
}

BatchManager::CompareSettlement BatchManager::settleComparison( GpuExportProof *work, bool compareOk, bool compareCancelled )
{
    CompareSettlement s;
    if( compareCancelled )
    {
        /* A7: a difference already counted is evidence; keep it as a (partial) compare and drop the cancel note.
         * adversary 14b07074 A3: and say it is partial, in the status, the json and the .txt: the counts cover only the
         * files compared before the cancel, and the per-clip DNG tally never ran. */
        if( work->hasDelta() )
        {
            work->comparisonError.clear();
            work->partial = true;
            work->partialReason = QStringLiteral("the compare was cancelled after %1 file(s) were compared; files not yet "
                                                 "compared were not checked, so more may differ")
                                      .arg( work->filesCompared );
            s.decided = true;
            s.compared = true;
        }
        return s;
    }
    work->partial = false;
    work->partialReason.clear();
    s.decided = true;          /* a finished comparison, or a non-cancelled compare error, beats a late cancel */
    s.compared = compareOk;
    return s;
}

QString BatchManager::compareDeltaStatus( const GpuExportProof &p, const QString &reportPath, const QString &reportError )
{
    const qint64 differ = p.mismatchedCount + p.missingInGpuCount + p.extraInGpuCount;
    const QString where = p.deltaSummary();
    const QString saved = reportPath.isEmpty()
        ? tr( "the report could not be saved: %1" ).arg( reportError )
        : tr( "report saved to %1" ).arg( QDir::toNativeSeparators( reportPath ) );
    if( p.partial )
        return tr( "PARTIAL DELTA: at least %1 file(s) differ (%2); %3; %4" ).arg( differ ).arg( where, p.partialReason, saved );
    return tr( "DELTA: %1 file(s) differ (%2); %3" ).arg( differ ).arg( where, saved );
}

namespace {

/* SHA-256 of the whole file, read in 1 MiB blocks; empty when it cannot be read or cancelFlag is set. */
QString contentSha256( const QString &path, const std::atomic<bool> *cancelFlag )
{
    QFile f( path );
    if( !f.open( QIODevice::ReadOnly ) ) return QString();
    QCryptographicHash h( QCryptographicHash::Sha256 );
    while( !f.atEnd() )
    {
        if( cancelFlag && cancelFlag->load( std::memory_order_acquire ) ) return QString();
        const QByteArray block = f.read( 1 << 20 );
        if( block.isEmpty() ) return f.error() == QFileDevice::NoError && f.atEnd() ? QString::fromLatin1( h.result().toHex() ) : QString();
        h.addData( block );
    }
    return QString::fromLatin1( h.result().toHex() );
}

/* Every external dark frame a receipt names (<darkFrameFileName>, ReceiptLoader.cpp). adversary ad126a4c A2: the loader
 * keeps the LAST tag; all of them are listed (the last one is the one in effect), so none can change unseen. */
QStringList receiptDarkFrames( const QString &receiptPath )
{
    QStringList out;
    QFile f( receiptPath );
    if( !f.open( QIODevice::ReadOnly ) ) return out;
    QXmlStreamReader xml( &f );
    while( !xml.atEnd() )
    {
        if( xml.readNext() == QXmlStreamReader::StartElement && xml.name() == QLatin1String("darkFrameFileName") )
        {
            const QString dark = xml.readElementText().trimmed();
            if( !dark.isEmpty() ) out << dark;
        }
    }
    return out;
}

} // namespace

QStringList BatchManager::exportInputsFingerprint( const BatchJob &job, const QString &childWorkDir,
                                                   const std::atomic<bool> *cancelFlag )
{
    QStringList out;
    const QDir workDir( childWorkDir );
    /* adversary 14b07074 A1: the child opens relative paths from its own working directory (BatchWorkerPool), so they
     * resolve there, never against this process's CWD. */
    auto resolve = [&workDir]( const QString &path ) {
        return path.isEmpty() ? QString() : QDir::cleanPath( workDir.absoluteFilePath( path ) );
    };
    /* Size and the full content hash: an in-place edit with its length and time restored is still seen. */
    auto digest = [&out, cancelFlag]( const QString &label, const QString &path ) {
        if( path.isEmpty() ) return;
        const QFileInfo fi( path );
        out << QStringLiteral("%1 %2|%3").arg( label, QDir::toNativeSeparators( path ),
                                                fi.isFile() ? QStringLiteral("%1:%2").arg( fi.size() ).arg( contentSha256( path, cancelFlag ) )
                                                            : QStringLiteral("missing") );
    };
    /* A clip and the chunks the MLV reader opens beside it (video_mlv.c load_all_chunks): for an .mlv, its name with the
     * last two characters replaced by 00, 01, ... 98, up to the first one missing (recorded, so a new chunk counts). */
    auto digestClip = [&]( const QString &label, const QString &path ) {
        digest( label, path );
        if( path.size() < 2 || QFileInfo( path ).suffix().compare( QLatin1String("mlv"), Qt::CaseInsensitive ) != 0 ) return;
        /* adversary ad126a4c A1: the .MAPP index a full open reads instead of walking the clip (video_mlv.c load_mapp: the
         * path up to its last '.' + ".MAPP"); recorded when missing too, so one that appears counts. */
        const QString mapp = path.left( path.lastIndexOf( QLatin1Char('.') ) ) + QStringLiteral(".MAPP");
        if( QFileInfo( mapp ).isFile() ) digest( label + QStringLiteral(" index"), mapp );
        else out << QStringLiteral("%1 index %2|missing").arg( label, QDir::toNativeSeparators( mapp ) );
        for( int n = 0; n < 99; ++n )
        {
            const QString chunk = path.left( path.size() - 2 ) + QStringLiteral("%1").arg( n, 2, 10, QLatin1Char('0') );
            if( !QFileInfo( chunk ).isFile() )
            {
                out << QStringLiteral("%1 chunk %2|missing").arg( label, QDir::toNativeSeparators( chunk ) );
                break;
            }
            digest( label + QStringLiteral(" chunk"), chunk );
        }
    };
    /* A receipt and the external dark frame it names (ReceiptApplier.cpp loads it from the child's working directory). */
    auto digestReceipt = [&]( const QString &label, const QString &path ) {
        if( path.isEmpty() ) return;
        digest( label, path );
        for( const QString &dark : receiptDarkFrames( path ) )
            digestClip( label + QStringLiteral(" dark frame"), resolve( dark ) );
    };
    digest( QStringLiteral("DNG properties"), QStandardPaths::writableLocation( QStandardPaths::DocumentsLocation )
                                                  + QStringLiteral("/mlv-dng-params.txt") );
    digestReceipt( QStringLiteral("job receipt"), resolve( job.receiptPath ) );
    /* With no job receipt, a clip with no receipt of its own uses the GUI default receipt when it is enabled
     * (BatchRunner.cpp, receipt priorities 2 and 3). */
    bool clipUsesRunReceipt = false;
    for( const BatchJobClip &clip : job.clips )
        if( clip.receiptPath.isEmpty() ) clipUsesRunReceipt = true;
    if( job.receiptPath.isEmpty() && clipUsesRunReceipt )
    {
        std::unique_ptr<QSettings> set = automation_settings::openAppSettings();
        if( set->value( QStringLiteral("defaultReceiptEnabled"), false ).toBool() )
        {
            const QString def = set->value( QStringLiteral("defaultReceiptFileName") ).toString();
            if( !def.isEmpty() && def != QDir::homePath() ) digestReceipt( QStringLiteral("default receipt"), resolve( def ) );
        }
    }
    for( const BatchJobClip &clip : job.clips )
    {
        digestReceipt( QStringLiteral("clip receipt"), resolve( clip.receiptPath ) );
        digestClip( QStringLiteral("clip"), resolve( clip.path ) );
    }
    /* ad126a4c A1 sibling: the focus (.fpm) and bad (.bpm) pixel maps the child opens by a bare name, so from its working
     * directory (pixelproc.c load_pixel_map: "<camera id>_<w>x<h>" + the suffix). Every one there is listed, so a map
     * that is edited, appears or goes away between the stages counts. */
    const QStringList maps = workDir.entryList( { QStringLiteral("*.fpm"), QStringLiteral("*.bpm") },
                                                QDir::Files | QDir::Hidden, QDir::Name | QDir::IgnoreCase );
    out << QStringLiteral("pixel maps %1|%2").arg( QDir::toNativeSeparators( workDir.absolutePath() ) ).arg( maps.size() );
    for( const QString &map : maps )
        digest( QStringLiteral("pixel map"), workDir.absoluteFilePath( map ) );
    return out;
}

QString BatchManager::describeExportInputChange( const QStringList &before, const QStringList &now )
{
    if( before == now ) return QString();
    for( int i = 0; i < qMax( before.size(), now.size() ); ++i )
        if( before.value( i ) != now.value( i ) )
            return QStringLiteral("an export input changed (%1)")
                       .arg( ( before.value( i ).isEmpty() ? now.value( i ) : before.value( i ) ).section( QLatin1Char('|'), 0, 0 ) );
    return QStringLiteral("an export input changed");
}

void BatchManager::endCompareStatus( const QString &text )
{
    m_lastCompareStatus = text;
    emit gpuProofStatus( text );
}

void BatchManager::reportCompareInconclusive( const QString &reason )
{
    m_lastVerifyError = tr( "Compare inconclusive: %1" )
                            .arg( reason.isEmpty() ? tr( "the compare did not finish" ) : reason );
    endCompareStatus( m_lastVerifyError );
}

void BatchManager::publishCompareResult( const QString &reportPath, const QString &reportError )
{
    /* Owner ruling 2026-11-29: identical, a DELTA (a defect for the user to raise) or inconclusive. None of them
     * touches the gate; a failed child, zero GPU frames or a changed backend is inconclusive, never a delta. */
    const GpuExportProof &p = m_proofRun.proof;
    const QString saveNote = reportError.isEmpty() ? QString()
                           : tr( " (the report could not be saved: %1)" ).arg( reportError );
    QString inconclusive;
    if( !p.comparisonError.isEmpty() ) /* the receipt or compare error that decided it (e.g. no GPU frames) */
        inconclusive = p.comparisonError;
    else if( p.cpuExitCode != 0 )
        inconclusive = tr( "the CPU export failed (exit %1)" ).arg( p.cpuExitCode );
    else if( p.gpuExitCode != 0 )
        inconclusive = tr( "the GPU export failed (exit %1)" ).arg( p.gpuExitCode );
    else if( p.gpuFramesTotal() <= 0 )
        inconclusive = tr( "the GPU produced no frames (not a Dual ISO clip, a setting outside the GPU's scope, or no CUDA backend)" );
    if( inconclusive.isEmpty() && p.hasDelta() )
    {
        m_lastVerifyError = compareDeltaStatus( p, reportPath, reportError ); /* adversary 14b07074 A3: PARTIAL when cut short */
        endCompareStatus( m_lastVerifyError );
        emit gpuCompareDelta( p.defectReport(), reportPath );
        return;
    }
    QString why;
    if( inconclusive.isEmpty() && !p.passed( &why ) ) inconclusive = why;
    if( !inconclusive.isEmpty() )
    {
        m_lastVerifyError = tr( "Compare inconclusive: %1" ).arg( inconclusive ) + saveNote;
        endCompareStatus( m_lastVerifyError );
        return;
    }
    m_lastVerifyError.clear();
    endCompareStatus( tr( "GPU and CPU exports identical: %1 files (%2 GPU frames)" )
                          .arg( p.filesCompared ).arg( p.gpuFramesTotal() ) + saveNote );
}

void BatchManager::finishProof( bool record, bool confirmedFailure )
{
    const bool isCancelled = m_verifyCancelled && m_verifyCancelled->load( std::memory_order_acquire );
    if( record && ( confirmedFailure || !isCancelled ) )
        publishCompareResult( QString(), QString() ); /* no comparison ran: a status, no report */

    if( !m_proofRun.cleaned && !m_proofRun.root.isEmpty() && !m_proofRun.cleaning && m_proofRun.runDirPin )
    {
        /* Run recursive cleanup off the GUI thread (early-exit path before compareProof),
         * transferring exclusive ProofRunPin ownership to the worker. */
        m_proofRun.cleaning = true;
        const QString base = m_proofRun.base;
        const QString root = m_proofRun.root;
        const bool createdParent = m_proofRun.createdScratchParent;
        struct CleanupState
        {
            std::unique_ptr<ProofRunPin> runDirPin;
            QString cleanupRefused;
        };
        auto state = std::make_shared<CleanupState>();
        state->runDirPin = std::move( m_proofRun.runDirPin );
        QThread *thread = QThread::create( [base, root, createdParent, state]() {
            cleanupExclusiveProofRunDir( base, root, std::move( state->runDirPin ), createdParent, &state->cleanupRefused );
        } );
        m_proofRun.workerThread = thread;
        connect( thread, &QThread::finished, this, [this, state, thread]() {
            m_proofRun.workerThread = nullptr;
            m_proofRun.cleaned = true;
            m_proofRun.cleaning = false;
            m_proofRun.cleanupRefused = state->cleanupRefused;
            thread->deleteLater();
            finalizeProofCleanupDone();
        } );
        thread->start();
        return;
    }

    finalizeProofCleanupDone();
}

void BatchManager::finalizeProofCleanupDone()
{
    if( !m_proofRun.cleanupRefused.isEmpty() )
    {
        qWarning().noquote() << "BatchManager: GPU verification scratch cleanup kept:"
                             << QDir::toNativeSeparators( m_proofRun.cleanupRefused );
        emit jobFilesKept( QLatin1String( kProofGpuId ),
                           tr( "GPU/CPU compare scratch files were kept at %1 (link, reparse point, or in use)." )
                               .arg( QDir::toNativeSeparators( m_proofRun.cleanupRefused ) ) );
    }
    m_proofRun = ProofRun();
    /* adversary 14b07074 A5: a gate refresh refused or dropped while the compare ran is redone now, so Use GPU never
     * stays on a stale or unready snapshot after a compare. ad126a4c A6: and after EVERY compare, owed or not: the
     * compare may have found the backend changed or gone, which the cached snapshot does not know. */
    {
        m_gateRefreshOwedAfterCompare = false;
        if( m_gateRefreshThread ) m_gateRefreshQueued = true; /* one is probing: run again when it ends */
        else refreshGpuGateAsync( false );
    }
    emit gpuProofChanged();
    schedule();
}
