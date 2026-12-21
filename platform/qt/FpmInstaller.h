/*!
 * \file FpmInstaller.h
 * \author masc4ii
 * \copyright 2019
 * \brief Install .fpm files to application directory
 */

#ifndef FPMINSTALLER_H
#define FPMINSTALLER_H

#include <QString>
#include <QStringList>
#include <QDir>
#include <QCoreApplication>
#include <QDebug>
#include <QByteArray>
#include <QCryptographicHash>
#include <QDateTime>
#include <QFileInfo>
#include <QFile>
#include <QLockFile>
#include <QSaveFile>
#include <QElapsedTimer>
#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>

// PR1140-FPM-DIALOG-CANCEL-CLEANUP-1 r7 (adversary c918ce8b A3): the installed focus pixel map state changes with every
// map write (a manual install, a clip's download, an update); a GPU verification compares it across its two renders.
inline std::atomic<unsigned long long> &fpmMapStateGenerationCounter()
{
    static std::atomic<unsigned long long> generation{ 0 };
    return generation;
}
inline unsigned long long fpmMapStateGeneration() { return fpmMapStateGenerationCounter().load( std::memory_order_acquire ); }
inline void fpmMapStateChanged() { fpmMapStateGenerationCounter().fetch_add( 1, std::memory_order_acq_rel ); }

// PR1140-FPM-DIALOG-CANCEL-CLEANUP-1 r10 (adversary c2d337df A2, A3, 17fcbe38 A3): every MLV App install, in any process,
// holds this lock while it writes the maps and counts the write in the install sequence file beside them; a verification
// that looks at the maps and then removes, saves or revokes a proof holds it from the look to the write, so no install
// lands between the two, and an install that is undone again before the next look (a map swapped in and back) still
// moves the sequence, so the look sees it. Both files sit in the application folder the batch workers load maps from.
inline QString fpmMapStateLockPath() { return QCoreApplication::applicationDirPath() + QStringLiteral( "/.mlvapp-fpm-install.lock" ); }
inline QString fpmInstallSequencePath() { return QCoreApplication::applicationDirPath() + QStringLiteral( "/.mlvapp-fpm-install.seq" ); }

// r10 fix iteration 1 (adversary 3f01d227 A2): how long a look or an install waits for another process's hold. It bounds
// only the wait: a lock not taken by then is not held (held() false), and nothing that needs it proceeds (an install
// fails, a verification step ends as a cancellation). A test seam.
#define MLVAPP_FPM_MAP_STATE_LOCK_FAILS_CLOSED 1   /* the contract above; tests/console/test_gpu_export_proof.cpp checks it */
inline std::atomic<int> &fpmMapStateLockTimeoutMs()
{
    static std::atomic<int> timeoutMs{ 5000 };
    return timeoutMs;
}

// r11 (adversary d79713ec A2): whether a cross-process lock attempt holds the lock: only a lock taken. No error (a lock
// that could not be created for want of permission included) stands in for a lock taken.
#define MLVAPP_FPM_MAP_STATE_LOCK_ONLY_TAKEN_IS_HELD 1   /* tests/console/test_gpu_export_proof.cpp checks it */
inline bool fpmMapStateLockTaken( bool taken, QLockFile::LockError error )
{
    Q_UNUSED( error );
    return taken;
}

