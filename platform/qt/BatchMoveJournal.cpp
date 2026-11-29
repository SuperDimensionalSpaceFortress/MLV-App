/* IN-APP-BATCH-ORCHESTRATOR-PARITY-1: the move journal (see BatchMoveJournal.h for the rules and the
 * orchestrator files they came from).
 *
 * Why append + sync instead of AtomicFileReplace::writeAtomically. The orchestrator rewrites one JSON
 * document through a temporary file after every step (Services/MoveJournalService.cs, WriteDocument with
 * File.Replace). writeAtomically would port that faithfully and is crash-safe, but every step would rewrite
 * the whole journal, and on Windows the replace can fail while an indexer or antivirus holds the old file,
 * which would stop a move half way for a reason unrelated to the footage. An append-only log only ever adds
 * bytes: the intent for a step is synced to disk before the step starts, a crash can tear at most the last
 * line, and the reader ignores a torn last line. The physical state on disk (which of source, destination,
 * partial copy exists) is the final word at repair time; the journal says which files belong to the set,
 * where they were going, and whether a copy (as opposed to an atomic rename) was in flight. */

#include "BatchMoveJournal.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonParseError>
#include <QStorageInfo>
#include <QSysInfo>
#include <QUuid>

#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <io.h>
#else
#include <cerrno>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace {

constexpr qint64 kChunkBytes = 8 * 1024 * 1024;

Qt::CaseSensitivity pathCase()
{
#ifdef Q_OS_WIN
    return Qt::CaseInsensitive;
#else
    return Qt::CaseSensitive;
#endif
}

bool samePath( const QString &a, const QString &b )
{
    if( a.isEmpty() || b.isEmpty() ) return false;
    return QDir::cleanPath( QFileInfo( a ).absoluteFilePath() )
               .compare( QDir::cleanPath( QFileInfo( b ).absoluteFilePath() ), pathCase() ) == 0;
}

/* Flush the OS cache for this file to the device. A record that is not durable must not be trusted. */
bool syncToDisk( QFile &file )
{
    if( !file.flush() ) return false;
    const int fd = file.handle();
    if( fd < 0 ) return false;
#ifdef Q_OS_WIN
    return _commit( fd ) == 0;
#else
    return ::fsync( fd ) == 0;
#endif
}

/* MoveJournalService.cs, MakeSafeFileName: invalid file-name characters become '_', at most 80 chars. */
QString makeSafeFileName( const QString &value )
{
    QString result = value;
    for( int i = 0; i < result.size(); ++i )
    {
        const QChar c = result.at( i );
        if( c.unicode() < 32 || QStringLiteral("<>:\"/\\|?*").contains( c ) ) result[i] = QLatin1Char('_');
    }
    return result.left( 80 );
}

QString phaseName( BatchJournalPhase phase )
{
    return phase == BatchJournalPhase::Forward ? QStringLiteral("forward") : QStringLiteral("rollback");
}

BatchJournalTerminal terminalFromName( const QString &name )
{
    if( name == QLatin1String("committed") )       return BatchJournalTerminal::Committed;
    if( name == QLatin1String("rolled-back") )     return BatchJournalTerminal::RolledBack;
    if( name == QLatin1String("needs-attention") ) return BatchJournalTerminal::NeedsAttention;
    if( name == QLatin1String("acknowledged") )    return BatchJournalTerminal::Acknowledged;
    return BatchJournalTerminal::None;
}

QString fileName( const QString &path )
{
    return QFileInfo( path ).fileName();
}

} // namespace

/* ---- BatchRealFileOps ------------------------------------------------------------------------------- */

bool BatchRealFileOps::exists( const QString &path )
{
    return !path.isEmpty() && QFileInfo::exists( path );
}

qint64 BatchRealFileOps::size( const QString &path )
{
    const QFileInfo info( path );
    return info.exists() ? info.size() : -1;
}

bool BatchRealFileOps::mkpath( const QString &dir )
{
    return !dir.isEmpty() && QDir().mkpath( dir );
}

QStringList BatchRealFileOps::listFiles( const QString &dir )
{
    QStringList out;
    const QFileInfoList entries = QDir( dir ).entryInfoList( QDir::Files | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot );
    for( const QFileInfo &info : entries ) out << info.absoluteFilePath();
    return out;
}

bool BatchRealFileOps::sameVolume( const QString &dirA, const QString &dirB )
{
    /* FileMovementService.cs, IsSameVolume compares path roots. A root comparison misses mounted folders and
     * SUBST drives, so ask the storage layer; when it cannot say, report "different" so the verified copy
     * path is used (a wrong "different" costs time, a wrong "same" is caught by the native rename failing). */
    const QStorageInfo a( dirA );
    const QStorageInfo b( dirB );
    if( !a.isValid() || !a.isReady() || !b.isValid() || !b.isReady() ) return false;
    return a.device() == b.device() && a.rootPath().compare( b.rootPath(), pathCase() ) == 0;
}

