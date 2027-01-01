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
#include <QStringList>
#include <QTextStream>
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

inline QString pixelText( const Pixel &pixel )
{
    return QString( "%1 %2\n" ).arg( pixel.x ).arg( pixel.y );
}

//All pixels of the map in file order, duplicates included
inline QVector<Pixel> pixels( const QByteArray &bytes )
{
    QVector<Pixel> result;
    QString txt = bytes;
    txt.replace( "\r", "" );
    txt.replace( "\t", "" );
#if QT_VERSION < QT_VERSION_CHECK(6, 0, 0)
    QStringList lines = txt.split( "\n", QString::SkipEmptyParts );
#else
    QStringList lines = txt.split( "\n", Qt::SkipEmptyParts );
#endif
    foreach( QString line, lines )
    {
        bool ok;
#if QT_VERSION < QT_VERSION_CHECK(6, 0, 0)
        QStringList xy = line.split( " ", QString::SkipEmptyParts );
#else
        QStringList xy = line.split( " ", Qt::SkipEmptyParts );
#endif
        //Stands for the read past the end of xy, which is undefined behaviour and cannot be tested
        const Pixel readPastTheEnd = { 0xFFFFFFFF, 0xFFFFFFFF };
        if( xy.size() < 1 ) { result.append( readPastTheEnd ); continue; }
        uint32_t x = xy.at( 0 ).toUInt( &ok );
        if( !ok ) continue;
        if( xy.size() < 2 ) { result.append( readPastTheEnd ); continue; }
        uint32_t y = xy.at( 1 ).toUInt( &ok );
        if( !ok ) continue;
        result.append( Pixel{ x, y } );
    }
    return result;
}

//Does the map hold this pixel?
inline bool containsPixel( const QByteArray &bytes, const Pixel &pixel )
{
    QString txt = bytes;
    return txt.contains( pixelText( pixel ) );
}

//The map without this pixel
inline QByteArray withoutPixel( const QByteArray &bytes, const Pixel &pixel )
{
    QString txt = bytes;
    txt.remove( pixelText( pixel ) );
    return txt.toUtf8();
}

//Add a line to the map
inline bool appendLine( QFile &file, const QByteArray &line )
{
    file.open( QIODevice::WriteOnly | QIODevice::Append );
    QTextStream ts(&file);
    ts << QString( line );
    file.close();
    return true;
}

//Remove a pixel from the map file
inline bool removePixel( const QString &path, const Pixel &pixel )
{
    QFile file( path );
    file.open( QIODevice::ReadOnly );
    const QByteArray bytes = file.readAll();
    file.close();

    if( !containsPixel( bytes, pixel ) ) return true;

    file.open( QIODevice::WriteOnly );
    QTextStream ts(&file);
    ts << QString( withoutPixel( bytes, pixel ) );
    file.close();
    return true;
}

} // namespace bad_pixel_map_file

#endif // BADPIXELMAPFILE_H
