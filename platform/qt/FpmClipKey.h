#ifndef FPMCLIPKEY_H
#define FPMCLIPKEY_H

// PR1140-FPM-DIALOG-CANCEL-CLEANUP-1 r3 (adversary b376621e A1): one key per clip file for the focus pixel map decision
// bookkeeping (the request's clip, the undecided clips, the batch dispatch hold, the export gates), however a valid path
// spells it: native or forward separators, "." and ".." segments, and letter case where the file system ignores case.
// r5 (adversary 941c03a0 A2/A3): a file that exists is keyed by what the file system resolves its path to, so a Windows
// short (8.3) alias, a link and any letter case the volume ignores reach the same key, and two files a case-sensitive
// volume keeps apart keep two keys. Windows asks the open file for its final path (long names, on-disk case) and folds
// case, as Windows names are case-insensitive; elsewhere realpath gives the resolved path (macOS returns the on-disk
// case on a case-insensitive volume) and no case is folded. A path that does not resolve (the file was deleted or
// moved) falls back to its cleaned absolute spelling, folded on Windows only; callers that key a file about to be
// renamed take its key before the rename.

#include <QDir>
#include <QFileInfo>
#include <QString>
#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#ifdef Q_OS_WIN
// The final path of an existing file ("\\?\" and "\\?\UNC\" prefixes dropped, forward separators), or empty
inline QString fpmClipFinalPathWin( const QString &absolutePath )
{
    const std::wstring native = QDir::toNativeSeparators( absolutePath ).toStdWString();
    HANDLE file = CreateFileW( native.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                               OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr );
    if( file == INVALID_HANDLE_VALUE ) return QString();
    std::wstring buffer( MAX_PATH + 1, L'\0' );
    DWORD length = GetFinalPathNameByHandleW( file, &buffer[0], static_cast<DWORD>( buffer.size() ), FILE_NAME_NORMALIZED | VOLUME_NAME_DOS );
    if( length >= buffer.size() )
    {
        buffer.assign( length + 1, L'\0' );
        length = GetFinalPathNameByHandleW( file, &buffer[0], static_cast<DWORD>( buffer.size() ), FILE_NAME_NORMALIZED | VOLUME_NAME_DOS );
    }
    CloseHandle( file );
    if( length == 0 || length >= buffer.size() ) return QString();
    QString path = QString::fromWCharArray( buffer.data(), static_cast<int>( length ) );
    if( path.startsWith( QStringLiteral( "\\\\?\\UNC\\" ) ) ) path = QStringLiteral( "\\\\" ) + path.mid( 8 );
    else if( path.startsWith( QStringLiteral( "\\\\?\\" ) ) ) path = path.mid( 4 );
    return QDir::fromNativeSeparators( path );
}
#endif

inline QString fpmClipKey( const QString &path )
{
    if( path.isEmpty() ) return QString();
    const QString absolute = QDir::cleanPath( QFileInfo( QDir::fromNativeSeparators( path ) ).absoluteFilePath() );
#ifdef Q_OS_WIN
    const QString resolved = fpmClipFinalPathWin( absolute );
    return ( resolved.isEmpty() ? absolute : resolved ).toCaseFolded();
#else
    const QString resolved = QFileInfo( absolute ).canonicalFilePath();
    return resolved.isEmpty() ? absolute : resolved;
#endif
}

#endif // FPMCLIPKEY_H
