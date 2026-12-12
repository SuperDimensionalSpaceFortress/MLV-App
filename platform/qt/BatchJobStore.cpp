#include "BatchJobStore.h"

#include "AtomicFileReplace.h"
#include "../../src/batch/BatchJob.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonParseError>
#include <QPair>
#include <QUuid>
#include <QtGlobal>

#include <cmath>
#include <limits>

#ifdef Q_OS_UNIX
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace {

/* INAPP-BATCH-GUI-HARDENING-1 (r16 item 6, sol S5): the largest count queue.json may hold. Every integer up to 2^53 is
 * exact as a JSON (double) number; a cast of a double past qint64's range is undefined behaviour. */
constexpr qint64 kMaxStoredCount = qint64( 1 ) << 53;

/* INAPP-BATCH-GUI-HARDENING-1 r2 (sol B1, B2): QJsonDocument turns every JSON number into a double (or a qint64), so
 * 1.00000000000000001 reads as 1 and 9223372036854775809 is rewritten as 9223372036854776000. This scanner walks text
 * QJsonDocument has ALREADY accepted and returns the exact text of each value, so counts are decided on their literal
 * and an entry kept verbatim is saved back as its own text. It never decides validity on its own: any text it cannot
 * walk makes load() refuse the file (read-only, the file untouched). */
struct JsonText
{
    const char *p;
    const char *end;

    void ws() { while( p < end && ( *p == ' ' || *p == '\t' || *p == '\n' || *p == '\r' ) ) ++p; }
    bool string()
    {
        if( p >= end || *p != '"' ) return false;
        for( ++p; p < end; ++p )
        {
            if( *p == '\\' )
            {
                if( ++p >= end ) return false;
                continue;
            }
            if( *p == '"' )
            {
                ++p;
                return true;
            }
        }
        return false;
    }
    bool value()
    {
        ws();
        if( p >= end ) return false;
        if( *p == '"' ) return string();
        if( *p == '{' || *p == '[' )
        {
            const bool object = *p == '{';
            const char close = object ? '}' : ']';
            ++p;
            ws();
            if( p < end && *p == close )
            {
                ++p;
                return true;
            }
            for( ;; )
            {
                if( object )
                {
                    ws();
                    if( !string() ) return false;
                    ws();
                    if( p >= end || *p != ':' ) return false;
                    ++p;
                }
                if( !value() ) return false;
                ws();
                if( p >= end ) return false;
                if( *p == ',' ) { ++p; continue; }
                if( *p == close ) { ++p; return true; }
                return false;
            }
        }
        /* a number, true, false or null: a run of literal characters */
        const char *start = p;
        while( p < end && ( ( *p >= '0' && *p <= '9' ) || ( *p >= 'a' && *p <= 'z' ) || ( *p >= 'A' && *p <= 'Z' )
                            || *p == '-' || *p == '+' || *p == '.' ) ) ++p;
        return p > start;
    }
};

/* A quoted key's text (quotes included) as the string Qt reads from it */
QString keyText( const char *b, const char *e )
{
    const QByteArray raw( b, int( e - b ) );
    if( !raw.contains( '\\' ) ) return QString::fromUtf8( raw.constData() + 1, raw.size() - 2 );
    return QJsonDocument::fromJson( "[" + raw + "]" ).array().at( 0 ).toString();
}

/* The members of the object written as text: key -> the value's exact text. False when the text is not one object, or
 * when it names a key twice (Qt keeps only one of them, so the text would not say which value Qt read). */
bool objectMembers( const QByteArray &text, QHash<QString, QByteArray> *members )
{
    JsonText t{ text.constData(), text.constData() + text.size() };
    t.ws();
    if( t.p >= t.end || *t.p != '{' ) return false;
    ++t.p;
    t.ws();
    if( t.p < t.end && *t.p == '}' ) { ++t.p; t.ws(); return t.p == t.end; }
    for( ;; )
    {
        t.ws();
        const char *k = t.p;
        if( !t.string() ) return false;
        const QString key = keyText( k, t.p );
        t.ws();
        if( t.p >= t.end || *t.p != ':' ) return false;
        ++t.p;
        t.ws();
        const char *v = t.p;
        if( !t.value() ) return false;
        if( members->contains( key ) ) return false;
        members->insert( key, QByteArray( v, int( t.p - v ) ) );
        t.ws();
        if( t.p >= t.end ) return false;
        if( *t.p == ',' ) { ++t.p; continue; }
        if( *t.p != '}' ) return false;
        ++t.p;
        t.ws();
        return t.p == t.end;
    }
}

/* The elements of the array written as text, each as its exact text */
bool arrayElements( const QByteArray &text, QList<QByteArray> *elements )
{
    JsonText t{ text.constData(), text.constData() + text.size() };
    t.ws();
    if( t.p >= t.end || *t.p != '[' ) return false;
    ++t.p;
    t.ws();
    if( t.p < t.end && *t.p == ']' ) { ++t.p; t.ws(); return t.p == t.end; }
    for( ;; )
    {
        t.ws();
        const char *v = t.p;
        if( !t.value() ) return false;
        elements->append( QByteArray( v, int( t.p - v ) ) );
        t.ws();
        if( t.p >= t.end ) return false;
        if( *t.p == ',' ) { ++t.p; continue; }
        if( *t.p != ']' ) return false;
        ++t.p;
        t.ws();
        return t.p == t.end;
    }
}

/* r2 (sol B1): a JSON number LITERAL whose exact value is a whole number in [lo, hi], decided on its digits, never on a
 * double: 12, 12.0, 1.2e1 and 120e-1 are 12; 1.00000000000000001 and 2147483647.00000001 are not whole. Every bound a
 * caller passes is below 10^18 in size, so a value of 19 or more digits is out of range without being computed. */
bool exactWholeNumber( const QByteArray &literal, qint64 lo, qint64 hi, qint64 *out )
{
    const int n = literal.size();
    int i = 0;
    const bool negative = i < n && literal.at( i ) == '-';
    if( negative ) ++i;
    auto isDigit = [&]( int k ) { return k < n && literal.at( k ) >= '0' && literal.at( k ) <= '9'; };
    QByteArray digits;
    qint64 exponent = 0;
    if( !isDigit( i ) ) return false;
    while( isDigit( i ) ) digits += literal.at( i++ );
    if( i < n && literal.at( i ) == '.' )
    {
        ++i;
        if( !isDigit( i ) ) return false;
        while( isDigit( i ) )
        {
            digits += literal.at( i++ );
            --exponent;
        }
    }
    if( i < n && ( literal.at( i ) == 'e' || literal.at( i ) == 'E' ) )
    {
        ++i;
        bool exponentNegative = false;
        if( i < n && ( literal.at( i ) == '+' || literal.at( i ) == '-' ) ) exponentNegative = literal.at( i++ ) == '-';
        if( !isDigit( i ) ) return false;
        qint64 e = 0;
        while( isDigit( i ) )
        {
            if( e < 100000000 ) e = e * 10 + ( literal.at( i ) - '0' ); /* saturates: past 10^8 the verdict is the same */
            ++i;
        }
        exponent += exponentNegative ? -e : e;
    }
    if( i != n ) return false;
    int last = digits.size();
    while( last > 0 && digits.at( last - 1 ) == '0' )
    {
        --last;
        ++exponent;
    }
    int first = 0;
    while( first < last && digits.at( first ) == '0' ) ++first;
    qint64 value = 0;
    if( first < last )
    {
        if( exponent < 0 ) return false;                         /* a nonzero digit after the decimal point */
        if( qint64( last - first ) + exponent > 18 ) return false; /* 10^18 or more: past every bound */
        for( int k = first; k < last; ++k ) value = value * 10 + ( digits.at( k ) - '0' );
        for( qint64 k = 0; k < exponent; ++k ) value *= 10;
        if( negative ) value = -value;
    }
    if( value < lo || value > hi ) return false;
    *out = value;
    return true;
}

/* A count in a child's progress event: its whole part when it is a finite number within +-2^53, else the fallback.
 * In range this is the cast the reader always made; out of range it is no longer undefined behaviour. */
qint64 eventNumber( const QJsonValue &v, qint64 fallback )
{
    if( !v.isDouble() ) return fallback;
    const double d = v.toDouble();
    if( !std::isfinite( d ) || std::fabs( d ) > double( kMaxStoredCount ) ) return fallback;
    return static_cast<qint64>( d );
}

/* An ETA in ms: a very slow rate makes the quotient leave qint64's range, where a cast is undefined behaviour. */
qint64 boundedMs( double ms )
{
    if( !( ms > 0.0 ) ) return 0;
    if( !std::isfinite( ms ) || ms > double( kMaxStoredCount ) ) return kMaxStoredCount;
    return static_cast<qint64>( ms );
}

/* What save() writes for a count: within [0, 2^53], so the strict reader always lists what this build wrote. */
double storedCount( qint64 v )
{
    return static_cast<double>( qBound<qint64>( 0, v, kMaxStoredCount ) );
}

} // namespace