bool BatchRealFileOps::renameNoReplace( const QString &from, const QString &to, QString *error )
{
    /* Not QFile::rename: when the native rename fails it silently falls back to an unverified copy. */
#ifdef Q_OS_WIN
    const std::wstring src = QDir::toNativeSeparators( from ).toStdWString();
    const std::wstring dst = QDir::toNativeSeparators( to ).toStdWString();
    /* No MOVEFILE_REPLACE_EXISTING (refuse to overwrite), no MOVEFILE_COPY_ALLOWED (same volume only). */
    if( ::MoveFileExW( src.c_str(), dst.c_str(), MOVEFILE_WRITE_THROUGH ) ) return true;
    if( error ) *error = qt_error_string( static_cast<int>( ::GetLastError() ) );
    return false;
#else
    const QByteArray src = QFile::encodeName( from );
    const QByteArray dst = QFile::encodeName( to );
    /* link() fails with EEXIST when the name is taken, so it is a no-replace rename on one file system. */
    if( ::link( src.constData(), dst.constData() ) == 0 )
    {
        if( ::unlink( src.constData() ) == 0 ) return true;
        const int err = errno;
        ::unlink( dst.constData() ); /* the second name of the same file; the original name still holds it */
        if( error ) *error = qt_error_string( err );
        return false;
    }
    const int err = errno;
    if( err == EEXIST || err == EXDEV || err == ENOENT || err == EACCES )
    {
        if( error ) *error = qt_error_string( err );
        return false;
    }
    /* File systems without hard links (FAT, exFAT camera media): check, then rename. */
    struct stat st;
    if( ::lstat( dst.constData(), &st ) == 0 )
    {
        if( error ) *error = QStringLiteral("destination already exists");
        return false;
    }
    if( ::rename( src.constData(), dst.constData() ) == 0 ) return true;
    if( error ) *error = qt_error_string( errno );
    return false;
#endif
}

bool BatchRealFileOps::copyNoReplace( const QString &from, const QString &to, QString *error )
{
    QFile in( from );
    if( !in.open( QIODevice::ReadOnly ) )
    {
        if( error ) *error = in.errorString();
        return false;
    }
    QFile out( to );
    if( !out.open( QIODevice::WriteOnly | QIODevice::NewOnly ) )
    {
        if( error ) *error = out.errorString();
        return false; /* not ours: it existed, or could not be created */
    }
    bool ok = true;
    QString why;
    while( ok && !in.atEnd() )
    {
        const QByteArray chunk = in.read( kChunkBytes );
        if( chunk.isEmpty() && !in.atEnd() ) { ok = false; why = in.errorString(); break; }
        if( out.write( chunk ) != chunk.size() ) { ok = false; why = out.errorString(); }
    }
    if( ok && !syncToDisk( out ) ) { ok = false; why = QStringLiteral("could not flush the copy to disk"); }
    if( ok ) out.setFileTime( in.fileTime( QFileDevice::FileModificationTime ), QFileDevice::FileModificationTime );
    out.close();
    if( !ok )
    {
        QFile::remove( to ); /* created by this call (NewOnly); the original is untouched */
        if( error ) *error = why;
    }
    return ok;
}

bool BatchRealFileOps::filesEqual( const QString &a, const QString &b, QString *error )
{
    QFile fa( a );
    QFile fb( b );
    if( !fa.open( QIODevice::ReadOnly ) ) { if( error ) *error = fa.errorString(); return false; }
    if( !fb.open( QIODevice::ReadOnly ) ) { if( error ) *error = fb.errorString(); return false; }
    if( fa.size() != fb.size() )
    {
        if( error ) *error = QStringLiteral("sizes differ (%1 vs %2 bytes)").arg( fa.size() ).arg( fb.size() );
        return false;
    }
    while( !fa.atEnd() )
    {
        const QByteArray ca = fa.read( kChunkBytes );
        const QByteArray cb = fb.read( kChunkBytes );
        if( ca.isEmpty() || ca != cb )
        {
            if( error ) *error = QStringLiteral("contents differ");
            return false;
        }
    }
    return true;
}

bool BatchRealFileOps::remove( const QString &path, QString *error )
{
    QFile f( path );
    if( f.remove() ) return true;
    if( error ) *error = f.errorString();
    return false;
}

/* ---- BatchMoveJournal: writing ---------------------------------------------------------------------- */

QString BatchMoveJournal::partialSuffix()
{
    return QStringLiteral(".batch-partial");
}

QString BatchMoveJournal::journalNameFilter()
{
    return QStringLiteral("move-journal-*.jsonl");
}

BatchMoveJournal::BatchMoveJournal( BatchFileOps &ops )
    : m_ops( ops )
{
}

BatchMoveJournal::~BatchMoveJournal()
{
    delete m_file;
}

