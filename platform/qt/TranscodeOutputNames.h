#ifndef TRANSCODEOUTPUTNAMES_H
#define TRANSCODEOUTPUTNAMES_H

#include <QChar>
#include <QDir>
#include <QFileInfo>
#include <QSet>
#include <QString>
#include <QStringList>

#ifdef Q_OS_WIN
#include <cerrno>
#include <io.h>
#endif

// Whether the files in the folder can be listed. Windows may refuse the list of a folder that QDir calls readable, and QDir
// then shows it as empty.
inline bool transcodeFolderCanBeListed( const QString &folder )
{
    if( !QDir( folder ).isReadable() ) return false;
#ifdef Q_OS_WIN
    const QString pattern = QDir::toNativeSeparators( folder + "/*" );
    _wfinddata_t entry;
    errno = 0;
    const intptr_t search = _wfindfirst( reinterpret_cast<const wchar_t *>( pattern.utf16() ), &entry );
    if( search == -1 ) return errno == ENOENT; // nothing is in there
    _findclose( search );
#endif
    return true;
}

// ASYNC-TRANSCODE-OUTPUT-IDENTITY-1: the output paths of one transcode batch, one per wanted name and in the same order.
// A wanted name is a file name without a folder. It is kept when the listing of the folder does not show it and no earlier
// clip of the batch has it; otherwise it gets -2, -3 and so on. Names are compared without letter case and without format
// characters on every system. A new name is never one that another clip of the batch wants, so a clip whose name is free
// keeps it.
// This is settled once, before the first task. It does not see a file that another program makes later, or a wanted name
// that is the Windows short name of a file. Ask transcodeFolderCanBeListed first.
inline QStringList transcodeOutputPaths( const QString &folder, const QStringList &wantedNames )
{
    const auto keyOf = []( const QString &name )
    {
        // HFS+ does not look at format characters, such as U+200C.
        QString seen;
        for( const QChar letter : name )
        {
            if( letter.category() != QChar::Other_Format ) seen.append( letter );
        }
        return seen.normalized( QString::NormalizationForm_C ).toCaseFolded();
    };
    const auto stemOf = []( const QString &name )
    {
        const int dot = name.lastIndexOf( QChar( '.' ) );
        return dot < 0 ? name : name.left( dot );
    };

    // System: a broken link is listed too, and a task would write through it.
    QSet<QString> inFolder;
    QSet<QString> stemsInFolder;
    const QStringList entries = QDir( folder ).entryList( QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot );
    for( const QString &entry : entries )
    {
        inFolder.insert( keyOf( entry ) );
        stemsInFolder.insert( stemOf( keyOf( entry ) ) );
    }

    QSet<QString> wantedKeys;
    for( const QString &wanted : wantedNames ) wantedKeys.insert( keyOf( wanted ) );

    // The longest new name. Some systems count bytes and some count UTF-16 units; 255 bytes fit both.
    const int byteLimit = 255;

    QSet<QString> usedInBatch;
    QStringList paths;
    for( const QString &wanted : wantedNames )
    {
        QString name = wanted;
        QString key = keyOf( name );
        if( inFolder.contains( key ) || usedInBatch.contains( key ) )
        {
            const QString suffix = wanted.mid( stemOf( wanted ).size() );
            int number = 2;
            do
            {
                QString stem = stemOf( wanted );
                const QString tail = "-" + QString::number( number++ ) + suffix;
                name = stem + tail;
                while( !stem.isEmpty() && name.toUtf8().size() > byteLimit )
                {
                    stem.chop( stem.size() > 1 && stem.at( stem.size() - 1 ).isLowSurrogate() ? 2 : 1 );
                    name = stem + tail;
                }
                key = keyOf( name );
            }
            // By stem: the import takes further parts and a map file with the clip's stem as its own. The last check is for
            // a file that the listing does not show.
            while( stemsInFolder.contains( stemOf( key ) ) || usedInBatch.contains( key ) || wantedKeys.contains( key )
                   || QFileInfo::exists( folder + "/" + name ) );
        }
        usedInBatch.insert( key );
        paths.append( folder + "/" + name );
    }
    return paths;
}

#endif // TRANSCODEOUTPUTNAMES_H
