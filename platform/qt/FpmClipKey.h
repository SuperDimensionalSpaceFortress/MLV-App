#ifndef FPMCLIPKEY_H
#define FPMCLIPKEY_H

// PR1140-FPM-DIALOG-CANCEL-CLEANUP-1 r3 (adversary b376621e A1): one key per clip file for the focus pixel map decision
// bookkeeping (the request's clip, the undecided clips, the batch dispatch hold, the export gates), however a valid path
// spells it.
// r5 (adversary 941c03a0 A2/A3, 9c383c74 A4/A5): a file that exists is keyed by its file identity, the volume and file
// index on Windows and the device and inode elsewhere, so every name the file system resolves to one file (a Windows
// short 8.3 alias, letter case the volume ignores, a symlink, a hard link, a symlinked folder followed by "..") shares
// one key, and two files a case-sensitive volume keeps apart keep two. The path is resolved as the clip opener resolves
// it: Windows collapses "." and ".." in the name before it opens the file, POSIX resolves each segment on disk, so a
// POSIX path is not cleaned first. A path that does not resolve (the file is gone) falls back to its cleaned absolute
// spelling, case folded on Windows only; the "file-id:" prefix keeps the two kinds apart. A rename keeps the identity.
// r7 (adversary c918ce8b A7): the key names the file the clip opener opens. The opener passes the path's Latin-1 bytes to
// the narrow C runtime (initMlvObjectWithClip( fileName.toLatin1().data() )), which decodes them with the ANSI code page
// on Windows and hands them to the kernel as they are elsewhere; a name outside ASCII can name another file than its wide
// spelling (or none), so the path is resolved from those bytes.

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QString>
#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <io.h>        // r8: _get_osfhandle
#else
#include <sys/stat.h>
#endif
#include <cstdio>      // r8: the open clip's FILE

// r7 fix iteration 1 (adversary a4af68d1 A1): the bytes the clip opener passes to the C runtime, as openMlv encodes them
// (MainWindow.cpp: toUtf8 under Q_OS_UNIX, toLatin1 elsewhere)
inline QByteArray fpmClipOpenerBytes( const QString &path )
{
#ifdef Q_OS_UNIX
    return path.toUtf8();
#else
    return path.toLatin1();
#endif
}

// r7: the name the narrow opener resolves for a path (Windows: its Latin-1 bytes decoded with the ANSI code page, as
// fopen does; elsewhere the opener's bytes themselves are resolved, see fpmClipFileId)
inline QString fpmClipOpenedName( const QString &path )
{
#ifdef Q_OS_WIN
    return QString::fromLocal8Bit( fpmClipOpenerBytes( path ) );
#else
    return path;
#endif
}

// r8: one spelling of a file identity, whether it is read through a path or through the handle the opener holds
#ifdef Q_OS_WIN
inline QString fpmClipFileIdOfHandle( HANDLE file )
{
    BY_HANDLE_FILE_INFORMATION info;
    if( !GetFileInformationByHandle( file, &info ) ) return QString();
    return QStringLiteral( "file-id:%1:%2%3" ).arg( info.dwVolumeSerialNumber, 8, 16, QLatin1Char( '0' ) )
        .arg( info.nFileIndexHigh, 8, 16, QLatin1Char( '0' ) ).arg( info.nFileIndexLow, 8, 16, QLatin1Char( '0' ) );
}
#else
inline QString fpmClipFileIdOfStat( const struct stat &st )
{
    return QStringLiteral( "file-id:%1:%2" ).arg( static_cast<qulonglong>( st.st_dev ) ).arg( static_cast<qulonglong>( st.st_ino ) );
}
#endif

// The identity of the existing file the clip opener opens for a path ("file-id:<volume or device>:<file index or
// inode>"), or empty
inline QString fpmClipFileId( const QString &path )
{
#ifdef Q_OS_WIN
    const std::wstring native = QDir::toNativeSeparators( QFileInfo( fpmClipOpenedName( path ) ).absoluteFilePath() ).toStdWString();
    HANDLE file = CreateFileW( native.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                               OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr );
    if( file == INVALID_HANDLE_VALUE ) return QString();
    const QString id = fpmClipFileIdOfHandle( file );
    CloseHandle( file );
    return id;
#else
    // r7: the opener's bytes, a relative path resolved against the working directory by the kernel as fopen resolves it
    struct stat st;
    if( ::stat( fpmClipOpenerBytes( path ).constData(), &st ) != 0 ) return QString();
    return fpmClipFileIdOfStat( st );
#endif
}

// r8 (adversary a4af68d1 A5): the identity of the file a clip opener holds open, read from its handle, so a path that
// names another file after the open (a symlink retargeted, a file replaced) cannot change it; empty without a file
inline QString fpmClipFileIdOfOpenFile( FILE *opened )
{
    if( !opened ) return QString();
#ifdef Q_OS_WIN
    const intptr_t handle = _get_osfhandle( _fileno( opened ) );
    if( handle == -1 ) return QString();
    return fpmClipFileIdOfHandle( reinterpret_cast<HANDLE>( handle ) );
#else
    struct stat st;
    if( ::fstat( fileno( opened ), &st ) != 0 ) return QString();
    return fpmClipFileIdOfStat( st );
#endif
}

inline QString fpmClipKey( const QString &path )
{
    if( path.isEmpty() ) return QString();
    const QString spelled = QDir::fromNativeSeparators( path );
    const QString id = fpmClipFileId( spelled );
    if( !id.isEmpty() ) return id;
    QString key = QDir::cleanPath( QFileInfo( fpmClipOpenedName( spelled ) ).absoluteFilePath() );   // r7: as the opener names it
#ifdef Q_OS_WIN
    key = key.toCaseFolded();
#endif
    return key;
}

// r8 (adversary a4af68d1 A5): the loaded clip's key, taken when the clip opens: the identity of the file the opener
// holds open (an MLV's first chunk, an MCRAW file), else the path's key (a DNG folder holds no file open)
inline QString fpmOpenedClipKey( FILE *opened, const QString &path )
{
    const QString id = fpmClipFileIdOfOpenFile( opened );
    return id.isEmpty() ? fpmClipKey( path ) : id;
}

#endif // FPMCLIPKEY_H
