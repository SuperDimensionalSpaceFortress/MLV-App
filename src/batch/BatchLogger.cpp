#include "BatchLogger.h"
#include "BatchProgressJson.h"

#include <QFile>
#include <QDir>
#include <QFileInfo>
#include <QTextStream>

/* File-scope statics — no heap allocation needed.
 * s_logFile is opened/closed by init()/shutdown(). */
static QFile       s_logFile;
static QTextStream s_logStream;
static bool        s_logOpen = false;

void BatchLogger::init(const QString &logPath)
{
    if( logPath.isEmpty() ) return;

    /* Create parent directory if needed */
    QString dir = QFileInfo(logPath).absolutePath();
    QDir().mkpath(dir);

    s_logFile.setFileName(logPath);
    if( !s_logFile.open( QIODevice::WriteOnly | QIODevice::Truncate | QIODevice::Text ) )
    {
        QTextStream e(stderr);
        e << QStringLiteral("[BATCH] WARNING: Cannot open log file: %1\n").arg(logPath);
        e.flush();
        return;
    }
    s_logStream.setDevice(&s_logFile);
    s_logOpen = true;
}

void BatchLogger::out(const QString &line)
{
    if( BatchProgressJson::enabled() )
    {
        /* --progress-json: stdout is the JSON event stream; the human line moves to stderr. */
        QTextStream e(stderr);
        e << line;
        e.flush();
        BatchProgressJson::emitText(line);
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

    /* --progress-json: typed problems are events too (the help text and other stderr prose are not). */
    if( BatchProgressJson::enabled()
     && ( line.startsWith( QStringLiteral("[BATCH] ERROR") ) || line.startsWith( QStringLiteral("[BATCH] WARNING") ) ) )
    {
        BatchProgressJson::emitText(line.section( QLatin1Char('\n'), 0, 0 ));
    }

    if( s_logOpen )
    {
        s_logStream << line;
        s_logStream.flush();
    }
}

void BatchLogger::shutdown()
{
    if( s_logOpen )
    {
        s_logStream.flush();
        s_logStream.setDevice(nullptr);
        s_logFile.close();
        s_logOpen = false;
    }
}
