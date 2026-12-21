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
#include <atomic>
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

class FpmMapStateLock
{
public:
    FpmMapStateLock()
    {
        State &s = state();
        s.mutex.lock();   // this process's threads (the GUI thread installs, the proof workers look and write)
        if( s.depth++ == 0 )
        {
            // other processes; a folder the lock cannot be created in takes no install either (installs write there)
            s.file.reset( new QLockFile( fpmMapStateLockPath() ) );
            s.file->setStaleLockTime( 30000 );
            if( !s.file->tryLock( 5000 ) ) s.file.reset();
        }
    }
    ~FpmMapStateLock()
    {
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
    struct State
    {
        std::recursive_mutex mutex;
        int depth = 0;
        std::unique_ptr<QLockFile> file;
    };
    static State &state()
    {
        static State s;
        return s;
    }
};

// r10: called under FpmMapStateLock after an install changed the maps on disk (a file removed or written)
inline void fpmInstallSequenceAdvance()
{
    const QString path = fpmInstallSequencePath();
    QFile current( path );
    unsigned long long sequence = 0;
    if( current.open( QIODevice::ReadOnly ) ) sequence = current.readAll().trimmed().toULongLong();
    current.close();
    QSaveFile next( path );
    if( next.open( QIODevice::WriteOnly ) )
    {
        next.write( QByteArray::number( sequence + 1 ) );
        if( !next.commit() ) qWarning().noquote() << "FpmInstaller: could not advance the install sequence" << path;
    }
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
        if( sequence.open( QIODevice::ReadOnly ) ) hash.addData( sequence.readAll() );
    }
    const QFileInfoList maps = QDir( QCoreApplication::applicationDirPath() )
        .entryInfoList( QStringList() << QStringLiteral( "*.fpm" ), QDir::Files | QDir::Hidden, QDir::Name );
    for( const QFileInfo &map : maps )
    {
        hash.addData( map.fileName().toUtf8() );
        hash.addData( QByteArray::number( map.size() ) );
        hash.addData( QByteArray::number( map.lastModified().toMSecsSinceEpoch() ) );
        // r9 fix iteration 1 (adversary 17fcbe38 A2): and its bytes, so another map of the same size written with the
        // old modification time is seen too (a map that cannot be read hashes as unreadable, which is a change too)
        QFile bytes( map.absoluteFilePath() );
        if( bytes.open( QIODevice::ReadOnly ) ) hash.addData( &bytes );
        else hash.addData( QByteArrayLiteral( "unreadable" ) );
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
      const FpmMapStateLock hold;
      //Where to install it?
      QString newFileName = QCoreApplication::applicationDirPath().append( "/" ).append( QFileInfo(fileName).fileName() );
      // r10 (advisory c2d337df A7): the installed map itself, opened as a manual install, is already installed
      const QString sourceCanonical = QFileInfo( fileName ).canonicalFilePath();
      if( !sourceCanonical.isEmpty() && sourceCanonical == QFileInfo( newFileName ).canonicalFilePath() ) return true;
      bool changed = false;
      //Remove existing script
      if( QFileInfo( newFileName ).exists() )
      {
          changed = QFile( newFileName ).remove();
      }
      //Copy new one to app
      bool ret = QFile::copy( fileName, newFileName );
      if( ret || changed )
      {
          fpmMapStateChanged();
          fpmInstallSequenceAdvance();
      }
      return ret;
  }
  static void installFpm( QStringList *fileNameList )
  {
      const FpmMapStateLock hold;   // r10: as the single install
      bool changed = false;
      for( int i = 0; i < fileNameList->count(); i++ )
      {
          QString fileName = fileNameList->at(i);
#ifdef Q_OS_WIN //Qt Bug?
          if( fileName.startsWith( "/" ) ) fileName.remove( 0, 1 );
#endif
          //Where to install it?
          QString newFileName = QCoreApplication::applicationDirPath().append( "/" ).append( QFileInfo(fileName).fileName() );
          // r10 (advisory c2d337df A7): the installed map itself is already installed; it is not removed
          const QString sourceCanonical = QFileInfo( fileName ).canonicalFilePath();
          if( !sourceCanonical.isEmpty() && sourceCanonical == QFileInfo( newFileName ).canonicalFilePath() ) continue;
          //Remove existing script
          if( QFileInfo( newFileName ).exists() )
          {
              if( QFile( newFileName ).remove() ) changed = true;
          }
          //Only install fpm files
          if( !newFileName.endsWith( ".fpm" ) )
          {
              fileNameList->removeAt(i);
              continue;
          }
          //Copy new one to app
          bool ret = QFile::copy( fileName, newFileName );
          if( ret ) changed = true;
          if( !ret ) fileNameList->removeAt(i);
      }
      if( changed )
      {
          fpmMapStateChanged();
          fpmInstallSequenceAdvance();
      }
      return;
  }
};

#endif // FPMINSTALLER_H