bool BatchMoveJournal::isOpen() const
{
    return m_file && m_file->isOpen();
}

bool BatchMoveJournal::begin( const QString &journalDir, const QString &baseName, const QString &operation,
                              const QString &outcome, const QString &destinationFolder,
                              const QList<BatchJournalFile> &files, QString *error )
{
    if( journalDir.isEmpty() )
    {
        if( error ) *error = QStringLiteral("no move journal folder");
        return false;
    }
    if( !QDir().mkpath( journalDir ) )
    {
        if( error ) *error = QStringLiteral("cannot create the move journal folder %1").arg( journalDir );
        return false;
    }
    const QString id = QUuid::createUuid().toString( QUuid::Id128 );
    const QString name = QStringLiteral("move-journal-%1-%2-%3.jsonl")
                             .arg( QDateTime::currentDateTime().toString( QStringLiteral("yyyyMMdd-HHmmss-zzz") ),
                                   makeSafeFileName( baseName.isEmpty() ? QStringLiteral("clip") : baseName ),
                                   id.left( 8 ) );
    delete m_file;
    m_path = QDir( journalDir ).filePath( name );
    m_file = new QFile( m_path );
    m_healthy = true;
    if( !m_file->open( QIODevice::WriteOnly | QIODevice::Append | QIODevice::NewOnly | QIODevice::Unbuffered ) )
    {
        if( error ) *error = QStringLiteral("cannot create the move journal %1: %2").arg( m_path, m_file->errorString() );
        m_healthy = false;
        return false;
    }

    QJsonArray list;
    for( const BatchJournalFile &f : files )
    {
        QJsonObject o;
        o.insert( QStringLiteral("src"), f.source );
        o.insert( QStringLiteral("dst"), f.destination );
        o.insert( QStringLiteral("size"), static_cast<double>( f.size ) );
        list.append( o );
    }
    QJsonObject record;
    record.insert( QStringLiteral("t"), QStringLiteral("begin") );
    record.insert( QStringLiteral("schema"), QLatin1String( kSchema ) );
    record.insert( QStringLiteral("journal"), id );
    record.insert( QStringLiteral("machine"), QSysInfo::machineHostName() );
    record.insert( QStringLiteral("base"), baseName );
    record.insert( QStringLiteral("op"), operation );
    record.insert( QStringLiteral("outcome"), outcome );
    record.insert( QStringLiteral("dest"), destinationFolder );
    record.insert( QStringLiteral("files"), list );
    return append( record, error );
}

bool BatchMoveJournal::reopen( const QString &path, QString *error )
{
    delete m_file;
    m_path = path;
    m_file = new QFile( m_path );
    m_healthy = true;
    if( !m_file->open( QIODevice::WriteOnly | QIODevice::Append | QIODevice::ExistingOnly | QIODevice::Unbuffered ) )
    {
        if( error ) *error = QStringLiteral("cannot reopen the move journal %1: %2").arg( m_path, m_file->errorString() );
        m_healthy = false;
        return false;
    }
    return true;
}

bool BatchMoveJournal::append( QJsonObject record, QString *error )
{
    record.insert( QStringLiteral("at"), QDateTime::currentDateTimeUtc().toString( Qt::ISODateWithMs ) );
    QByteArray line = QJsonDocument( record ).toJson( QJsonDocument::Compact );
    line.append( '\n' );
    if( !isOpen() || m_file->write( line ) != line.size() || !syncToDisk( *m_file ) )
    {
        m_healthy = false;
        if( error ) *error = QStringLiteral("the move journal %1 could not be written").arg( m_path );
        return false;
    }
    return true;
}

bool BatchMoveJournal::markFailed( int index, BatchJournalPhase phase, const QString &why )
{
    QJsonObject r;
    r.insert( QStringLiteral("t"), QStringLiteral("fail") );
    r.insert( QStringLiteral("i"), index );
    r.insert( QStringLiteral("phase"), phaseName( phase ) );
    r.insert( QStringLiteral("error"), why );
    return append( r, nullptr );
}

bool BatchMoveJournal::markRollbackBegin( const QString &reason )
{
    QJsonObject r;
    r.insert( QStringLiteral("t"), QStringLiteral("rollback-begin") );
    r.insert( QStringLiteral("reason"), reason );
    return append( r, nullptr );
}

bool BatchMoveJournal::finish( BatchJournalTerminal terminal, const QString &note )
{
    QJsonObject r;
    r.insert( QStringLiteral("t"), QStringLiteral("end") );
    r.insert( QStringLiteral("result"), terminalName( terminal ) );
    if( !note.isEmpty() ) r.insert( QStringLiteral("note"), note );
    return append( r, nullptr );
}

