#include "BatchProgressJson.h"

#include <QElapsedTimer>
#include <QHash>
#include <QJsonDocument>
#include <QPair>
#include <QRegularExpression>
#include <QStringList>
#include <QStringView>
#include <QTextStream>
#include <QVector>

#include <cstdio>
#ifdef _WIN32
#include <io.h>
#define BPJ_DUP _dup
#define BPJ_DUP2 _dup2
#define BPJ_CLOSE _close
#define BPJ_FILENO _fileno
#define BPJ_FDOPEN _fdopen
#else
#include <unistd.h>
#define BPJ_DUP dup
#define BPJ_DUP2 dup2
#define BPJ_CLOSE close
#define BPJ_FILENO fileno
#define BPJ_FDOPEN fdopen
#endif

static bool s_enabled = false;
static qint64 s_seq = 0;
static QString s_currentClip;
static QString s_startInput;
static QString s_startOutput;
static QString s_startFfmpeg;
static QStringList s_knownStrings; /* r6 (adversary r5 b77ee82b A1): setKnownStrings */
static FILE *s_jsonOut = nullptr;
static QElapsedTimer &progressClock()
{
    static QElapsedTimer timer;
    if( !timer.isValid() ) timer.start();
    return timer;
}

bool BatchProgressJson::setEnabled( bool enabled )
{
    progressClock();
    if( !enabled )
    {
        s_enabled = false;
        return true;
    }
    if( !s_jsonOut )
    {
        /* Keep the real stdout for the JSON stream only, and point file descriptor 1 at stderr, so a printf
         * anywhere in the engine (the camera-matrix dumps, decoder diagnostics) can never land in the middle
         * of the event stream a reader parses line by line.
         * INAPP-BATCH-SPLIT-A-ENGINE-1 r1 (adversary 8f704e5d A4): JSON mode is on only once all three steps
         * worked. If the dup, the fdopen or the dup2 fails, nothing is left half done and JSON mode stays off,
         * so an event can never share stdout with human text; the caller sees false and refuses the run. */
        fflush( stdout );
        const int jsonFd = BPJ_DUP( BPJ_FILENO( stdout ) );
        if( jsonFd < 0 ) { s_enabled = false; return false; }
        FILE *json = BPJ_FDOPEN( jsonFd, "w" );
        if( !json ) { BPJ_CLOSE( jsonFd ); s_enabled = false; return false; }
        if( BPJ_DUP2( BPJ_FILENO( stderr ), BPJ_FILENO( stdout ) ) < 0 ) { fclose( json ); s_enabled = false; return false; }
        s_jsonOut = json;
    }
    s_enabled = true;
    return true;
}

bool BatchProgressJson::enabled()
{
    return s_enabled;
}

void BatchProgressJson::setCurrentClip( const QString &clipName )
{
    s_currentClip = clipName;
}

void BatchProgressJson::setStartPaths( const QString &input, const QString &output, const QString &ffmpeg )
{
    s_startInput = input;
    s_startOutput = output;
    s_startFfmpeg = ffmpeg;
}

void BatchProgressJson::setKnownStrings( const QStringList &strings )
{
    s_knownStrings.clear();
    for( const QString &k : strings )
        if( !k.isEmpty() ) s_knownStrings << k;
}

/* INAPP-BATCH-SPLIT-A-ENGINE-1 r2 (adversary a423ff7f A1): every runner string the translator is told about.
 * r6 (adversary r5 b77ee82b A1): including every string given to setKnownStrings, so the coverage and the framing
 * check below apply to them exactly as to the clip and the START paths. */
static QStringList knownRunnerStrings()
{
    QStringList known;
    for( const QString *k : { &s_currentClip, &s_startInput, &s_startOutput, &s_startFfmpeg } )
        if( !k->isEmpty() ) known << *k;
    known << s_knownStrings;
    return known;
}

/* A line ends with a known runner string that itself ends in a line break character (a path "C:/f\r" last on its
 * line): that character is the string's own, not the line's ending. */
static bool endsWithKnownString( const QString &line )
{
    for( const QString &k : knownRunnerStrings() )
        if( ( k.endsWith( QLatin1Char('\n') ) || k.endsWith( QLatin1Char('\r') ) ) && line.endsWith( k ) ) return true;
    return false;
}

/* r2 (adversary a423ff7f A1): the line's own CR/LF ending goes, never the last character of a known path */
static QString withoutLineEnding( const QString &lineIn )
{
    QString line = lineIn;
    while( ( line.endsWith( QLatin1Char('\n') ) || line.endsWith( QLatin1Char('\r') ) ) && !endsWithKnownString( line ) )
        line.chop( 1 );
    return line;
}

/* INAPP-BATCH-SPLIT-A-ENGINE-1 r3 (sol r1 B1, adversary r2b A1): the runner's record grammar, the text after
 * "[BATCH] <TAG> " as BatchRunner.cpp and CdngSequenceExport.cpp print it. A tag with a fixed tail after the clip
 * (FILE, DONE, FRAME, RENDER_PROGRESS, RENDER_CANCELLED, RENDER_DUAL_ISO_ABORTED, RENDER_VERIFIED, RESUME) names its
 * clip as group 1, so the clip is everything before that tail, whole, even with no current clip set. The framing check
 * (translateText) uses the same grammar to ask whether a piece of text could be a genuine record. A tag not listed is
 * free text. */