BatchJobStore::BatchJobStore( const QString &directory )
    : m_directory( directory )
{
}

QString BatchJobStore::queueFilePath() const
{
    return QDir( m_directory ).filePath( QStringLiteral("queue.json") );
}

QString BatchJobStore::jobFilePath( const QString &id ) const
{
    return QDir( m_directory ).filePath( QStringLiteral("jobs/%1.json").arg( id ) );
}

QString BatchJobStore::receiptPathFor( const QString &id, int clipIndex ) const
{
    return QDir( m_directory ).filePath( QStringLiteral("jobs/%1/clip%2.marxml").arg( id ).arg( clipIndex + 1 ) );
}

QString BatchJobStore::stateName( QueuedJobState state )
{
    switch( state )
    {
    case QueuedJobState::Queued:    return QStringLiteral("queued");
    case QueuedJobState::Running:   return QStringLiteral("running");
    case QueuedJobState::Paused:    return QStringLiteral("paused");
    case QueuedJobState::Done:      return QStringLiteral("done");
    case QueuedJobState::Failed:    return QStringLiteral("failed");
    case QueuedJobState::Cancelled: return QStringLiteral("cancelled");
    }
    return QStringLiteral("queued");
}

QueuedJobState BatchJobStore::stateFromName( const QString &name, bool *known )
{
    if( known ) *known = true;
    if( name == QLatin1String("queued") )    return QueuedJobState::Queued;
    if( name == QLatin1String("running") )   return QueuedJobState::Running;
    if( name == QLatin1String("paused") )    return QueuedJobState::Paused;
    if( name == QLatin1String("done") )      return QueuedJobState::Done;
    if( name == QLatin1String("failed") )    return QueuedJobState::Failed;
    if( name == QLatin1String("cancelled") ) return QueuedJobState::Cancelled;
    if( known ) *known = false; /* r16 item 6 (sol S5): not one of the six names, so not a state this build knows */
    return QueuedJobState::Queued;
}