BatchTransferResult BatchMoveJournal::transfer( int index, const QString &from, const QString &to,
                                                BatchJournalPhase phase, bool *usedCopy, QString *error )
{
    const bool copy = !m_ops.sameVolume( QFileInfo( from ).absolutePath(), QFileInfo( to ).absolutePath() );
    if( usedCopy ) *usedCopy = copy;
    const QString partial = to + partialSuffix();

    QJsonObject intent;
    intent.insert( QStringLiteral("t"), QStringLiteral("intent") );
    intent.insert( QStringLiteral("step"), QStringLiteral("move") );
    intent.insert( QStringLiteral("i"), index );
    intent.insert( QStringLiteral("phase"), phaseName( phase ) );
    intent.insert( QStringLiteral("mode"), copy ? QStringLiteral("copy") : QStringLiteral("rename") );
    intent.insert( QStringLiteral("from"), from );
    intent.insert( QStringLiteral("to"), to );
    if( copy ) intent.insert( QStringLiteral("partial"), partial );
    QString e;
    if( !append( intent, &e ) )
    {
        /* Nothing moves without a durable intent. */
        if( error ) *error = e;
        return BatchTransferResult::NotMoved;
    }

    auto failed = [&]( const QString &why ) {
        markFailed( index, phase, why );
        if( error ) *error = why;
        return BatchTransferResult::NotMoved;
    };

    if( !m_ops.exists( from ) ) return failed( QStringLiteral("%1 is no longer there").arg( fileName( from ) ) );
    if( m_ops.exists( to ) )
        return failed( QStringLiteral("%1 already exists in %2; nothing was overwritten")
                           .arg( fileName( to ), QFileInfo( to ).absolutePath() ) );

    if( !copy )
    {
        if( !m_ops.renameNoReplace( from, to, &e ) )
            return failed( QStringLiteral("could not move %1: %2").arg( fileName( from ), e ) );
    }
    else
    {
        QString ignored;
        if( m_ops.exists( partial ) )
            return failed( QStringLiteral("a partial copy %1 from an earlier attempt is in the way").arg( partial ) );
        if( !m_ops.copyNoReplace( from, partial, &e ) )
            return failed( QStringLiteral("could not copy %1: %2").arg( fileName( from ), e ) );
        if( !m_ops.filesEqual( from, partial, &e ) )
        {
            m_ops.remove( partial, &ignored );
            return failed( QStringLiteral("the copy of %1 did not match the original (%2)").arg( fileName( from ), e ) );
        }
        if( !m_ops.renameNoReplace( partial, to, &e ) )
        {
            m_ops.remove( partial, &ignored );
            return failed( QStringLiteral("could not finish the copy of %1: %2").arg( fileName( from ), e ) );
        }
        if( !m_ops.remove( from, &e ) )
        {
            /* Both copies are verified identical. Withdraw ours so the set stays in one place. */
            QString e2;
            if( m_ops.remove( to, &e2 ) )
                return failed( QStringLiteral("copied %1 but could not remove the original (%2); the copy was withdrawn")
                                   .arg( fileName( from ), e ) );
            const QString why = QStringLiteral("copied %1 but could not remove the original (%2) or the copy (%3); "
                                               "both identical copies remain").arg( fileName( from ), e, e2 );
            markFailed( index, phase, why );
            if( error ) *error = why;
            return BatchTransferResult::BothRemain;
        }
    }

    QJsonObject done;
    done.insert( QStringLiteral("t"), QStringLiteral("done") );
    done.insert( QStringLiteral("step"), QStringLiteral("move") );
    done.insert( QStringLiteral("i"), index );
    done.insert( QStringLiteral("phase"), phaseName( phase ) );
    append( done, nullptr ); /* the move happened; if this line is lost, physical state says so at repair */
    return BatchTransferResult::Moved;
}

bool BatchMoveJournal::removeDuplicate( int index, const QString &victim, const QString &keep, QString *error )
{
    QJsonObject intent;
    intent.insert( QStringLiteral("t"), QStringLiteral("intent") );
    intent.insert( QStringLiteral("step"), QStringLiteral("dedupe") );
    intent.insert( QStringLiteral("i"), index );
    intent.insert( QStringLiteral("remove"), victim );
    intent.insert( QStringLiteral("keep"), keep );
    QString e;
    if( !append( intent, &e ) ) { if( error ) *error = e; return false; }
    if( !m_ops.exists( keep ) || !m_ops.filesEqual( victim, keep, &e ) )
    {
        const QString why = QStringLiteral("%1 and %2 are not proven identical (%3); both kept")
                                .arg( victim, keep, e.isEmpty() ? QStringLiteral("missing") : e );
        markFailed( index, BatchJournalPhase::Rollback, why );
        if( error ) *error = why;
        return false;
    }
    if( !m_ops.remove( victim, &e ) )
    {
        const QString why = QStringLiteral("could not remove the duplicate %1: %2").arg( victim, e );
        markFailed( index, BatchJournalPhase::Rollback, why );
        if( error ) *error = why;
        return false;
    }
    QJsonObject done;
    done.insert( QStringLiteral("t"), QStringLiteral("done") );
    done.insert( QStringLiteral("step"), QStringLiteral("dedupe") );
    done.insert( QStringLiteral("i"), index );
    append( done, nullptr );
    return true;
}

