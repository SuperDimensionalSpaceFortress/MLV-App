#include "BatchLogger.h"
#include "BatchConsoleGuard.h"

#include <QFile>
#include <QDir>
#include <QFileInfo>
#include <QTextStream>
#include <QJsonArray>
#include <QJsonDocument>

#include <cstdlib>
#include <exception>

/* File-scope statics — no heap allocation needed.
 * s_logFile is opened/closed by init()/shutdown(). */
static QFile       s_logFile;
static QTextStream s_logStream;
static bool        s_logOpen = false;
static void      (*s_progressSink)(const QString &line) = nullptr;
static void      (*s_recordSink)(const QString &record) = nullptr; /* r9 (adversary 646e6838 A2): err()'s records, whole */
static QString     s_pendingSinkLine; /* r8 (adversary 1b65e7a6 A4): init's warning, for a sink set after it */

/* BATCH-LOGGER-STDERR-READER-GONE-1 */
static bool      (*s_fileOnlyRecord)(const QString &record) = nullptr;
static bool        s_logKeeps = false;       /* a regular file: not the null device, and not the failed stream under another name */
static bool        s_logFailed = false;      /* a write to the open log failed: reported once, at shutdown */
static qint64      s_logUndelivered = 0;     /* bytes of the records it did not take */

/* One record to the log file, flushed and checked by itself. */
static bool writeLog(const QString &record)
{
    if( !s_logOpen ) return false;
    if( !s_logFailed )
    {
        s_logStream << record;
        s_logStream.flush();
        s_logFailed = s_logStream.status() != QTextStream::Ok;
    }
    if( s_logFailed ) s_logUndelivered += record.toUtf8().size();
    return !s_logFailed;
}

/* The progress sink first, then the log, then the console stream: a console that fails can no longer keep a record from
 * the log. A sink that throws still leaves what it always left: the console line, no log record, and the exception. */
template<typename Sink, typename Console>
static void writeToEach(const QString &record, Sink sink, Console console)
{
    std::exception_ptr sinkFailure;
    try { sink(); }
    catch( ... ) { sinkFailure = std::current_exception(); }
    if( !sinkFailure ) writeLog(record);
    console();
    if( sinkFailure ) std::rethrow_exception(sinkFailure);
}

/* The record of a failed stream: file only. True when a console stream had to take it. That one must not be able to wait, for it
 * would stop the run that the guard has just saved; with no such stream the record is dropped. */
static bool recordFailedStream(const QString &record, batch_console_guard::Stream failed, bool lastResort)
{
    if( s_logKeeps && writeLog(record) ) return false;
    if( s_fileOnlyRecord && s_fileOnlyRecord(record) ) return false;
    const bool toStdout = failed == batch_console_guard::Stream::Stderr;
    if( !lastResort || ( toStdout && s_progressSink ) /* stdout is the event stream */
     || !batch_console_guard::neverWaits(toStdout ? batch_console_guard::Stream::Stdout : batch_console_guard::Stream::Stderr) ) return false;
    QTextStream other(toStdout ? stdout : stderr);
    other << record;
    other.flush();
    return true;
}

static void recordFailedStreams()
{
    for( const bool lastResort : { true, false } )
    {
        bool again = false;
        for( const batch_console_guard::Trace &trace : batch_console_guard::takeTraces() )
            again = recordFailedStream(QString::fromLatin1(trace.line.c_str()), trace.stream, lastResort) || again;
        if( !again ) return;
        batch_console_guard::settle( true ); /* that record went to a console stream, and nothing else keeps it */
    }
}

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
    s_logKeeps = batch_console_guard::isRegularFile(s_logFile.handle());
}

void BatchLogger::setProgressSink(void (*sink)(const QString &line), void (*recordSink)(const QString &record))
{
    s_progressSink = sink;
    s_recordSink = recordSink;
    if( recordSink && !s_pendingSinkLine.isEmpty() ) recordSink(s_pendingSinkLine);
    s_pendingSinkLine.clear();
}

void BatchLogger::out(const QString &line)
{
    writeToEach( line, [&line] { if( s_progressSink ) s_progressSink(line); }, [&line]
    {
        if( s_progressSink )
        {
            /* --progress-json: stdout is the JSON event stream; the human line moves to stderr. */
            QTextStream e(stderr);
            e << line;
            e.flush();
            return;
        }
        QTextStream o(stdout);
        // A POSIX path can contain a newline followed by any event
        // marker. Frame the complete record at its source for opt-in
        // evidence stdout only. Keep log files and progress sinks intact.
        const int lf = line.indexOf( QLatin1Char('\n') );
        if( lf >= 0 && lf < line.size() - 1 && qgetenv("MLVAPP_PROFILE_LOOK_ASSIST_RECEIPT") == "1" )
        {
            const QJsonArray record{ line.endsWith( QLatin1Char('\n') ) ? line.chopped( 1 ) : line };
            o << QStringLiteral("[BATCH] LOOK_ASSIST multiline ")
              << QString::fromUtf8( QJsonDocument( record ).toJson( QJsonDocument::Compact ) ) << '\n';
        }
        else o << line;
        o.flush();
    } );
}

void BatchLogger::err(const QString &line)
{
    /* --progress-json: typed problems are events too (the help text and other stderr prose are not). r8 (adversary
     * 1b65e7a6 A4): so is a rendered clip's cancellation record, which is written to stderr.
     * r9 (adversary 646e6838 A2, card BATCHLOG-CONTROL-CHAR-1): one err() call is ONE record, and it reaches the record
     * sink whole. A line break inside it (a POSIX clip name or path) is the record's own text: it is never cut there, so
     * the record keeps its fields, and never split there, so text after it can never become an event of its own. */
    const auto sink = [&line]
    {
        if( s_recordSink
         && ( line.startsWith( QStringLiteral("[BATCH] ERROR") ) || line.startsWith( QStringLiteral("[BATCH] WARNING") )
           || line.startsWith( QStringLiteral("[BATCH] RENDER_CANCELLED ") ) ) )
        {
            s_recordSink(line);
        }
    };
    writeToEach( line, sink, [&line]
    {
        QTextStream e(stderr);
        e << line;
        e.flush();
    } );
}

void BatchLogger::guardConsole(bool (*fileOnlyRecord)(const QString &record))
{
    s_fileOnlyRecord = fileOnlyRecord;
    batch_console_guard::install();
    static const bool atExit = std::atexit( &BatchLogger::finishConsole ) == 0; /* the parser ends the process itself */
    Q_UNUSED( atExit );
}

void BatchLogger::finishConsole()
{
    batch_console_guard::settle();
    recordFailedStreams();
    batch_console_guard::finish();
    recordFailedStreams();
}

void BatchLogger::shutdown()
{
    batch_console_guard::settle();
    recordFailedStreams();
    s_pendingSinkLine.clear();
    if( s_logOpen )
    {
        s_logStream.flush();
        s_logStream.setDevice(nullptr);
        s_logFile.close();
        s_logOpen = false;
        s_logKeeps = false;
        if( s_logFailed && s_fileOnlyRecord )
            s_fileOnlyRecord( QStringLiteral("[BATCH] WARNING STREAM_DISABLED stream=log reason=write_error undelivered_bytes=%1\n")
                                  .arg( s_logUndelivered ) );
    }
    s_logFailed = false;
    s_logUndelivered = 0;
}
