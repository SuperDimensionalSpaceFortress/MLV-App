/*!
 * \file LogLineField.h
 * \brief How a value from outside the app is written into a key=value log line, and how CrashForensics folds a log record onto
 *        one line (pure, unit-tested).
 *
 * PLAYBACK-PREP-CONFLATED-MOVE-FR1B-AB-1 r2 (adversary A1 and A2 on #726): the playback_smoke.* lines are read back by the
 * dual-venue runner as key=value fields separated by single spaces. envValueForLog used to map only space and tab, so an
 * inherited value kept CR, LF and Unicode spaces, and CrashForensics then turned CR/LF into separators: a launcher environment
 * holding MLVAPP_PLAYBACK_SCOPE_INTERVAL_MS="150\rprep_conflated_move_active=1" or MLVAPP_FORCE_SINGLETHREAD="0\rworker_threads=8"
 * wrote a field of its own onto the start line. fieldValue() maps every character that could end a field, or be read as one
 * later, to '_': C0 and C1 controls, DEL, every Unicode space, line and paragraph separator, every format character (zero-width
 * space and joiners, bidi marks), '%' (a QString::arg placeholder, so a value cannot shift the fields after it) and '"' (it opens a
 * quoted value). An '=' or a "'" inside a value ends no field and is kept.
 */

#ifndef LOGLINEFIELD_H
#define LOGLINEFIELD_H

#include <QChar>
#include <QSize>
#include <QString>
#include <QStringList>
#include <QtGlobal>