// r12 (adversary 0616f786 A3): a test seam run between the two waits (this process's hold, then the other processes'),
// where a caller can be descheduled past its deadline. Only tests set it.
inline std::atomic<void ( * )()> &fpmMapStateLockBetweenWaitsForTest()
{
    static std::atomic<void ( * )()> hook{ nullptr };
    return hook;
}
// r12 fix iteration 1 (adversary 1e3caeb0 A1): a test seam run right after the cross-process attempt, where a caller can be
// held up past its deadline inside the attempt. Only tests set it.
inline std::atomic<void ( * )()> &fpmMapStateLockAfterAttemptForTest()
{
    static std::atomic<void ( * )()> hook{ nullptr };
    return hook;
}
// r13 (r12 R11B-LOAD-FLAKE): a test seam told, right before the cross-process attempt, how long this caller had already
// waited (ns, as the deadline reads it) and the wait the attempt is given (ms), so a test checks the one-deadline split
// exactly instead of against a wall-clock bound a loaded host misses. Only tests set it.
inline std::atomic<void ( * )( qint64, qint64 )> &fpmMapStateLockAttemptBudgetForTest()
{
    static std::atomic<void ( * )( qint64, qint64 )> hook{ nullptr };
    return hook;
}
// r14 (adversary 475c6a5b A4): a test clock (ns) the lock reads its one deadline from instead of a real timer, so a test
// moves time inside a seam and sweeps every split without real sleeps. Only tests set it.
inline std::atomic<qint64 ( * )()> &fpmMapStateLockClockForTest()
{
    static std::atomic<qint64 ( * )()> hook{ nullptr };
    return hook;
}
// r14 (adversary 475c6a5b A4): a test seam told, at the cross-process attempt itself, how long this caller had waited by
// then (ns) and the wait the attempt is given (ms; -1 when no attempt is made). Only tests set it.
inline std::atomic<void ( * )( qint64, qint64 )> &fpmMapStateLockAttemptForTest()
{
    static std::atomic<void ( * )( qint64, qint64 )> hook{ nullptr };
    return hook;
}

