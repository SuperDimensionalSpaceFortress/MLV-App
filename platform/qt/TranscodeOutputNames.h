#ifndef TRANSCODEOUTPUTNAMES_H
#define TRANSCODEOUTPUTNAMES_H

#include <QChar>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QSet>
#include <QString>
#include <QStringList>

#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <cerrno>
#include <dirent.h>
#endif

// The names in a folder, on Windows with the short names, from one listing. Without "listed" the names say nothing: the folder
// is gone or cannot be read.
struct TranscodeFolderListing
{
    bool listed = false;
    QStringList names;
};

// QDir shows a folder that it cannot list as an empty one, so the system is asked directly.
inline TranscodeFolderListing listTranscodeFolder( const QString &folder )
{
    TranscodeFolderListing listing;
    const auto add = [&listing]( const QString &name )
    {
        if( name != "." && name != ".." ) listing.names.append( name );
    };
#ifdef Q_OS_WIN
    const QString pattern = QDir::toNativeSeparators( folder + "/*" );
    WIN32_FIND_DATAW entry;
    const HANDLE search = FindFirstFileW( reinterpret_cast<const wchar_t *>( pattern.utf16() ), &entry );
    if( search == INVALID_HANDLE_VALUE )
    {
        // An empty drive has not even the entry "."; a folder that is gone gives another error.
        listing.listed = GetLastError() == ERROR_FILE_NOT_FOUND;
        return listing;
    }
    do
    {
        add( QString::fromWCharArray( entry.cFileName ) );
        // A file with a short name can be opened by it too, and that name can be any.
        if( entry.cAlternateFileName[0] ) add( QString::fromWCharArray( entry.cAlternateFileName ) );
    }
    while( FindNextFileW( search, &entry ) );
    listing.listed = GetLastError() == ERROR_NO_MORE_FILES;
    FindClose( search );
#else
    DIR *search = opendir( QFile::encodeName( folder ).constData() );
    if( !search ) return listing;
    errno = 0;
    while( const dirent *entry = readdir( search ) )
    {
        add( QFile::decodeName( entry->d_name ) );
        errno = 0;
    }
    listing.listed = errno == 0;
    closedir( search );
#endif
    return listing;
}

// ASYNC-TRANSCODE-OUTPUT-IDENTITY-1: the output paths of one transcode batch, one per wanted name and in the same order; none
// when the folder could not be listed.
// The promise: a task never writes over the output of another task of the batch, nor over a file that the listing shows.
// A wanted name is a file name without a folder. It gets -2, -3 and so on when the listing or an earlier clip of the batch has
// it, when a part or map file in the folder has its stem, or when it has the form of a Windows short name. Names are compared
// without letter case on every system. A new name is never one that another clip of the batch wants.
// Limits: a file that another program makes after the listing is not seen. A name or path that is too long for the system
// makes its task fail. Two names that differ only by an invisible format character can be one file on some volumes (old
// Mac volumes, ext4 folders that ignore letter case). The Windows converter reads its arguments in the ANSI code page, so a
// letter outside it can turn one name into another.
inline QStringList transcodeOutputPaths( const QString &folder, const TranscodeFolderListing &listing, const QStringList &wantedNames )
{
    if( !listing.listed ) return QStringList();

    const auto keyOf = []( const QString &name )
    {
        return name.normalized( QString::NormalizationForm_C ).toCaseFolded();
    };
    const auto stemOf = []( const QString &name )
    {
        const int dot = name.lastIndexOf( QChar( '.' ) );
        return dot < 0 ? name : name.left( dot );
    };
    const auto isDigit = []( const QChar letter ) { return letter >= QChar( '0' ) && letter <= QChar( '9' ); };
    // What the import takes as its own beside a clip: further parts (M00, M01 and so on) and the map file.
    const auto isSideFile = [&]( const QString &key )
    {
        const QString extension = key.mid( stemOf( key ).size() );
        return extension == ".mapp"
               || ( extension.size() == 4 && extension.startsWith( ".m" ) && isDigit( extension.at( 2 ) ) && isDigit( extension.at( 3 ) ) );
    };
    // Such as ABCDEF~1: Windows can give this name to another file of the folder, also to an output of this batch.
    const auto isShortNameForm = [&]( const QString &name )
    {
        const QString stem = stemOf( name );
        int end = stem.size();
        while( end > 0 && isDigit( stem.at( end - 1 ) ) ) end--;
        return stem.size() <= 8 && name.size() - stem.size() <= 4 && end < stem.size() && end > 0 && stem.at( end - 1 ) == QChar( '~' );
    };

    QSet<QString> inFolder;
    QSet<QString> stemsInFolder;
    QSet<QString> stemsOfSideFiles;
    for( const QString &entry : listing.names )
    {
        const QString key = keyOf( entry );
        inFolder.insert( key );
        stemsInFolder.insert( stemOf( key ) );
        if( isSideFile( key ) ) stemsOfSideFiles.insert( stemOf( key ) );
    }

    QSet<QString> wantedKeys;
    for( const QString &wanted : wantedNames ) wantedKeys.insert( keyOf( wanted ) );

    QSet<QString> usedInBatch;
    QStringList paths;
    for( const QString &wanted : wantedNames )
    {
        QString name = wanted;
        QString key = keyOf( name );
        if( inFolder.contains( key ) || usedInBatch.contains( key ) || stemsOfSideFiles.contains( stemOf( key ) )
            || isShortNameForm( wanted ) )
        {
            const QString stem = stemOf( wanted );
            const QString suffix = wanted.mid( stem.size() );
            int number = 2;
            do
            {
                name = stem + "-" + QString::number( number++ ) + suffix;
                key = keyOf( name );
            }
            // The last check is for a file that the listing does not show.
            while( stemsInFolder.contains( stemOf( key ) ) || usedInBatch.contains( key ) || wantedKeys.contains( key )
                   || QFileInfo::exists( folder + "/" + name ) );
        }
        usedInBatch.insert( key );
        paths.append( folder + "/" + name );
    }
    return paths;
}

#endif // TRANSCODEOUTPUTNAMES_H
