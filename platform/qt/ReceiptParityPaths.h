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
 * Two paths are one file when their canonical paths match (links resolved; only for a path that exists), else when
 * their cleaned absolute paths match. On Windows the comparison ignores case, as the file system does. */

#include "../../src/mlv/mlv_chunk_names.h"

#include <QByteArray>
#include <QDir>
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

/* Every continuation part name the reader can derive from `input`. The rule works on the path's bytes in the encoding
 * the callers hand to initMlvObjectWithClip (UTF-8 on Unix, Latin-1 elsewhere), and it depends on how the path is
 * spelled (a '.' in a directory name ends it), so it is applied to the input as given, to its cleaned absolute path and
 * to its canonical path: whichever spelling reaches the reader, its parts are in the list. */
inline QStringList continuationPartNames( const QString &input )
{
    QStringList names;
    if( input.isEmpty() ) return names;
    const QFileInfo info( input );
    QStringList spellings;
    spellings << input << QDir::cleanPath( info.absoluteFilePath() );
    if( info.exists() ) spellings << info.canonicalFilePath();
    spellings.removeDuplicates();
    for( const QString &spelling : spellings )
    {
        if( spelling.isEmpty() ) continue;
#ifdef Q_OS_UNIX
        const QByteArray base = spelling.toUtf8();
#else
        const QByteArray base = spelling.toLatin1();
#endif
        QByteArray name( base.size() + 1, '\0' );
        for( int seq = 0; seq < MLV_CHUNK_SEQ_COUNT; ++seq )
        {
            if( !mlv_chunk_file_name( base.constData(), seq, name.data(), (size_t)name.size() ) ) break;
#ifdef Q_OS_UNIX
            names << QString::fromUtf8( name.constData() );
#else
            names << QString::fromLatin1( name.constData() );
#endif
        }
    }
    names.removeDuplicates();
    return names;
}

/* true when `output` is the same file as `input`, one of `input`'s continuation parts, or `receipt` */
inline bool outputNamesAnInput( const QString &output, const QString &input, const QString &receipt )
{
    const QString out = pathIdentity( output );
    if( out.isEmpty() ) return false;
    if( out == pathIdentity( input ) || out == pathIdentity( receipt ) ) return true;
    for( const QString &part : continuationPartNames( input ) )
        if( out == pathIdentity( part ) ) return true;
    return false;
}

/* r22 RED (sol A3 on da98518c): the form that also takes the files the receipt names. It does not check them yet. */
inline bool outputNamesAnInput( const QString &output, const QString &input, const QString &receipt,
                                const QStringList &receiptFiles )
{
    Q_UNUSED( receiptFiles );
    return outputNamesAnInput( output, input, receipt );
}

} // namespace receipt_parity

#endif // RECEIPTPARITYPATHS_H