class FpmMapStateLock
{
public:
    // r10 fix iteration 2 (adversary 8dd66fc2 A3): a caller with its own deadline on the event loop (a download's
    // completion) waits 0 ms: a lock another process keeps fails it at once instead of holding the loop
    explicit FpmMapStateLock( int timeoutMs = -1 )
    {
        State &s = state();
        const int waitMs = timeoutMs < 0 ? fpmMapStateLockTimeoutMs().load() : timeoutMs;
        // this process's threads (the GUI thread installs, the proof workers look and write). r11 (adversary d79713ec
        // A1): the same bounded wait as the other processes' hold, so a 0 ms caller on the event loop never waits for a
        // proof worker's hold either; a hold not taken by then is not held and is not released. r11 fix iteration 1
        // (adversary c551d834 A2): a standard timed mutex (no Qt 5.14 API); A3: ONE deadline for both waits, so the
        // other processes' hold gets only what this process's hold left of it
        QElapsedTimer waited;
        waited.start();
        qint64 ( *clock )() = fpmMapStateLockClockForTest().load();
        const qint64 clockStart = clock ? clock() : 0;
        const auto elapsedNs = [&]() -> qint64 { return clock ? clock() - clockStart : waited.nsecsElapsed(); };
        m_owns = s.mutex.try_lock_for( std::chrono::milliseconds( waitMs ) );
        if( !m_owns ) return;
        if( s.depth++ == 0 )
        {
            if( void ( *between )() = fpmMapStateLockBetweenWaitsForTest().load() ) between();
            // r12 (adversary 0616f786 A3 = ca447318 A1): the remainder is read right before the attempt, and a positive
            // deadline is checked on both sides of it: one already spent makes no attempt, and a lock taken after it
            // passed (a caller descheduled before or inside the attempt) is let go again, not held. A 0 ms caller is a
            // probe with no deadline to keep, so its one attempt stands. r12 fix iteration 1 (adversary 1e3caeb0 A1): in
            // nanoseconds, so a lock taken in the deadline's own millisecond, after it, is not read as on time.
            const qint64 deadlineNs = static_cast<qint64>( waitMs ) * 1000000;
            const qint64 leftNs = deadlineNs - elapsedNs();
            const bool deadlineSpent = waitMs > 0 && leftNs <= 0;
            const qint64 fileWaitMs = qMax<qint64>( 0, leftNs / 1000000 );
            if( void ( *budget )( qint64, qint64 ) = fpmMapStateLockAttemptBudgetForTest().load() ) budget( deadlineNs - leftNs, fileWaitMs );
            // other processes. r10 fix iteration 1 (3f01d227 A2): no age makes a live holder's lock stale (only a holder
            // that is gone, which QLockFile sees by its process id); a lock another holder keeps is not held.
            s.file.reset( new QLockFile( fpmMapStateLockPath() ) );
            s.file->setStaleLockTime( 0 );
            // r14 (adversary 475c6a5b A4): the deadline is read again at the attempt itself, so a caller paused after the
            // first sample (descheduled, or held up making the lock file) makes no attempt once it is spent and is given
            // only what is left of it, never the first sample's stale budget
            const qint64 attemptLeftNs = deadlineNs - elapsedNs();
            const bool spentAtAttempt = deadlineSpent || ( waitMs > 0 && attemptLeftNs <= 0 );
            const qint64 attemptWaitMs = qMin<qint64>( fileWaitMs, qMax<qint64>( 0, attemptLeftNs / 1000000 ) );
            if( void ( *attempt )( qint64, qint64 ) = fpmMapStateLockAttemptForTest().load() )
                attempt( deadlineNs - attemptLeftNs, spentAtAttempt ? -1 : attemptWaitMs );
            s.held = !spentAtAttempt && s.file->tryLock( static_cast<int>( attemptWaitMs ) );
            if( void ( *after )() = fpmMapStateLockAfterAttemptForTest().load() ) after();
            if( s.held && waitMs > 0 && elapsedNs() > deadlineNs )
            {
                s.file->unlock();
                s.held = false;
            }
            if( !s.held )
            {
                // r11 (adversary d79713ec A2): a lock file this user cannot create (a folder it cannot write) is not held
                // either: another user who can write the folder can still install there, so nothing that needs the
                // lock proceeds (a verification ends as a cancellation, an install fails)
                s.held = fpmMapStateLockTaken( false, s.file->error() );
                s.file.reset();
            }
        }
    }
    bool held() const { return m_owns && state().held; }
    ~FpmMapStateLock()
    {
        if( !m_owns ) return;
        State &s = state();
        if( --s.depth == 0 && s.file )
        {
            s.file->unlock();
            s.file.reset();
        }
        s.mutex.unlock();
    }
    FpmMapStateLock( const FpmMapStateLock & ) = delete;
    FpmMapStateLock &operator=( const FpmMapStateLock & ) = delete;

private:
    bool m_owns = false;
    struct State
    {
        std::recursive_timed_mutex mutex;
        int depth = 0;
        bool held = false;
        std::unique_ptr<QLockFile> file;
    };
    static State &state()
    {
        static State s;
        return s;
    }
};

// r14 (adversary 475c6a5b A2): a test seam run on every whole-file read of map state (the install sequence, an installed
// map an update compares), where a read error (EIO) before any byte comes back as an empty result. It may change the bytes
// and mark the read failed. Only tests set it.
inline std::atomic<void ( * )( const QString &, QByteArray *, bool * )> &fpmFileReadForTest()
{
    static std::atomic<void ( * )( const QString &, QByteArray *, bool * )> hook{ nullptr };
    return hook;
}
// r14 (adversary 475c6a5b A2): reads the whole of an open file; false when the read failed (an error, or fewer bytes than
// the file's size), which an empty result alone cannot tell apart from an empty file
inline bool fpmReadAllChecked( QFile &file, QByteArray *bytes )
{
    *bytes = file.readAll();
    bool ok = file.error() == QFileDevice::NoError && bytes->size() == file.size();
    if( void ( *hook )( const QString &, QByteArray *, bool * ) = fpmFileReadForTest().load() ) hook( file.fileName(), bytes, &ok );
    return ok;
}

