#ifndef TRANSCODEOUTPUTNAMES_H
#define TRANSCODEOUTPUTNAMES_H

#include <QChar>
#include <QDir>
#include <QSet>
#include <QString>
#include <QStringList>

// ASYNC-TRANSCODE-OUTPUT-IDENTITY-1: the output paths of one transcode batch, one per wanted name and in the same order.
// No path is in the folder already and no two are the same, so a task never writes over a clip or over the output of
// another task. Names are compared without letter case on every system. A name that is taken gets -2, -3 and so on; a new
// name is never one that another clip of the batch wants, so a clip whose name is free keeps it.
inline QStringList transcodeOutputPaths( const QString &folder, const QStringList &wantedNames )
{
    const auto keyOf = []( const QString &name )
    {
        return name.normalized( QString::NormalizationForm_C ).toCaseFolded();
    };

    // System: a broken link is listed too, and a task would write through it.
    QSet<QString> inFolder;
    const QStringList entries = QDir( folder ).entryList( QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot );
    for( const QString &entry : entries ) inFolder.insert( keyOf( entry ) );

    QSet<QString> wantedKeys;
    for( const QString &wanted : wantedNames ) wantedKeys.insert( keyOf( wanted ) );

    QSet<QString> usedInBatch;
    QStringList paths;
    for( const QString &wanted : wantedNames )
    {
        QString name = wanted;
        QString key = keyOf( name );
        if( inFolder.contains( key ) || usedInBatch.contains( key ) )
        {
            const int dot = wanted.lastIndexOf( QChar( '.' ) );
            const QString stem = dot < 0 ? wanted : wanted.left( dot );
            const QString suffix = dot < 0 ? QString() : wanted.mid( dot );
            int number = 2;
            do
            {
                name = stem + "-" + QString::number( number++ ) + suffix;
                key = keyOf( name );
            }
            while( inFolder.contains( key ) || usedInBatch.contains( key ) || wantedKeys.contains( key ) );
        }
        usedInBatch.insert( key );
        paths.append( folder + "/" + name );
    }
    return paths;
}

#endif // TRANSCODEOUTPUTNAMES_H
