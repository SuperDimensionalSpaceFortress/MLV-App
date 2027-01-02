#include "BatchLogger.h"

#include <QFile>
#include <QDir>
#include <QFileInfo>
#include <QTextStream>
#include <QJsonArray>
#include <QJsonDocument>

/* File-scope statics — no heap allocation needed.
 * s_logFile is opened/closed by init()/shutdown(). */
static QFile       s_logFile;
static QTextStream s_logStream;
static bool        s_logOpen = false;
static void      (*s_progressSink)(const QString &line) = nullptr;
static void      (*s_recordSink)(const QString &record) = nullptr; /* r9 (adversary 646e6838 A2): err()'s records, whole */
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
        /* r8 (adversary 1b65e7a6 A4): a typed warning is a progress event too; a sink set after init gets it then
         * (setProgressSink). r9 (adversary 646e6838 A2): the record goes whole, never cut at a line break in the path */
        if( s_recordSink ) s_recordSink(warning);
        else s_pendingSinkLine = warning;
        return;
    }
    s_logStream.setDevice(&s_logFile);
    s_logOpen = true;
}

void BatchLogger::setProgressSink(void (*sink)(const QString &line), void (*recordSink)(const QString &record))
{
    s_progressSink = sink;
    s_recordSink = recordSink;
    if( recordSink && !s_pendingSinkLine.isEmpty() ) recordSink(s_pendingSinkLine);
    s_pendingSinkLine.clear();
}

// A POSIX path can contain a newline followed by any event
// marker. Frame the complete record at its source for opt-in
// evidence stdout only. Keep log files and progress sinks intact.
static QString framedForStdout(const QString &line)
{
    const int lf = line.indexOf( QLatin1Char('\n') );
    if( lf < 0 || lf >= line.size() - 1 || qgetenv("MLVAPP_PROFILE_LOOK_ASSIST_RECEIPT") != "1" ) return line;
    const QJsonArray record{ line.endsWith( QLatin1Char('\n') ) ? line.chopped( 1 ) : line };
    return QStringLiteral("[BATCH] LOOK_ASSIST multiline ")
           + QString::fromUtf8( QJsonDocument( record ).toJson( QJsonDocument::Compact ) ) + QLatin1Char('\n');
}

void BatchLogger::outToEach(const QString &line, const QString &instead)
{
    const auto give = [&line, &instead]( auto write )
    {
        try { write( line ); return; }
        catch( ... ) {}
        try { write( instead ); }
        catch( ... ) {}
    };
    /* Encoded before the first byte goes out, so a write that throws has written nothing. A QTextStream that throws in flush()
     * keeps its text and writes it from its destructor. */
    give( []( const QString &text )
    {
        const QByteArray bytes = ( s_progressSink ? text : framedForStdout( text ) ).toUtf8();
        FILE *const to = s_progressSink ? stderr : stdout;
        fwrite( bytes.constData(), 1, static_cast<size_t>( bytes.size() ), to );
        fflush( to );
    } );
    if( s_progressSink ) give( s_progressSink );
    if( s_logOpen ) give( []( const QString &text )
    {
        s_logFile.write( text.toUtf8() ); /* s_logStream is flushed after each line, so nothing waits in it */
        s_logFile.flush();
    } );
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
        o << framedForStdout( line );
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
     * 1b65e7a6 A4): so is a rendered clip's cancellation record, which is written to stderr.
     * r9 (adversary 646e6838 A2, card BATCHLOG-CONTROL-CHAR-1): one err() call is ONE record, and it reaches the record
     * sink whole. A line break inside it (a POSIX clip name or path) is the record's own text: it is never cut there, so
     * the record keeps its fields, and never split there, so text after it can never become an event of its own. */
    if( s_recordSink
     && ( line.startsWith( QStringLiteral("[BATCH] ERROR") ) || line.startsWith( QStringLiteral("[BATCH] WARNING") )
       || line.startsWith( QStringLiteral("[BATCH] RENDER_CANCELLED ") ) ) )
    {
        s_recordSink(line);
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