// r10 fix iteration 1 (adversary 3f01d227 A3, A6): the install sequence moves BEFORE the maps change, under the lock, and
// an install whose sequence cannot be written changes no map; one that then changed nothing puts the sequence back (no
// look runs in between: every look that acts holds the lock; a put-back that fails leaves only a spurious cancellation).
// r14 (adversary 475c6a5b A2): *ok is false when the sequence exists but cannot be read (it does not open, or its read
// fails), which is not the same as an absent or empty sequence
inline QByteArray fpmInstallSequenceRead( bool *ok = nullptr )
{
    QFile current( fpmInstallSequencePath() );
    QByteArray bytes;
    bool readOk = true;
    if( current.open( QIODevice::ReadOnly ) ) readOk = fpmReadAllChecked( current, &bytes );
    else readOk = !QFileInfo::exists( fpmInstallSequencePath() );
    if( ok ) *ok = readOk;
    return readOk ? bytes : QByteArray();
}
inline bool fpmInstallSequenceStore( const QByteArray &value )
{
    const QString path = fpmInstallSequencePath();
    if( value.isEmpty() ) return !QFileInfo::exists( path ) || QFile::remove( path );
    QSaveFile next( path );
    if( !next.open( QIODevice::WriteOnly ) ) return false;
    if( next.write( value ) != value.size() ) return false;
    return next.commit();
}
// called under a held FpmMapStateLock before a write that may change the maps; false: nothing may be written
inline bool fpmInstallSequenceAdvance( QByteArray *before )
{
    // r14 (adversary 475c6a5b A2): a sequence that cannot be read is not advanced from nothing (that would store 1 over
    // it, and a put-back would remove it): nothing may be written
    bool readOk = false;
    *before = fpmInstallSequenceRead( &readOk );
    if( !readOk )
    {
        qWarning().noquote() << "FpmInstaller: could not read the install sequence" << fpmInstallSequencePath();
        return false;
    }
    if( !fpmInstallSequenceStore( QByteArray::number( before->trimmed().toULongLong() + 1 ) ) )
    {
        qWarning().noquote() << "FpmInstaller: could not advance the install sequence" << fpmInstallSequencePath();
        return false;
    }
    return true;
}
inline void fpmInstallSequenceSettle( bool changed, const QByteArray &before )
{
    if( changed ) fpmMapStateChanged();
    else if( !fpmInstallSequenceStore( before ) )
        qWarning().noquote() << "FpmInstaller: could not put the install sequence back" << fpmInstallSequencePath();
}

// r10 fix iteration 1 (adversary 3f01d227 A8): the look runs on the GUI thread too (the start of a verification, a receipt,
// a launch), so it reads at most this many bytes of each map; the map's size and modification time are hashed whole.
constexpr qint64 kFpmFingerprintByteCap = 4 * 1024 * 1024;
inline std::atomic<unsigned long long> &fpmOversizedMapLooks()
{
    static std::atomic<unsigned long long> looks{ 0 };
    return looks;
}
// r13 (adversary 1e3caeb0 A6): a test seam run on the look's listing of the application folder, where a folder that denies
// listing comes back empty. Only tests set it.
inline std::atomic<void ( * )( QFileInfoList * )> &fpmMapListingForTest()
{
    static std::atomic<void ( * )( QFileInfoList * )> hook{ nullptr };
    return hook;
}
// r13 (adversary 1e3caeb0 A6): the look's listing of a folder: its .fpm files, and whether the running executable (which
// sits in it) was listed too (a listing without it is one that failed). r14 (adversary 475c6a5b A3): its own function, so a
// test lists a folder whose executable name carries wildcard characters.
inline QFileInfoList fpmMapListing( const QString &dirPath, const QString &executable, bool *listed )
{
    // r14 (adversary 475c6a5b A3): no name filter: a filter is a wildcard pattern, so an executable named with wildcard
    // characters (MLVApp[stable].exe) would not match its own literal name and every look would read as unlisted. The
    // whole folder is listed and each name is compared literally.
    QFileInfoList maps = QDir( dirPath ).entryInfoList( QDir::Files | QDir::Hidden, QDir::Name );
    if( void ( *listing )( QFileInfoList * ) = fpmMapListingForTest().load() ) listing( &maps );
    *listed = false;
    for( int i = maps.size() - 1; i >= 0; --i )
    {
        const QString name = maps[i].fileName();
        const bool isMap = name.endsWith( QStringLiteral( ".fpm" ), Qt::CaseInsensitive );
        if( name.compare( executable, Qt::CaseInsensitive ) == 0 ) *listed = true;
        else if( isMap ) continue;
        if( !isMap ) maps.removeAt( i );
    }
    return maps;
}