static const QRegularExpression *recordGrammar( const QString &tag )
{
    static const QRegularExpression::PatternOptions dot = QRegularExpression::DotMatchesEverythingOption;
    static const QRegularExpression stoppedRender( QStringLiteral("^(.*) frames=(\\d+/\\d+) partial_removed=(.*)$"), dot );
    static const QHash<QString, QRegularExpression> grammar = {
        { QStringLiteral("FILE"), QRegularExpression( QStringLiteral("^(.+) frames=(\\S+)$"), dot ) },
        { QStringLiteral("DONE"), QRegularExpression( QStringLiteral("^(.+) exported=(\\S+) skipped=(\\S+) elapsed=(\\S+)$"), dot ) },
        { QStringLiteral("GPU_EXPORT"), QRegularExpression( QStringLiteral("^(.+) gpuFrames=(\\S+) frames=(\\S+)$"), dot ) },
        { QStringLiteral("FRAME"), QRegularExpression( QStringLiteral("^(.+) (\\S+/\\S+)$"), dot ) },
        { QStringLiteral("RENDER_PROGRESS"), QRegularExpression( QStringLiteral("^(.+) frames=(\\S+) elapsed=(\\S+)$"), dot ) },
        /* r5 (fable r4 B1): partial_removed is the partial file's path, <output dir>/<clip>.mlvapp-partial.<ext>
         * (BatchRunner.cpp:614, BatchRenderedVideoPlan.cpp:3173-3188), last on the line: it runs to the end, spaces and
         * all; the counts are the runner's two integers. r10 (adversary 7a8cdc46 A1): the clip may be empty (a job clip
         * whose source base name is empty), and that record is genuine too */
        { QStringLiteral("RENDER_CANCELLED"), stoppedRender },
        { QStringLiteral("RENDER_DUAL_ISO_ABORTED"), stoppedRender },
        /* r3 (adversary 07b6b322 A1): container_probe is the probe executable's path (BatchRunner.cpp:810), spaces and all */
        { QStringLiteral("RENDER_VERIFIED"), QRegularExpression( QStringLiteral(
              "^(.+) decoded_frames=\\S+ decoded_duration=\\S+ decoded_frame_bytes=\\S+ dimensions=\\S+ bytes=\\S+ "
              "container_probe=.* probe_source=\\S+ codec=\\S+ container=\\S+ sar=\\S+ dar=\\S+$"), dot ) },
        { QStringLiteral("RESUME"), QRegularExpression( QStringLiteral(
              "^(.+) (already_complete|advancing|no_advance|suffix_not_found|no_existing_frames|no_output_folder)((?: .*)?)$"), dot ) },
        { QStringLiteral("FAIL"), QRegularExpression( QStringLiteral("^(.+?) error=(.*) exported=(\\S+) skipped=(\\S+) elapsed=(\\S+)$"), dot ) },
        { QStringLiteral("COMPLETE"), QRegularExpression( QStringLiteral("^files=\\S+ succeeded=\\S+ failed=\\S+ total_elapsed=\\S+$"), dot ) },
        { QStringLiteral("START"), QRegularExpression( QStringLiteral("^input=.* output=.*$"), dot ) },
        { QStringLiteral("RENDER_START"), QRegularExpression( QStringLiteral("^.+ codec=.* out=.*$"), dot ) },
        { QStringLiteral("RENDER_AUDIO_DROPPED"), QRegularExpression( QStringLiteral("^.+ reason=.*$"), dot ) } };
    const auto it = grammar.constFind( tag );
    return it == grammar.constEnd() ? nullptr : &it.value();
}

/* r3 (sol r1 B1): could this text be ONE genuine runner record? A line without the runner prefix is a log line (any
 * text); a runner line must fit its tag's grammar. */
static bool plausibleRecord( const QString &text )
{
    static const QString prefix = QStringLiteral("[BATCH] ");
    const QString line = withoutLineEnding( text );
    if( !line.startsWith( prefix ) ) return true;
    const QString body = line.mid( prefix.size() );
    const int sp = body.indexOf( QLatin1Char(' ') );
    const QRegularExpression *g = recordGrammar( sp < 0 ? body : body.left( sp ) );
    return !g || g->match( sp < 0 ? QString() : body.mid( sp + 1 ) ).hasMatch();
}

void BatchProgressJson::resetForTests()
{
    s_seq = 0;
    s_currentClip.clear();
    s_startInput.clear();
    s_startOutput.clear();
    s_startFfmpeg.clear();
    s_knownStrings.clear();
    progressClock().restart();
}

/* "12" -> 12, "1.5" -> 1.5, anything else stays a string. */
static QJsonValue typedValue( const QString &raw )
{
    bool ok = false;
    const qlonglong i = raw.toLongLong( &ok );
    if( ok ) return QJsonValue( static_cast<double>( i ) );
    const double d = raw.toDouble( &ok );
    if( ok ) return QJsonValue( d );
    return QJsonValue( raw );
}

/* Where each " key=" starts: a value runs up to the next one, so a path or an output name with spaces in
 * it ("input=C:/My Clips/A") stays whole. */
static const QRegularExpression &keyPattern()
{
    static const QRegularExpression re( QStringLiteral("(?:^| )([A-Za-z_][A-Za-z0-9_-]*)=") );
    return re;
}

/* The text before the first key=value, trimmed, without the known-clip rule. */
static QString beforeFirstKeyIgnoringClip( const QString &rest, QString *afterOut )
{
    const QRegularExpressionMatch m = keyPattern().match( rest );
    if( !m.hasMatch() )
    {
        if( afterOut ) afterOut->clear();
        return rest.trimmed();
    }
    if( afterOut ) *afterOut = rest.mid( m.capturedStart( 0 ) ).trimmed();
    return rest.left( m.capturedStart( 0 ) ).trimmed();
}

/* sol r7b A3: the key=value text after the clip keeps its END as it is: the last field may be a path that
 * ends in a space, and the per-value trim in addKeyValues already drops the separators of the other fields. */
static QString leftTrimmed( const QString &s )
{
    int i = 0;
    while( i < s.size() && s.at( i ).isSpace() ) ++i;
    return s.mid( i );
}

