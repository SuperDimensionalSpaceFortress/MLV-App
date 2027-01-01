/*!
 * \file BadPixelMapFile.h
 * \brief Reading and changing the text of a bad pixel map (.bpm): one pixel per line, "x y"
 */

#ifndef BADPIXELMAPFILE_H
#define BADPIXELMAPFILE_H

#include "AtomicFileReplace.h"

#include <QByteArray>
#include <QFile>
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
inline void skipBlanks( const QByteArray &line, int *pos )
{
    while( *pos < line.size() && ( line.at( *pos ) == ' ' || line.at( *pos ) == '\t' ) ) ++*pos;
}

//Read decimal digits that fit into a signed 32 bit int, and move pos behind them
inline bool readNumber( const QByteArray &line, int *pos, quint32 *number )
{
    const int start = *pos;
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
    int pos = 0;
    quint32 x = 0, y = 0;
    skipBlanks( line, &pos );
    if( !readNumber( line, &pos, &x ) ) return false;
    const int gap = pos;
    skipBlanks( line, &pos );
    if( pos == gap ) return false;
    if( !readNumber( line, &pos, &y ) ) return false;
    *pixel = Pixel{ x, y };
    return true;
}

//The end of the line that starts at from, its line feed included
inline int lineEnd( const QByteArray &bytes, int from )
{
    const int feed = static_cast<int>( bytes.indexOf( '\n', from ) );
    return feed < 0 ? static_cast<int>( bytes.size() ) : feed + 1;
}

//All pixels of the map in file order, duplicates included
inline QVector<Pixel> pixels( const QByteArray &bytes )
{
    QVector<Pixel> result;
    for( int from = 0, to = 0; from < bytes.size(); from = to )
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
    for( int from = 0, to = 0; from < bytes.size(); from = to )
    {
        to = lineEnd( bytes, from );
        const QByteArray line = bytes.mid( from, to - from );
        Pixel read = { 0, 0 };
        if( !( parseLine( line, &read ) && read == pixel ) ) rest.append( line );
    }
    return rest;
}

//Add a line to the map. False when it could not be saved; the file then holds its old bytes.
inline bool appendLine( QFile &file, const QByteArray &line )
{
    const bool existed = file.exists();
    //ReadWrite does not empty an existing file
    if( !file.open( QIODevice::ReadWrite | QIODevice::Unbuffered ) ) return false;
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
        file.resize( oldSize );
        file.close();
        if( !existed ) file.remove();
        return false;
    }
    file.close();
    return file.error() == QFileDevice::NoError;
}

//Remove a pixel from the map file. False when it could not be saved; the file then holds its old bytes.
inline bool removePixel( const QString &path, const Pixel &pixel )
{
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
