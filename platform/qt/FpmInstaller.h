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