/* The text before the first key=value ("<clip> k=v ..." -> "<clip>"), trimmed. */
static QString beforeFirstKey( const QString &rest, QString *afterOut )
{
    /* sol A8: the runner's own clip name first, so "A event=done" stays one clip name. */
    if( !s_currentClip.isEmpty()
     && ( rest == s_currentClip || rest.startsWith( s_currentClip + QLatin1Char(' ') ) ) )
    {
        if( afterOut ) *afterOut = leftTrimmed( rest.mid( s_currentClip.size() ) );
        return s_currentClip;
    }
    const QRegularExpressionMatch m = keyPattern().match( rest );
    if( !m.hasMatch() )
    {
        if( afterOut ) afterOut->clear();
        return rest.trimmed();
    }
    if( afterOut ) *afterOut = leftTrimmed( rest.mid( m.capturedStart( 0 ) ) );
    return rest.left( m.capturedStart( 0 ) ).trimmed();
}

/* key=value pairs; a value may contain spaces.
 * sol r7b A3: tailKey names the one free-text field the runner puts LAST on the line (a path, a transfer
 * expression, a reason). Its value runs to the end of the line as it is, so a " key=" inside it is never read
 * as another field; no key after it is parsed. */
static void addKeyValues( QJsonObject *o, const QString &rest, const QString &tailKey = QString() )
{
    QRegularExpressionMatchIterator it = keyPattern().globalMatch( rest );
    QList<QRegularExpressionMatch> matches;
    while( it.hasNext() ) matches.append( it.next() );
    for( int i = 0; i < matches.size(); ++i )
    {
        const QRegularExpressionMatch &m = matches.at( i );
        const QString key = m.captured( 1 );
        const bool tail = !tailKey.isEmpty() && key == tailKey;
        /* sol A8: a parsed key never replaces the event's own identity fields. */
        static const QStringList reserved = { QStringLiteral("event"), QStringLiteral("clip"), QStringLiteral("state"),
                                              QStringLiteral("stage"), QStringLiteral("kind"), QStringLiteral("seq"),
                                              QStringLiteral("ms"), QStringLiteral("clipAmbiguous"),
                                              QStringLiteral("pathsAmbiguous") };
        if( reserved.contains( key ) ) continue;
        const int valueStart = m.capturedEnd( 0 );
        if( tail )
        {
            o->insert( key, QJsonValue( rest.mid( valueStart ) ) );
            return;
        }
        const int valueEnd = i + 1 < matches.size() ? matches.at( i + 1 ).capturedStart( 0 ) : rest.size();
        const QString value = rest.mid( valueStart, valueEnd - valueStart ).trimmed();
        /* "frames=12/40" -> frame 12, total 40 */
        const int slash = value.indexOf( QLatin1Char('/') );
        if( key == QStringLiteral("frames") && slash > 0 )
        {
            o->insert( QStringLiteral("frame"), typedValue( value.left( slash ) ) );
            o->insert( QStringLiteral("total"), typedValue( value.mid( slash + 1 ) ) );
            continue;
        }
        /* sol r4b A9: a path or free text is a string even when it looks like a number ("--output 123").
         * sol r7b A3: a field is typed by its key, not by its shape: a transfer expression "1", a codec, a container
         * or probe name, an ffmpeg rate ("25", "24000/1001") and an aspect ratio stay strings. */
        static const QStringList textKeys = { QStringLiteral("input"), QStringLiteral("output"), QStringLiteral("out"),
                                              QStringLiteral("ffmpeg"), QStringLiteral("error"), QStringLiteral("reason"),
                                              QStringLiteral("message"), QStringLiteral("transfer"), QStringLiteral("codec"),
                                              QStringLiteral("container"), QStringLiteral("container_probe"),
                                              QStringLiteral("probe_source"), QStringLiteral("fps"), QStringLiteral("sar"),
                                              QStringLiteral("dar") };
        if( textKeys.contains( key ) )
        {
            o->insert( key, QJsonValue( value ) );
            continue;
        }
        /* INAPP-BATCH-SPLIT-A-ENGINE-1 r1 (adversary 8f704e5d A1): the runner follows some numbers with a
         * parenthetical ("cutIn=5 (was 1)"). The number stays the field's JSON number and the parenthetical's
         * text goes beside it as <key>Note, so a reader that expects a number never gets a string. */
        static const QRegularExpression withNote( QStringLiteral("^(\\S+)\\s+\\((.*)\\)$") );
        const QRegularExpressionMatch noted = withNote.match( value );
        if( noted.hasMatch() )
        {
            const QJsonValue number = typedValue( noted.captured( 1 ) );
            if( number.isDouble() )
            {
                o->insert( key, number );
                o->insert( key + QStringLiteral("Note"), noted.captured( 2 ) );
                continue;
            }
        }
        o->insert( key, typedValue( value ) );
    }
}

/* r3 (adversary r2b A1): the clip of a "<TAG> <clip> k=v ..." line. The runner's own clip first (sol A8); else, for a
 * tag whose record has a fixed tail, everything before that tail, whole; else the text before the first key. */
static QString clipOf( const QString &tag, const QString &rest, bool restStartsWithClip, QString *afterOut )
{
    static const QStringList fixedTail = { QStringLiteral("FILE"), QStringLiteral("DONE"), QStringLiteral("GPU_EXPORT"),
                                           QStringLiteral("RENDER_PROGRESS"), QStringLiteral("RENDER_CANCELLED"),
                                           QStringLiteral("RENDER_DUAL_ISO_ABORTED"), QStringLiteral("RENDER_VERIFIED") };
    if( !restStartsWithClip && fixedTail.contains( tag ) )
    {
        const QRegularExpressionMatch m = recordGrammar( tag )->match( rest );
        if( m.hasMatch() )
        {
            if( afterOut ) *afterOut = leftTrimmed( rest.mid( m.capturedEnd( 1 ) ) );
            return m.captured( 1 );
        }
    }
    return beforeFirstKey( rest, afterOut );
}

