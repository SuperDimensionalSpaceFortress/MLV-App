#ifndef TRANSCODEOUTPUTNAMES_H
#define TRANSCODEOUTPUTNAMES_H

#include <QString>
#include <QStringList>

// ASYNC-TRANSCODE-OUTPUT-IDENTITY-1: the output paths of one transcode batch, one per wanted name and in the same order.
inline QStringList transcodeOutputPaths( const QString &folder, const QStringList &wantedNames )
{
    QStringList paths;
    for( const QString &wanted : wantedNames )
    {
        paths.append( folder + "/" + wanted );
    }
    return paths;
}

#endif // TRANSCODEOUTPUTNAMES_H
