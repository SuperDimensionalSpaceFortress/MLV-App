#ifndef RECEIPTPARITYPATHS_H
#define RECEIPTPARITYPATHS_H

/* INAPP-BATCH-SPLIT-C-GUI-1 r17 (sol S1): --receipt-parity removes its --output report before the run, so an --output
 * that names the --input clip or the --receipt would delete the run's own input. Both callers (main.cpp's wrapper and
 * MainWindow::runReceiptParity) refuse that with exit 2 before anything is removed.
 *
 * r20 (sol S1 on 2b528111): the reader also opens the input's continuation parts, so those are inputs as well. Their
 * names come from mlv_chunk_file_name (src/mlv/mlv_chunk_names.h), every name the reader could probe, whether that
 * part exists or not.
 *
 * r22 (sol A1, A3 on da98518c): an input also counts under the name the C reader really opens for it (readerOpenedNames),
 * and the files the receipt names (dark frame clip, LUT) are inputs as well.
 *
 * Two paths are one file when their canonical paths match (links resolved; only for a path that exists), else when
 * their cleaned absolute paths match. On Windows the comparison ignores case, as the file system does. */

#include "../../src/mlv/mlv_chunk_names.h"

#include <QByteArray>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QString>
#include <QStringList>

namespace receipt_parity {

inline QString pathIdentity( const QString &path )
{
    if( path.isEmpty() ) return QString();
    const QFileInfo info( path );
    QString identity = info.exists() ? info.canonicalFilePath() : QString();
    if( identity.isEmpty() ) identity = QDir::cleanPath( info.absoluteFilePath() );
#ifdef Q_OS_WIN
    identity = identity.toCaseFolded();
#endif
    return identity;
}

/* r22 (sol A1 on da98518c): the bytes every caller hands the C reader for `path` (initMlvObjectWithClip in
 * MainWindow.cpp and BatchRunner.cpp, the dark frame in ReceiptApplier.cpp, the LUT in ReceiptGradeApplier.cpp), and the
 * name of the file the reader's narrow fopen opens for those bytes. On Unix both are UTF-8, so the name is `path`. On
 * Windows the callers hand over toLatin1() and fopen reads the bytes in the ANSI code page: under a code page other than
 * Latin-1 the reader opens another name than `path`. */
inline QByteArray readerBytes( const QString &path )
{
#ifdef Q_OS_UNIX
    return path.toUtf8();
#else
    return path.toLatin1();
#endif
}

inline QString readerName( const QByteArray &bytes )
{
#ifdef Q_OS_UNIX
    return QString::fromUtf8( bytes );
#else
    return QString::fromLocal8Bit( bytes );
#endif
}

/* The names a file the C reader reads goes by: `path` as given and the name the reader opens for it. Both count. */
inline QStringList readerOpenedNames( const QString &path )
{
    QStringList names;
    if( path.isEmpty() ) return names;
    names << path << readerName( readerBytes( path ) );
    names.removeDuplicates();
    return names;
}

/* Every continuation part name the reader can derive from `input`. The rule works on the path's bytes (readerBytes),
 * and it depends on how the path is spelled (a '.' in a directory name ends it), so it is applied to the input as given,
 * to the name the reader opens for it, and to the cleaned absolute and canonical paths of both: whichever spelling
 * reaches the reader, its parts are in the list. On Windows each spelling is also taken in the ANSI code page, and each
 * part is named both ways back (Latin-1, and the code page fopen reads it in). */
inline QStringList continuationPartNames( const QString &input )
{
    QStringList names;
    if( input.isEmpty() ) return names;
    QStringList spellings;
    for( const QString &name : readerOpenedNames( input ) )
    {
        const QFileInfo info( name );
        spellings << name << QDir::cleanPath( info.absoluteFilePath() );
        if( info.exists() ) spellings << info.canonicalFilePath();
    }
    spellings.removeDuplicates();
    QList<QByteArray> bases;
    bases << readerBytes( input );
    for( const QString &spelling : spellings )
    {
        if( spelling.isEmpty() ) continue;
        QList<QByteArray> encoded;
        encoded << readerBytes( spelling );
#ifndef Q_OS_UNIX
        encoded << spelling.toLocal8Bit();
#endif
        for( const QByteArray &base : encoded )
            if( !bases.contains( base ) ) bases << base;
    }
    for( const QByteArray &base : bases )
    {
        QByteArray name( base.size() + 1, '\0' );
        for( int seq = 0; seq < MLV_CHUNK_SEQ_COUNT; ++seq )
        {
            if( !mlv_chunk_file_name( base.constData(), seq, name.data(), (size_t)name.size() ) ) break;
#ifdef Q_OS_UNIX
            names << QString::fromUtf8( name.constData() );
#else
            names << QString::fromLatin1( name.constData() ) << readerName( QByteArray( name.constData() ) );
#endif
        }
    }
    names.removeDuplicates();
    return names;
}

/* true when `output` is the same file as `receipt`, or as `input` or one of the `receiptFiles` (r22, sol A3 on da98518c:
 * the dark frame clip and the LUT the receipt names, which the run reads too) under any name the reader opens for it,
 * or one of their continuation parts. */
inline bool outputNamesAnInput( const QString &output, const QString &input, const QString &receipt,
                                const QStringList &receiptFiles )
{
    const QString out = pathIdentity( output );
    if( out.isEmpty() ) return false;
    if( out == pathIdentity( receipt ) ) return true;
    const QStringList readFiles = QStringList() << input << receiptFiles;
    for( const QString &file : readFiles )
    {
        if( file.isEmpty() ) continue;
        for( const QString &name : readerOpenedNames( file ) )
            if( out == pathIdentity( name ) ) return true;
        for( const QString &part : continuationPartNames( file ) )
            if( out == pathIdentity( part ) ) return true;
    }
    return false;
}

/* the same, for a caller that has not read the receipt (main.cpp's early check; runReceiptParity checks again with the
 * receipt's files before it removes anything) */
inline bool outputNamesAnInput( const QString &output, const QString &input, const QString &receipt )
{
    return outputNamesAnInput( output, input, receipt, QStringList() );
}

/* r24 RED seam (fable B1, sol 1 and 3 on ba4fda72): the r22 behaviour, named the way the r24 tests call it. r22 has no
 * rule about a file that already exists at --output: runReceiptParity removes it, and QSaveFile replaces whatever is at
 * the path when the report is written. The fix is the next commit. */
inline bool outputPathTaken( const QString &output )
{
    Q_UNUSED( output );
    return false;
}

inline bool writeNewReport( const QString &path, const QByteArray &bytes, QString *error )
{
    QFile::remove( path );
    QFile out( path );
    if( !out.open( QIODevice::WriteOnly ) || out.write( bytes ) != bytes.size() )
    {
        if( error ) *error = out.errorString();
        return false;
    }
    return true;
}

} // namespace receipt_parity

#endif // RECEIPTPARITYPATHS_H