/* r3 (adversary 07b6b322 A2, sibling: the START fallback): with no start paths known, a START record is read by the
 * grammar BatchRunner prints it with (the CDNG run, or the rendered run that ends with ffmpeg=). Its input and output
 * are free text in the MIDDLE of the record, so the fixed fields after them pin their ends and " key=" text inside a
 * path is never a field. Where a path holds " output=", or the rendered record's fixed middle repeats inside a path,
 * the boundary is a guess the event names (pathsAmbiguous). false: neither grammar fits (the caller parses keys). */
static bool startByGrammar( QJsonObject *o, const QString &rest )
{
    static const QRegularExpression::PatternOptions dot = QRegularExpression::DotMatchesEverythingOption;
    static const QRegularExpression cdng( QStringLiteral("^input=(.*) output=(.*) (skip-errors=\\S+ resume=\\S+ max-frames=\\S+ "
        "cdng-codec=\\S+ export-format=\\S+ rendered-codec=\\S+ rendered-container=\\S+)$"), dot );
    static const QRegularExpression rendered( QStringLiteral("^input=(.*) output=(.*) (export-format=\\S+ rendered-codec=\\S+ "
        "rendered-container=\\S+) ffmpeg=(.*)$"), dot );
    static const QRegularExpression middle( QStringLiteral(" export-format=\\S+ rendered-codec=\\S+ rendered-container=\\S+ ffmpeg=") );
    /* r5 (adversary r5 004aec25 A1): the CDNG record's fixed fields, which a path (the rendered record's ffmpeg path
     * last of all) can hold too */
    static const QRegularExpression cdngFields( QStringLiteral(" skip-errors=\\S+ resume=\\S+ max-frames=\\S+ cdng-codec=\\S+ "
        "export-format=\\S+ rendered-codec=\\S+ rendered-container=\\S+") );
    const QRegularExpressionMatch cdngMatch = cdng.match( rest );
    const QRegularExpressionMatch renderedMatch = rendered.match( rest );
    const bool isCdng = cdngMatch.hasMatch();
    const QRegularExpressionMatch m = isCdng ? cdngMatch : renderedMatch;
    if( !m.hasMatch() ) return false;
    o->insert( QStringLiteral("input"), m.captured( 1 ) );
    o->insert( QStringLiteral("output"), m.captured( 2 ) );
    addKeyValues( o, m.captured( 3 ) );
    if( !isCdng ) o->insert( QStringLiteral("ffmpeg"), m.captured( 4 ) );
    const QString paths = rest.left( m.capturedEnd( 2 ) );
    const QString outputKey = QStringLiteral(" output=");
    int middles = 0;
    for( QRegularExpressionMatchIterator it = middle.globalMatch( rest ); it.hasNext(); it.next() ) ++middles;
    int cdngBlocks = 0;
    for( QRegularExpressionMatchIterator it = cdngFields.globalMatch( rest ); it.hasNext(); it.next() ) ++cdngBlocks;
    /* r5 (adversary r5 004aec25 A1): a record that fits BOTH grammars (a rendered START whose ffmpeg path ends with the
     * CDNG fixed fields, or a CDNG START whose output path holds the rendered middle) cannot be told apart either */
    if( paths.indexOf( outputKey ) != paths.lastIndexOf( outputKey ) || middles > 1 || cdngBlocks > 1
     || ( cdngMatch.hasMatch() && renderedMatch.hasMatch() ) )
        o->insert( QStringLiteral("pathsAmbiguous"), true );
    return true;
}

/* r10 (adversary 30130349 A2): set only while translateRecord translates one record, whose own terminator is already
 * gone. withoutLineEnding's known-string test cannot tell a record ending with a known string plus the logger's newline
 * from one ending with the known string alone, so the record is taken as it is. */
static bool s_recordAsIs = false;

