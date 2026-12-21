#ifndef FPMCLIPKEY_H
#define FPMCLIPKEY_H

// PR1140-FPM-DIALOG-CANCEL-CLEANUP-1 r3 (adversary b376621e A1): one key per clip file for the focus pixel map decision
// bookkeeping (the request's clip, the undecided clips, the batch dispatch hold, the export gates), however a valid path
// spells it: native or forward separators, "." and ".." segments, and letter case where the file system ignores case
// (Windows, macOS). No disk access, so a renamed, moved or deleted file still has the key it had.

#include <QDir>
#include <QFileInfo>
#include <QString>

inline QString fpmClipKey( const QString &path )
{
    if( path.isEmpty() ) return QString();
    QString key = QDir::cleanPath( QFileInfo( QDir::fromNativeSeparators( path ) ).absoluteFilePath() );
#if defined( Q_OS_WIN ) || defined( Q_OS_MACOS )
    key = key.toCaseFolded();
#endif
    return key;
}

#endif // FPMCLIPKEY_H