bool BatchMoveJournal::discardPartial( int index, const QString &partial, const QString &original, QString *error )
{
    QJsonObject intent;
    intent.insert( QStringLiteral("t"), QStringLiteral("intent") );
    intent.insert( QStringLiteral("step"), QStringLiteral("discard-partial") );
    intent.insert( QStringLiteral("i"), index );
    intent.insert( QStringLiteral("remove"), partial );
    intent.insert( QStringLiteral("original"), original );
    QString e;
    if( !append( intent, &e ) ) { if( error ) *error = e; return false; }
    if( !m_ops.exists( original ) )
    {
        if( error ) *error = QStringLiteral("the original of %1 is gone; the partial copy was kept").arg( partial );
        return false;
    }
    if( !m_ops.remove( partial, &e ) ) { if( error ) *error = e; return false; }
    QJsonObject done;
    done.insert( QStringLiteral("t"), QStringLiteral("done") );
    done.insert( QStringLiteral("step"), QStringLiteral("discard-partial") );
    done.insert( QStringLiteral("i"), index );
    append( done, nullptr );
    return true;
}

bool BatchMoveJournal::rollBack( const QList<BatchJournalFile> &files, int lastIndex, const QVector<bool> &copied,
                                 QVector<BatchFileMoveStatus> *status, QStringList *errors )
{
    bool allBack = true;
    for( int i = qMin( lastIndex, static_cast<int>( files.size() ) - 1 ); i >= 0; --i )
    {
        const BatchJournalFile &f = files.at( i );
        if( samePath( f.source, f.destination ) ) continue;
        BatchFileMoveStatus &st = ( *status )[i];
        const bool atSource = m_ops.exists( f.source );
        const bool atDest = m_ops.exists( f.destination );
        if( st != BatchFileMoveStatus::Moved )
        {
            /* Never moved by this batch: its original is where it was; a destination file is not ours. */
            if( atSource ) continue;
            st = BatchFileMoveStatus::RollbackFailed;
            if( errors ) *errors << QStringLiteral("%1 is not in %2").arg( fileName( f.source ), QFileInfo( f.source ).absolutePath() );
            allBack = false;
            continue;
        }
        QString e;
        if( atSource && !atDest )
        {
            st = BatchFileMoveStatus::RolledBack;
        }
        else if( !atSource && atDest )
        {
            const BatchTransferResult r = transfer( i, f.destination, f.source, BatchJournalPhase::Rollback, nullptr, &e );
            if( r == BatchTransferResult::Moved ) st = BatchFileMoveStatus::RolledBack;
            else
            {
                st = r == BatchTransferResult::BothRemain ? BatchFileMoveStatus::RollbackSkipped : BatchFileMoveStatus::RollbackFailed;
                if( errors ) *errors << e;
                allBack = false;
            }
        }
        else if( atSource && atDest && i < copied.size() && copied.at( i )
                 && removeDuplicate( i, f.destination, f.source, &e ) )
        {
            st = BatchFileMoveStatus::RolledBack;
        }
        else if( atSource && atDest )
        {
            st = BatchFileMoveStatus::RollbackSkipped;
            if( errors ) *errors << ( e.isEmpty() ? QStringLiteral("%1 is in both folders; both kept").arg( fileName( f.source ) ) : e );
            allBack = false;
        }
        else
        {
            st = BatchFileMoveStatus::RollbackFailed;
            if( errors ) *errors << QStringLiteral("%1 is missing from both folders").arg( fileName( f.source ) );
            allBack = false;
        }
    }
    return allBack;
}

/* ---- BatchMoveJournal: reading and startup repair --------------------------------------------------- */

