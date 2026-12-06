#ifndef RECEIPTPARITYPATHS_H
#define RECEIPTPARITYPATHS_H

/* INAPP-BATCH-SPLIT-C-GUI-1 r17 (sol S1): --receipt-parity removes its --output report before the run, so an --output
 * that names the --input clip or the --receipt would delete the run's own input. Both callers (main.cpp's wrapper and
 * MainWindow::runReceiptParity) refuse that with exit 2 before anything is removed.
 *
 * Two paths are one file when their canonical paths match (links resolved; only for a path that exists), else when
 * their cleaned absolute paths match. On Windows the comparison ignores case, as the file system does. */

#include <QDir>
#include <QFileInfo>
#include <QString>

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

/* true when `output` is the same file as `input` or `receipt` */
inline bool outputNamesAnInput( const QString &output, const QString &input, const QString &receipt )
{
    const QString out = pathIdentity( output );
    if( out.isEmpty() ) return false;
    return out == pathIdentity( input ) || out == pathIdentity( receipt );
}

} // namespace receipt_parity

#endif // RECEIPTPARITYPATHS_H