QJsonObject BatchProgressJson::translate( const QString &lineIn )
{
    const QString line = s_recordAsIs ? lineIn : withoutLineEnding( lineIn );
    QJsonObject o;

    static const QString prefix = QStringLiteral("[BATCH] ");
    if( !line.startsWith( prefix ) )
    {
        o.insert( QStringLiteral("event"), QStringLiteral("log") );
        o.insert( QStringLiteral("text"), line );
        return o;
    }
    const QString body = line.mid( prefix.size() );
    const int sp = body.indexOf( QLatin1Char(' ') );
    const QString tag = sp < 0 ? body : body.left( sp );
    const QString rest = sp < 0 ? QString() : body.mid( sp + 1 );
    /* For "<TAG> <clip> k=v ..." lines: the clip name (which may contain spaces), then the key=values. */
    const bool restStartsWithClip = !s_currentClip.isEmpty()
        && ( rest == s_currentClip || rest.startsWith( s_currentClip + QLatin1Char(' ') ) );
    QString afterClip;
    QString clip = clipOf( tag, rest, restStartsWithClip, &afterClip );

    if( tag == QStringLiteral("START") )
    {
        o.insert( QStringLiteral("event"), QStringLiteral("start") );
        /* sol r4b A9: the runner's own paths first, so a "key=" inside one is never read as a field */
        const QString known = QStringLiteral("input=%1 output=%2").arg( s_startInput, s_startOutput );
        if( !s_startInput.isEmpty() && !s_startOutput.isEmpty()
         && ( rest == known || rest.startsWith( known + QLatin1Char(' ') ) ) )
        {
            QString tail = rest.mid( known.size() );
            const QString ffmpegKey = QStringLiteral(" ffmpeg=") + s_startFfmpeg;
            const bool knownFfmpeg = !s_startFfmpeg.isEmpty() && tail.endsWith( ffmpegKey );
            if( knownFfmpeg ) tail.chop( ffmpegKey.size() );
            addKeyValues( &o, tail.trimmed(), QStringLiteral("ffmpeg") );
            o.insert( QStringLiteral("input"), s_startInput );
            o.insert( QStringLiteral("output"), s_startOutput );
            if( knownFfmpeg ) o.insert( QStringLiteral("ffmpeg"), s_startFfmpeg );
        }
        else if( !startByGrammar( &o, rest ) )
        {
            addKeyValues( &o, rest, QStringLiteral("ffmpeg") ); /* the rendered START ends with ffmpeg= */
        }
    }
    else if( tag == QStringLiteral("FILE") )
    {
        o.insert( QStringLiteral("event"), QStringLiteral("file") );
        o.insert( QStringLiteral("clip"), clip );
        addKeyValues( &o, afterClip );
    }
    else if( tag == QStringLiteral("FRAME") )
    {
        /* "[BATCH] FRAME <clip> <done>/<total>": the count is the last token. */
        o.insert( QStringLiteral("event"), QStringLiteral("frame") );
        /* INAPP-BATCH-SPLIT-A-ENGINE-1 r1 (adversary 8f704e5d A2): the runner's own clip name first, whole (a
         * leading or trailing space included), as FILE, DONE and RESUME take it; the count follows it. */
        QString count;
        if( !s_currentClip.isEmpty() && rest.startsWith( s_currentClip + QLatin1Char(' ') ) )
        {
            count = rest.mid( s_currentClip.size() ).trimmed();
            o.insert( QStringLiteral("clip"), s_currentClip );
        }
        else if( const QRegularExpressionMatch m = recordGrammar( tag )->match( rest ); m.hasMatch() )
        {
            /* r3 (adversary r2b A1, sibling): no current clip: the clip is everything before the count, whole */
            count = m.captured( 2 );
            o.insert( QStringLiteral("clip"), m.captured( 1 ) );
        }
        else
        {
            const QString trimmed = rest.trimmed();
            const int sp3 = trimmed.lastIndexOf( QLatin1Char(' ') );
            count = sp3 < 0 ? trimmed : trimmed.mid( sp3 + 1 );
            o.insert( QStringLiteral("clip"), sp3 < 0 ? QString() : trimmed.left( sp3 ) );
        }
        const int slash = count.indexOf( QLatin1Char('/') );
        if( slash > 0 )
        {
            o.insert( QStringLiteral("frame"), typedValue( count.left( slash ) ) );
            o.insert( QStringLiteral("total"), typedValue( count.mid( slash + 1 ) ) );
        }
    }
    else if( tag == QStringLiteral("RENDER_PROGRESS") )
    {
        o.insert( QStringLiteral("event"), QStringLiteral("frame") );
        o.insert( QStringLiteral("clip"), clip );
        addKeyValues( &o, afterClip );
    }
    else if( tag == QStringLiteral("RESUME") )
    {
        /* "[BATCH] RESUME <clip> <state> k=v ...": the state is the last word before the first key. */
        o.insert( QStringLiteral("event"), QStringLiteral("resume") );
        if( clip == s_currentClip && !s_currentClip.isEmpty() )
        {
            /* known clip: the state is the first word after it */
            QString afterState;
            o.insert( QStringLiteral("state"), beforeFirstKeyIgnoringClip( afterClip, &afterState ) );
            o.insert( QStringLiteral("clip"), clip );
            addKeyValues( &o, afterState );
        }
        else if( const QRegularExpressionMatch m = recordGrammar( tag )->match( rest ); m.hasMatch() )
        {
            /* r3 (adversary r2b A1, sibling :327-345): no current clip: the state is the LAST runner state word, the
             * clip everything before it, whole (a clip may hold " advancing" or a " key=") */
            o.insert( QStringLiteral("state"), m.captured( 2 ) );
            o.insert( QStringLiteral("clip"), m.captured( 1 ) );
            addKeyValues( &o, leftTrimmed( m.captured( 3 ) ) );
        }
        else
        {
            const int sp3 = clip.lastIndexOf( QLatin1Char(' ') );
            o.insert( QStringLiteral("state"), sp3 < 0 ? clip : clip.mid( sp3 + 1 ) );
            o.insert( QStringLiteral("clip"), sp3 < 0 ? QString() : clip.left( sp3 ) );
            addKeyValues( &o, afterClip );
        }
    }
    else if( tag == QStringLiteral("FINGERPRINT") || tag == QStringLiteral("GRADE") )
    {
        o.insert( QStringLiteral("event"), QStringLiteral("fingerprint") );
        o.insert( QStringLiteral("kind"), tag == QStringLiteral("GRADE") ? QStringLiteral("grade") : QStringLiteral("raw") );
        /* sol r7b A3: GRADE ends with transfer=<expression> (ReceiptGradeApplier::gradeFingerprint) */
        addKeyValues( &o, rest, tag == QStringLiteral("GRADE") ? QStringLiteral("transfer") : QString() );
    }
    else if( tag == QStringLiteral("DONE") )
    {
        o.insert( QStringLiteral("event"), QStringLiteral("done") );
        o.insert( QStringLiteral("clip"), clip );
        addKeyValues( &o, afterClip );
    }
    else if( tag == QStringLiteral("FAIL") )
    {
        /* "[BATCH] FAIL <clip> error=<free text> exported=N skipped=N elapsed=S": the error text is free, so
         * the clip ends at " error=" and the counters are matched from the end. */
        o.insert( QStringLiteral("event"), QStringLiteral("fail") );
        const bool knownClip = !s_currentClip.isEmpty() && rest.startsWith( s_currentClip + QStringLiteral(" error=") );
        const int errorAt = knownClip ? s_currentClip.size() : rest.indexOf( QStringLiteral(" error=") );
        const QString failRest = errorAt < 0 ? afterClip : rest.mid( errorAt + 1 );
        /* adversary 8f704e5d A2: a known clip is taken whole, never trimmed.
         * r3 (adversary r2b A1, sibling :365-369): nor is a clip without context; the clip and the error are both
         * free text, so where " error=" occurs again the boundary is a guess and the event says so (clipAmbiguous) */
        o.insert( QStringLiteral("clip"), knownClip ? s_currentClip : ( errorAt < 0 ? clip : rest.left( errorAt ) ) );
        if( !knownClip && errorAt >= 0 && rest.indexOf( QStringLiteral(" error="), errorAt + 1 ) >= 0 )
            o.insert( QStringLiteral("clipAmbiguous"), true );
        /* r2 (adversary a423ff7f A1, sibling :348): the error text may carry a known path with a line break in it */
        static const QRegularExpression re( QStringLiteral("^error=(.*) exported=(\\S+) skipped=(\\S+) elapsed=(\\S+)$"),
                                            QRegularExpression::DotMatchesEverythingOption );
        const QRegularExpressionMatch m = re.match( failRest );
        if( m.hasMatch() )
        {
            o.insert( QStringLiteral("error"), m.captured( 1 ) );
            o.insert( QStringLiteral("exported"), typedValue( m.captured( 2 ) ) );
            o.insert( QStringLiteral("skipped"), typedValue( m.captured( 3 ) ) );
            o.insert( QStringLiteral("elapsed"), typedValue( m.captured( 4 ) ) );
        }
        else
        {
            o.insert( QStringLiteral("error"), failRest.startsWith( QStringLiteral("error=") ) ? failRest.mid( 6 ) : failRest );
        }
    }
    else if( tag == QStringLiteral("GPU_EXPORT") )
    {
        o.insert( QStringLiteral("event"), QStringLiteral("gpu") );
        o.insert( QStringLiteral("clip"), clip );
        addKeyValues( &o, afterClip );
    }
    else if( tag == QStringLiteral("GPU_FALLBACK") )
    {
        o.insert( QStringLiteral("event"), QStringLiteral("gpu_fallback") );
        o.insert( QStringLiteral("reason"), rest.startsWith( QStringLiteral("reason=") ) ? rest.mid( 7 ) : rest );
    }
    else if( tag == QStringLiteral("COMPLETE") )
    {
        o.insert( QStringLiteral("event"), QStringLiteral("complete") );
        addKeyValues( &o, rest );
    }
    else if( tag == QStringLiteral("ERROR:") )
    {
        o.insert( QStringLiteral("event"), QStringLiteral("error") );
        o.insert( QStringLiteral("message"), rest );
    }
    else if( tag == QStringLiteral("WARNING") || tag == QStringLiteral("WARNING:") )
    {
        o.insert( QStringLiteral("event"), QStringLiteral("warning") );
        o.insert( QStringLiteral("message"), rest );
    }
    else if( tag == QStringLiteral("RENDER_COMMAND") )
    {
        /* adversary 11c87cea A5: RENDER_COMMAND carries "<executable> <arguments>" (BatchRunner.cpp, verbose
         * only), not a clip name; the clip is the one being exported and the command stays whole, so an
         * argument such as "title=x" is never read as a field. */
        o.insert( QStringLiteral("event"), QStringLiteral("render") );
        o.insert( QStringLiteral("stage"), QStringLiteral("command") );
        o.insert( QStringLiteral("clip"), s_currentClip );
        o.insert( QStringLiteral("command"), rest );
    }
    else if( tag.startsWith( QStringLiteral("RENDER_") ) )
    {
        o.insert( QStringLiteral("event"), QStringLiteral("render") );
        o.insert( QStringLiteral("stage"), tag.mid( 7 ).toLower() );
        /* sol r7b A3: RENDER_START ends with out=<path> and RENDER_AUDIO_DROPPED with reason=<text>
         * (BatchRunner::exportRenderedVideoFile); either runs to the end of the line. */
        QString tailKey;
        QString separator;
        if( tag == QStringLiteral("RENDER_START") ) { tailKey = QStringLiteral("out"); separator = QStringLiteral(" codec="); }
        else if( tag == QStringLiteral("RENDER_AUDIO_DROPPED") ) { tailKey = QStringLiteral("reason"); separator = QStringLiteral(" reason="); }
        /* r5 (fable r4 B1): RENDER_CANCELLED ends with partial_removed=<path>, and that path carries the clip name
         * (BatchRunner.cpp:614), so it runs to the end of the line; a " key=" inside it is never a field.
         * RENDER_DUAL_ISO_ABORTED has the same fields after its clip and is read the same way. */
        const bool stoppedRender = tag == QStringLiteral("RENDER_CANCELLED") || tag == QStringLiteral("RENDER_DUAL_ISO_ABORTED");
        if( stoppedRender ) tailKey = QStringLiteral("partial_removed");
        /* r5 (fable r4 B1, face 1): with no current clip, the clip ends where the record's fixed fields
         * " frames=<n>/<m> partial_removed=" start. Where they occur more than once, the event says so (clipAmbiguous). The
         * fields hold a '/', which no source base name can, so the runner's own fields are the first ones and the others
         * are text of the output path (adversary 0db221bd A1). */
        if( stoppedRender && !restStartsWithClip )
        {
            static const QRegularExpression fixedFields( QStringLiteral(" frames=\\d+/\\d+ partial_removed=") );
            QVector<QPair<int, int>> places; /* start, end */
            for( QRegularExpressionMatchIterator it = fixedFields.globalMatch( rest ); it.hasNext(); )
            {
                const QRegularExpressionMatch m = it.next();
                /* r10 (adversary 7a8cdc46 A1): a place at 0 is an empty clip's fixed fields, a real reading too */
                places.append( qMakePair( m.capturedStart( 0 ), m.capturedEnd( 0 ) ) );
            }
            if( !places.isEmpty() )
            {
                int pick = 0;
                bool clipUnknown = false;
                if( places.size() > 1 )
                {
                    static const QRegularExpression fullPath( QStringLiteral("^(?:[A-Za-z]:)?[/\\\\]") );
                    auto pathAt = [&]( int i ) { return rest.mid( places.at( i ).second ); };
                    /* "none" is the runner's word for no path, and a partial file's name ends with its extension, so it
                     * is never the tail of a path: these are the runner's own fields */
                    if( pathAt( places.size() - 1 ) == QStringLiteral("none") ) pick = places.size() - 1;
                    /* Text before the first fields that is followed by no full path is a clip with a relative output path,
                     * or a longer text whose own full path names its file after it ("/<all the text before>.<ending>").
                     * Those records are the same bytes, so then the later fields are read but no clip is named; a path that
                     * only holds that text somewhere is none (adversary 90b26ce8 A1). An empty clip is never such a text
                     * (it is the one clip name the runner cannot make known). */
                    else if( places.at( 0 ).first > 0 && !fullPath.match( pathAt( 0 ) ).hasMatch() )
                        for( int i = places.size() - 1; i > 0 && pick == 0; --i )
                        {
                            const QString path = pathAt( i );
                            const QString named = QLatin1Char('/') + rest.left( places.at( i ).first ) + QLatin1Char('.');
                            const int at = path.lastIndexOf( named );
                            if( at >= 0 && path.indexOf( QLatin1Char('/'), at + named.size() ) < 0 && fullPath.match( path ).hasMatch() )
                            {
                                pick = i;
                                clipUnknown = true;
                            }
                        }
                    o.insert( QStringLiteral("clipAmbiguous"), true );
                }
                clip = clipUnknown ? QString() : rest.left( places.at( pick ).first );
                afterClip = rest.mid( places.at( pick ).first + 1 );
            }
        }
        /* r3 (adversary r2b A1, sibling :411-421): no current clip: the clip runs, whole, to the record's first field
         * (codec= / reason=), and where that field's key occurs again the boundary is a guess the event names */
        const int separatorAt = separator.isEmpty() || restStartsWithClip ? -1 : rest.indexOf( separator );
        if( separatorAt >= 0 )
        {
            clip = rest.left( separatorAt );
            afterClip = rest.mid( separatorAt + 1 );
            if( rest.indexOf( separator, separatorAt + 1 ) >= 0 ) o.insert( QStringLiteral("clipAmbiguous"), true );
        }
        /* r3 (adversary 07b6b322 A1): with no current clip, RENDER_VERIFIED's clip ends where its fixed fields start;
         * clipOf takes the last such place, and a shorter clip that fits too makes it a guess the event names */
        if( tag == QStringLiteral("RENDER_VERIFIED") && !restStartsWithClip )
        {
            static const QRegularExpression shortest( QStringLiteral("^(.+?) decoded_frames=\\S+ decoded_duration=\\S+ "
                "decoded_frame_bytes=\\S+ dimensions=\\S+ bytes=\\S+ container_probe=.* probe_source=\\S+ codec=\\S+ "
                "container=\\S+ sar=\\S+ dar=\\S+$"), QRegularExpression::DotMatchesEverythingOption );
            const QRegularExpressionMatch m = shortest.match( rest );
            if( m.hasMatch() && m.captured( 1 ) != clip ) o.insert( QStringLiteral("clipAmbiguous"), true );
        }
        o.insert( QStringLiteral("clip"), clip );
        /* r3 (adversary 07b6b322 A2): RENDER_VERIFIED's container_probe is the probe executable's path, in the MIDDLE of
         * the record; the fixed fields before and after it pin its ends, so " key=" text inside it is never a field */
        static const QRegularExpression verified( QStringLiteral("^(decoded_frames=\\S+ decoded_duration=\\S+ decoded_frame_bytes=\\S+ "
            "dimensions=\\S+ bytes=\\S+) container_probe=(.*) (probe_source=\\S+ codec=\\S+ container=\\S+ sar=\\S+ dar=\\S+)$"),
            QRegularExpression::DotMatchesEverythingOption );
        const QRegularExpressionMatch v = tag == QStringLiteral("RENDER_VERIFIED") ? verified.match( afterClip )
                                                                                   : QRegularExpressionMatch();
        if( v.hasMatch() )
        {
            addKeyValues( &o, v.captured( 1 ) );
            o.insert( QStringLiteral("container_probe"), v.captured( 2 ) );
            addKeyValues( &o, v.captured( 3 ) );
        }
        else
            addKeyValues( &o, afterClip, tailKey );
    }
    else
    {
        o.insert( QStringLiteral("event"), QStringLiteral("log") );
        o.insert( QStringLiteral("text"), line );
    }
    return o;
}

