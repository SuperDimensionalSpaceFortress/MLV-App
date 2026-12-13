#ifndef RECEIPTPARITYPATHS_H
#define RECEIPTPARITYPATHS_H

/* INAPP-BATCH-SPLIT-C-GUI-1 r24 (hub ruling 2026-12-07 item 1; fable B1, sol 1 and 3 on ba4fda72): --receipt-parity
 * never removes or replaces a file that is already at --output. Both callers (main.cpp's wrapper and
 * MainWindow::runReceiptParity) refuse an --output at which anything exists with exit 2 before anything is read, and the
 * report is created only as a new file. Any spelling of an input (another case, a trailing dot, an 8.3 name, a link, a
 * share or subst drive) names an existing file, so it is refused by construction, with no path-string comparison; and a
 * new report path is never refused for how it is spelled.
 *
 * Limit: a file created at --output between the check and the write is not replaced either; the write then fails
 * (exit 3), because the report is opened with NewOnly. */

#include <QByteArray>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QString>

#include <sys/types.h>
#include <sys/stat.h>

namespace receipt_parity {

/* Windows: a ':' in the last path component names an NTFS stream of the file before it ("clip.bin:report"). Creating
 * that stream writes into that file, so such a name is taken whether or not the stream exists yet. */
inline bool namesAStream( const QString &output )
{
#ifdef Q_OS_WIN
    const QString native = QDir::toNativeSeparators( output );
    const int separator = native.lastIndexOf( QLatin1Char( '\\' ) );
    QString component = native.mid( separator + 1 );
    // a drive-relative path ("C:report.json") starts with its drive, which is not a stream
    if( separator < 0 && component.size() >= 2 && component.at( 1 ) == QLatin1Char( ':' ) && component.at( 0 ).isLetter() )
        component = component.mid( 2 );
    return component.contains( QLatin1Char( ':' ) );
#else
    Q_UNUSED( output );
    return false;
#endif
}

/* true when anything is at `output`: a file, a directory, or a link (also one whose target is missing). The C runtime's
 * stat is asked as well, so a spelling the operating system resolves to an existing file (Windows strips a trailing dot
 * or space) counts as taken, and so does a Windows stream name (namesAStream). */
inline bool outputPathTaken( const QString &output )
{
    if( output.isEmpty() ) return false;
    if( namesAStream( output ) ) return true;
    const QFileInfo info( output );
    if( info.exists() || info.isSymLink() ) return true;
#ifdef Q_OS_WIN
    struct _stat64 st;
    return _wstat64( reinterpret_cast<const wchar_t *>( output.utf16() ), &st ) == 0;
#else
    struct stat st;
    return ::lstat( QFile::encodeName( output ).constData(), &st ) == 0;
#endif
}

/* Creates `path` as a new file holding `bytes`. Fails, leaving whatever is there untouched, when `path` is taken
 * (outputPathTaken: so every spelling the caller's check refuses is refused here too; Qt opens an absolute Windows path
 * with the \\?\ prefix, which would otherwise create "clip.bin." as a file of its own beside clip.bin) or when anything
 * appears at `path` before the create (NewOnly: the create itself refuses an existing file, and does not follow a link).
 * A short write removes only the file this call created. */
inline bool writeNewReport( const QString &path, const QByteArray &bytes, QString *error )
{
    if( path.isEmpty() || outputPathTaken( path ) )
    {
        if( error ) *error = path.isEmpty() ? QStringLiteral( "no report path" )
                                            : QStringLiteral( "the path already exists or names a stream of another file" );
        return false;
    }
    QFile out( path );
    if( !out.open( QIODevice::WriteOnly | QIODevice::NewOnly ) )
    {
        if( error ) *error = out.errorString();
        return false;
    }
    if( out.write( bytes ) != bytes.size() || !out.flush() )
    {
        if( error ) *error = out.errorString();
        out.close();
        out.remove();
        return false;
    }
    out.close();
    if( out.error() != QFileDevice::NoError )
    {
        if( error ) *error = out.errorString();
        out.remove();
        return false;
    }
    return true;
}

} // namespace receipt_parity

#endif // RECEIPTPARITYPATHS_H
