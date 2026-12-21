#include "BatchManager.h"

#include "AtomicFileReplace.h"
#include "AutomationSettings.h"
#include "FpmInstaller.h"   /* r10: FpmMapStateLock */
#include "../../src/batch/BatchJob.h"
#include "../../src/batch/BatchRenderedVideoPlan.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDebug>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QSet>
#include <QSettings>
#include <QStandardPaths>
#include <QStorageInfo>
#include <QThread>
#include <QUuid>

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

/* PR1140-FPM-DIALOG-CANCEL-CLEANUP-1 r3 (adversary d0f0204d A2): a focus pixel map decision is open in the window.
 * r6 (adversary ce7a9123 A1/A3/A5): it holds every job, so no clip has to be matched to the window's. */
bool BatchManager::dispatchHeld() const
{
    return m_dispatchHold && m_dispatchHold();
}

void BatchManager::schedule()
{
    if( !m_queueRunning || m_proofRun.active ) return;
    // PR1140-FPM-DIALOG-CANCEL-CLEANUP-1 r3/r6: an FPM decision is open; resumeHeldDispatch() schedules again
    if( dispatchHeld() ) return;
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
    const bool wantsGpu = job->gpuExport && !isRenderedFormat( job->job.exportFormat );
    const bool gpu = wantsGpu && allowGpu && !m_pool.hasRunningGpuJob();
    const QString useDll = gpu ? pinnedDll : QString();
    const QString useDllSha256 = gpu ? pinnedDllSha256 : QString();
    const QString useGpuUuid = gpu ? pinnedGpuUuid : QString();
    if( wantsGpu && !gpu )
    {
        const QString reason = gpuFallbackReason.isEmpty()
            ? tr( "GPU export has not been verified on this machine" ) : gpuFallbackReason;
        job->gpuFallbackReason = reason;
        job->message = tr( "GPU export is not verified (%1); running on the CPU" ).arg( reason );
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
        /* r9 fix iteration 1 (adversary 17fcbe38 A1): every event of a run that holds a receipt failure looks at the maps,
         * not only the event that brought the first failure (a later clip's receipt, after the maps changed) */
        /* r10 (adversary c2d337df A3 sibling): the look at the maps and the revocation below are one step for an install */
        std::unique_ptr<FpmMapStateLock> mapsHeld;
        if( !m_proofRun.proof.comparisonError.isEmpty()
         && !( m_verifyCancelled && m_verifyCancelled->load( std::memory_order_acquire ) ) )
        {
            mapsHeld.reset( new FpmMapStateLock );
            if( !mapsHeld->held() )   /* r10 fix iteration 1 (adversary 3f01d227 A2): an install may be under way; nothing is revoked */
            {
                emit gpuProofStatus( tr( "GPU verification cancelled: the focus pixel maps could not be locked" ) );
                m_proofRun.receiptCancelled = true;   // r11 (adversary d79713ec A3): no later exit records this run
                cancelGpuVerification();
                return;
            }
            if( proofMapsChanged() )   /* r9 (adversary a4af68d1 A4): a run under changed maps revokes nothing; it ends now, as a cancellation */
            {
                /* The renders ran under other maps than the start's, so the receipt's failure proves nothing about the
                 * GPU path and the run can only end as a cancellation; ending it now frees the GPU instead of waiting
                 * for a child whose outcome would be discarded (finishProof). r10 (adversary c2d337df A1): a revocation
                 * an earlier receipt of this run persisted stands; finishProof shows it in the cached gate. */
                emit gpuProofStatus( tr( "GPU verification cancelled: the focus pixel maps changed while it ran" ) );
                m_proofRun.receiptCancelled = true;   // r11 (adversary d79713ec A3)
                cancelGpuVerification();
                return;
            }
        }
        if( !hadReceiptError && !m_proofRun.proof.comparisonError.isEmpty()
         && !( m_verifyCancelled && m_verifyCancelled->load( std::memory_order_acquire ) ) )
        {
            /* A non-cancelled worker receipt recorded a definitive failure (e.g. skipped frames or
             * contradictory telemetry): persist revocation immediately so a late cancel or exit
             * cannot leave an older passing proof intact. */
            m_proofRun.confirmedReceiptFailure = true;
            const QString proofPath = gpuProofPath();
            // r11 (adversary d79713ec A7): a passing proof the revocation could not remove is remembered, so a run that
            // then ends without recording keeps the gate locked (invalidateGpuProofOnFailure's latch) instead of letting
            // a fresh load of that proof unlock it
            if( QFileInfo::exists( proofPath )
             && ( gpu_export_proof::hasLinkedAncestorOrSelf( proofPath ) || !QFile::remove( proofPath ) ) )
                m_proofRun.revocationLeftProofOnDisk = true;
            QString revokeErr;
            if( !gpu_export_proof::writeRevocationMarker( proofPath, m_proofRun.proof.comparisonError, &revokeErr ) )
            {
                // r12 (adversary 0616f786 A7): a revocation that persisted nothing latches too: a proof the store hid
                // (out of reach, so not visible above) can come back and must not unlock the gate
                m_proofRun.revocationLeftProofOnDisk = true;
                qWarning().noquote() << "BatchManager: failed to persist GPU proof revocation:" << revokeErr;
            }
        }
        if( BatchJobStore::applyEvent( run, event ) )
            emit gpuProofStatus( tr( "Verifying GPU export: %1 run, %2/%3 frames" )
                                 .arg( id == QLatin1String( kProofCpuId ) ? tr( "CPU" ) : tr( "GPU" ) )
                                 .arg( run->framesDone ).arg( qMax( run->framesTotal, run->framesDone ) ) );
        return;
    }
    QueuedJob *q = m_store.find( id );
    if( !q ) return;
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
            if( !q->gpuFallbackReason.isEmpty() )
                q->message = tr( "Ran on CPU (GPU export not verified: %1)" ).arg( q->gpuFallbackReason );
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
    }
    else if( m_gpuHardwareOverriddenForTest )
    {
        m_identity.gpuUuid = m_testGpuUuid;
        m_identity.gpuName = m_testGpuName;
        m_identity.driverVersion = m_testDriverVersion;
    }
    else if( forceHardwareProbe || changed
          || m_identity.gpuUuid.isEmpty() || m_identity.gpuName.isEmpty() || m_identity.driverVersion.isEmpty() )
    {
        m_identity.gpuUuid.clear();
        m_identity.gpuName.clear();
        m_identity.driverVersion.clear();
        gpu_export_proof::queryNvidiaSmiIdentity( &m_identity );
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
        if( !cfg.fixedIdentity.complete() && errorOut )
        {
            *errorOut = cfg.fixedIdentity.reconDllSha256.isEmpty()
                ? tr( "No CUDA backend at %1." ).arg( cfg.fixedIdentity.reconDllPath )
                : tr( "No NVIDIA GPU found (nvidia-smi did not answer)." );
        }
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
        if( errorOut ) *errorOut = tr( "CUDA_VISIBLE_DEVICES hides all GPUs or is invalid." );
        return id;
    }
    if( cfg.hardwareOverridden )
    {
        id.gpuUuid = cfg.testGpuUuid;
        id.gpuName = cfg.testGpuName;
        id.driverVersion = cfg.testDriverVersion;
        if( !id.complete() && errorOut )
            *errorOut = tr( "No NVIDIA GPU found (nvidia-smi did not answer)." );
        return id;
    }
    QString smiError;
    if( !gpu_export_proof::queryNvidiaSmiIdentity( &id, &smiError ) )
    {
        id.gpuUuid.clear();
        id.gpuName.clear();
        id.driverVersion.clear();
        if( errorOut )
            *errorOut = smiError.isEmpty()
                ? tr( "No NVIDIA GPU found (nvidia-smi did not answer)." )
                : smiError;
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
        *error = tr( "No local non-network scratch directory is available for GPU verification." );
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

BatchManager::GpuGateSnapshot BatchManager::cachedGpuGateSnapshot() const
{
    GpuGateSnapshot snap = m_gateSnapshot;
    if( m_lastVerifySaveFailed )
    {
        snap.ready = true;
        snap.allowed = false;
        snap.pinnedDllPath.clear();
        snap.pinnedDllSha256.clear();
        snap.pinnedGpuUuid.clear();
        snap.reason = m_lastVerifyError.isEmpty()
            ? tr( "the latest GPU verification proof could not be saved" ) : m_lastVerifyError;
    }
    else if( !snap.ready )
    {
        snap.allowed = false;
        snap.pinnedDllPath.clear();
        snap.pinnedDllSha256.clear();
        snap.pinnedGpuUuid.clear();
        snap.reason = tr( "checking GPU verification status..." );
    }
    return snap;
}

void BatchManager::updateGateSnapshotFromState( const GpuExportIdentity &id, bool hasProof, const GpuExportProof &proof )
{
    ++m_gpuGateRefreshGen;
    m_gateSnapshot = GpuGateSnapshot();
    m_gateSnapshot.ready = true;
    m_gateSnapshot.hasProof = hasProof;
    if( hasProof )
    {
        m_gateSnapshot.proofDate = proof.createdUtc.left( 10 );
        m_gateSnapshot.filesCompared = proof.filesCompared;
        m_gateSnapshot.gpuFramesTotal = proof.gpuFramesTotal();
    }
    if( m_lastVerifySaveFailed )
    {
        m_gateSnapshot.allowed = false;
        m_gateSnapshot.reason = m_lastVerifyError.isEmpty()
            ? tr( "the latest GPU verification proof could not be saved" ) : m_lastVerifyError;
    }
    else if( !hasProof )
    {
        m_gateSnapshot.allowed = false;
        m_gateSnapshot.reason = gpu_export_proof::isRevoked( gpuProofPath() )
            ? tr( "GPU export proof was revoked after a failed verification" )
            : tr( "GPU export has not been verified on this machine" );
    }
    else
    {
        QString why;
        m_gateSnapshot.allowed = proof.validFor( id, &why );
        m_gateSnapshot.reason = why;
        if( m_gateSnapshot.allowed )
        {
            m_gateSnapshot.pinnedDllPath = id.reconDllPath;
            m_gateSnapshot.pinnedDllSha256 = id.reconDllSha256;
            m_gateSnapshot.pinnedGpuUuid = id.singlePinnedGpuUuid();
        }
    }
}

void BatchManager::invalidateGpuProofOnFailure( const QString &reason )
{
    /* Fail closed on ANY verification failure (including setup failure): clear any previous proof file on disk
     * if present AND ALWAYS persist revocation (sibling marker + QSettings fallback) even if proofPath currently
     * appears absent (e.g. proof directory temporarily inaccessible), so lockout survives restart until a new
     * passing proof saves cleanly. */
    const QString proofPath = gpuProofPath();
    bool staleProofRemains = false;
    if( QFileInfo::exists( proofPath ) )
    {
        if( gpu_export_proof::hasLinkedAncestorOrSelf( proofPath ) || !QFile::remove( proofPath ) )
            staleProofRemains = true;
    }
    QString revokeErr;
    if( !gpu_export_proof::writeRevocationMarker( proofPath, reason, &revokeErr ) )
    {
        staleProofRemains = true;   // r12 (adversary 0616f786 A7 sibling): nothing persisted; a hidden proof can come back
        qWarning().noquote() << "BatchManager: failed to persist GPU proof revocation:" << revokeErr;
    }
    m_lastVerifySaveFailed = staleProofRemains;
    m_lastVerifyError = tr( "GPU export NOT verified: %1" ).arg( reason );
    m_gpuLaunchRefreshGen = 0;
    updateGateSnapshotFromState( m_identityKnown ? m_identity : GpuExportIdentity(), false, GpuExportProof() );
    m_gateSnapshot.reason = m_lastVerifyError;
    emit gpuProofStatus( m_lastVerifyError );
}

/* PR1140-FPM-DIALOG-CANCEL-CLEANUP-1 r10 (adversary c2d337df A1): a receipt of this run revoked the proof on disk under the
 * start's maps, and the run then ended without recording (it was cancelled, or the maps changed after that receipt). The
 * revocation stands, so the cached gate the Batch Queue reads shows it; nothing on disk is touched again. */
void BatchManager::reflectPersistedRevocation( const QString &reason )
{
    // r11 (adversary d79713ec A7; fix iteration 1, c551d834 A4: a setup or GPU-probe revocation as well as a receipt's)
    if( m_proofRun.revocationLeftProofOnDisk ) m_lastVerifySaveFailed = true;
    m_lastVerifyError = tr( "GPU export NOT verified: %1" )
                            .arg( reason.isEmpty() ? tr( "a worker receipt of the verification failed" ) : reason );
    m_gpuLaunchRefreshGen = 0;
    updateGateSnapshotFromState( m_identityKnown ? m_identity : GpuExportIdentity(), false, GpuExportProof() );
    m_gateSnapshot.reason = m_lastVerifyError;
}

/* r10 fix iteration 1 (adversary 3f01d227 A4): a worker persisted this failure's revocation under the map state lock with
 * the start's maps. Its completion removes and revokes again (a proof the worker could not remove) only under the lock with
 * the maps still the start's; otherwise the worker's revocation stands and only the cached gate shows it. */
void BatchManager::invalidateProofOnPersistedFailure( const QString &reason )
{
    const FpmMapStateLock mapsHeld;
    if( !mapsHeld.held() || proofMapsChanged() )
    {
        reflectPersistedRevocation( reason );
        emit gpuProofStatus( m_lastVerifyError );
        return;
    }
    invalidateGpuProofOnFailure( reason );
}

void BatchManager::refreshGpuGateAsync( bool forLaunch )
{
    if( m_proofRun.active ) return;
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
    const QString proofPath = gpuProofPath();

    struct GateRefreshResult
    {
        GpuExportIdentity identity;
        bool hasProof = false;
        GpuExportProof proof;
    };
    auto res = std::make_shared<GateRefreshResult>();
    QThread *thread = QThread::create( [res, probeCfg, proofPath]() {
        res->identity = probeGpuIdentityOffThread( probeCfg, nullptr );
        QString err;
        res->hasProof = GpuExportProof::load( proofPath, &res->proof, &err );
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
            updateGateSnapshotFromState( m_identityOverriddenForTest ? m_identity : res->identity,
                                         res->hasProof, res->proof );
            if( thisRefreshForLaunch && ( !m_pool.hasRunningGpuJob() || !m_gateSnapshot.allowed ) )
                m_gpuLaunchRefreshGen = m_gpuGateRefreshGen;
            emit gpuProofChanged();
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
        }
        if( m_gpuLaunchRefreshPending )
        {
            m_gpuLaunchRefreshPending = false;
            schedule();
        }
    } );
    thread->start();
}

