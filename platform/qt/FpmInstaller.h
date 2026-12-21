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
#include <atomic>

// PR1140-FPM-DIALOG-CANCEL-CLEANUP-1 r7 (adversary c918ce8b A3): the installed focus pixel map state changes with every
// map write (a manual install, a clip's download, an update); a GPU verification compares it across its two renders.
inline std::atomic<unsigned long long> &fpmMapStateGenerationCounter()
{
    static std::atomic<unsigned long long> generation{ 0 };
    return generation;
}
inline unsigned long long fpmMapStateGeneration() { return fpmMapStateGenerationCounter().load( std::memory_order_acquire ); }
inline void fpmMapStateChanged() { fpmMapStateGenerationCounter().fetch_add( 1, std::memory_order_acq_rel ); }

// r7 fix iteration 1 (adversary a4af68d1 A3): another process (a second window) installs into the same folder the batch
// workers load maps from (the application folder) and changes no counter here, so the state is also the installed maps
// themselves: the name, size and modification time of every .fpm file there, with this process's generation. Safe on
// any thread (the comparison worker reads it).
inline unsigned long long fpmMapStateFingerprint()
{
    QCryptographicHash hash( QCryptographicHash::Sha1 );
    const unsigned long long generation = fpmMapStateGeneration();
    hash.addData( QByteArray::number( generation ) );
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
      fpmMapStateChanged();
      //Where to install it?
      QString newFileName = QCoreApplication::applicationDirPath().append( "/" ).append( QFileInfo(fileName).fileName() );
      //Remove existing script
      if( QFileInfo( newFileName ).exists() )
      {
          QFile( newFileName ).remove();
      }
      //Copy new one to app
      bool ret = QFile::copy( fileName, newFileName );
      return ret;
  }
  static void installFpm( QStringList *fileNameList )
  {
      fpmMapStateChanged();
      for( int i = 0; i < fileNameList->count(); i++ )
      {
          QString fileName = fileNameList->at(i);
#ifdef Q_OS_WIN //Qt Bug?
          if( fileName.startsWith( "/" ) ) fileName.remove( 0, 1 );
#endif
          //Where to install it?
          QString newFileName = QCoreApplication::applicationDirPath().append( "/" ).append( QFileInfo(fileName).fileName() );
          //Remove existing script
          if( QFileInfo( newFileName ).exists() )
          {
              QFile( newFileName ).remove();
          }
          //Only install fpm files
          if( !newFileName.endsWith( ".fpm" ) )
          {
              fileNameList->removeAt(i);
              continue;
          }
          //Copy new one to app
          bool ret = QFile::copy( fileName, newFileName );
          if( !ret ) fileNameList->removeAt(i);
      }
      return;
  }
};

#endif // FPMINSTALLER_H
