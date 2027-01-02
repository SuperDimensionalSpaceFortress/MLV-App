/*!
 * \file BadPixelMapFile.h
 * \brief Reading and changing the text of a bad pixel map (.bpm): one pixel per line, "x y"
 */

#ifndef BADPIXELMAPFILE_H
#define BADPIXELMAPFILE_H

#include "AtomicFileReplace.h"

#include <QByteArray>
#include <QDateTime>
#include <QFile>
#include <QFileInfo>
#include <QLockFile>
#include <QString>
#include <QVector>

namespace bad_pixel_map_file {

struct Pixel
{
    quint32 x;
    quint32 y;
};

inline bool operator==( const Pixel &a, const Pixel &b )
{
    return a.x == b.x && a.y == b.y;
}

//Move pos behind the spaces and tabs
inline void skipBlanks( const QByteArray &line, qint64 *pos )
{
    while( *pos < line.size() && ( line.at( *pos ) == ' ' || line.at( *pos ) == '\t' ) ) ++*pos;
}

//Read decimal digits that fit into a signed 32 bit int, and move pos behind them
inline bool readNumber( const QByteArray &line, qint64 *pos, quint32 *number )
{
    const qint64 start = *pos;
    quint64 value = 0;
    for( ; *pos < line.size() && line.at( *pos ) >= '0' && line.at( *pos ) <= '9'; ++*pos )
    {
        value = value * 10 + static_cast<quint64>( line.at( *pos ) - '0' );
        if( value > 0x7FFFFFFF ) return false;
    }
    *number = static_cast<quint32>( value );
    return *pos > start;
}

//The one parser of a line: two numbers with a space or tab between them, and then anything. The decoder ignores what follows,
//too (load_pixel_map in pixelproc.c). Every other line is no pixel.
inline bool parseLine( const QByteArray &line, Pixel *pixel )
{
    qint64 pos = 0;
    quint32 x = 0, y = 0;
    skipBlanks( line, &pos );
    if( !readNumber( line, &pos, &x ) ) return false;
    const qint64 gap = pos;
    skipBlanks( line, &pos );
    if( pos == gap ) return false;
    if( !readNumber( line, &pos, &y ) ) return false;
    *pixel = Pixel{ x, y };
    return true;
}

//The end of the line that starts at from, its line feed included
inline qint64 lineEnd( const QByteArray &bytes, qint64 from )
{
    const qint64 feed = bytes.indexOf( '\n', from );
    return feed < 0 ? bytes.size() : feed + 1;
}

//All pixels of the map in file order, duplicates included
inline QVector<Pixel> pixels( const QByteArray &bytes )
{
    QVector<Pixel> result;
    for( qint64 from = 0, to = 0; from < bytes.size(); from = to )
    {
        to = lineEnd( bytes, from );
        Pixel pixel = { 0, 0 };
        if( parseLine( bytes.mid( from, to - from ), &pixel ) ) result.append( pixel );
    }
    return result;
}

//Does the map hold this pixel?
inline bool containsPixel( const QByteArray &bytes, const Pixel &pixel )
{
    return pixels( bytes ).contains( pixel );
}

//The map without the lines of this pixel. Lines that are no pixel stay: another tool may have written them.
inline QByteArray withoutPixel( const QByteArray &bytes, const Pixel &pixel )
{
    QByteArray rest;
    for( qint64 from = 0, to = 0; from < bytes.size(); from = to )
    {
        to = lineEnd( bytes, from );
        const QByteArray line = bytes.mid( from, to - from );
        Pixel read = { 0, 0 };
        if( !( parseLine( line, &read ) && read == pixel ) ) rest.append( line );
    }
    return rest;
}

//Read the whole map; no file is an empty map. False when there is a map and it cannot be read.
inline bool readMap( const QString &path, QByteArray *bytes )
{
    bytes->clear();
    QFile file( path );
    if( !file.exists() ) return true;
    if( !file.open( QIODevice::ReadOnly ) ) return false;
    *bytes = file.readAll();
    return file.error() == QFileDevice::NoError;
}

//The lock file of a map. A link to the map leads to the same one.
inline QString lockPath( const QString &path )
{
    const QString real = QFileInfo( path ).canonicalFilePath();
    return ( real.isEmpty() ? path : real ) + QStringLiteral( ".lock" );
}

//An edit takes some milliseconds. A lock file that is older than this was left behind. Also when the clock was set back.
constexpr int kLockLifeMs = 30000;
inline bool isLeftBehind( qint64 ageMs )
{
    return qAbs( ageMs ) > kLockLifeMs;
}

//Take the lock that a copy of the app holds while it changes the map. It never waits. A lock whose process has died does not count.
//An old lock file that the system lets nobody delete does not count either: the edit then goes on without a lock.
inline bool lockMap( QLockFile *lock )
{
    lock->setStaleLockTime( kLockLifeMs );
    if( lock->tryLock( 0 ) ) return true;
    const QFileInfo left( lock->fileName() );
    return left.exists() && isLeftBehind( left.lastModified().msecsTo( QDateTime::currentDateTime() ) );
}

//Add a line to the map. False when it could not be saved; the file then holds its old bytes, unless the system allows neither to cut
//it nor to replace it.
inline bool appendLine( QFile &file, const QByteArray &line )
{
    QLockFile lock( lockPath( file.fileName() ) );
    if( !lockMap( &lock ) ) return false;
    const bool existed = file.exists();
    //ReadWrite does not empty an existing file. Append: where the system can, a program without our lock is not written over.
    if( !file.open( QIODevice::ReadWrite | QIODevice::Append | QIODevice::Unbuffered ) ) return false;
    const qint64 oldSize = file.size();
    QByteArray bytes = line;
    bool saved = true;
    if( oldSize > 0 )
    {
        char last = 0;
        saved = file.seek( oldSize - 1 ) && file.read( &last, 1 ) == 1;
        if( last != '\n' ) bytes.prepend( '\n' );
    }
    saved = saved && file.seek( oldSize ) && file.write( bytes ) == bytes.size();
    if( !saved )
    {
        //When the file cannot be cut back, a whole new file takes over the old bytes, which still stand at its start
        const bool cut = file.resize( oldSize );
        QByteArray old;
        if( !cut && file.seek( 0 ) ) old = file.read( oldSize );
        file.close();
        if( !existed ) file.remove();
        else if( !cut && old.size() == oldSize ) writeAtomically( file.fileName(), old );
        return false;
    }
    file.close();
    return file.error() == QFileDevice::NoError;
}

//Remove a pixel from the map file. False when it could not be saved; the file then holds its old bytes.
inline bool removePixel( const QString &path, const Pixel &pixel )
{
    QLockFile lock( lockPath( path ) );
    if( !lockMap( &lock ) ) return false;
    QFile file( path );
    if( !file.open( QIODevice::ReadOnly ) ) return false;
    const QByteArray bytes = file.readAll();
    if( file.error() != QFileDevice::NoError ) return false;
    file.close();

    const QByteArray rest = withoutPixel( bytes, pixel );
    if( rest == bytes ) return true;
    return writeAtomically( path, rest );
}

} // namespace bad_pixel_map_file

#endif // BADPIXELMAPFILE_H