bool BatchJobStore::readEntryFields( const QJsonObject &o, const QByteArray &rawEntry, QueuedJob *q )
{
    /* r2 (sol B1): the entry's own text, so each count is read from its literal; an entry whose text names a key twice
     * is not one this build reads */
    QHash<QString, QByteArray> raw;
    if( !objectMembers( rawEntry, &raw ) ) return false;
    /* INAPP-BATCH-GUI-HARDENING-1 (r16 item 6, sol S5): a key that is present must hold a value of its exact kind; an
     * absent key keeps its default. Anything else is an entry this build cannot interpret, so load() keeps it verbatim
     * rather than guessing (an unknown state read as Queued would run a job its writer had finished or held). */
    const QJsonValue stateValue = o.value( QStringLiteral("state") );
    QueuedJobState state = QueuedJobState::Queued; /* a missing state is Queued (AnUnreadableEntrySurvivesASave) */
    if( !stateValue.isUndefined() )
    {
        bool known = false;
        if( !stateValue.isString() ) return false;
        state = stateFromName( stateValue.toString(), &known );
        if( !known ) return false;
    }
    qint64 framesDone = 0;
    qint64 framesTotal = 0;
    qint64 estimateTotal = -1;
    qint64 exitCode = -1;
    const struct { const char *key; qint64 lo; qint64 hi; qint64 *out; } numbers[] = {
        { "framesDone",    0, kMaxStoredCount, &framesDone },
        { "framesTotal",   0, kMaxStoredCount, &framesTotal },
        { "estimateTotal", 0, kMaxStoredCount, &estimateTotal },
        { "exitCode",      std::numeric_limits<int>::min(), std::numeric_limits<int>::max(), &exitCode },
    };
    for( const auto &n : numbers )
    {
        const QJsonValue v = o.value( QLatin1String( n.key ) );
        if( v.isUndefined() ) continue;
        /* r2 (sol B1): a number, whose LITERAL is exactly a whole number in range (Qt's double would round
         * 1.00000000000000001 to 1) */
        const auto literal = raw.constFind( QLatin1String( n.key ) );
        if( !v.isDouble() || literal == raw.constEnd() || !exactWholeNumber( literal.value(), n.lo, n.hi, n.out ) )
            return false;
    }
    bool flags[2] = { false, false };
    const char *flagKeys[2] = { "outputClaimed", "gpuExport" };
    for( int i = 0; i < 2; ++i )
    {
        const QJsonValue v = o.value( QLatin1String( flagKeys[i] ) );
        if( v.isUndefined() ) continue;
        if( !v.isBool() ) return false;
        flags[i] = v.toBool();
    }
    const QJsonValue messageValue = o.value( QStringLiteral("message") );
    if( !messageValue.isUndefined() && !messageValue.isString() ) return false;

    q->state = state;
    /* r17 (opus key3 B1): a saved running job launched, so it owns its output even when its claim was not saved */
    const bool wasRunning = q->state == QueuedJobState::Running;
    if( wasRunning ) q->state = QueuedJobState::Paused;
    q->framesDone = framesDone;
    q->framesTotal = framesTotal;
    q->estimateTotal = estimateTotal >= 0 ? estimateTotal : framesTotal; /* absent: the total, as before */
    q->exitCode = int( exitCode );
    q->message = messageValue.toString();
    /* sol r8b A3: a queue written before the flag existed still says a job wrote when it has frames done */
    q->outputClaimed = flags[0] || q->framesDone > 0 || wasRunning;
    q->gpuExport = flags[1];
    return true;
}

bool BatchJobStore::isSafeJobId( const QString &id )
{
    /* sol r5 A2: the id names jobs/<id> and jobs/<id>.json, which removal deletes recursively; ".", ".." or a
     * separator would reach outside the job's own folder */
    if( id.isEmpty() || id.size() > 64 ) return false;
    for( const QChar c : id )
    {
        const ushort u = c.unicode();
        const bool ok = ( u >= 'a' && u <= 'z' ) || ( u >= 'A' && u <= 'Z' ) || ( u >= '0' && u <= '9' )
                     || u == '-' || u == '_';
        if( !ok ) return false;
    }
    return true;
}

bool BatchJobStore::isFinished( QueuedJobState state )
{
    return state == QueuedJobState::Done || state == QueuedJobState::Failed || state == QueuedJobState::Cancelled;
}

bool BatchJobStore::openRegularFileForRead( const QString &path, QFile *file, QString *error )
{
#ifdef Q_OS_UNIX
    /* r2 (sol B6): the type is decided on the OPENED descriptor. O_NONBLOCK makes open() of a FIFO with no writer return
     * at once, and fstat then refuses it, so a regular file swapped for a FIFO after any check by path is never waited
     * on. A symlink to a regular file is followed, as QFileInfo::isFile() follows it (the link policy is unchanged). */
    const int fd = ::open( QFile::encodeName( path ).constData(), O_RDONLY | O_NONBLOCK | O_CLOEXEC );
    if( fd < 0 )
    {
        if( error ) *error = QStringLiteral("cannot read %1").arg( path );
        return false;
    }
    struct stat st;
    if( ::fstat( fd, &st ) != 0 || !S_ISREG( st.st_mode ) )
    {
        ::close( fd );
        if( error ) *error = QStringLiteral("%1 is not a regular file").arg( path );
        return false;
    }
    const int flags = ::fcntl( fd, F_GETFL );
    if( flags >= 0 ) ::fcntl( fd, F_SETFL, flags & ~O_NONBLOCK );
    if( !file->open( fd, QIODevice::ReadOnly, QFileDevice::AutoCloseHandle ) )
    {
        ::close( fd );
        if( error ) *error = QStringLiteral("cannot read %1").arg( path );
        return false;
    }
    return true;
#else
    /* Windows has no FIFO in the file namespace (a named pipe lives under \\.\pipe\, and opening one with no server
     * fails at once), and opening a folder fails, so a plain open never blocks here. */
    file->setFileName( path );
    if( !file->open( QIODevice::ReadOnly ) )
    {
        if( error ) *error = QFileInfo( path ).isDir() ? QStringLiteral("%1 is not a regular file").arg( path )
                                                       : QStringLiteral("cannot read %1").arg( path );
        return false;
    }
    return true;
#endif
}

