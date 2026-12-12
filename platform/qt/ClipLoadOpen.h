/*!
 * \file ClipLoadOpen.h
 * \brief GUI-CLIP-LOAD-IO-OFF-THREAD-1: the one clip-open dispatch (CinemaDNG folder / MCRAW / MLV) that openMlv and
 * openMlvForPreview used to inline. It runs on the clip-load worker (ClipLoadWorker.h), which owns the returned object
 * alone until it publishes it. Like initMlvObjectWith*, it always returns an object (free it, also on an error).
 */

#ifndef CLIPLOADOPEN_H
#define CLIPLOADOPEN_H

#include <QByteArray>
#include <QFileInfo>
#include <QString>

#include "../../src/mlv_include.h"

inline mlvObject_t *openClipForGui( const QString &fileName, int mlvOpenMode, int *mlvErr, char *mlvErrMsg )
{
#ifdef Q_OS_UNIX
    QByteArray path = fileName.toUtf8();
#else
    QByteArray path = fileName.toLatin1();
#endif
    if( QFileInfo( fileName ).isDir() )
    {
        /* CinemaDNG folder source: a directory of per-frame .dng files. */
        return initMlvObjectWithDngFolder( path.data(), mlvOpenMode, mlvErr, mlvErrMsg );
    }
    if( fileName.endsWith( QStringLiteral( ".mcraw" ), Qt::CaseInsensitive ) )
    {
        return initMlvObjectWithMcrawClip( path.data(), mlvOpenMode, mlvErr, mlvErrMsg );
    }
    return initMlvObjectWithClip( path.data(), mlvOpenMode, mlvErr, mlvErrMsg );
}

#endif // CLIPLOADOPEN_H
