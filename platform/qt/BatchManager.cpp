#include "BatchManager.h"

#include "AutomationSettings.h"
#include "../../src/batch/BatchJob.h"
#include "../../src/batch/BatchRenderedVideoPlan.h"

#include <QDebug>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QSet>
#include <QSettings>
#include <QStandardPaths>

#ifndef Q_OS_WIN
/* r13 (adversary 87c40814 A1): the POSIX descriptor walk (FolderPin, removeTreeAt) */
#include <cerrno>
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "OutputDirIdentity.h" /* last: it pulls in <windows.h> */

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
#endif

#ifdef Q_OS_WIN
/* r12 (adversary 43d3a7f3 A2): a folder held while its entries are listed and deleted, so it cannot become a link
 * between a check and the walk. The folder itself is opened (FILE_FLAG_OPEN_REPARSE_POINT: a link is opened as itself,
 * never followed) with read access and shared for reading only, so while it is held nobody can rename or delete it,
 * put a link in its place, or open it for writing to make it a link. held is false for a link, a file, a missing path
 * or a folder another process has open for writing; then nothing in it is deleted.
 * r13 (CoS G3 on PR 970, adversary 87c40814 A1): Windows only. On Linux and macOS this was a one-time lstat check, not
 * a pin; there the deletes now go by descriptor instead (removeTreeAt, and the store descriptor BatchManager holds from
 * loadQueue). That side is not compiled on the Windows host this PR was built on, nor by the PR's CI (the Linux and
 * macOS builds are dispatch-only): card=BATCH-POSIX-FOLDER-WALK-BY-FD-1 carries its compile and run proof. */
class FolderPin
{
public:
    explicit FolderPin( const QString &path )
    {
        m_handle = CreateFileW( extendedPath( path ).c_str(), FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES, FILE_SHARE_READ,
                                nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr );
        BY_HANDLE_FILE_INFORMATION info;
        held = m_handle != INVALID_HANDLE_VALUE && GetFileInformationByHandle( m_handle, &info )
            && ( info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY ) != 0
            && ( info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT ) == 0;
    }
    ~FolderPin()
    {
        if( m_handle != INVALID_HANDLE_VALUE ) CloseHandle( m_handle );
    }
    FolderPin( const FolderPin & ) = delete;
    FolderPin &operator=( const FolderPin & ) = delete;
    bool held = false;

private:
    HANDLE m_handle = INVALID_HANDLE_VALUE;
};
#endif

/* r13 (CoS G4 on PR 970, adversary 87c40814 A2): a path a delete kept is never silent. It is logged, the first one
 * is named in *refused, and the result is false. */
bool keptPath( const QString &path, QString *refused, const char *why )
{
    qWarning().noquote() << QStringLiteral( "BatchManager: not deleted (%1): %2" )
                                .arg( QString::fromLatin1( why ), QDir::toNativeSeparators( path ) );
    if( refused && refused->isEmpty() ) *refused = path;
    return false;
}

#ifndef Q_OS_WIN
/* r13 (adversary 87c40814 A1, CoS G3): the POSIX walk, by descriptor. `name` is opened relative to parentFd with
 * O_DIRECTORY|O_NOFOLLOW (a symlink or anything but a folder is refused, never followed), listed through that
 * descriptor, and every entry is removed relative to it (unlinkat): a name swapped for a symlink after the listing is
 * then removed as the link itself or refused, never walked. A symlink inside is kept with its folder, and said. A
 * missing folder is nothing to delete. */
