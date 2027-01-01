#include "BatchLogger.h"

#include <QFile>
#include <QDir>
#include <QFileInfo>
#include <QTextStream>
#include <QJsonArray>
#include <QJsonDocument>

#include <cstdio>
#ifdef Q_OS_WIN
#include <io.h>
#else
#include <unistd.h>
#endif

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

/* The bytes are made first and no text stream gets the line. A stream that finds no memory for a line keeps it and tries again in its
 * destructor or with the next line, where the caller cannot catch it (adversary b38d7bf4 A1, A2). Here a line for which there is no
 * memory is lost. A write may take a part; each loop ends when one takes nothing. The record sink gets what err() gives it.
 * The log stream writes first what it still holds; where it has failed, err() writes nothing more, and neither does this. The bytes go
 * to the handle of the log file, not into the buffer of s_logFile: bytes that wait there make the flush of the next ordinary line
 * fail with them, and then the stream drops every later line (adversary ca946e85 A1). s_logFile is then told the new position: in a
 * log that was opened again its next write goes back to the position it knows. */
void BatchLogger::optionalWarning(const QString &line)
{
    const QByteArray bytes = line.toUtf8();
    QByteArray logBytes = bytes;
#ifdef Q_OS_WIN
    logBytes.replace( "\n", "\r\n" ); /* the log is a text file */
#endif
    const size_t size = static_cast<size_t>( bytes.size() );
    size_t written = 0;
    while( written < size )
    {
        const size_t now = std::fwrite( bytes.constData() + written, 1, size - written, stderr );
        if( now == 0 ) break;
        written += now;
    }
    std::fflush( stderr );

    if( s_recordSink
     && ( line.startsWith( QStringLiteral("[BATCH] ERROR") ) || line.startsWith( QStringLiteral("[BATCH] WARNING") )
       || line.startsWith( QStringLiteral("[BATCH] RENDER_CANCELLED ") ) ) )
    {
        s_recordSink(line);
    }

    if( s_logOpen )
    {
        s_logStream.flush();
        const int file = s_logStream.status() == QTextStream::Ok && s_logFile.flush() ? s_logFile.handle() : -1;
        qsizetype stored = 0;
        while( file >= 0 && stored < logBytes.size() )
        {
#ifdef Q_OS_WIN
            const qsizetype now = _write( file, logBytes.constData() + stored, static_cast<unsigned>( logBytes.size() - stored ) );
#else
            const qsizetype now = ::write( file, logBytes.constData() + stored, static_cast<size_t>( logBytes.size() - stored ) );
#endif
            if( now <= 0 ) break;
            stored += now;
        }
        if( !s_logFile.isSequential() ) s_logFile.seek( s_logFile.pos() + stored );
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