// r7 fix iteration 1 (adversary a4af68d1 A3): another process (a second window) installs into the same folder the batch
// workers load maps from (the application folder) and changes no counter here, so the state is also the installed maps
// themselves: the name, size and modification time of every .fpm file there, with this process's generation. Safe on
// any thread (the comparison worker reads it).
inline unsigned long long fpmMapStateFingerprint()
{
    QCryptographicHash hash( QCryptographicHash::Sha1 );
    const unsigned long long generation = fpmMapStateGeneration();
    hash.addData( QByteArray::number( generation ) );
    {
        // r10 (adversary c2d337df A2): every install by any MLV App process, including one undone before this look
        QFile sequence( fpmInstallSequencePath() );
        hash.addData( QByteArrayLiteral( "sequence:" ) );
        // r13 (adversary 1e3caeb0 A6): a sequence that exists but cannot be read hides every install: a change at every look.
        // r14 (adversary 475c6a5b A2): so is one that opens but whose read fails (an empty result is not an empty sequence)
        QByteArray bytes;
        bool readOk = true;
        if( sequence.open( QIODevice::ReadOnly ) ) readOk = fpmReadAllChecked( sequence, &bytes );
        else readOk = !QFileInfo::exists( fpmInstallSequencePath() );
        if( readOk ) hash.addData( bytes );
        else
            hash.addData( QByteArray( "unreadable-sequence:" ) + QByteArray::number( fpmOversizedMapLooks().fetch_add( 1 ) ) );
    }
    // r13 (adversary 1e3caeb0 A6): the listing also asks for the running executable, which sits in this folder, so a
    // listing without it is one that failed (a folder that permits traversal, known files and the lock but denies
    // listing comes back empty): no map in it is observable, so the look is a change at every look, never a snapshot
    const QString executable = QFileInfo( QCoreApplication::applicationFilePath() ).fileName();
    bool listed = false;
    QFileInfoList maps = fpmMapListing( QCoreApplication::applicationDirPath(), executable, &listed );
    if( !listed ) hash.addData( QByteArray( "unlisted:" ) + QByteArray::number( fpmOversizedMapLooks().fetch_add( 1 ) ) );
    for( const QFileInfo &map : maps )
    {
        hash.addData( map.fileName().toUtf8() );
        hash.addData( QByteArray::number( map.size() ) );
        hash.addData( QByteArray::number( map.lastModified().toMSecsSinceEpoch() ) );
        // r9 fix iteration 1 (adversary 17fcbe38 A2): and its bytes, so another map of the same size written with the
        // old modification time is seen too (a map that cannot be read hashes as unreadable, which is a change too)
        // r11 (adversary d79713ec A6): a map longer than the cap would hide a change past it, so it is a change at every
        // look (a verification with such a map ends as a cancellation, never as a proof). r11 fix iteration 1 (adversary
        // c551d834 A5): so is one whose listed size is over the cap, one that cannot be read, and one whose read comes
        // back shorter than its listed size: none of their bytes can be compared
        const QByteArray unhashable = QByteArray( "unhashable:" ) + QByteArray::number( fpmOversizedMapLooks().fetch_add( 1 ) );
        QFile bytes( map.absoluteFilePath() );
        if( map.size() > kFpmFingerprintByteCap || !bytes.open( QIODevice::ReadOnly ) ) hash.addData( unhashable );
        else
        {
            const QByteArray head = bytes.read( kFpmFingerprintByteCap + 1 );
            if( head.size() > kFpmFingerprintByteCap || head.size() < map.size() ) hash.addData( unhashable );
            else hash.addData( head );
        }
    }
    const QByteArray digest = hash.result();
    unsigned long long value = 0;
    for( int i = 0; i < 8 && i < digest.size(); ++i ) value = ( value << 8 ) | static_cast<unsigned char>( digest[i] );
    return value;
}

