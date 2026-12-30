#ifndef BATCHPROGRESSJSON_H
#define BATCHPROGRESSJSON_H

/* BATCH-CLI-JOB-FILE-PROGRESS-JSON-1: `--progress-json`.
 *
 * Under the flag, stdout carries ONLY newline-delimited JSON events and the human `[BATCH] ...` text moves
 * to stderr (and the --log file, unchanged). The events are TRANSLATED from the runner's own text lines in
 * one place (BatchLogger), so the export loops stay as they are and the JSON can never say something the
 * text did not. Every event has "event", "seq" (from 1) and "ms" (since the run started):
 *
 *   start        {input, output, ...}                     the run's settings
 *   file         {clip, frames}                           a clip was opened
 *   resume       {clip, state, ...}                       --resume decision for a clip
 *   fingerprint  {kind: "raw"|"grade", ...}               settings that reached the pipeline
 *   frame        {clip, frame, total}                     one frame done (frame is the count done so far)
 *   done         {clip, exported, skipped, elapsed}       a clip succeeded
 *   fail         {clip, error, exported, skipped, elapsed} a clip failed
 *   complete     {files, succeeded, failed, total_elapsed} the run ended (the exit code follows)
 *   error / warning {message}                            a typed problem
 *   render       {stage, clip, ...}                       rendered-video start / verified / cancelled
 *   log          {text}                                   any other line
 *   framing-ambiguous {text}                              r3 (sol r1 B1): text that is one record holding a known
 *                                                         string with a line break AND, byte for byte, several genuine
 *                                                         records; text carries it whole (translateText)
 *
 * r3 (adversary r2b A1): a clip-bearing event whose clip had to be cut from free text without the runner's current
 * clip (FAIL error=, RENDER_START codec=, RENDER_AUDIO_DROPPED reason=, where that key occurs more than once) also
 * carries "clipAmbiguous": true. So does a stopped render (RENDER_CANCELLED, RENDER_DUAL_ISO_ABORTED) whose output path
 * holds the record's fixed fields again; its clip is empty where the text cannot tell it. A free-text field in the MIDDLE of a record (RENDER_VERIFIED's container_probe path;
 * START's input and output when no start paths are known) is read by the record's grammar, so " key=" text inside it is
 * never a field; a START whose path repeats " output=" carries "pathsAmbiguous": true (adversary 07b6b322 A1, A2).
 *
 * Numeric fields are numbers; everything else is a string. A number the runner follows with a parenthetical
 * ("cutIn=5 (was 1)") is the number, with the parenthetical's text beside it as <key>Note. Widget-free and
 * testable.
 */

#include <QByteArray>
#include <QJsonObject>
#include <QList>
#include <QString>
#include <QStringList>

class BatchProgressJson
{
public:
    /* INAPP-BATCH-SPLIT-A-ENGINE-1 r1 (adversary 8f704e5d A4): true when JSON mode is on, i.e. stdout has been
     * set aside for the event stream and file descriptor 1 now points at stderr. false when that could not be
     * done (no descriptor or stream left); JSON mode then stays off and the caller must refuse --progress-json
     * rather than run with events and human text on one stdout. setEnabled(false) always succeeds. */
    static bool setEnabled( bool enabled );
    static bool enabled();

    /* The JSON object for ONE text line (without the trailing newline). Never fails: an unknown line is
     * a "log" event. seq and ms are NOT set here (emitLine adds them). */
    static QJsonObject translate( const QString &line );

    /* INAPP-BATCH-SPLIT-A-ENGINE-1 r1 (adversary 11c87cea A3), r2 (adversary a423ff7f A1): the events for every
     * non-blank line of `text`, without seq and ms. A line break inside any known runner string (the current clip
     * name, setCurrentClip, the three START paths, setStartPaths, and r6 every string given to setKnownStrings) does
     * not split a line, wherever the line
     * carries the string, so none of them can ever start an event of its own.
     * r3 (sol r1 B1): such a string can also match genuine runner text across the newline between two records. Where
     * the text could be either (every other reading's pieces start with "[BATCH] " and fit the runner's record
     * grammar), the line is one framing-ambiguous event carrying the text whole: no record is swallowed or forged. */
    static QList<QJsonObject> translateText( const QString &text );

    /* Translate every line of `text` (translateText) and write each event to the set-aside stdout as one
     * compact JSON line. Writes nothing unless setEnabled(true) succeeded and JSON mode is still on. */
    static void emitText( const QString &text );

    /* INAPP-BATCH-SPLIT-B-RUNNER-1 r9 (adversary 646e6838 A2, card BATCHLOG-CONTROL-CHAR-1): the events for ONE runner
     * record (BatchLogger::err hands each record whole). The record is never split: a line break inside it is its own
     * text (a POSIX clip name or path), so nothing after it starts an event. Only the record's own trailing line ending
     * goes. A record whose tag has a grammar (RENDER_CANCELLED, ...) that it does not fit yields no event at all, never
     * one with a wrong clip or missing counts. seq and ms are not set. */
    static QList<QJsonObject> translateRecord( const QString &record );

    /* translateRecord, written like emitText. */
    static void emitRecord( const QString &record );

    /* sol A8: the clip the runner is exporting now. A "<TAG> <clip> k=v" line whose text starts with this
     * name takes it whole as the clip, so a name holding " event=done" or " frames=1/2" is never read as
     * keys. Keys parsed from a line also never replace the event's own fields (event, clip, state, stage,
     * kind). Empty (the default): r3 (adversary r2b A1) a record with a fixed tail (FILE, DONE, FRAME,
     * RENDER_PROGRESS, RENDER_CANCELLED, RENDER_DUAL_ISO_ABORTED, RENDER_VERIFIED, RESUME) takes everything before that
     * tail as the clip, whole; a record whose clip is followed by free text cuts at its first field and marks a guess
     * clipAmbiguous; any other line falls back to "the text before the first key". */
    static void setCurrentClip( const QString &clipName );

    /* sol r4b A9: the input, output and ffmpeg paths of the START line the runner prints next. A START line
     * that carries exactly these takes them whole, as strings, so "input=" inside an output path or a path
     * that looks like a number never changes a field. Empty values fall back to parsing. */
    static void setStartPaths( const QString &input, const QString &output, const QString &ffmpeg );

    /* INAPP-BATCH-SPLIT-A-ENGINE-1 r6 (adversary r5 b77ee82b A1, fable r1 H1): every OTHER runner string the runner
     * prints into a record and may hold a line break (the GRADE transfer text, RENDER_VERIFIED's container_probe path, a
     * RECEIPT path, the dark-frame file name). translateText treats each exactly as it treats the clip and the START
     * paths: a line break inside an occurrence never splits a line, and the framing check refuses a line that could also
     * be genuine records. The call replaces the earlier set; empty strings are ignored. */
    static void setKnownStrings( const QStringList &strings );

    /* Reset the sequence counter and clock, the current clip, the START paths and the known strings (tests). */
    static void resetForTests();

private:
    BatchProgressJson() = delete;
};

#endif // BATCHPROGRESSJSON_H