bool BatchJobStore::load( QString *error )
{
    if( !QFile::exists( queueFilePath() ) )
    {
        m_jobs.clear();
        m_unreadable = QJsonArray();
        m_unreadableText.clear();
        m_keptJobs.clear();
        return true;
    }
    /* INAPP-BATCH-GUI-HARDENING-1 (r16 item 10, sol S9): a queue.json that is a folder, a FIFO or a device is refused
     * before open(), which would block on a FIFO with no writer. isFile() follows a symlink to a regular file, so the
     * link policy is unchanged. BatchManager::loadQueue turns the refusal into read-only plus loadFailed.
     * r2 (sol B6): this check by path only gives the early message; openRegularFileForRead decides again on the opened
     * file, so a FIFO swapped in between is refused there too, never waited on. */
    QFile file;
    QString openError;
    if( !QFileInfo( queueFilePath() ).isFile() || !openRegularFileForRead( queueFilePath(), &file, &openError ) )
    {
        if( error ) *error = openError.isEmpty() || openError.contains( QStringLiteral("is not a regular file") )
            ? QStringLiteral("queue file %1 is not a regular file").arg( queueFilePath() ) : openError;
        return false;
    }
    const QByteArray text = file.readAll();
    file.close();
    QJsonParseError parseError;
    const QJsonDocument doc = QJsonDocument::fromJson( text, &parseError );
    if( !doc.isObject() )
    {
        if( error ) *error = QStringLiteral("queue file is not JSON (%1)").arg( parseError.errorString() );
        return false;
    }
    const QJsonObject root = doc.object();
    if( root.value( QStringLiteral("schema") ).toString() != QLatin1String( kSchema ) )
    {
        if( error ) *error = QStringLiteral("unsupported queue schema '%1'").arg( root.value( QStringLiteral("schema") ).toString() );
        return false;
    }
    /* sol r6 A4: "jobs" that is missing or not a list is a queue this build cannot interpret, not an empty one;
     * reading it as empty would let the next save replace every job the file holds. */
    const QJsonValue jobsValue = root.value( QStringLiteral("jobs") );
    if( !jobsValue.isArray() )
    {
        if( error ) *error = QStringLiteral("queue file has no list of jobs");
        return false;
    }
    const QJsonArray jobs = jobsValue.toArray();
    /* r2 (sol B1, B2): the exact text of every entry, from the same bytes Qt read. Text this scanner cannot walk to the
     * same entries (a key the root names twice, so Qt kept one of them) refuses the file rather than guess. */
    QList<QByteArray> entryTexts;
    {
        int bom = text.startsWith( "\xEF\xBB\xBF" ) ? 3 : 0;
        QHash<QString, QByteArray> rootMembers;
        const auto jobsText = objectMembers( text.mid( bom ), &rootMembers )
            ? rootMembers.constFind( QStringLiteral("jobs") ) : rootMembers.constEnd();
        if( jobsText == rootMembers.constEnd() || !arrayElements( jobsText.value(), &entryTexts )
         || entryTexts.size() != jobs.size() )
        {
            if( error ) *error = QStringLiteral("queue file %1 names a key twice or cannot be read exactly").arg( queueFilePath() );
            return false;
        }
    }
    /* sol r4b A4: the list is replaced only once the file has been read */
    m_jobs.clear();
    m_unreadable = QJsonArray();
    m_unreadableText.clear();
    m_keptJobs.clear();
    auto keep = [this]( const QJsonValue &value, const QByteArray &entryText ) {
        m_unreadable.append( value );
        m_unreadableText.append( entryText );
        /* r2 (sol B3): a kept entry whose job still reads may own that job's output */
        const QJsonValue jobValue = value.toObject().value( QStringLiteral("job") );
        BatchJob keptJob;
        QString keptError;
        if( jobValue.isObject() && batch_job::fromJson( QJsonDocument( jobValue.toObject() ).toJson(), &keptJob, &keptError ) )
            m_keptJobs.append( keptJob );
    };
    /* r8 (adversary 15437f24 A2): an unreadable entry reserves its id wherever it stands, so readable ones wait */
    struct Readable { QueuedJob job; QJsonValue value; QByteArray text; };
    QList<Readable> readable;
    for( int i = 0; i < jobs.size(); ++i )
    {
        const QJsonValue value = jobs.at( i );
        const QByteArray &entryText = entryTexts.at( i );
        /* sol r6 A4: an entry that cannot be read is not listed, but it is kept verbatim and saved back */
        if( !value.isObject() )
        {
            keep( value, entryText );
            continue;
        }
        const QJsonObject o = value.toObject();
        QueuedJob q;
        QString jobError;
        const QJsonValue jobValue = o.value( QStringLiteral("job") );
        if( !jobValue.isObject()
         || !batch_job::fromJson( QJsonDocument( jobValue.toObject() ).toJson(), &q.job, &jobError )
         || !isSafeJobId( q.job.id ) )
        {
            keep( value, entryText );
            continue;
        }
        /* r16 item 6 (sol S5): an unknown state or a count, flag or message of the wrong kind is kept verbatim too */
        if( !readEntryFields( o, entryText, &q ) )
        {
            keep( value, entryText );
            continue;
        }
        readable.append( Readable{ q, value, entryText } );
    }
    QHash<QString, int> uses; /* r8 pass 8 A1: an id two entries share names one document, so neither is listed */
    for( const auto &entry : readable ) ++uses[entry.job.job.id.toLower()];
    for( const auto &entry : readable )
    {
        if( uses.value( entry.job.job.id.toLower() ) > 1 || idInUse( entry.job.job.id ) )
            keep( entry.value, entry.text ); /* r5 A3: ignores case */
        else m_jobs.append( entry.job );
    }
    return true;
}

