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

    /* RAWC-ASPECT-ANOMALY-WARNING-1: err() for a line that the run can do without (the crop shape warning, no other caller).
     * Rule: line is one whole line with its line feed and holds no half of a surrogate pair, so it needs no encoder state from
     * an earlier call. A failed write loses the line, whole or in part, and is not reported; bytes that the log file took but
     * could not store yet go out before its next line, as they do for err(). An exception (no memory) can leave this function;
     * the caller catches it. */
    static void optionalWarning(const QString &line);

    /* Flush and close the log file. */
    static void shutdown();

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
