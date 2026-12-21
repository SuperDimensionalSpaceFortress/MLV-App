#ifndef SOURCEPREOPENGUARD_H
#define SOURCEPREOPENGUARD_H

/* GPU-PREVIEW-PRESENTATION-RUNTIME-1 r2 continuation (adversary b9f92abc A18): the clip held against writers from BEFORE
 * the loader opens it.
 *
 * MainWindow::recordClipOpenSourceStamp takes the open stamp and the SourceWriteGuard (VisualCaptureSourceGuard.h) only after
 * the loader has opened the clip and read its headers and index. A writer that changed a byte in between, and closed, is
 * invisible to both: their stamps are taken after the change. This guard is taken from the clip's PATH before the open: it
 * opens the .MLV and each chunk the loader will open (the loader's own naming: the last two characters of the name replaced
 * by 00, 01, ... until one is missing, src/mlv/video_mlv.c) with share mode FILE_SHARE_READ only. While it holds them no
 * writer can open them, and taking it fails when a writer already has one open (the same refusal the SourceWriteGuard's
 * share-read reopen relies on; VisualCaptureSourceGuard.h r11 lists what was measured). covers() then requires every file
 * the loader actually opened to be one of the files held here (same volume and file index), so the open guard is taken over
 * bytes no writer could reach since before the open.
 *
 * Windows only, like the writer-excluding guard: elsewhere held() is false (fail closed). */

#include <QString>
#include <QVector>

#include <cstdio>

#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <io.h>
#include <QDir>
#include <QFileInfo>
#endif

namespace visual_capture_source_difference
{

class PreOpenWriteGuard
{
public:
    explicit PreOpenWriteGuard( const QString &mlvPath )
    {
#ifdef Q_OS_WIN
        const QString path = QDir::toNativeSeparators( QFileInfo( mlvPath ).absoluteFilePath() );
        if( path.size() < 3 || !hold( path ) ) return;
        // the loader's chunk names: the last two characters replaced by 00, 01, ... until one does not exist
        for( int seq = 0; seq < 100; ++seq )
        {
            const QString chunk = path.left( path.size() - 2 ) + QStringLiteral( "%1" ).arg( seq, 2, 10, QLatin1Char( '0' ) );
            if( !QFileInfo::exists( chunk ) ) break;
            if( !hold( chunk ) ) return;   // a chunk a writer holds (or that cannot be opened) is not held
        }
        m_held = true;
#else
        Q_UNUSED( mlvPath );
#endif
    }

    ~PreOpenWriteGuard()
    {
#ifdef Q_OS_WIN
        for( HANDLE h : m_handles ) CloseHandle( h );
#endif
    }

    PreOpenWriteGuard( const PreOpenWriteGuard & ) = delete;
    PreOpenWriteGuard &operator=( const PreOpenWriteGuard & ) = delete;

    bool held() const { return m_held; }

    // every file the loader opened is one this guard has held since before the open
    bool covers( FILE * const *files, int count ) const
    {
        if( !m_held || !files || count <= 0 ) return false;
#ifdef Q_OS_WIN
        for( int i = 0; i < count; ++i )
        {
            if( !files[i] ) return false;
            const intptr_t os = _get_osfhandle( _fileno( files[i] ) );
            quint64 id[3];
            if( os == -1 || !identity( reinterpret_cast<HANDLE>( os ), id ) ) return false;
            bool found = false;
            for( int k = 0; k + 2 < m_ids.size() && !found; k += 3 )
                found = m_ids[k] == id[0] && m_ids[k + 1] == id[1] && m_ids[k + 2] == id[2];
            if( !found ) return false;
        }
        return true;
#else
        return false;
#endif
    }

private:
#ifdef Q_OS_WIN
    static bool identity( HANDLE h, quint64 *out )
    {
        BY_HANDLE_FILE_INFORMATION info;
        if( !GetFileInformationByHandle( h, &info ) ) return false;
        out[0] = info.dwVolumeSerialNumber;
        out[1] = info.nFileIndexHigh;
        out[2] = info.nFileIndexLow;
        return true;
    }

    bool hold( const QString &nativePath )
    {
        const HANDLE h = CreateFileW( reinterpret_cast<const wchar_t *>( nativePath.utf16() ), GENERIC_READ, FILE_SHARE_READ,
                                      nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr );
        if( h == INVALID_HANDLE_VALUE || h == nullptr ) return false;
        m_handles.append( h );
        quint64 id[3];
        if( !identity( h, id ) ) return false;
        m_ids << id[0] << id[1] << id[2];
        return true;
    }

    QVector<HANDLE> m_handles;
    QVector<quint64> m_ids;
#endif
    bool m_held = false;
};

} // namespace visual_capture_source_difference

#endif // SOURCEPREOPENGUARD_H