BatchJournalRead BatchMoveJournal::read( const QString &path )
{
    BatchJournalRead r;
    r.path = path;
    QFile file( path );
    if( !file.open( QIODevice::ReadOnly ) )
    {
        r.error = file.errorString();
        return r;
    }
    const QList<QByteArray> raw = file.readAll().split( '\n' );
    QList<QByteArray> lines;
    for( const QByteArray &l : raw ) if( !l.trimmed().isEmpty() ) lines << l;

    bool sawBegin = false;
    bool damaged = false;
    for( int k = 0; k < lines.size(); ++k )
    {
        QJsonParseError pe;
        const QJsonDocument doc = QJsonDocument::fromJson( lines.at( k ), &pe );
        if( !doc.isObject() )
        {
            if( k == lines.size() - 1 ) break; /* torn last line: the step it announced never ran */
            damaged = true;
            r.error = QStringLiteral("line %1 is damaged").arg( k + 1 );
            continue; /* keep scanning only to see an acknowledgement */
        }
        const QJsonObject o = doc.object();
        const QString t = o.value( QStringLiteral("t") ).toString();
        if( t == QLatin1String("end") )
        {
            const BatchJournalTerminal term = terminalFromName( o.value( QStringLiteral("result") ).toString() );
            if( damaged && term != BatchJournalTerminal::Acknowledged ) continue;
            r.terminal = term;
            continue;
        }
        if( damaged ) continue;
        if( k == 0 )
        {
            if( t != QLatin1String("begin") || o.value( QStringLiteral("schema") ).toString() != QLatin1String( kSchema ) )
            {
                damaged = true;
                r.error = QStringLiteral("not a move journal of schema %1").arg( QLatin1String( kSchema ) );
                continue;
            }
            sawBegin = true;
            r.journalId = o.value( QStringLiteral("journal") ).toString();
            r.baseName = o.value( QStringLiteral("base") ).toString();
            r.operation = o.value( QStringLiteral("op") ).toString();
            r.outcome = o.value( QStringLiteral("outcome") ).toString();
            r.destinationFolder = o.value( QStringLiteral("dest") ).toString();
            const QJsonArray list = o.value( QStringLiteral("files") ).toArray();
            for( const QJsonValue &v : list )
            {
                const QJsonObject fo = v.toObject();
                BatchJournalFile f;
                f.source = fo.value( QStringLiteral("src") ).toString();
                f.destination = fo.value( QStringLiteral("dst") ).toString();
                f.size = static_cast<qint64>( fo.value( QStringLiteral("size") ).toDouble( -1 ) );
                if( f.source.isEmpty() || f.destination.isEmpty() )
                {
                    damaged = true;
                    r.error = QStringLiteral("a file record has no source or destination");
                }
                r.files << f;
            }
            r.forwardCopyIntent = QVector<bool>( r.files.size(), false );
            r.rollbackCopyIntent = QVector<bool>( r.files.size(), false );
            continue;
        }
        if( t == QLatin1String("rollback-begin") ) r.rollbackBegun = true;
        if( t == QLatin1String("intent") && o.value( QStringLiteral("step") ).toString() == QLatin1String("move")
            && o.value( QStringLiteral("mode") ).toString() == QLatin1String("copy") )
        {
            const int i = o.value( QStringLiteral("i") ).toInt( -1 );
            if( i < 0 || i >= r.files.size() ) { damaged = true; r.error = QStringLiteral("a record names an unknown file"); continue; }
            if( o.value( QStringLiteral("phase") ).toString() == QLatin1String("rollback") ) r.rollbackCopyIntent[i] = true;
            else r.forwardCopyIntent[i] = true;
        }
    }
    if( !sawBegin && !damaged && lines.size() <= 1 )
    {
        /* Empty, or only a torn begin record: the begin is synced before the first move, so nothing moved. */
        r.readable = true;
        return r;
    }
    if( !sawBegin && r.error.isEmpty() ) r.error = QStringLiteral("the journal has no begin record");
    r.readable = sawBegin && !damaged;
    return r;
}

QStringList BatchMoveJournal::listJournals( const QString &journalDir )
{
    QStringList out;
    QDir dir( journalDir );
    const QStringList names = dir.entryList( QStringList() << journalNameFilter(), QDir::Files, QDir::Name );
    for( const QString &n : names ) out << dir.filePath( n );
    return out;
}