namespace log_line_field
{

// One code point. r3 (sol A3 and fable on #726): judged by code point, not by UTF-16 unit, so a supplementary-plane format character
// (U+E0001 is two surrogate halves, neither of them Other_Format) is caught; a surrogate that reaches here is unpaired and breaks too.
inline bool breaksField( uint u )
{
    if( u < 0x20 || u == 0x7f || ( u >= 0x80 && u <= 0x9f ) ) return true;   // C0, DEL, C1
    if( u == '%' || u == '"' ) return true;   // PLAYBACK-FRAME-HANDOFF-LAND-1 r16: a '"' opens a quoted value for a reader
    if( u >= 0xd800 && u <= 0xdfff ) return true;   // an unpaired surrogate
    if( QChar::isSpace( u ) ) return true;
    switch( QChar::category( u ) )
    {
    case QChar::Separator_Space:
    case QChar::Separator_Line:
    case QChar::Separator_Paragraph:
    case QChar::Other_Control:
    case QChar::Other_Format:
        return true;
    default:
        return false;
    }
}

// A value written as one field: every code point that breaksField() is one '_'. Empty stays empty.
inline QString fieldValue( const QString &raw )
{
    QString value;
    value.reserve( raw.size() );
    for( qsizetype i = 0; i < raw.size(); ++i )
    {
        const QChar c = raw.at( i );
        if( c.isHighSurrogate() && i + 1 < raw.size() && raw.at( i + 1 ).isLowSurrogate() )
        {
            const QChar low = raw.at( ++i );
            if( breaksField( QChar::surrogateToUcs4( c, low ) ) ) value += QLatin1Char( '_' );
            else { value += c; value += low; }
        }
        else if( breaksField( c.unicode() ) ) value += QLatin1Char( '_' );
        else value += c;
    }
    return value;
}

// An environment variable as one field: "unset" when it is unset or empty.
inline QString envFieldValue( const char *name )
{
    const QString value = qEnvironmentVariable( name );
    return value.isEmpty() ? QStringLiteral( "unset" ) : fieldValue( value );
}

// CrashForensics::writeLogLine's fold: a record stays on one line of the log file (CR -> space, LF -> " | ").
inline QString recordMessage( const QString &message )
{
    QString sanitized = message;
    sanitized.replace( QLatin1Char( '\r' ), QLatin1Char( ' ' ) );
    sanitized.replace( QLatin1Char( '\n' ), QStringLiteral( " | " ) );
    return sanitized;
}

// CrashForensics::writeLogLine's Qt location suffix ` (<file>:<line>)`, empty when the message context names no file.
// PLAYBACK-PREP-CONFLATED-MOVE-FR1B-AB-1 r5 (sol r4 B1 on #726): ONE multi-argument QString::arg call, which substitutes every marker
// in one pass and never rescans what it inserted, so the path is written verbatim. The chained `.arg(file).arg(line)` it replaces
// substituted the line number into a path holding `%1` (`C:/build %1/MainWindow.cpp` -> ` (C:/build 25846/MainWindow.cpp:%2)`).
inline QString locationSuffix( const char *file, int line )
{
    if( !file || !*file ) return QString();
    return QStringLiteral( " (%1:%2)" ).arg( QString::fromLocal8Bit( file ), QString::number( line ) );
}

// One record of the run log as CrashForensics::writeLogLine writes it: `[<utc>] [<LEVEL>] [0x<thread>] <message><location>\n`.
// r5: one multi-argument arg call for the same reason, so a message holding `%1`..`%5` neither takes the location nor moves it.
inline QString recordLine( const QString &timestamp, const QString &level, const QString &thread, const QString &message,
                           const QString &location )
{
    return QStringLiteral( "[%1] [%2] [%3] %4%5\n" ).arg( timestamp, level, thread, message, location );
}

// The engagement record of the prep-conflated-move route for one playback session. It carries no text from outside the app, so
// nothing a launcher sets can forge it; the dual-venue runner reads engagement from this line only (Get-DvPrepConflatedMoveEvidence).
inline QString prepRouteLine( qulonglong session, bool prepConflatedMoveActive )
{
    return QStringLiteral( "playback_smoke.prep_route session=%1 prep_conflated_move_active=%2" )
        .arg( session )
        .arg( prepConflatedMoveActive ? 1 : 0 );
}

// CPU-S1-FS-SPIKE-TEAM-PARTITION-1: the OpenMP team sizes of one playback session, written once at play start. Integers the app
// derived only (no env text), so the dual-venue runner reads the partition from this record (Get-DvTeamPartitionEvidence).
// partition is "off" unless a knob is set, then "<recon request>+<prep request>". recon_omp / prep_omp are the EFFECTIVE teams
// (ompEffectiveTeam: the request capped by the thread's max team and the OpenMP thread limit; 0 = unset, that thread keeps its
// own team); recon_cpu_cores / prep_pointwise are the counts the recon side's cpu_cores and the prep pointwise num_threads use;
// thread_limit is omp_get_thread_limit(), max_active_levels omp_get_max_active_levels() and dynamic omp_get_dynamic() (an inherited
// OMP_THREAD_LIMIT / OMP_DYNAMIC can shrink a team below its request, adversary A1 on 84d66a4b; OMP_MAX_ACTIVE_LEVELS=0 runs every
// region on one thread, adversary pass 2 A1 on 95d5498e).
inline int ompEffectiveTeam( int request, int maxThreads, int threadLimit, int maxActiveLevels )
{
    if( request <= 0 ) return 0;
    if( maxActiveLevels <= 0 ) return 1;
    int team = request;
    if( maxThreads > 0 && maxThreads < team ) team = maxThreads;
    if( threadLimit > 0 && threadLimit < team ) team = threadLimit;
    return team;
}

inline QString ompTeamsLine( qulonglong session, int reconRequest, int reconCpuCores, int prepRequest, int prepPointwise,
                             int prefetchDecoders, int logicalCpus, int maxThreads, int threadLimit, int maxActiveLevels,
                             bool dynamic, bool overrideActive )
{
    const QString partition = ( reconRequest > 0 || prepRequest > 0 )
        ? QStringLiteral( "%1+%2" ).arg( qMax( 0, reconRequest ) ).arg( qMax( 0, prepRequest ) )
        : QStringLiteral( "off" );
    // Every value is an integer or "off"/"r+p", so the chained arg calls cannot rescan a '%' they inserted.
    return QStringLiteral( "playback_smoke.omp_teams session=%1 partition=%2 recon_omp=%3 recon_cpu_cores=%4 prep_omp=%5 "
                           "prep_pointwise=%6 prefetch_decoders=%7 logical_cpus=%8 thread_limit=%9 max_active_levels=%10 "
                           "dynamic=%11 override=%12" )
        .arg( QString::number( session ), partition,
              QString::number( ompEffectiveTeam( reconRequest, maxThreads, threadLimit, maxActiveLevels ) ),
              QString::number( reconCpuCores ),
              QString::number( ompEffectiveTeam( prepRequest, maxThreads, threadLimit, maxActiveLevels ) ),
              QString::number( prepPointwise ), QString::number( qMax( 0, prefetchDecoders ) ),
              QString::number( logicalCpus ), QString::number( threadLimit ) )
        .arg( qMax( 0, maxActiveLevels ) )
        .arg( dynamic ? 1 : 0 )
        .arg( overrideActive ? 1 : 0 );
}

// PLAYBACK-SUMMARY-SELF-DESCRIBING-1: which backend presented one playback session's frames.
struct RunBackend
{
    const char *name = "none";
    qint64 frames = 0;       // the named class's frames (mixed: the tied count)
    qint64 otherFrames = 0;  // every other presented frame
    const char *source = "counters";  // "request": the engine name is what the process asked for, not what was measured
};

// r4 (adversary 367bfb49:A1): a GPU surface only stages the frame it takes and draws it at its next paint, so a frame is credited when
// that paint reports its serial. One frame waits: the next hand-off replaces it, and a frame never painted is never credited.
struct GpuPreviewPaints
{
    int drawn = 0;
    quint64 waiting = 0;
    quint64 painted = 0;
    void credit() { if( waiting != 0 && waiting == painted ) { ++drawn; waiting = 0; } }
    void noteHandOff( quint64 serial, bool gpuTookPreview ) { waiting = gpuTookPreview ? serial : 0; credit(); }
    void notePainted( quint64 serial ) { painted = serial; credit(); }
};

// The five counters of playback_smoke.gpu_summary (each presented frame is in exactly one). The recon and texture classes are one
// compute backend, named by the engine the process asked for at start. The class with the most frames names the run; a tie is "mixed".
// r2 (adversary 601449ce:A2): a texture-readback frame can hold a Bayer the CPU reconstructed (output validation with no working recon
// DLL), and the counter does not say which. A session with any such frame is "recon_unverified", never an engine; an ordinary GPU play
// has none, because it presents without readback.
// r4 (adversary 5570ea60:A2): a frame counts as GPU preview once it was ADMITTED for it, also when the GPU present then refused it and
// the CPU drew it. Only the frames a GPU surface drew (GpuPreviewPaints) name gpu_preview; the rest are "preview_unverified".
inline RunBackend runBackend( int cpuFrames, int previewFrames, int previewDrawnFrames, int reconReadbackFrames,
                              int textureReadbackFrames, int textureNoReadbackFrames, bool openGlComputeRequested )
{
    if( textureReadbackFrames > 0 )
        return { "recon_unverified", textureReadbackFrames,
                 static_cast<qint64>( cpuFrames ) + previewFrames + reconReadbackFrames + textureNoReadbackFrames, "counters" };
    const int drawn = qBound( 0, previewDrawnFrames, qMax( 0, previewFrames ) );
    const RunBackend classes[] = {
        { "cpu", cpuFrames, 0, "counters" },
        { "gpu_preview", drawn, 0, "counters" },
        { "preview_unverified", static_cast<qint64>( previewFrames ) - drawn, 0, "counters" },
        { openGlComputeRequested ? "opengl" : "cuda", static_cast<qint64>( reconReadbackFrames ) + textureNoReadbackFrames, 0, "request" } };
    RunBackend winner;
    qint64 total = 0;
    for( const RunBackend &candidate : classes )
    {
        total += candidate.frames;
        if( candidate.frames <= 0 || candidate.frames < winner.frames ) continue;
        const bool tie = candidate.frames == winner.frames;
        winner.name = tie ? "mixed" : candidate.name;
        winner.source = tie ? "counters" : candidate.source;
        winner.frames = candidate.frames;
    }
    winner.otherFrames = total - winner.frames;
    return winner;
}

// The size a frame was presented at. The render thread reports the size it rendered; the CPU prep route then box-reduces that frame by
// its own factor (PlaybackPrepCpuRoute.cpp: rw = width / factor, rh = height / factor).
inline QSize presentedRenderSize( int renderedWidth, int renderedHeight, bool prepCpuRouteActive, int prepReducedFactor )
{
    if( prepCpuRouteActive && prepReducedFactor > 1 )
        return QSize( renderedWidth / prepReducedFactor, renderedHeight / prepReducedFactor );
    return QSize( renderedWidth, renderedHeight );
}

// The sizes of one session's last presented frame. Opening another clip during Play clears the stored facts before Play stops for it,
// so the opener keeps them first: `kept` stands in for `current` until a later frame fills the cleared facts again (r3, adversary
// 09a0f686:A1: a rename during Play reopens the clip and Play goes on). With no frame presented the stored facts are an earlier
// session's, so both sizes stay empty.
struct RunSizes
{
    QSize render;
    QSize source;
};
inline RunSizes sessionRunSizes( qint64 presentedFrames, const RunSizes &kept, const RunSizes &current )
{
    if( presentedFrames <= 0 ) return RunSizes();
    return current.source.isEmpty() ? kept : current;
}

// What one playback session measured. A Look Assist value is 1, 0, or -1 when it could not be read ("na", never 0).
struct RunIdentity
{
    qulonglong session = 0;
    QString host;    // a label (hub_host_playback_guard::recordHostLabel), never the computer name
    QString build;
    RunBackend backend;
    double nativeFps = 0.0;
    int lookAssistStart = -1;
    int lookAssist = -1;
    int lookAssistLanded = -1;
    int lookAssistDynamic = -1;
    QString lookAssistFlavor;
    QSize renderSizeLast;
    QSize sourceSize;
    QSize viewSize;
    bool fullscreen = false;
};

// A text value of the run identity record. The dual-venue due-wake reader refuses a window whose playback_smoke record names the word
// `session` twice or holds a ` (` it cannot read as a Qt location, so besides fieldValue() a value keeps neither: `(` is `_`, and a
// whole word `session` (bounded by any character outside [A-Za-z0-9_], any case) gets a trailing `_`.
inline QString identityFieldValue( const QString &raw, const char *whenEmpty )
{
    QString value = fieldValue( raw );
    if( value.isEmpty() ) return QString::fromLatin1( whenEmpty );
    value.replace( QLatin1Char( '(' ), QLatin1Char( '_' ) );
    const auto isNameChar = []( QChar c )
    {
        const ushort u = c.unicode();
        return ( u >= 'a' && u <= 'z' ) || ( u >= 'A' && u <= 'Z' ) || ( u >= '0' && u <= '9' ) || u == '_';
    };
    const QLatin1String word( "session" );
    for( qsizetype at = value.indexOf( word, 0, Qt::CaseInsensitive ); at >= 0; at = value.indexOf( word, at + 1, Qt::CaseInsensitive ) )
    {
        const qsizetype end = at + word.size();
        if( ( at == 0 || !isNameChar( value.at( at - 1 ) ) ) && ( end == value.size() || !isNameChar( value.at( end ) ) ) )
            value.insert( end, QLatin1Char( '_' ) );
    }
    return value;
}

// The one record that names what a playback session measured, printed at Stop beside the summary lines. `session=` joins it to them
// within one app run, as it joins gpu_summary; it restarts at 1 in the next run. The line is built from finished `key=value` items, so no value is ever scanned as an arg marker.
inline QString runIdentityLine( const RunIdentity &identity )
{
    const auto flag = []( int value )
    {
        return value == 1 ? QStringLiteral( "1" ) : value == 0 ? QStringLiteral( "0" ) : QStringLiteral( "na" );
    };
    const auto size = []( const QSize &value )
    {
        return value.width() > 0 && value.height() > 0
            ? QString::number( value.width() ) + QLatin1Char( 'x' ) + QString::number( value.height() )
            : QStringLiteral( "na" );
    };
    const QStringList items = {
        QStringLiteral( "playback_smoke.run_identity" ),
        QStringLiteral( "session=" ) + QString::number( identity.session ),
        QStringLiteral( "host=" ) + identityFieldValue( identity.host, "unknown" ),
        QStringLiteral( "build=" ) + identityFieldValue( identity.build, "unknown" ),
        QStringLiteral( "backend=" ) + identityFieldValue( QString::fromLatin1( identity.backend.name ), "unknown" ),
        QStringLiteral( "backend_source=" ) + identityFieldValue( QString::fromLatin1( identity.backend.source ), "unknown" ),
        QStringLiteral( "backend_frames=" ) + QString::number( identity.backend.frames ),
        QStringLiteral( "backend_other_frames=" ) + QString::number( identity.backend.otherFrames ),
        QStringLiteral( "native_fps=" ) + QString::number( identity.nativeFps, 'f', 3 ),
        QStringLiteral( "look_assist_start=" ) + flag( identity.lookAssistStart ),
        QStringLiteral( "look_assist=" ) + flag( identity.lookAssist ),
        QStringLiteral( "look_assist_landed=" ) + flag( identity.lookAssistLanded ),
        QStringLiteral( "look_assist_dynamic=" ) + flag( identity.lookAssistDynamic ),
        QStringLiteral( "look_assist_flavor=" ) + identityFieldValue( identity.lookAssistFlavor, "none" ),
        QStringLiteral( "render_size_last=" ) + size( identity.renderSizeLast ),
        QStringLiteral( "source_size=" ) + size( identity.sourceSize ),
        QStringLiteral( "view_size=" ) + size( identity.viewSize ),
        QStringLiteral( "fullscreen=" ) + QString::number( identity.fullscreen ? 1 : 0 ) };
    return items.join( QLatin1Char( ' ' ) );
}

} // namespace log_line_field

#endif // LOGLINEFIELD_H