bool BatchManager::latestGpuProof( GpuExportProof *out )
{
    QString error;
    return GpuExportProof::load( gpuProofPath(), out, &error );
}

bool BatchManager::gpuExportAllowed( QString *why, bool forceHardwareProbe )
{
    if( m_lastVerifySaveFailed )
    {
        const QString reason = m_lastVerifyError.isEmpty()
            ? tr( "the latest GPU verification proof could not be saved" ) : m_lastVerifyError;
        if( why ) *why = reason;
        m_gateSnapshot.ready = true;
        m_gateSnapshot.allowed = false;
        m_gateSnapshot.pinnedDllPath.clear();
        m_gateSnapshot.pinnedDllSha256.clear();
        m_gateSnapshot.pinnedGpuUuid.clear();
        m_gateSnapshot.reason = reason;
        return false;
    }
    GpuExportProof proof;
    QString loadError;
    const bool hasProof = GpuExportProof::load( gpuProofPath(), &proof, &loadError );
    if( !hasProof )
    {
        const QString reason = gpu_export_proof::isRevoked( gpuProofPath() )
            ? ( loadError.isEmpty() ? tr( "GPU export proof was revoked after a failed verification" ) : loadError )
            : tr( "GPU export has not been verified on this machine" );
        if( why ) *why = reason;
        updateGateSnapshotFromState( m_identity, false, proof );
        m_gateSnapshot.reason = reason;
        return false;
    }
    const GpuExportIdentity &id = gpuIdentity( forceHardwareProbe );
    QString reason;
    const bool ok = proof.validFor( id, &reason );
    updateGateSnapshotFromState( id, true, proof );
    if( why ) *why = reason;
    return ok;
}