bool BatchJobStore::save( QString *error ) const
{
    QList<QByteArray> jobs;
    for( const QueuedJob &q : m_jobs )
    {
        QJsonObject o;
        o.insert( QStringLiteral("job"), batch_job::toJsonObject( q.job ) );
        o.insert( QStringLiteral("state"), stateName( q.state ) );
        /* r4 B4 sibling: a running job comes back Paused after a restart, so it is saved at its committed frames,
         * never at the provisional FRAME counts of its child. */
        QueuedJob committed;
        if( q.state == QueuedJobState::Running )
        {
            committed = q;
            settleUncommitted( &committed );
        }
        const QueuedJob &saved = q.state == QueuedJobState::Running ? committed : q;
        /* r16 item 6 sibling: written within [0, 2^53], the range the strict reader lists */
        o.insert( QStringLiteral("framesDone"), storedCount( saved.framesDone ) );
        o.insert( QStringLiteral("framesTotal"), storedCount( saved.framesTotal ) );
        o.insert( QStringLiteral("estimateTotal"), storedCount( q.estimateTotal ) );
        o.insert( QStringLiteral("exitCode"), q.exitCode );
        o.insert( QStringLiteral("message"), q.message );
        o.insert( QStringLiteral("outputClaimed"), q.outputClaimed ); /* sol r8b A3 */
        o.insert( QStringLiteral("gpuExport"), q.gpuExport );
        jobs.append( QJsonDocument( o ).toJson( QJsonDocument::Indented ).trimmed() );
    }
    /* sol r6 A4: kept entries are saved back. r2 (sol B2): as the text the file held, never re-serialized through
     * Qt's numbers (9223372036854775809 would come back as 9223372036854776000). */
    for( const QByteArray &kept : m_unreadableText ) jobs.append( kept );
    /* the same document QJsonDocument wrote (keys in order: "jobs", then "schema"), composed by hand so the kept text
     * goes in byte for byte */
    QByteArray text( "{\n    \"jobs\": [\n" );
    for( int i = 0; i < jobs.size(); ++i )
    {
        if( i ) text += ",\n";
        text += jobs.at( i );
    }
    text += "\n    ],\n    \"schema\": \"";
    text += kSchema; /* letters, digits, '.', '-' and '/': nothing JSON escapes */
    text += "\"\n}\n";
    QDir().mkpath( m_directory );
    if( !writeAtomically( queueFilePath(), text ) )
    {
        if( error ) *error = QStringLiteral("cannot write %1").arg( queueFilePath() );
        return false;
    }
    return true;
}

bool BatchJobStore::writeJobFile( const QueuedJob &job, QString *error ) const
{
    const QString path = jobFilePath( job.job.id );
    QDir().mkpath( QFileInfo( path ).absolutePath() );
    if( !writeAtomically( path, batch_job::toJson( job.job ) ) )
    {
        if( error ) *error = QStringLiteral("cannot write %1").arg( path );
        return false;
    }
    return true;
}

QString BatchJobStore::newJobId()
{
    QString id;
    do
    {
        id = QStringLiteral("%1-%2")
                 .arg( QDateTime::currentDateTimeUtc().toString( QStringLiteral("yyyyMMddTHHmmss") ) )
                 .arg( QUuid::createUuid().toString( QUuid::Id128 ).left( 8 ) );
    } while( idInUse( id ) || idTakenOnDisk( id ) ); /* r5 A3 sibling */
    return id;
}

bool BatchJobStore::idTakenOnDisk( const QString &id ) const
{
    /* r8 A2: a kept entry whose id cannot be read may own any name under jobs */
    const QStringList names = QDir( QDir( m_directory ).filePath( QStringLiteral("jobs") ) )
                                  .entryList( QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot );
    for( const QString &name : names )
        if( sameJobId( name, id ) || sameJobId( name, id + QStringLiteral(".json") ) ) return true;
    return false;
}

bool BatchJobStore::sameJobId( const QString &a, const QString &b )
{
    /* r5 A3 (adversary 09c50a6c A3): the id names jobs/<id> and jobs/<id>.json, and Windows storage ignores case, so
     * "a" and "A" are one folder and one job. Ids are ASCII letters, digits, '-' and '_', so this compare is exact. */
    return a.compare( b, Qt::CaseInsensitive ) == 0;
}

int BatchJobStore::indexOf( const QString &id ) const
{
    for( int i = 0; i < m_jobs.size(); ++i ) if( sameJobId( m_jobs.at( i ).job.id, id ) ) return i;
    return -1;
}

bool BatchJobStore::idInUse( const QString &id ) const
{
    if( indexOf( id ) >= 0 ) return true;
    /* r5 A3: an entry kept verbatim (sol r6 A4) still names its files, so its id stays taken */
    for( const QJsonValue &kept : m_unreadable )
    {
        const QJsonValue keptId = kept.toObject().value( QStringLiteral("job") ).toObject().value( QStringLiteral("id") );
        if( keptId.isString() && sameJobId( keptId.toString(), id ) ) return true;
    }
    return false;
}

QueuedJob *BatchJobStore::find( const QString &id )
{
    const int i = indexOf( id );
    return i < 0 ? nullptr : &m_jobs[i];
}