QList<QJsonObject> BatchProgressJson::translateText( const QString &text )
{
    /* INAPP-BATCH-SPLIT-A-ENGINE-1 r1 (adversary 11c87cea A3), r2 (adversary a423ff7f A1, a41b56cb A1): EVERY runner
     * string the translator knows (the clip name and the three START paths) may hold a line break (a legal POSIX file
     * name). The text is split only at a newline that lies inside NO occurrence of any known string: every
     * occurrence of every string is found, overlapping ones included (an output path "LE A\n" that starts inside
     * "[BATCH] FILE A\n..." before the clip does), and each newline any of them covers belongs to that string, never
     * to the line structure. Nothing is substituted, so one string can never take another one's occurrence apart. A
     * known string thus stays whole wherever a line carries it (a START path, a FAIL error, a RENDER_START out, a
     * WARNING, a RENDER_COMMAND) and never starts an event of its own.
     * A string that ENDS in a line break is ambiguous where the text right after it starts a runner line ("[BATCH] ")
     * or the text ends: ".../A\n[BATCH] WARNING" is a line ending in "/A" as well as the clip "A\n". There its trailing
     * breaks are the line's own and that occurrence covers the string less them. (Where the runner prints such a
     * string last on its line, its own newline follows the string, so the string stays whole.)
     * r3 (sol r1 B1): an occurrence covers its newlines however it arose, and a known string that holds
     * "<text>\n[BATCH] ..." can also match GENUINE runner text across the newline between two records. Every line
     * that a covering occurrence joined is therefore weighed against the other readings: for each set of its
     * occurrences taken as coincidence, the newlines only they cover become record boundaries; such a reading is
     * possible when every boundary is followed by the runner prefix "[BATCH] " (every runner record starts with it)
     * and every piece fits the runner's record grammar (recordGrammar). If any other reading is possible, the bytes
     * cannot tell a known string from separate records, so the line is the typed refusal
     * {"event":"framing-ambiguous","text":<the line, whole>}: no record is swallowed into another event, none forged. */
    static const QString lineStart = QStringLiteral("[BATCH] ");
    auto isBreak = []( QChar c ) { return c == QLatin1Char('\n') || c == QLatin1Char('\r'); };
    QVector<bool> covered( text.size(), false );
    struct Span { int start; int end; };
    QVector<Span> spans; /* the occurrences that cover a newline */
    for( const QString &k : knownRunnerStrings() )
    {
        if( !k.contains( QLatin1Char('\n') ) ) continue; /* only a newline splits a line */
        int trailing = 0;
        while( trailing < k.size() && isBreak( k.at( k.size() - 1 - trailing ) ) ) ++trailing;
        for( int at = text.indexOf( k ); at >= 0; at = text.indexOf( k, at + 1 ) )
        {
            int end = at + k.size();
            if( trailing > 0 && ( end == text.size() || QStringView( text ).mid( end ).startsWith( lineStart ) ) )
                end -= trailing;
            bool newline = false;
            for( int i = at; i < end; ++i ) { covered[i] = true; newline = newline || text.at( i ) == QLatin1Char('\n'); }
            if( newline ) spans.append( Span{ at, end } );
        }
    }
    /* Is there a reading of text[from, to) other than one record? */
    auto ambiguous = [&]( int from, int to ) {
        QVector<Span> inLine;
        for( const Span &sp : spans ) if( sp.start >= from && sp.end <= to ) inLine.append( sp );
        if( inLine.isEmpty() ) return false;
        if( inLine.size() > 12 ) return true; /* too many readings to weigh: refuse rather than guess */
        QVector<int> newlines;
        for( int p = from; p < to; ++p ) if( text.at( p ) == QLatin1Char('\n') ) newlines.append( p );
        for( int mask = 1; mask < ( 1 << inLine.size() ); ++mask )
        {
            QVector<int> boundaries;
            for( int p : newlines )
            {
                bool inMask = false, outside = false;
                for( int s = 0; s < inLine.size(); ++s )
                    if( inLine.at( s ).start <= p && p < inLine.at( s ).end )
                    {
                        if( mask & ( 1 << s ) ) inMask = true;
                        else outside = true;
                    }
                if( inMask && !outside ) boundaries.append( p );
            }
            if( boundaries.isEmpty() ) continue;
            bool possible = true;
            int pieceStart = from;
            for( int b = 0; b <= boundaries.size() && possible; ++b )
            {
                const int pieceEnd = b < boundaries.size() ? boundaries.at( b ) : to;
                const QString piece = text.mid( pieceStart, pieceEnd - pieceStart );
                possible = ( b == 0 || piece.startsWith( lineStart ) ) && plausibleRecord( piece );
                pieceStart = pieceEnd + 1;
            }
            if( possible ) return true;
        }
        return false;
    };
    QList<QJsonObject> events;
    int start = 0;
    for( int i = 0; i <= text.size(); ++i )
    {
        if( i < text.size() && ( text.at( i ) != QLatin1Char('\n') || covered.at( i ) ) ) continue;
        const QString line = text.mid( start, i - start );
        const int from = start;
        start = i + 1;
        if( line.trimmed().isEmpty() ) continue;
        if( ambiguous( from, i ) )
        {
            QJsonObject refused;
            refused.insert( QStringLiteral("event"), QStringLiteral("framing-ambiguous") );
            refused.insert( QStringLiteral("text"), line );
            events.append( refused );
            continue;
        }
        events.append( translate( line ) );
    }
    return events;
}