bool BatchManager::verifyGpuExport( const QString &jobId, QString *error )
{
    if( refuseIfReadOnly( error ) ) return false;
    if( m_proofRun.active )
    {
        if( error ) *error = tr( "A GPU verification is already running." );
        return false;
    }
    if( m_queueRunning || m_pool.runningCount() > 0 )
    {
        if( error ) *error = tr( "Pause the queue and wait for running jobs to stop before verifying." );
        return false;
    }
    /* PR1140-FPM-DIALOG-CANCEL-CLEANUP-1 r6 (adversary ce7a9123 A2, 9c383c74 A6): the proof renders the job's clips, so it
     * waits for an open focus pixel map decision as the queue does; its two launches check again (verifyProofHeld). */
    if( dispatchHeld() )
    {
        if( error ) *error = tr( "A focus pixel map decision is open in the window. Verify once it is answered." );
        return false;
    }
    const QueuedJob *q = m_store.find( jobId );
    if( !q || isRenderedFormat( q->job.exportFormat ) )
    {
        if( error ) *error = tr( "Select a CinemaDNG job with a Dual ISO clip to verify with." );
        return false;
    }

    QStringList expectedClips;
    QSet<QString> expectedSet;
    for( int i = 0; i < q->job.clips.size(); ++i )
    {
        const QString outName = batch_job::outputNameFor( q->job, i, nullptr );
        if( outName.trimmed().isEmpty() || expectedSet.contains( outName ) )
        {
            if( error ) *error = tr( "Job clip output names must be non-empty and unique to verify GPU export." );
            return false;
        }
        expectedSet.insert( outName );
        expectedClips << outName;
    }
    if( expectedClips.isEmpty() )
    {
        if( error ) *error = tr( "Select a CinemaDNG job with at least one clip to verify with." );
        return false;
    }
    // the start's look holds the map state lock as every later look does, so it never reads an install's provisional
    // sequence; with the lock not held (an install in flight) nothing starts
    unsigned long long lookedMapState = 0;
    {
        const FpmMapStateLock look;   // r11 (adversary d79713ec A4)
        if( !look.held() )
        {
            if( error ) *error = tr( "Focus pixel maps are being installed. Verify once the install is done." );
            return false;
        }
        lookedMapState = m_mapStateGeneration ? m_mapStateGeneration() : 0;
    }

    /* Mark active immediately so cancellation and queue exclusion cover the entire async setup stage.
     * Identity probing (nvidia-smi + binary hashing), scratch creation, and job-doc writes all run
     * off the GUI thread so the window never stalls. */
    m_verifyCancelled = std::make_shared<std::atomic<bool>>( false );
    m_proofRun = ProofRun();
    m_proofRun.active = true;
    m_proofRun.settingUp = true;
    /* r7 (adversary c918ce8b A3): both renders and the comparison must see this map state (verifyProofHeld) */
    m_proofMapStateGeneration = lookedMapState;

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
        bool mapsChanged = false;   /* r9 fix iteration 1 (adversary 17fcbe38 A4) */
        bool leftProofOnDisk = false;   /* r11 fix iteration 1 (adversary c551d834 A4): the revocation could not remove it */
        GpuExportIdentity identity;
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
    const QString proofPath = gpuProofPath();

    const std::function<unsigned long long()> mapState = m_mapStateGeneration;   /* r9 fix iteration 1 (adversary 17fcbe38 A4) */
    const unsigned long long startMapState = m_proofMapStateGeneration;

    QThread *thread = QThread::create( [res, sourceJob, framesTotal, probeCfg, scratchParentForTest, storeDir, proofPath, cancelFlag, setupDoneHook, mapState, startMapState]() {
        auto persistSetupRevocation = [&]( const QString &errMsg ) {
            /* r10 (adversary c2d337df A3): no install lands between the look and the removal and revocation */
            const FpmMapStateLock mapsHeld;
            if( !mapsHeld.held() )   /* r10 fix iteration 1 (adversary 3f01d227 A2): as changed maps */
            {
                res->mapsChanged = true;
                return;
            }
            /* r9 fix iteration 1 (adversary 17fcbe38 A4): a setup that fails after the maps changed is a cancellation:
             * the previous proof is neither removed nor revoked */
            if( mapState && mapState() != startMapState )
            {
                res->mapsChanged = true;
                return;
            }
            /* Persist failure revocation on the worker BEFORE cleanup/exit so closing the window
             * mid-cleanup can never let a previous passing proof survive restart. */
            if( QFileInfo::exists( proofPath )
             && ( gpu_export_proof::hasLinkedAncestorOrSelf( proofPath ) || !QFile::remove( proofPath ) ) )
                res->leftProofOnDisk = true;   // r11 fix iteration 1 (adversary c551d834 A4)
            QString revokeErr;
            if( !gpu_export_proof::writeRevocationMarker( proofPath, errMsg, &revokeErr ) )
            {
                res->leftProofOnDisk = true;   // r12 (adversary 0616f786 A7 sibling): nothing persisted
                qWarning().noquote() << "BatchManager: failed to persist GPU proof revocation:" << revokeErr;
            }
        };
        auto failSetup = [&]( const QString &errMsg ) {
            res->error = errMsg;
            persistSetupRevocation( errMsg );
        };

        if( cancelFlag && cancelFlag->load( std::memory_order_acquire ) )
        {
            res->cancelled = true;
            return;
        }

        QString probeErr;
        res->identity = probeGpuIdentityOffThread( probeCfg, &probeErr );
        res->hasProbedIdentity = true;
        if( !res->identity.complete() )
        {
            failSetup( probeErr.isEmpty()
                           ? QStringLiteral("No NVIDIA GPU found (nvidia-smi did not answer).")
                           : probeErr );
            return;
        }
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
                persistSetupRevocation( errMsg );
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

        if( !res->ok && !res->cancelled && res->mapsChanged )   /* r9 fix iteration 1 (adversary 17fcbe38 A4) */
        {
            m_proofRun.cleanupRefused = res->cleanupRefused;
            emit gpuProofStatus( tr( "GPU verification cancelled: the focus pixel maps changed while it ran" ) );
            finalizeProofCleanupDone();
            return;
        }
        if( !res->ok && !res->cancelled )
        {
            /* Confirmed setup failure strictly beats a late cancellation arriving while setup exited. */
            m_proofRun.cleanupRefused = res->cleanupRefused;
            if( res->leftProofOnDisk ) m_proofRun.revocationLeftProofOnDisk = true;   // r11 fix iteration 1 (c551d834 A4)
            invalidateProofOnPersistedFailure( res->error );   /* r10 fix iteration 1 (adversary 3f01d227 A4) */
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
                emit gpuProofStatus( tr( "GPU verification cancelled" ) );
                finishProof( false );
                return;
            }
            m_proofRun.cleanupRefused = res->cleanupRefused;
            emit gpuProofStatus( tr( "GPU verification cancelled" ) );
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
        m_proofRun.proof.expectedClips = expectedClips;
        m_proofRun.proof.createdUtc = res->createdUtc;
        m_proofRun.proof.jobName = res->jobName;

        /* an install by another process lands before the look (which cancels this launch) or after the launch (a later
         * checkpoint cancels it), never between them; verifyProofHeld's own lock nests in this one */
        const FpmMapStateLock launchHeld;   /* r13 (adversary 0616f786 A4): from the look through the launch */
        if( verifyProofHeld() ) return;   /* r6 (adversary ce7a9123 A2): a decision opened during the setup */
        QString startError;
        if( !m_pool.start( QLatin1String( kProofCpuId ), m_proofRun.cpuJobFile, false, QString(), QString(), &startError ) )
        {
            /* r10 (adversary c2d337df A4): the maps may have changed since verifyProofHeld looked; a start failure under
             * changed maps is a cancellation, like every other failure of such a run */
            const FpmMapStateLock mapsHeld;
            if( !mapsHeld.held() || proofMapsChanged() )   /* r10 fix iteration 1 (3f01d227 A2): a lock not held, as changed maps */
            {
                emit gpuProofStatus( tr( "GPU verification cancelled: the focus pixel maps changed while it ran" ) );
                finishProof( false );
                return;
            }
            invalidateGpuProofOnFailure( startError );
            finishProof( false );
            return;
        }
        emit gpuProofStatus( tr( "Verifying GPU export: CPU run" ) );
    } );

    emit gpuProofChanged();
    emit gpuProofStatus( tr( "Verifying GPU export: probing GPU and preparing scratch folder..." ) );
    thread->start();
    return true;
}