bool removeTreeAt( int parentFd, const QByteArray &name, const QString &shown, QString *refused )
{
    const int fd = ::openat( parentFd, name.constData(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC );
    if( fd < 0 ) return errno == ENOENT ? true : keptPath( shown, refused, "a link, not a folder, or unreadable" );
    const int listFd = ::dup( fd );
    DIR *dir = listFd >= 0 ? ::fdopendir( listFd ) : nullptr;
    if( !dir )
    {
        if( listFd >= 0 ) ::close( listFd );
        ::close( fd );
        return keptPath( shown, refused, "the folder cannot be listed" );
    }
    QList<QByteArray> names;
    while( const dirent *entry = ::readdir( dir ) )
    {
        const QByteArray entryName( entry->d_name );
        if( entryName != "." && entryName != ".." ) names << entryName;
    }
    ::closedir( dir ); /* closes listFd */
    bool whole = true;
    for( const QByteArray &entryName : names )
    {
        const QString entryShown = shown + QLatin1Char('/') + QFile::decodeName( entryName );
        struct stat st;
        if( ::fstatat( fd, entryName.constData(), &st, AT_SYMLINK_NOFOLLOW ) != 0 )
        {
            if( errno != ENOENT ) whole = keptPath( entryShown, refused, "unreadable" ) && whole;
            continue;
        }
        if( S_ISLNK( st.st_mode ) ) whole = keptPath( entryShown, refused, "a link, kept with its folder" ) && whole;
        else if( S_ISDIR( st.st_mode ) ) whole = removeTreeAt( fd, entryName, entryShown, refused ) && whole;
        else if( ::unlinkat( fd, entryName.constData(), 0 ) != 0 && errno != ENOENT )
            whole = keptPath( entryShown, refused, "in use or read-only" ) && whole;
    }
    ::close( fd );
    if( whole && ::unlinkat( parentFd, name.constData(), AT_REMOVEDIR ) != 0 && errno != ENOENT )
        whole = keptPath( shown, refused, "the folder could not be removed" );
    return whole;
}
#endif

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

BatchManager::~BatchManager()
{
#ifndef Q_OS_WIN
    if( m_storeFd >= 0 ) ::close( m_storeFd );
#endif
}

/* Deletes a folder and its contents but never through a link: a link inside stays, and so does its folder.
 * r12 (adversary 43d3a7f3 A2): on Windows each folder is pinned before it is listed and stays pinned while its entries
 * go, so a folder swapped for a link after the caller's check is refused, not walked. Its parent is still pinned while
 * it is removed (the recursion), and a folder is removed only after its own pin is released. r13 (adversary 87c40814
 * A1): on Linux and macOS the walk goes by descriptor (removeTreeAt).
 * r13 (CoS G4, adversary 87c40814 A2): nothing kept is silent. A refused folder, a link kept inside, a file that cannot
 * be deleted and a folder that cannot be removed are each logged, *refused names the first, and the result is false;
 * a missing folder is nothing to delete, not a refusal. */
bool BatchManager::removeFolderKeepingLinks( const QString &folder, QString *refused )
{
#ifdef Q_OS_WIN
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
#else
    /* the caller's own path up to the folder is trusted (opened as given); the folder and all below it go by descriptor.
     * r13 (adversary bf5cedd3 A1 sibling): the queue's own deletes do not come here; they go relative to the store
     * descriptor BatchManager holds from loadQueue (discardJobFiles). */
    const QFileInfo info( QDir::cleanPath( QFileInfo( folder ).absoluteFilePath() ) );
    const int parentFd = ::open( QFile::encodeName( info.absolutePath() ).constData(), O_RDONLY | O_DIRECTORY | O_CLOEXEC );
    if( parentFd < 0 ) return errno == ENOENT ? true : keptPath( folder, refused, "its parent folder cannot be opened" );
    const bool whole = removeTreeAt( parentFd, QFile::encodeName( info.fileName() ), folder, refused );
    ::close( parentFd );
    return whole;
#endif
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
#ifndef Q_OS_WIN
    /* r13 (adversary bf5cedd3 A1): the store folder loaded here is held from now on, and job files are deleted
     * relative to it, so a store path swapped for a symlink later is never followed. */
    if( m_storeFd < 0 )
        m_storeFd = ::open( QFile::encodeName( m_store.directory() ).constData(), O_RDONLY | O_DIRECTORY | O_CLOEXEC );
#endif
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
    case QueuedJobState::Paused:
    case QueuedJobState::Done:
        return true;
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
        if( atLaunch && pastSelf && !hasClaimedOutput( q ) ) continue;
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

bool BatchManager::addJob( const BatchJob &job, qint64 estimatedFrames, QString *error )
{
    /* sol r4b A10: the window writes a new job's receipts under jobs/<id> before it asks. A refused job takes
     * them back out, so no refusal (read-only, validation, collision) leaves files the queue does not list.
     * Only a new id: the files of a job the queue holds are never touched. */
    /* r5 A3: "known" ignores case and counts entries kept verbatim, whose files share the folder on Windows */
    const bool knownId = job.id.isEmpty() || m_store.idInUse( job.id );
    if( addJobChecked( job, estimatedFrames, error ) ) return true;
    if( !knownId ) discardJobFiles( job.id );
    return false;
}

bool BatchManager::addJobChecked( const BatchJob &job, qint64 estimatedFrames, QString *error )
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
        m_store.find( id )->message = tr( "Not removed: %1, its folder or its jobs folder is a link or cannot be read. "
                                          "Remove the link, then the job." )
                                          .arg( QDir::toNativeSeparators( folder ) );
        persist();
        emit jobChanged( id );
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
#ifdef Q_OS_WIN
        /* r12 (adversary 43d3a7f3 A2): jobs is pinned while the job's files go, so it cannot become a link after that
         * check; the job's folder is pinned by removeFolderKeepingLinks itself. The store folder above it cannot be
         * renamed or replaced while this window holds queue.lock open inside it (QLockFile keeps its handle). A missing
         * jobs folder holds nothing to delete. */
        const FolderPin jobs( jobsFolder );
        if( jobs.held )
        {
            if( !QFile::remove( document ) && QFileInfo::exists( document ) ) keptPath( document, &refused, "in use or read-only" );
            removeFolderKeepingLinks( jobFolder, &refused );
        }
        else if( isLinkOrUnknown( jobsFolder ) || QFileInfo::exists( jobsFolder ) )
            keptPath( jobsFolder, &refused, "a link, not a folder, or open in another program" );
#else
        /* r13 (adversary 87c40814 A1 sibling, adversary bf5cedd3 A1): on Linux and macOS jobs is opened relative to the
         * store descriptor held since loadQueue, with O_DIRECTORY|O_NOFOLLOW, and the document and the job's folder are
         * deleted relative to it: neither a store path nor a jobs swapped for a symlink later is ever followed. */
        const int jobsFd = m_storeFd >= 0 ? ::openat( m_storeFd, "jobs", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC ) : -1;
        if( jobsFd >= 0 )
        {
            if( ::unlinkat( jobsFd, QFile::encodeName( id + QStringLiteral(".json") ).constData(), 0 ) != 0 && errno != ENOENT )
                keptPath( document, &refused, "in use or read-only" );
            removeTreeAt( jobsFd, QFile::encodeName( id ), jobFolder, &refused );
            ::close( jobsFd );
        }
        else if( m_storeFd < 0 || errno != ENOENT )
            keptPath( jobsFolder, &refused, "a link, not a folder, or the queue folder is not held" );
#endif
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
     * have left half-written (BatchRunner's resume tail). */
    if( !isRenderedFormat( q->job.exportFormat ) && !q->job.resume )
    {
        q->job.resume = true;
        QString error;
        m_store.writeJobFile( *q, &error );
    }
    if( hasClaimedOutput( *q ) ) q->outputClaimed = true; /* sol r8b A3: Queued again, still the owner */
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
    if( m_readOnly ) return;
    m_queueRunning = true;
    emit queueChanged();
    schedule();
}

void BatchManager::pauseQueue()
{
    m_queueRunning = false;
    for( const QueuedJob &q : m_store.jobs() )
        if( q.state == QueuedJobState::Running ) pauseJob( q.job.id );
    emit queueChanged();
}

void BatchManager::cancelAll()
{
    m_queueRunning = false;
    QStringList ids;
    for( const QueuedJob &q : m_store.jobs() ) ids << q.job.id;
    for( const QString &id : ids ) cancelJob( id );
    emit queueChanged();
}

void BatchManager::clearFinished()
{
    QStringList ids;
    for( const QueuedJob &q : m_store.jobs() )
        if( q.state == QueuedJobState::Done || q.state == QueuedJobState::Cancelled ) ids << q.job.id;
    for( const QString &id : ids ) removeJob( id );
}

void BatchManager::schedule()
{
    if( !m_queueRunning ) return;
    while( m_pool.hasFreeSlot() )
    {
        const QString id = m_store.nextQueued();
        if( id.isEmpty() ) break;
        QueuedJob *q = m_store.find( id );
        if( !launch( q ) ) continue; /* launch marked it Failed; try the next one */
    }
    bool anyActive = false;
    for( const QueuedJob &q : m_store.jobs() )
        if( q.state == QueuedJobState::Queued || q.state == QueuedJobState::Running ) anyActive = true;
    if( !anyActive && m_pool.runningCount() == 0 )
    {
        m_queueRunning = false; /* the queue ran dry */
        emit queueChanged();
    }
}

bool BatchManager::launch( QueuedJob *job )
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
    if( !m_store.writeJobFile( *job, &error ) ) return fail( error );
    /* r12 (adversary 43d3a7f3 A3): Running and the output claim are saved BEFORE the child starts. A window killed after
     * the start then reopens the job Paused (BatchJobStore::load maps running to paused) and Resume adds --resume; it
     * never reopens Queued without resume. If the save fails, the child is not started. trySave tells nobody, so no
     * listener sees the tentative Running state. */
    job->state = QueuedJobState::Running;
    job->outputClaimed = true;
    QString saveError;
    if( !trySave( &saveError ) ) return fail( saveError );
    if( !m_pool.start( job->job.id, m_store.jobFilePath( job->job.id ), &error ) ) return fail( error );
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
    QueuedJob *q = m_store.find( id );
    if( !q ) return;
    if( BatchJobStore::applyEvent( q, event ) ) emit jobChanged( id );
}

void BatchManager::onJobFinished( const QString &id, int exitCode, bool stopped )
{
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