QList<QJsonObject> BatchProgressJson::translateRecord( const QString &record )
{
    QList<QJsonObject> events;
    /* r10 (adversary 30130349 A2): the record's own terminator is the ONE newline the runner's format string ends with
     * (BatchLogger::err gets each record with it); exactly that goes, so a record whose text ends with a line break of
     * its own (a clip or a path) keeps it, whether or not that text is a known string */
    const QString whole = record.endsWith( QLatin1Char('\n') ) ? record.left( record.size() - 1 ) : record;
    if( whole.trimmed().isEmpty() || !plausibleRecord( whole ) ) return events;
    s_recordAsIs = true;
    events.append( translate( whole ) );
    s_recordAsIs = false;
    return events;
}

static void writeEvents( const QList<QJsonObject> &events );

void BatchProgressJson::emitRecord( const QString &record )
{
    if( !s_enabled || !s_jsonOut ) return;
    writeEvents( translateRecord( record ) );
}

void BatchProgressJson::emitText( const QString &text )
{
    /* adversary 8f704e5d A4: events go only to the stream setEnabled set aside, never to the shared stdout;
     * adversary 11c87cea A4: and only while JSON mode is on */
    if( !s_enabled || !s_jsonOut ) return;
    writeEvents( translateText( text ) );
}

static void writeEvents( const QList<QJsonObject> &events )
{
    FILE *out = s_jsonOut;
    for( QJsonObject event : events )
    {
        event.insert( QStringLiteral("seq"), static_cast<double>( ++s_seq ) );
        event.insert( QStringLiteral("ms"), static_cast<double>( progressClock().elapsed() ) );
        QByteArray bytes = QJsonDocument( event ).toJson( QJsonDocument::Compact );
        bytes.append( '\n' );
        fwrite( bytes.constData(), 1, static_cast<size_t>( bytes.size() ), out );
    }
    fflush( out );
}
