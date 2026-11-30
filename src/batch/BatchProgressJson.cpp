#include "BatchProgressJson.h"

#include <QElapsedTimer>
#include <QJsonDocument>
#include <QPair>
#include <QRegularExpression>
#include <QStringList>
#include <QStringView>
#include <QTextStream>

#include <algorithm>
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

/* INAPP-BATCH-SPLIT-A-ENGINE-1 r2 (adversary a423ff7f A1): every runner string the translator is told about. */
static QStringList knownRunnerStrings()
{
    QStringList known;
    for( const QString *k : { &s_currentClip, &s_startInput, &s_startOutput, &s_startFfmpeg } )
        if( !k->isEmpty() ) known << *k;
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

void BatchProgressJson::resetForTests()
{
    s_seq = 0;
    s_currentClip.clear();
    s_startInput.clear();
    s_startOutput.clear();
    s_startFfmpeg.clear();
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
                                              QStringLiteral("ms") };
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

QJsonObject BatchProgressJson::translate( const QString &lineIn )
{
    QString line = lineIn;
    /* r2 (adversary a423ff7f A1): the line's own CR/LF ending goes, never the last character of a known path */
    while( ( line.endsWith( QLatin1Char('\n') ) || line.endsWith( QLatin1Char('\r') ) ) && !endsWithKnownString( line ) )
        line.chop( 1 );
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
    QString afterClip;
    QString clip = beforeFirstKey( rest, &afterClip );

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
        else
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
        /* adversary 8f704e5d A2: a known clip is taken whole, never trimmed */
        o.insert( QStringLiteral("clip"), knownClip ? s_currentClip : ( errorAt < 0 ? clip : rest.left( errorAt ).trimmed() ) );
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
        o.insert( QStringLiteral("clip"), clip );
        /* sol r7b A3: RENDER_START ends with out=<path> and RENDER_AUDIO_DROPPED with reason=<text>
         * (BatchRunner::exportRenderedVideoFile); either runs to the end of the line. */
        QString tailKey;
        if( tag == QStringLiteral("RENDER_START") ) tailKey = QStringLiteral("out");
        else if( tag == QStringLiteral("RENDER_AUDIO_DROPPED") ) tailKey = QStringLiteral("reason");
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
    /* INAPP-BATCH-SPLIT-A-ENGINE-1 r1 (adversary 11c87cea A3), r2 (adversary a423ff7f A1): EVERY runner string the
     * translator knows (the clip name and the three START paths) may hold a line break (a legal POSIX file name).
     * Each one that does is replaced by a marker of its own, which neither the text nor any known string contains,
     * before the text is split into lines, and put back in each line. So a known string stays whole wherever a line
     * carries it (a START path, a FAIL error, a RENDER_START out, a WARNING, a RENDER_COMMAND) and never starts an
     * event of its own. The longest string goes first, so one that holds another (an input path holding the clip
     * name) is protected whole.
     * A string that ENDS in a line break is ambiguous where the text right after it starts a runner line ("[BATCH] ")
     * or the text ends: "…/A\n[BATCH] WARNING" is a line ending in "/A" as well as the clip "A\n". There its trailing
     * break is the line's own; the string less that break is protected instead when it still holds one. (Where the
     * runner prints such a string last on its line, its own newline follows the string, so the string stays whole.) */
    auto hasBreak = []( const QString &s ) { return s.contains( QLatin1Char('\n') ) || s.contains( QLatin1Char('\r') ); };
    auto endsWithBreak = []( const QString &s ) { return s.endsWith( QLatin1Char('\n') ) || s.endsWith( QLatin1Char('\r') ); };
    const QStringList known = knownRunnerStrings();
    QStringList candidates;
    for( const QString &k : known )
    {
        candidates << k;
        QString stripped = k;
        while( endsWithBreak( stripped ) ) stripped.chop( 1 );
        if( stripped != k ) candidates << stripped;
    }
    QList<QPair<QString, QString>> protect; /* string, marker; longest string first */
    for( const QString &k : candidates )
    {
        if( k.isEmpty() || !hasBreak( k ) || !text.contains( k ) ) continue;
        bool dup = false;
        for( const auto &p : protect ) if( p.first == k ) dup = true;
        if( !dup ) protect.append( qMakePair( k, QString() ) );
    }
    std::stable_sort( protect.begin(), protect.end(),
                      []( const QPair<QString, QString> &a, const QPair<QString, QString> &b ) { return a.first.size() > b.first.size(); } );
    /* Each marker starts with its own character from U+FDD0 (a noncharacter), so no marker is a prefix of another,
     * and is padded with U+FDEF until neither the text nor any known string contains it. */
    for( int i = 0; i < protect.size(); ++i )
    {
        QString marker( QChar( static_cast<ushort>( 0xFDD0 + i ) ) );
        auto taken = [&]( const QString &m ) {
            if( text.contains( m ) ) return true;
            for( const QString &k : known ) if( k.contains( m ) ) return true;
            return false; };
        while( taken( marker ) ) marker += QChar( 0xFDEF );
        protect[i].second = marker;
    }
    /* One pass each way, so a replacement is never scanned again: a string that matches across a marker, or a
     * marker that a put-back string completes, cannot happen. */
    auto swapPass = [&endsWithBreak]( const QString &in, const QList<QPair<QString, QString>> &pairs, bool toMarker ) {
        if( pairs.isEmpty() ) return in;
        static const QString lineStart = QStringLiteral("[BATCH] ");
        QString out;
        out.reserve( in.size() );
        int pos = 0;
        while( pos < in.size() )
        {
            bool hit = false;
            for( const auto &p : pairs )
            {
                const QString &from = toMarker ? p.first : p.second;
                if( QStringView( in ).mid( pos ).startsWith( from ) )
                {
                    const int end = pos + from.size();
                    /* the ambiguous ending above: try the shorter reading */
                    if( toMarker && endsWithBreak( from )
                     && ( end == in.size() || QStringView( in ).mid( end ).startsWith( lineStart ) ) )
                        continue;
                    out += toMarker ? p.second : p.first;
                    pos += from.size();
                    hit = true;
                    break;
                }
            }
            if( !hit ) out += in.at( pos++ );
        }
        return out;
    };
    const QString work = swapPass( text, protect, true );
    QList<QJsonObject> events;
    for( const QString &piece : work.split( QLatin1Char('\n') ) )
    {
        const QString line = swapPass( piece, protect, false );
        if( line.trimmed().isEmpty() ) continue;
        events.append( translate( line ) );
    }
    return events;
}

void BatchProgressJson::emitText( const QString &text )
{
    /* adversary 8f704e5d A4: events go only to the stream setEnabled set aside, never to the shared stdout;
     * adversary 11c87cea A4: and only while JSON mode is on */
    if( !s_enabled || !s_jsonOut ) return;
    FILE *out = s_jsonOut;
    for( QJsonObject event : translateText( text ) )
    {
        event.insert( QStringLiteral("seq"), static_cast<double>( ++s_seq ) );
        event.insert( QStringLiteral("ms"), static_cast<double>( progressClock().elapsed() ) );
        QByteArray bytes = QJsonDocument( event ).toJson( QJsonDocument::Compact );
        bytes.append( '\n' );
        fwrite( bytes.constData(), 1, static_cast<size_t>( bytes.size() ), out );
    }
    fflush( out );
}
