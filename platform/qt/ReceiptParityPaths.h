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
#include <QFile>
#include <QFileInfo>
#include <QString>

#include <sys/types.h>
#include <sys/stat.h>

namespace receipt_parity {

/* true when anything is at `output`: a file, a directory, or a link (also one whose target is missing). The C runtime's
 * stat is asked as well, so a spelling the operating system resolves to an existing file (Windows strips a trailing dot
 * or space) counts as taken. */
inline bool outputPathTaken( const QString &output )
{
    if( output.isEmpty() ) return false;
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

/* Creates `path` as a new file holding `bytes`. Fails, leaving whatever is there untouched, when anything already exists
 * at `path` (NewOnly: the create itself refuses an existing file, and does not follow a link). A short write removes
 * only the file this call created. */
inline bool writeNewReport( const QString &path, const QByteArray &bytes, QString *error )
{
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
