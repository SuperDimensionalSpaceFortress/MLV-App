#ifndef TRANSCODEOUTPUTNAMES_H
#define TRANSCODEOUTPUTNAMES_H

#include <QChar>
#include <QDir>
#include <QFileInfo>
#include <QSet>
#include <QString>
#include <QStringList>

// Whether the files in the folder can be listed.
inline bool transcodeFolderCanBeListed( const QString &folder )
{
    return QDir( folder ).isReadable();
}

// ASYNC-TRANSCODE-OUTPUT-IDENTITY-1: the output paths of one transcode batch, one per wanted name and in the same order.
// A wanted name is a file name without a folder. It is kept when the listing of the folder does not show it and no earlier
// clip of the batch has it; otherwise it gets -2, -3 and so on. Names are compared without letter case on every system. A
// new name is never one that another clip of the batch wants, so a clip whose name is free keeps it.
// This is settled once, before the first task. It does not see a file that another program makes later, a wanted name that
// is the Windows short name of a file, or the files of a folder that Windows does not let us list.
inline QStringList transcodeOutputPaths( const QString &folder, const QStringList &wantedNames )
{
    const auto keyOf = []( const QString &name )
    {
        return name.normalized( QString::NormalizationForm_C ).toCaseFolded();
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

    // The longest file name: 255 bytes or, where a longer wanted name is legal, 255 UTF-16 units.
    const int nameLimit = 255;

    QSet<QString> usedInBatch;
    QStringList paths;
    for( const QString &wanted : wantedNames )
    {
        QString name = wanted;
        QString key = keyOf( name );
        if( inFolder.contains( key ) || usedInBatch.contains( key ) )
        {
            const QString suffix = wanted.mid( stemOf( wanted ).size() );
            const int byteLimit = qMax( nameLimit, int( wanted.toUtf8().size() ) );
            int number = 2;
            do
            {
                QString stem = stemOf( wanted );
                const QString tail = "-" + QString::number( number++ ) + suffix;
                name = stem + tail;
                while( !stem.isEmpty() && ( name.size() > nameLimit || name.toUtf8().size() > byteLimit ) )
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