void BatchManager::cancelGpuVerification()
{
    if( !m_proofRun.active ) return;
    /* Latch cancellation across every verification sub-state (Setup, RunningCpu, ProbingGpu, RunningGpu, Comparing). */
    if( m_verifyCancelled ) m_verifyCancelled->store( true, std::memory_order_release );
    emit gpuProofStatus( tr( "Cancelling GPU verification..." ) );
    m_pool.stop( QLatin1String( kProofCpuId ) );
    m_pool.stop( QLatin1String( kProofGpuId ) );
    emit gpuProofChanged();
}

/* PR1140-FPM-DIALOG-CANCEL-CLEANUP-1 r6 (adversary ce7a9123 A2, 9c383c74 A6): a focus pixel map decision opened in the
 * window while the verification was set up or ran its CPU reference. Its next render could run before the decision, or
 * with another map state than the run it is compared with, so the verification ends as a cancellation: nothing is
 * recorded and no earlier proof is revoked. r7 (adversary c918ce8b A3): a decision that opened and closed inside one leg,
 * a manual install or an update changed the maps without a hold at either launch; the map state recorded at the start is
 * compared at both launches and, with decisionHolds false, before the comparison (an open decision there changed
 * nothing the renders used). */
bool BatchManager::verifyProofHeld( bool decisionHolds )
{
    // the look holds the map state lock: an install's provisional sequence (moved before its maps change, put back
    // when none did) is never seen, and a lock not held is changed maps
    const FpmMapStateLock look;   // r11 (adversary d79713ec A4)
    const bool mapsChanged = !look.held() || proofMapsChanged();
    if( !mapsChanged && !( decisionHolds && dispatchHeld() ) ) return false;
    emit gpuProofStatus( mapsChanged ? tr( "GPU verification cancelled: the focus pixel maps changed while it ran" )
                                     : tr( "GPU verification cancelled: a focus pixel map decision is open in the window" ) );
    finishProof( false );
    return true;
}

