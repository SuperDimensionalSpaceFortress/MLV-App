/*!
 * \file ClipLoadOpen.h
 * \brief GUI-CLIP-LOAD-IO-OFF-THREAD-1: the one clip-open dispatch (CinemaDNG folder / MCRAW / MLV) that openMlv and
 * openMlvForPreview used to inline. It runs on the clip-load worker (ClipLoadWorker.h), which owns the returned object
 * alone until it publishes it. Like initMlvObjectWith*, it returns an object (free it, also on an error), except when the
 * worker's start gate (ClipLoadStartGate.h, r12 A3) refuses after the folder query: then nullptr, and no loader ran.
 */

#ifndef CLIPLOADOPEN_H
#define CLIPLOADOPEN_H

#include <QByteArray>
#include <QFileInfo>
#include <QString>

#include "../../src/mlv_include.h"
#include "ClipLoadStartGate.h"

inline mlvObject_t *openClipForGui( const QString &fileName, int mlvOpenMode, int *mlvErr, char *mlvErrMsg )
{
#ifdef Q_OS_UNIX
    QByteArray path = fileName.toUtf8();
#else
    QByteArray path = fileName.toLatin1();
#endif
    // r12 (adversary 351d96d2 A3): the folder query is a filesystem call that can return after the GUI abandoned the open
    // (a share). The native loader, which writes the MAPP index, is entered only while the worker's start gate still allows
    // it, asked after that query. Refused: nothing opened, nothing written, no object (the worker gives the job up).
    const bool isDngFolder = QFileInfo( fileName ).isDir();
    if( !clipload::clipOpenMayStart() )
    {
        if( mlvErr ) *mlvErr = MLV_ERR_OPEN;
        return nullptr;
    }
    if( isDngFolder )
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
