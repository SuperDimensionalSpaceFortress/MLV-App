#ifndef BATCHLOGGER_H
#define BATCHLOGGER_H

#include <QString>

/* Tiny static helper that mirrors batch output to a log file.
 * stdout lines go through out(), stderr lines go through err().
 * When no --log was given, these just write to the console. */
class BatchLogger
{
public:
    /* Open the log file.  Call once from runBatch() after parsing args.
     * If logPath is empty, logging goes to console only.
     * If the file can't be opened, prints a warning to stderr and continues. */
    static void init(const QString &logPath);

    /* Write a line to stdout (and mirror to log file if open). */
    static void out(const QString &line);

    /* Write a line to stderr (and mirror to log file if open). */
    static void err(const QString &line);

    /* Flush and close the log file. With a guarded console (guardConsole) it first gives the console readers their bounded
     * time and leaves the record of a stream that failed in the log. */
    static void shutdown();

    /* BATCH-LOGGER-STDERR-READER-GONE-1: call first in a batch process. A console reader that closed its pipe or does not
     * read it can then neither end nor stop the run (BatchConsoleGuard.h; every writer of descriptors 1 and 2 is covered,
     * the engine's printf too, and nothing at a call site is needed). A stream that failed leaves ONE record per run,
     * "[BATCH] WARNING STREAM_DISABLED stream=stderr reason=broken_pipe undelivered_bytes=122", never an event: in the
     * --log file, or, when that is absent, closed, failed or not a regular file, through fileOnlyRecord, which must not
     * write to the console and returns false when it kept nothing. With neither, the record goes to the other console
     * stream if a write to that one cannot wait (it is guarded and did not fail, or it is a file; never a terminal) and it is not
     * the event stream; else the record is dropped.
     * The end of the process is covered too (std::atexit); call finishConsole() before _exit(). */
    static void guardConsole(bool (*fileOnlyRecord)(const QString &record));
    static void finishConsole();

    /* INAPP-BATCH-SPLIT-B-RUNNER-1: --progress-json. With a sink set, out() writes the human line to stderr
     * (stdout carries the events) and hands the line to the sink.
     * r9 (adversary 646e6838 A2, card BATCHLOG-CONTROL-CHAR-1): err() hands a "[BATCH] ERROR", "[BATCH] WARNING" or
     * "[BATCH] RENDER_CANCELLED" text to recordSink WHOLE, as one record (init's log-open warning too, once a recordSink
     * is set): a line break inside it is never a cut and never a record boundary. nullptr (the default) is the plain
     * behaviour. main.cpp sets BatchProgressJson::emitText and BatchProgressJson::emitRecord; BatchLogger itself never
     * links the translator. */
    static void setProgressSink(void (*sink)(const QString &line), void (*recordSink)(const QString &record));

private:
    BatchLogger() = delete; /* Pure static — no instances */
};

#endif // BATCHLOGGER_H
