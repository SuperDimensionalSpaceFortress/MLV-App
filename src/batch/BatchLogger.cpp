#include "BatchLogger.h"

#include <QFile>
#include <QDir>
#include <QFileInfo>
#include <QTextStream>

/* File-scope statics — no heap allocation needed.
 * s_logFile is opened/closed by init()/shutdown(). */
static QFile       s_logFile;
static QTextStream s_logStream;
static bool        s_logOpen = false;
static void      (*s_progressSink)(const QString &line) = nullptr;
static QString     s_pendingSinkLine; /* r8 (adversary 1b65e7a6 A4): init's warning, for a sink set after it */

void BatchLogger::init(const QString &logPath)
{
    if( logPath.isEmpty() ) return;

    /* Create parent directory if needed */
    QString dir = QFileInfo(logPath).absolutePath();
    QDir().mkpath(dir);

    s_logFile.setFileName(logPath);
    if( !s_logFile.open( QIODevice::WriteOnly | QIODevice::Truncate | QIODevice::Text ) )
    {
        const QString warning = QStringLiteral("[BATCH] WARNING: Cannot open log file: %1\n").arg(logPath);
        QTextStream e(stderr);
        e << warning;
        e.flush();
        /* r8 (adversary 1b65e7a6 A4): a typed warning is a progress event too; the sink is usually set after init,
         * so the warning waits for it (setProgressSink) */
        if( s_progressSink ) s_progressSink(warning.section( QLatin1Char('\n'), 0, 0 ));
        else s_pendingSinkLine = warning.section( QLatin1Char('\n'), 0, 0 );
        return;
    }
    s_logStream.setDevice(&s_logFile);
    s_logOpen = true;
}

void BatchLogger::setProgressSink(void (*sink)(const QString &line))
{
    s_progressSink = sink;
    if( sink && !s_pendingSinkLine.isEmpty() ) sink(s_pendingSinkLine);
    s_pendingSinkLine.clear();
}

void BatchLogger::out(const QString &line)
{
    if( s_progressSink )
    {
        /* --progress-json: stdout is the JSON event stream; the human line moves to stderr. */
        QTextStream e(stderr);
        e << line;
        e.flush();
        s_progressSink(line);
    }
    else
    {
        QTextStream o(stdout);
        o << line;
        o.flush();
    }

    if( s_logOpen )
    {
        s_logStream << line;
        s_logStream.flush();
    }
}

void BatchLogger::err(const QString &line)
{
    QTextStream e(stderr);
    e << line;
    e.flush();

    /* --progress-json: typed problems are events too (the help text and other stderr prose are not). r8 (adversary
     * 1b65e7a6 A4): so is a rendered clip's cancellation record, which is written to stderr. */
    if( s_progressSink
     && ( line.startsWith( QStringLiteral("[BATCH] ERROR") ) || line.startsWith( QStringLiteral("[BATCH] WARNING") )
       || line.startsWith( QStringLiteral("[BATCH] RENDER_CANCELLED ") ) ) )
    {
        s_progressSink(line.section( QLatin1Char('\n'), 0, 0 ));
    }

    if( s_logOpen )
    {
        s_logStream << line;
        s_logStream.flush();
    }
}

void BatchLogger::shutdown()
{
    s_pendingSinkLine.clear();
    if( s_logOpen )
    {
        s_logStream.flush();
        s_logStream.setDevice(nullptr);
        s_logFile.close();
        s_logOpen = false;
    }
}