namespace {

enum class RepairFileState { AtSource, AtDestination, Duplicate, Same };

BatchRepairItem repairOne( const BatchJournalRead &r, BatchFileOps &ops )
{
    BatchRepairItem item;
    item.journalPath = r.path;
    item.baseName = r.baseName.isEmpty() ? QFileInfo( r.path ).completeBaseName() : r.baseName;
    const QString clip = item.baseName;

    if( !r.readable )
    {
        item.action = BatchRepairAction::NeedsAttention;
        item.summary = QStringLiteral("The move record %1 could not be read (%2). No files were touched. Check the clip's "
                                      "source folder and %3 before running it again.")
                           .arg( r.path, r.error, r.destinationFolder.isEmpty() ? QStringLiteral("its outcome folder") : r.destinationFolder );
        return item;
    }
    if( r.terminal == BatchJournalTerminal::NeedsAttention )
    {
        item.action = BatchRepairAction::StillNeedsAttention;
        item.summary = QStringLiteral("%1 still needs you: an earlier move left its files split or doubled. "
                                      "See %2.").arg( clip, r.path );
        return item;
    }

    /* Classify every file from what is on disk, touching nothing (StartupRecoveryRepairService.cs, BuildRepairPlan). */
    const int n = r.files.size();
    QVector<RepairFileState> state( n, RepairFileState::AtSource );
    QVector<bool> copied( n, false );
    struct Partial { int index; QString path; QString original; };
    QList<Partial> partials;
    QStringList problems;
    for( int i = 0; i < n; ++i )
    {
        const BatchJournalFile &f = r.files.at( i );
        copied[i] = r.forwardCopyIntent.value( i ) || r.rollbackCopyIntent.value( i );
        if( samePath( f.source, f.destination ) ) { state[i] = RepairFileState::Same; continue; }
        const QString fwdPartial = f.destination + BatchMoveJournal::partialSuffix();
        const QString rbPartial = f.source + BatchMoveJournal::partialSuffix();
        if( ops.exists( fwdPartial ) )
        {
            if( r.forwardCopyIntent.value( i ) && ops.exists( f.source ) ) partials << Partial{ i, fwdPartial, f.source };
            else problems << QStringLiteral("%1 has no original next to it").arg( fwdPartial );
        }
        if( ops.exists( rbPartial ) )
        {
            if( r.rollbackCopyIntent.value( i ) && ops.exists( f.destination ) ) partials << Partial{ i, rbPartial, f.destination };
            else problems << QStringLiteral("%1 has no original next to it").arg( rbPartial );
        }
        const bool s = ops.exists( f.source );
        const bool d = ops.exists( f.destination );
        QString e;
        if( s && !d ) state[i] = RepairFileState::AtSource;
        else if( !s && d ) state[i] = RepairFileState::AtDestination;
        else if( s && d && copied.at( i ) && ops.filesEqual( f.source, f.destination, &e ) ) state[i] = RepairFileState::Duplicate;
        else if( s && d ) problems << QStringLiteral("%1 is in both %2 and %3").arg( fileName( f.source ),
                                          QFileInfo( f.source ).absolutePath(), QFileInfo( f.destination ).absolutePath() );
        else problems << QStringLiteral("%1 is missing from both %2 and %3").arg( fileName( f.source ),
                                          QFileInfo( f.source ).absolutePath(), QFileInfo( f.destination ).absolutePath() );
    }

    BatchMoveJournal journal( ops );
    QString e;
    if( !journal.reopen( r.path, &e ) )
    {
        item.action = BatchRepairAction::NeedsAttention;
        item.summary = QStringLiteral("%1: an interrupted move was found but its record could not be reopened (%2). "
                                      "No files were touched.").arg( clip, e );
        return item;
    }
    if( n == 0 )
    {
        journal.finish( BatchJournalTerminal::RolledBack, QStringLiteral("interrupted before any file moved") );
        item.action = BatchRepairAction::RolledBack;
        item.summary = QStringLiteral("A move of %1 was interrupted before any file moved; nothing changed.").arg( clip );
        return item;
    }
    if( !problems.isEmpty() )
    {
        journal.finish( BatchJournalTerminal::NeedsAttention, problems.join( QStringLiteral("; ") ) );
        item.action = BatchRepairAction::NeedsAttention;
        item.summary = QStringLiteral("%1 was interrupted while moving and cannot be repaired automatically: %2. "
                                      "No files were touched. Put the clip's files back together in one folder "
                                      "before running it again.").arg( clip, problems.join( QStringLiteral("; ") ) );
        return item;
    }

    for( const Partial &p : partials )
    {
        if( !journal.discardPartial( p.index, p.path, p.original, &e ) )
        {
            journal.finish( BatchJournalTerminal::NeedsAttention, e );
            item.action = BatchRepairAction::NeedsAttention;
            item.summary = QStringLiteral("%1: a leftover partial copy could not be removed (%2). Nothing else was touched.").arg( clip, e );
            return item;
        }
    }

    QVector<BatchFileMoveStatus> status( n, BatchFileMoveStatus::NotStarted );
    for( int i = 0; i < n; ++i )
        if( state.at( i ) == RepairFileState::AtDestination || state.at( i ) == RepairFileState::Duplicate )
            status[i] = BatchFileMoveStatus::Moved;

    bool rollback = r.rollbackBegun;
    QString reason;
    int finishedHere = 0;
    if( !rollback )
    {
        /* Complete toward the destination (StartupRecoveryRepairService.cs, RepairToDestination). */
        for( int i = 0; i < n && !rollback; ++i )
        {
            const BatchJournalFile &f = r.files.at( i );
            if( state.at( i ) == RepairFileState::AtSource )
            {
                bool usedCopy = false;
                const BatchTransferResult t = journal.transfer( i, f.source, f.destination, BatchJournalPhase::Forward, &usedCopy, &e );
                if( t == BatchTransferResult::Moved ) { status[i] = BatchFileMoveStatus::Moved; copied[i] = copied.at( i ) || usedCopy; ++finishedHere; }
                else
                {
                    if( t == BatchTransferResult::BothRemain ) { status[i] = BatchFileMoveStatus::Moved; copied[i] = true; }
                    rollback = true;
                    reason = e;
                }
            }
            else if( state.at( i ) == RepairFileState::Duplicate )
            {
                if( journal.removeDuplicate( i, f.source, f.destination, &e ) ) ++finishedHere;
                else { rollback = true; reason = e; }
            }
        }
        if( !rollback )
        {
            journal.finish( BatchJournalTerminal::Committed, QStringLiteral("repaired at startup") );
            item.action = BatchRepairAction::Completed;
            item.summary = QStringLiteral("%1 was interrupted while moving to %2. The move was finished: %3 file(s) "
                                          "moved now, all %4 are together there.")
                               .arg( clip, r.destinationFolder ).arg( finishedHere ).arg( n );
            return item;
        }
        journal.markRollbackBegin( reason );
    }

    /* Undo: put every file back at its source (an interrupted rollback, or a repair that could not finish). */
    QStringList errors;
    if( journal.rollBack( r.files, n - 1, copied, &status, &errors ) )
    {
        journal.finish( BatchJournalTerminal::RolledBack, QStringLiteral("repaired at startup") );
        item.action = BatchRepairAction::RolledBack;
        item.summary = QStringLiteral("%1 was interrupted while moving to %2%3. All %4 file(s) were put back in the "
                                      "source folder; nothing was lost.")
                           .arg( clip, r.destinationFolder,
                                 reason.isEmpty() ? QString() : QStringLiteral(" and could not be finished (%1)").arg( reason ) )
                           .arg( n );
        return item;
    }
    journal.finish( BatchJournalTerminal::NeedsAttention, errors.join( QStringLiteral("; ") ) );
    item.action = BatchRepairAction::NeedsAttention;
    item.summary = QStringLiteral("%1 was interrupted while moving and could not be fully put back: %2. Do not run it "
                                  "again until its files are together in one folder.")
                       .arg( clip, errors.join( QStringLiteral("; ") ) );
    return item;
}

} // namespace