bool BatchJobStore::add( const BatchJob &job, qint64 estimatedFrames, QString *error )
{
    /* r5 A3 sibling: an id that differs from a queued (or kept) one only in case is taken too */
    if( !isSafeJobId( job.id ) || idInUse( job.id ) )
    {
        if( error ) *error = QStringLiteral("job id is empty, not letters, digits, '-' and '_', or already queued");
        return false;
    }
    if( job.clips.isEmpty() )
    {
        if( error ) *error = QStringLiteral("job has no clips");
        return false;
    }
    QueuedJob q;
    q.job = job;
    q.framesTotal = estimatedFrames > 0 ? estimatedFrames : 0;
    q.estimateTotal = q.framesTotal;
    m_jobs.append( q );
    return true;
}

bool BatchJobStore::remove( const QString &id )
{
    const int i = indexOf( id );
    if( i < 0 ) return false;
    m_jobs.removeAt( i );
    return true;
}

void BatchJobStore::insert( int index, const QueuedJob &job )
{
    m_jobs.insert( qBound( 0, index, int( m_jobs.size() ) ), job );
}

bool BatchJobStore::move( const QString &id, int delta )
{
    const int from = indexOf( id );
    if( from < 0 ) return false;
    const int to = from + delta;
    if( to < 0 || to >= m_jobs.size() || to == from ) return false;
    m_jobs.move( from, to );
    return true;
}

QString BatchJobStore::nextQueued() const
{
    for( const QueuedJob &q : m_jobs ) if( q.state == QueuedJobState::Queued ) return q.job.id;
    return QString();
}

void BatchJobStore::resetRun( QueuedJob *job )
{
    job->clipDone.clear();
    job->clipTotal.clear();
    job->clipOccurrence = 0;
    job->clipOpen = false;
    job->clipFileSeen = false;
    job->clipCredit.clear();
    job->clipProcessed.clear();
    job->clipSettled.clear();
    job->framesDone = 0;
    job->framesTotal = job->estimateTotal;
    job->fps = 0.0;
    job->etaMs = -1;
    job->rateStartMs = -1;
    job->rateStartFrames = 0;
    job->exitCode = -1;
    job->message.clear();
    job->gpuFallbackReason.clear();
}

namespace {

/* INAPP-BATCH-GUI-HARDENING-1 r2 (sol B4): the row ETA is the frames still to do at the current rate. It is refreshed
 * whenever the totals change (FRAME, DONE, FAIL, RESUME, a stop), not only when a FRAME moves the rate, so the row never
 * shows the time to frames a settled clip gave up. No rate yet: unchanged (-1 after resetRun). */
void refreshEta( QueuedJob *job )
{
    if( !( job->fps > 0.0 ) ) return;
    job->etaMs = BatchJobStore::frameFraction( *job ) >= 0.0 /* r8 A3: no ETA to an unknown total */
        ? boundedMs( ( job->framesTotal - job->framesDone ) * 1000.0 / job->fps ) : -1;
}

/* The job's frames done and total from its per-clip counts. Clips the child has not reached yet keep their share
 * of the estimate. INAPP-BATCH-SPLIT-C-GUI-1 (adversary df68a662 A1): every event that changes a clip's count
 * (FRAME, DONE, FAIL) refreshes these, so a clip settled by DONE alone (a resume that found every frame on disk)
 * is never left at 0/0. */
void refreshTotals( QueuedJob *job )
{
    qint64 sumDone = 0;
    for( qint64 v : job->clipDone ) sumDone += v;
    /* INAPP-BATCH-GUI-HARDENING-1 (r16 item 7, sol S6): a clip is seen once it has a total of its own OR a DONE or FAIL
     * settled it. A settled clip is complete at its settled frames (clipDone), not at its total: a DONE sets both
     * equal, and a FAIL with exported= settles at what was committed. So a failed clip gives up its share of the
     * estimate and the frames it never wrote, and a setup failure with no total still stops holding an estimate share. */
    QSet<QString> seen = job->clipSettled;
    for( auto it = job->clipTotal.constBegin(); it != job->clipTotal.constEnd(); ++it ) seen.insert( it.key() );
    qint64 sumTotal = 0;
    for( const QString &key : seen )
        sumTotal += job->clipSettled.contains( key ) ? job->clipDone.value( key, 0 ) : job->clipTotal.value( key, 0 );
    const qint64 clipsSeen = seen.size();
    const qint64 clipCount = job->job.clips.size();
    if( clipCount > clipsSeen && job->estimateTotal > 0 && clipCount > 0 )
    {
        /* estimate * unseen / clips, split so the product never leaves qint64 (estimate is at most 2^53) */
        const qint64 unseen = clipCount - clipsSeen;
        sumTotal += ( job->estimateTotal / clipCount ) * unseen + ( job->estimateTotal % clipCount ) * unseen / clipCount;
    }
    job->framesDone = sumDone;
    /* r8 (adversary 15437f24 A3): with no estimate, a clip not reached or open with no total of its own leaves the
     * total unknown (0: no percent). A clip DONE or FAIL settled is complete at its count. */
    bool unknown = false;
    if( job->estimateTotal <= 0 )
    {
        for( auto it = job->clipDone.constBegin(); it != job->clipDone.constEnd(); ++it )
            if( !seen.contains( it.key() ) ) unknown = true;
        unknown = unknown || clipsSeen < clipCount;
    }
    job->framesTotal = unknown ? 0 : qMax( sumTotal, sumDone );
    refreshEta( job );
}

} // namespace