/* r7 fix iteration 1 (adversary a4af68d1 A2, A4): the focus pixel maps changed since the verification started (a map
 * installed after the last checkpoint, by this process or another). No outcome of such a run is recorded or revoked:
 * finishProof, the receipt revocation and the comparison worker's persisted failure all treat it as a cancellation. */
bool BatchManager::proofMapsChanged() const
{
    return m_mapStateGeneration && m_mapStateGeneration() != m_proofMapStateGeneration;
}

void BatchManager::onProofStageFinished( const QString &id, int exitCode, bool stopped )
{
    // r11 (adversary d79713ec A3): a receipt ended this run as a cancellation (the maps changed, or the lock was not
    // held); the child's own exit, delivered before the stop it was sent, does not turn it into a recorded failure
    if( m_proofRun.receiptCancelled )
    {
        emit gpuProofStatus( tr( "GPU verification cancelled" ) );
        finishProof( false );
        return;
    }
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
        /* A cancelled verification proves nothing and must not replace the previous proof. */
        emit gpuProofStatus( tr( "GPU verification cancelled" ) );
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
        emit gpuProofStatus( tr( "Verifying GPU export: re-checking GPU identity before GPU run..." ) );

        const ProofProbeConfig probeCfg = currentProbeConfig();
        const GpuExportIdentity expectedId = m_proofRun.proof.identity;
        const QString base = m_proofRun.base;
        const QString root = m_proofRun.root;
        const QString gpuOutputPath = m_proofRun.gpuJob.job.outputPath;
        const QString gpuJobFile = m_proofRun.gpuJobFile;
        const QString proofPath = gpuProofPath();
        const bool createdParent = m_proofRun.createdScratchParent;
        std::shared_ptr<std::atomic<bool>> cancelFlag = m_verifyCancelled;

        struct GpuProbeResult
        {
            bool ok = false;
            bool cancelled = false;
            bool confirmedFailure = false;
            bool cleaned = false;
            bool claimed = false;
            bool hasProbedIdentity = false;
            bool mapsChanged = false;   /* r9 fix iteration 1 (adversary 17fcbe38 A4) */
            bool leftProofOnDisk = false;   /* r11 fix iteration 1 (adversary c551d834 A4): a revocation that keeps the file */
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

        const std::function<unsigned long long()> mapState = m_mapStateGeneration;   /* r9 fix iteration 1 (adversary 17fcbe38 A4) */
        const unsigned long long startMapState = m_proofMapStateGeneration;
        QThread *thread = QThread::create(
            [res, probeCfg, expectedId, base, root, gpuOutputPath, gpuJobFile, proofPath, createdParent, cancelFlag, mapState, startMapState]() {
            auto cleanAndFail = [&]( const QString &errMsg, bool wasCancelled ) {
                {
                /* r10 (adversary c2d337df A3 sibling): the look and the revocation are one step for an install */
                const FpmMapStateLock mapsHeld;
                /* r9 fix iteration 1 (adversary 17fcbe38 A4): a failure found after the maps changed is a cancellation
                 * (r10 fix iteration 1, adversary 3f01d227 A2: so is one found while the lock is not held) */
                if( !wasCancelled && ( !mapsHeld.held() || ( mapState && mapState() != startMapState ) ) )
                {
                    res->mapsChanged = true;
                    wasCancelled = true;
                }
                if( !wasCancelled )
                {
                    /* Confirmed failure strictly beats any late cancel: persist revocation BEFORE cleanup! */
                    res->confirmedFailure = true;
                    res->error = errMsg;
                    res->leftProofOnDisk = QFileInfo::exists( proofPath );   // r11 fix iteration 1 (c551d834 A4): not removed here
                    QString revokeErr;
                    if( !gpu_export_proof::writeRevocationMarker( proofPath, errMsg, &revokeErr ) )
                    {
                        res->leftProofOnDisk = true;   // r12 (adversary 0616f786 A7 sibling): nothing persisted
                        qWarning().noquote() << "BatchManager: failed to persist GPU proof revocation:" << revokeErr;
                    }
                }
                else
                {
                    res->cancelled = true;
                }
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
             * detected GPU/driver/DLL swap is always persisted as confirmedFailure. */
            if( !res->nowIdentity.complete() || res->nowIdentity != expectedId )
            {
                cleanAndFail( QStringLiteral("the app, CUDA backend, GPU or driver changed before the GPU stage launched"), false );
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
                cleanAndFail( QStringLiteral("the app or CUDA backend changed immediately before the GPU stage launched"), false );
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
                /* Confirmed pre-GPU failure strictly beats any late cancel arriving during cleanup! */
                m_proofRun.proof.comparisonError = res->error;
                if( res->leftProofOnDisk ) m_proofRun.revocationLeftProofOnDisk = true;   // r11 fix iteration 1 (c551d834 A4)
                invalidateProofOnPersistedFailure( res->error );   /* r10 fix iteration 1 (adversary 3f01d227 A4 sibling) */
                finalizeProofCleanupDone();
                return;
            }
            if( res->cancelled || ( m_verifyCancelled && m_verifyCancelled->load( std::memory_order_acquire ) ) )
            {
                emit gpuProofStatus( res->mapsChanged ? tr( "GPU verification cancelled: the focus pixel maps changed while it ran" )
                                                      : tr( "GPU verification cancelled" ) );   /* r9 fix iteration 1 (17fcbe38 A4) */
                finishProof( false );
                return;
            }
            if( !res->ok )
            {
                /* r10 (adversary c2d337df A4 sibling): no revocation without a fresh look at the maps */
                const FpmMapStateLock mapsHeld;
                if( !mapsHeld.held() || proofMapsChanged() )   /* r10 fix iteration 1 (3f01d227 A2) */
                {
                    emit gpuProofStatus( tr( "GPU verification cancelled: the focus pixel maps changed while it ran" ) );
                    finishProof( false );
                    return;
                }
                m_proofRun.proof.comparisonError = res->error;
                invalidateGpuProofOnFailure( res->error );
                finalizeProofCleanupDone();
                return;
            }
            const FpmMapStateLock launchHeld;   /* r13 (adversary 0616f786 A4): from the look through the launch */
            if( verifyProofHeld() ) return;   /* r6 (adversary ce7a9123 A2): the GPU run renders with the CPU run's map state */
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
            emit gpuProofStatus( tr( "Verifying GPU export: GPU run" ) );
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
    if( verifyProofHeld( false ) ) return;   /* r7 (adversary c918ce8b A3): the maps changed during the GPU run */
    compareProof();
}

void BatchManager::compareProof()
{
    if( !m_proofRun.confirmedReceiptFailure
     && m_verifyCancelled && m_verifyCancelled->load( std::memory_order_acquire ) )
    {
        emit gpuProofStatus( tr( "GPU verification cancelled" ) );
        finishProof( false );
        return;
    }
    /* Preflight link checks, byte-for-byte comparison, final identity re-probe, AND recursive cleanup
     * of our exclusive runDir all execute OFF the GUI thread with exclusive ProofRunPin ownership so
     * the UI never blocks and shutdown can detach safely without handle races. */
    m_proofRun.comparing = true;
    emit gpuProofStatus( tr( "Verifying GPU export: comparing every file byte for byte" ) );
    if( m_verifyCancelled && m_verifyCancelled->load( std::memory_order_acquire ) )
    {
        m_proofRun.comparing = false;
        emit gpuProofStatus( tr( "GPU verification cancelled" ) );
        finishProof( false );
        return;
    }
    const QString base = m_proofRun.base;
    const QString root = m_proofRun.root;
    const QString cpuRoot = m_proofRun.cpuJob.job.outputPath;
    const QString gpuRoot = m_proofRun.gpuJob.job.outputPath;
    const QString proofPath = gpuProofPath();
    const bool createdParent = m_proofRun.createdScratchParent;
    const ProofProbeConfig probeCfg = currentProbeConfig();
    std::shared_ptr<std::atomic<bool>> cancelFlag = m_verifyCancelled;

    struct CompareState
    {
        GpuExportProof work;
        std::unique_ptr<ProofRunPin> runDirPin;
        bool hasProbedIdentity = false;
        GpuExportIdentity nowIdentity;
        bool definitiveFailurePersisted = false;
        bool definitiveFailureSaveFailed = false;
        QString definitiveFailureMessage;
        QString cleanupRefused;
        bool mapsChanged = false;   /* r7 fix iteration 1 (adversary a4af68d1 A2) */
    };
    auto state = std::make_shared<CompareState>();
    state->work = m_proofRun.proof;
    state->runDirPin = std::move( m_proofRun.runDirPin );
    const std::function<unsigned long long()> mapState = m_mapStateGeneration;
    const unsigned long long startMapState = m_proofMapStateGeneration;

    QThread *thread = QThread::create( [state, base, root, cpuRoot, gpuRoot, proofPath, createdParent, probeCfg, cancelFlag, mapState, startMapState]() {
        QString failWhy;
        auto isCancelledNow = [&]() {
            return cancelFlag && cancelFlag->load( std::memory_order_acquire );
        };
        const bool hadPriorError = !state->work.comparisonError.isEmpty();
        if( hadPriorError )
        {
            state->work.passed( &failWhy );
            state->definitiveFailurePersisted = true;
        }
        else if( !isCancelledNow() )
        {
            if( !state->runDirPin || !state->runDirPin->stillMatches( root )
             || gpu_export_proof::hasLinkedAncestorOrSelf( base )
             || gpu_export_proof::hasLinkedAncestorOrSelf( root )
             || gpu_export_proof::hasLinkedAncestorOrSelf( cpuRoot )
             || gpu_export_proof::hasLinkedAncestorOrSelf( gpuRoot ) )
            {
                state->work.comparisonError = QStringLiteral("verification scratch folder or an ancestor became a link or reparse point");
                state->work.passed( &failWhy );
                state->definitiveFailurePersisted = true;
            }
            else
            {
                QString error;
                bool compareCancelled = false;
                const bool compareOk = state->work.compareTrees( cpuRoot, gpuRoot, &error, cancelFlag.get(), &compareCancelled );
                if( !compareOk && !compareCancelled && state->work.comparisonError.isEmpty() )
                    state->work.comparisonError = error.isEmpty() ? QStringLiteral("comparison failed") : error;

                /* Any non-cancelled comparison error (including link refusal or unreadable file),
                 * any already-recorded mismatch/missing/extra file, or any non-cancelled passed()
                 * failure beats a late cancel and must persist revocation before cleanup. */
                const bool hasRecordedMismatch = state->work.mismatchedCount > 0
                                              || state->work.missingInGpuCount > 0
                                              || state->work.extraInGpuCount > 0;
                const bool confirmedCompareFailure = ( !compareOk && !compareCancelled )
                                                  || hasRecordedMismatch
                                                  || ( !compareCancelled && !state->work.passed( &failWhy ) );
                if( confirmedCompareFailure )
                {
                    state->definitiveFailurePersisted = true;
                }
                else if( !compareCancelled && !isCancelledNow() )
                {
                    /* Re-verify binaries/GPU identity off the GUI thread before recording so an update
                     * mid-verification cannot stamp a stale proof. Evaluate the completed probe result
                     * BEFORE checking late cancel. */
                    state->nowIdentity = probeGpuIdentityOffThread( probeCfg, nullptr );
                    state->hasProbedIdentity = true;
                    if( !state->nowIdentity.complete() || state->nowIdentity != state->work.identity )
                    {
                        state->work.comparisonError = QStringLiteral("the app, CUDA backend, GPU or driver changed during verification");
                        state->work.passed( &failWhy );
                        state->definitiveFailurePersisted = true;
                    }
                }
            }
        }
        {
        /* r10 (adversary 17fcbe38 A3): no install lands between this look and the save or revocation below */
        const FpmMapStateLock mapsHeld;
        /* r7 fix iteration 1 (adversary a4af68d1 A2): the two renders ran under other maps than the start's, so a
         * mismatch proves nothing about the GPU path; it is neither saved nor allowed to revoke the previous proof. */
        if( mapsHeld.held() && mapState && mapState() != startMapState )   /* r13 (adversary 1e3caeb0 A7): only a held look */
        {
            state->mapsChanged = true;
            state->definitiveFailurePersisted = false;
        }
        if( !mapsHeld.held() )   /* r10 fix iteration 1 (adversary 3f01d227 A2): as changed maps */
        {
            state->mapsChanged = true;
            state->definitiveFailurePersisted = false;
        }
        /* Persist any confirmed verification failure IMMEDIATELY BEFORE scratch cleanup begins,
         * ignoring any later cancelFlag so a confirmed mismatch can never be discarded. */
        if( state->definitiveFailurePersisted )
        {
            if( failWhy.isEmpty() ) state->work.passed( &failWhy );
            QString saveErr;
            const bool saved = !gpu_export_proof::hasLinkedAncestorOrSelf( proofPath )
                            && state->work.save( proofPath, &saveErr );
            if( !saved )
            {
                if( saveErr.isEmpty() )
                    saveErr = QStringLiteral("proof path %1 crosses a link or cannot be written safely")
                                  .arg( QDir::toNativeSeparators( proofPath ) );
                QString revokeErr;
                if( !gpu_export_proof::writeRevocationMarker( proofPath, saveErr, &revokeErr ) )
                    qWarning().noquote() << "BatchManager: failed to persist GPU proof revocation:" << revokeErr;
                state->definitiveFailureSaveFailed = true;
                state->definitiveFailureMessage = QStringLiteral("GPU export NOT verified: could not save proof (%1)").arg( saveErr );
            }
            else
            {
                state->definitiveFailureSaveFailed = false;
                state->definitiveFailureMessage = QStringLiteral("GPU export NOT verified: %1").arg( failWhy );
            }
        }
        }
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
        if( state->mapsChanged )
        {
            emit gpuProofStatus( tr( "GPU verification cancelled: the focus pixel maps changed while it ran" ) );
            finishProof( false );
            return;
        }
        if( state->definitiveFailurePersisted )
        {
            /* Failure was already persisted before cleanup; never let a late cancel during cleanup
             * mask it or revert to an older passing proof! */
            m_lastVerifySaveFailed = state->definitiveFailureSaveFailed;
            m_lastVerifyError = state->definitiveFailureMessage;
            updateGateSnapshotFromState( m_identityKnown ? m_identity : m_proofRun.proof.identity,
                                         !state->definitiveFailureSaveFailed, m_proofRun.proof );
            if( state->definitiveFailureSaveFailed ) m_gateSnapshot.reason = m_lastVerifyError;
            emit gpuProofStatus( m_lastVerifyError );
            finalizeProofCleanupDone();
            return;
        }
        if( m_verifyCancelled && m_verifyCancelled->load( std::memory_order_acquire ) )
        {
            emit gpuProofStatus( tr( "GPU verification cancelled" ) );
            finishProof( false );
            return;
        }
        finishProof( true );
    } );
    thread->start();
}

void BatchManager::finishProof( bool record, bool confirmedFailure )
{
    /* r10 (adversary 17fcbe38 A3 sibling): the look at the maps and the save or revocation below are one step for an install */
    std::unique_ptr<FpmMapStateLock> mapsHeld;
    if( record ) mapsHeld.reset( new FpmMapStateLock );
    if( record && mapsHeld->held() && proofMapsChanged() )   /* r7 fix iteration 1 (adversary a4af68d1 A2, A4): a cancellation; r13 (adversary 1e3caeb0 A7): only a held look */
    {
        emit gpuProofStatus( tr( "GPU verification cancelled: the focus pixel maps changed while it ran" ) );
        record = false;
    }
    if( record && !mapsHeld->held() )   /* r10 fix iteration 1 (adversary 3f01d227 A2): an install may be under way */
    {
        emit gpuProofStatus( tr( "GPU verification cancelled: the focus pixel maps could not be locked" ) );
        record = false;
    }
    /* r10 (adversary c2d337df A1): a receipt of this run already revoked the proof on disk (under the start's maps); a
     * run that ends without recording leaves that revocation in place, and the cached gate shows it */
    if( !record && m_proofRun.confirmedReceiptFailure ) reflectPersistedRevocation( m_proofRun.proof.comparisonError );
    const bool isCancelled = m_verifyCancelled && m_verifyCancelled->load( std::memory_order_acquire );
    if( record && ( confirmedFailure || !isCancelled ) )
    {
        QString saveError;
        const QString proofPath = gpuProofPath();
        const bool saved = !gpu_export_proof::hasLinkedAncestorOrSelf( proofPath )
                        && m_proofRun.proof.save( proofPath, &saveError );
        if( !saved )
        {
            if( saveError.isEmpty() )
                saveError = tr( "proof path %1 crosses a link or cannot be written safely" )
                                .arg( QDir::toNativeSeparators( proofPath ) );
            /* Write persistent revocation (sibling marker + QSettings fallback) so lockout survives
             * process restart even if the proof directory is read-only or the file lock is released! */
            QString revokeErr;
            if( !gpu_export_proof::writeRevocationMarker( proofPath, saveError, &revokeErr ) )
                qWarning().noquote() << "BatchManager: failed to persist GPU proof revocation:" << revokeErr;
            m_lastVerifySaveFailed = true;
            m_lastVerifyError = tr( "GPU export NOT verified: could not save proof (%1)" ).arg( saveError );
            updateGateSnapshotFromState( m_identityKnown ? m_identity : m_proofRun.proof.identity,
                                         false, GpuExportProof() );
            m_gateSnapshot.reason = m_lastVerifyError;
            emit gpuProofStatus( m_lastVerifyError );
        }
        else
        {
            m_lastVerifySaveFailed = false;
            QString why;
            const bool ok = m_proofRun.proof.passed( &why );
            updateGateSnapshotFromState( m_identityKnown ? m_identity : m_proofRun.proof.identity,
                                         true, m_proofRun.proof );
            if( ok )
            {
                m_lastVerifyError.clear();
                emit gpuProofStatus( tr( "GPU export verified: %1 files identical to the CPU export, %2 frames from the GPU" )
                                         .arg( m_proofRun.proof.filesCompared ).arg( m_proofRun.proof.gpuFramesTotal() ) );
            }
            else
            {
                m_lastVerifyError = tr( "GPU export NOT verified: %1" ).arg( why );
                emit gpuProofStatus( m_lastVerifyError );
            }
        }
    }
    mapsHeld.reset();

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
                           tr( "GPU verification scratch files were kept at %1 (link, reparse point, or in use)." )
                               .arg( QDir::toNativeSeparators( m_proofRun.cleanupRefused ) ) );
    }
    m_proofRun = ProofRun();
    emit gpuProofChanged();
    schedule();
}