BatchRepairReport BatchMoveJournal::repairAll( const QString &journalDir, BatchFileOps &ops )
{
    BatchRepairReport report;
    const QStringList paths = listJournals( journalDir );
    report.journalsInspected = paths.size();
    int completed = 0;
    int rolledBack = 0;
    for( const QString &path : paths )
    {
        const BatchJournalRead r = read( path );
        if( r.terminal == BatchJournalTerminal::Committed || r.terminal == BatchJournalTerminal::RolledBack
            || r.terminal == BatchJournalTerminal::Acknowledged )
            continue;
        const BatchRepairItem item = repairOne( r, ops );
        if( item.action == BatchRepairAction::Completed ) ++completed;
        else if( item.action == BatchRepairAction::RolledBack ) ++rolledBack;
        else ++report.needsAttention;
        report.items << item;
    }
    if( !report.items.isEmpty() )
    {
        QStringList parts;
        if( completed ) parts << QStringLiteral("%1 interrupted move(s) finished").arg( completed );
        if( rolledBack ) parts << QStringLiteral("%1 put back where they started").arg( rolledBack );
        if( report.needsAttention ) parts << QStringLiteral("%1 need(s) you").arg( report.needsAttention );
        report.summary = QStringLiteral("File moves from the last session: %1.").arg( parts.join( QStringLiteral(", ") ) );
    }
    return report;
}

bool BatchMoveJournal::acknowledge( const QString &path, const QString &note, QString *error )
{
    BatchRealFileOps ops;
    BatchMoveJournal journal( ops );
    if( !journal.reopen( path, error ) ) return false;
    if( !journal.finish( BatchJournalTerminal::Acknowledged, note ) )
    {
        if( error ) *error = QStringLiteral("the move journal %1 could not be written").arg( path );
        return false;
    }
    return true;
}

QString BatchMoveJournal::terminalName( BatchJournalTerminal terminal )
{
    switch( terminal )
    {
    case BatchJournalTerminal::None:           return QString();
    case BatchJournalTerminal::Committed:      return QStringLiteral("committed");
    case BatchJournalTerminal::RolledBack:     return QStringLiteral("rolled-back");
    case BatchJournalTerminal::NeedsAttention: return QStringLiteral("needs-attention");
    case BatchJournalTerminal::Acknowledged:   return QStringLiteral("acknowledged");
    }
    return QString();
}

QString BatchMoveJournal::statusName( BatchFileMoveStatus status )
{
    switch( status )
    {
    case BatchFileMoveStatus::NotStarted:             return QStringLiteral("NotStarted");
    case BatchFileMoveStatus::Planned:                return QStringLiteral("Planned");
    case BatchFileMoveStatus::Moved:                  return QStringLiteral("Moved");
    case BatchFileMoveStatus::SkippedSameDestination: return QStringLiteral("SkippedSameDestination");
    case BatchFileMoveStatus::Failed:                 return QStringLiteral("Failed");
    case BatchFileMoveStatus::RolledBack:             return QStringLiteral("RolledBack");
    case BatchFileMoveStatus::RollbackSkipped:        return QStringLiteral("RollbackSkipped");
    case BatchFileMoveStatus::RollbackFailed:         return QStringLiteral("RollbackFailed");
    }
    return QString();
}