bool BatchJobStore::applyEvent( QueuedJob *job, const QJsonObject &event )
{
    const QString kind = event.value( QStringLiteral("event") ).toString();
    /* r16 item 6 sibling: every count an event carries is read through eventNumber, never an unchecked cast */
    const qint64 ms = eventNumber( event.value( QStringLiteral("ms") ), -1 );
    if( kind == QLatin1String("gpu_fallback") )
    {
        const QString reason = event.value( QStringLiteral("reason") ).toString().trimmed();
        if( !reason.isEmpty() )
        {
            job->gpuFallbackReason = reason;
            job->message = QStringLiteral("GPU export disabled (%1); running on the CPU").arg( reason );
            return true;
        }
        return false;
    }
    /* sol r4b A7: a job can export one clip twice (two output names), and both exports report the clip's
     * name. The child exports its clips one after another and opens each with a FILE event, so progress is
     * counted per FILE event, not per name. */
    if( kind == QLatin1String("file") )
    {
        job->clipOccurrence++;
        job->clipOpen = true;
        job->clipFileSeen = true;
        return true;
    }
    /* INAPP-BATCH-SPLIT-C-GUI-1 (sol r8b A1): a clip that fails in its setup (a missing receipt, an unreadable clip,
     * a naming refusal) ends with FAIL and never had a FILE. Once FILE events key the counts, that FAIL (or DONE)
     * opens its own occurrence, so it settles that clip at its own count and the clip before it keeps its credit. */
    /* INAPP-BATCH-GUI-HARDENING-1 (r16 item 8, sol S7): that holds before the first FILE too, so two setup failures
     * before any FILE are two clips ("#1", "#2"), not one "name:" key; the child prints FILE only once a clip opens
     * (BatchRunner.cpp exportSingleFile), after any setup refusal. A RESUME or FRAME never opens an occurrence. */
    /* r2 (sol B5): ...but progress a clip reported before any FILE (a FRAME, a RESUME credit) is keyed by its name, as
     * before this card, and that clip's own DONE or FAIL settles the same name key, never a fresh occurrence beside it
     * (FRAME A 5/10 then DONE A exported=3 is 3 of 3, not 8 of 13). Only a DONE or FAIL with no clip open and nothing
     * pending under its name is a clip of its own. */
    /* r5 A1 (adversary f8b017a7 A1): occurrence keys and clip-name keys never share a spelling, so a name ("1") is never
     * the key of an occurrence. */
    const bool settles = kind == QLatin1String("done") || kind == QLatin1String("fail");
    const QString nameKey = QStringLiteral("name:") + event.value( QStringLiteral("clip") ).toString();
    const bool namePending = !job->clipFileSeen && !job->clipSettled.contains( nameKey )
                          && ( job->clipDone.contains( nameKey ) || job->clipCredit.contains( nameKey ) );
    QString clip;
    if( settles && !job->clipOpen && !namePending ) job->clipOccurrence++; /* a clip of its own */
    if( settles && !job->clipOpen && namePending ) clip = nameKey;
    else if( settles || job->clipFileSeen ) clip = QStringLiteral("#%1").arg( job->clipOccurrence );
    else clip = nameKey; /* FRAME or RESUME before any FILE */
    if( settles ) job->clipOpen = false;
    /* r4 B4: a DONE line settles its clip at what was written. A FAIL settles it only with its exported= count; a
     * FAIL without one leaves the clip's frames provisional, so an abnormal end still takes them back. */
    if( kind == QLatin1String("done")
     || ( kind == QLatin1String("fail") && event.value( QStringLiteral("exported") ).isDouble() ) )
        job->clipSettled.insert( clip );
    /* sol r5 A3: a resumed clip starts past the frames already on disk; its RESUME event says how many, and
     * they count as done, so a resume shows 91/200 rather than 1/110. */
    if( kind == QLatin1String("resume") )
    {
        const qint64 credit = eventNumber( event.value( QStringLiteral("credit") ), 0 );
        if( credit > 0 )
        {
            job->clipCredit.insert( clip, credit );
            /* r5 A1 (adversary 09c50a6c A1): the credit is committed work, so it counts in the clip's frames at once.
             * A stop before the clip's first FRAME then settles it at the credit, never at 0. */
            job->clipDone.insert( clip, qMax( job->clipDone.value( clip, 0 ), credit ) );
            refreshTotals( job );
        }
        /* r10 (adversary 27cc02ae A2): a clip found complete says existing=N and no credit; its N frames are on disk,
         * so it is settled at N at once (a stop or a save before its DONE keeps them). Its DONE skipped=N settles it
         * at N again, never 2N: the clip has no credit to add. */
        const qint64 existing = eventNumber( event.value( QStringLiteral("existing") ), 0 );
        if( event.value( QStringLiteral("state") ).toString() == QLatin1String("already_complete") && existing > 0 )
        {
            job->clipDone.insert( clip, existing );
            job->clipTotal.insert( clip, existing );
            job->clipSettled.insert( clip );
            refreshTotals( job );
        }
        return true;
    }
    const qint64 credit = job->clipCredit.value( clip, 0 );
    if( kind == QLatin1String("frame") )
    {
        const qint64 done = eventNumber( event.value( QStringLiteral("frame") ), 0 );
        const qint64 total = eventNumber( event.value( QStringLiteral("total") ), 0 );
        job->clipDone.insert( clip, credit + done );
        if( total > 0 ) job->clipTotal.insert( clip, credit + total );
        job->clipProcessed.insert( clip, qMax<qint64>( 0, done ) );
        refreshTotals( job );

        /* sol r6 A5: the rate counts frames processed in this run. A resume credit is work done by an earlier
         * run, so it counts toward progress (framesDone) but never toward the speed. r4 B3 (adversary r2 A2): nor
         * does a clip RESUME found already complete (DONE skipped=N, no credit field): the rate sums only what
         * this run's FRAME events reported, never framesDone minus the credits. */
        qint64 processed = 0;
        for( qint64 v : job->clipProcessed ) processed += v;
        if( ms >= 0 )
        {
            if( job->rateStartMs < 0 )
            {
                job->rateStartMs = ms;
                job->rateStartFrames = processed;
            }
            else if( ms > job->rateStartMs )
            {
                job->fps = ( processed - job->rateStartFrames ) * 1000.0 / double( ms - job->rateStartMs );
                job->etaMs = -1; /* no rate (fps 0): no ETA */
                refreshEta( job ); /* r2 (sol B4): the one ETA rule */
            }
        }
        return true;
    }
    if( kind == QLatin1String("done") )
    {
        const qint64 exported = eventNumber( event.value( QStringLiteral("exported") ), 0 );
        const qint64 skipped = eventNumber( event.value( QStringLiteral("skipped") ), 0 );
        if( exported + skipped > 0 )
        {
            job->clipDone.insert( clip, credit + exported + skipped );
            job->clipTotal.insert( clip, credit + exported + skipped );
        }
        refreshTotals( job ); /* adversary df68a662 A1: a clip settled by DONE alone (no FRAME) counts at once */
        return true;
    }
    if( kind == QLatin1String("fail") )
    {
        job->message = event.value( QStringLiteral("error") ).toString();
        /* sol r7b A5: frame events are provisional (the async CDNG writer reports a frame when it is queued, a
         * rendered export when it is piped to ffmpeg). The FAIL line carries what was committed, so it settles
         * the clip at that count, plus any resume credit. */
        const QJsonValue exportedValue = event.value( QStringLiteral("exported") );
        if( exportedValue.isDouble() )
        {
            const qint64 exported = qMax<qint64>( 0, eventNumber( exportedValue, 0 ) );
            job->clipDone.insert( clip, credit + exported );
            refreshTotals( job ); /* adversary df68a662 A1 sibling: the total follows too */
        }
        return true;
    }
    if( kind == QLatin1String("error") )
    {
        job->message = event.value( QStringLiteral("message") ).toString();
        return true;
    }
    return false;
}