class FpmInstaller
{
public:
  static bool installFpm( QString fileName )
  {
      // r10 (adversary c2d337df A3, 17fcbe38 A6): under the map state lock, and counted only when the maps on disk changed
      // r10 fix iteration 1 (adversary 3f01d227 A2, A3): an install that cannot hold the lock, or record its change in
      // the sequence first, changes nothing and fails
      const FpmMapStateLock hold;
      if( !hold.held() ) return false;
      //Where to install it?
      QString newFileName = QCoreApplication::applicationDirPath().append( "/" ).append( QFileInfo(fileName).fileName() );
      // r10 (advisory c2d337df A7): the installed map itself, opened as a manual install, is already installed
      const QString sourceCanonical = QFileInfo( fileName ).canonicalFilePath();
      if( !sourceCanonical.isEmpty() && sourceCanonical == QFileInfo( newFileName ).canonicalFilePath() ) return true;
      QByteArray sequenceBefore;
      if( !fpmInstallSequenceAdvance( &sequenceBefore ) ) return false;
      bool changed = false;
      //Remove existing script
      if( QFileInfo( newFileName ).exists() )
      {
          changed = QFile( newFileName ).remove();
      }
      //Copy new one to app
      bool ret = QFile::copy( fileName, newFileName );
      fpmInstallSequenceSettle( ret || changed, sequenceBefore );
      return ret;
  }
  static void installFpm( QStringList *fileNameList )
  {
      const FpmMapStateLock hold;   // r10: as the single install
      // r10 fix iteration 1 (adversary 3f01d227 A2, A3): nothing is installed without the lock and a recorded sequence
      QByteArray sequenceBefore;
      if( !hold.held() || !fpmInstallSequenceAdvance( &sequenceBefore ) )
      {
          fileNameList->clear();
          return;
      }
      bool changed = false;
      for( int i = 0; i < fileNameList->count(); i++ )
      {
          QString fileName = fileNameList->at(i);
#ifdef Q_OS_WIN //Qt Bug?
          if( fileName.startsWith( "/" ) ) fileName.remove( 0, 1 );
#endif
          //Where to install it?
          QString newFileName = QCoreApplication::applicationDirPath().append( "/" ).append( QFileInfo(fileName).fileName() );
          //Only install fpm files
          // r10 fix iteration 1 (adversary 3f01d227 A7): checked before anything is removed, so a dropped file that is not
          // a map never removes the application folder's file of that name
          if( !newFileName.endsWith( ".fpm" ) )
          {
              fileNameList->removeAt(i);
              i--;   // r10 fix iteration 2 (adversary 8dd66fc2 A4): the next entry moved to i; it is not skipped
              continue;
          }
          // r10 (advisory c2d337df A7): the installed map itself is already installed; it is not removed
          const QString sourceCanonical = QFileInfo( fileName ).canonicalFilePath();
          if( !sourceCanonical.isEmpty() && sourceCanonical == QFileInfo( newFileName ).canonicalFilePath() ) continue;
          //Remove existing script
          if( QFileInfo( newFileName ).exists() )
          {
              if( QFile( newFileName ).remove() ) changed = true;
          }
          //Copy new one to app
          bool ret = QFile::copy( fileName, newFileName );
          if( ret ) changed = true;
          if( !ret )
          {
              fileNameList->removeAt(i);
              i--;   // r10 fix iteration 2 (adversary 8dd66fc2 A4)
          }
      }
      fpmInstallSequenceSettle( changed, sequenceBefore );
      return;
  }
};

#endif // FPMINSTALLER_H