void BatchJobStore::settleUncommitted( QueuedJob *job )
{
    /* r4 B4 (adversary r2 A4, sol r3 B4): FILE; FRAME 1/1; crash with no DNG written must read 0 frames, not 1 (and
     * not a 100% queue). Keys are the clip occurrences (or names) clipDone already uses. */
    bool changed = false;
    /* r5 A1 sibling: a clip with a resume credit is counted even when no event put it in clipDone */
    for( auto it = job->clipCredit.constBegin(); it != job->clipCredit.constEnd(); ++it )
    {
        if( !job->clipDone.contains( it.key() ) )
        {
            job->clipDone.insert( it.key(), it.value() );
            changed = true;
        }
    }
    for( auto it = job->clipDone.begin(); it != job->clipDone.end(); ++it )
    {
        if( job->clipSettled.contains( it.key() ) ) continue;
        const qint64 committed = job->clipCredit.value( it.key(), 0 );
        if( it.value() != committed )
        {
            it.value() = committed;
            changed = true;
        }
    }
    job->clipProcessed.clear();
    job->clipOpen = false;
    if( changed || !job->clipDone.isEmpty() ) refreshTotals( job );
}

qint64 BatchJobStore::cumulativeFramesTotal( const QList<QueuedJob> &jobs )
{
    qint64 total = 0;
    for( const QueuedJob &q : jobs )
    {
        if( q.state == QueuedJobState::Cancelled ) continue;
        /* sol r6 A6: a failed job is settled at the frames it exported; the rest of its estimate is neither
         * done nor still to come */
        if( q.state == QueuedJobState::Failed ) total += q.framesDone;
        else total += qMax( q.framesTotal, q.framesDone );
    }
    return total;
}

qint64 BatchJobStore::cumulativeFramesDone( const QList<QueuedJob> &jobs )
{
    qint64 done = 0;
    for( const QueuedJob &q : jobs )
    {
        if( q.state == QueuedJobState::Cancelled ) continue;
        if( q.state == QueuedJobState::Done ) done += qMax( q.framesTotal, q.framesDone );
        else done += q.framesDone; /* sol r6 A6: a failed job counts only the frames it exported */
    }
    return done;
}

double BatchJobStore::frameFraction( const QueuedJob &job )
{
    if( job.state == QueuedJobState::Done ) return 1.0;
    /* r8 (adversary 15437f24 A3): no total, or fewer than the frames done, is an unknown total, never 100% */
    if( job.framesTotal <= 0 || job.framesTotal < job.framesDone ) return -1.0;
    return double( job.framesDone ) / double( job.framesTotal );
}

double BatchJobStore::cumulativeFraction( const QList<QueuedJob> &jobs )
{
    /* r8 A3: a job still to finish whose total is unknown makes the queue's fraction unknown too */
    for( const QueuedJob &q : jobs )
        if( !isFinished( q.state ) && frameFraction( q ) < 0.0 ) return -1.0;
    const qint64 total = cumulativeFramesTotal( jobs );
    if( total <= 0 ) return 0.0;
    const double f = double( cumulativeFramesDone( jobs ) ) / double( total );
    return f < 0.0 ? 0.0 : ( f > 1.0 ? 1.0 : f );
}

qint64 BatchJobStore::cumulativeEtaMs( const QList<QueuedJob> &jobs )
{
    double fps = 0.0;
    for( const QueuedJob &q : jobs ) if( q.state == QueuedJobState::Running ) fps += q.fps;
    if( fps <= 0.0 || cumulativeFraction( jobs ) < 0.0 ) return -1;
    const qint64 remaining = cumulativeFramesTotal( jobs ) - cumulativeFramesDone( jobs );
    return remaining <= 0 ? 0 : boundedMs( remaining * 1000.0 / fps );
}
