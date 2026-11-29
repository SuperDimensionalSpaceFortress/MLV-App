/* IN-APP-BATCH-ORCHESTRATOR-PARITY-1: outcome routing of a clip's source files and the move journal behind it
 * (ported from MLV Batch Orchestrator Services/FileMovementService.cs, MoveJournalService.cs,
 * StartupRecoveryRepairService.cs, FolderScanner.cs).
 *
 *  - the whole set (main file + spans) moves to the outcome folder, on one volume and across volumes
 *    (copy, byte check, then remove the original);
 *  - a name already taken in the destination refuses the whole set and is never overwritten;
 *  - a failure on the 3rd file puts the first two back;
 *  - a crash mid-move is finished on restart; a crash mid-copy leaves a partial that is discarded and redone;
 *    a crash mid-rollback is rolled back on restart;
 *  - a layout that cannot be proven safe is left untouched for the operator, reported until acknowledged;
 *  - a span that appears before the move blocks it; one that appears during the move is reported and left;
 *  - a torn last journal line is ignored. */

#include "../common/minitest.h"

#include "../../platform/qt/BatchFileRouter.h"
#include "../../platform/qt/BatchMoveJournal.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QTemporaryDir>

#include <functional>
#include <string>

namespace {

struct SimulatedCrash {};

/* The real file system, with the ability to fail, crash on, or hook any single step (1-based call counts). */
class FakeOps : public BatchRealFileOps
{
public:
    bool forceCrossVolume = false;
    int failRenameAt = -1;
    int crashRenameAt = -1;
    int crashCopyAt = -1;
    int hookRenameAt = -1;
    std::function<void()> hook;
    int renames = 0;
    int copies = 0;

    bool sameVolume( const QString &a, const QString &b ) override
    {
        return forceCrossVolume ? false : BatchRealFileOps::sameVolume( a, b );
    }
    bool renameNoReplace( const QString &from, const QString &to, QString *error ) override
    {
        ++renames;
        if( renames == crashRenameAt ) throw SimulatedCrash();
        if( renames == failRenameAt )
        {
            if( error ) *error = QStringLiteral("simulated failure");
            return false;
        }
        const bool ok = BatchRealFileOps::renameNoReplace( from, to, error );
        if( renames == hookRenameAt && hook ) hook();
        return ok;
    }
    bool copyNoReplace( const QString &from, const QString &to, QString *error ) override
    {
        ++copies;
        if( copies == crashCopyAt )
        {
            QFile in( from );
            QFile out( to );
            if( in.open( QIODevice::ReadOnly ) && out.open( QIODevice::WriteOnly | QIODevice::NewOnly ) )
                out.write( in.read( in.size() / 2 ) ); /* half a copy, then the power goes */
            throw SimulatedCrash();
        }
        return BatchRealFileOps::copyNoReplace( from, to, error );
    }
};

QString mainName()
{
    return QStringLiteral("A001.") + QStringLiteral("ML") + QStringLiteral("V");
}

void writeFile( const QString &path, const QByteArray &bytes )
{
    QDir().mkpath( QFileInfo( path ).absolutePath() );
    QFile f( path );
    if( !f.open( QIODevice::WriteOnly ) ) ::minitest::fail( __FILE__, __LINE__, "cannot write test file" );
    f.write( bytes );
}

QByteArray readFile( const QString &path )
{
    QFile f( path );
    if( !f.open( QIODevice::ReadOnly ) ) return QByteArray();
    return f.readAll();
}

QByteArray content( const QString &name )
{
    return QByteArray( "footage of " ) + name.toUtf8() + QByteArray( 4096, 'x' );
}

struct Fixture
{
    QTemporaryDir dir;
    QString input;
    QString journal;
    BatchRouteRoots roots;
    QStringList names;

    Fixture()
    {
        input = dir.filePath( QStringLiteral("input") );
        journal = dir.filePath( QStringLiteral("journal") );
        roots.processed = dir.filePath( QStringLiteral("processed") );
        roots.failed = dir.filePath( QStringLiteral("failed") );
        roots.review = dir.filePath( QStringLiteral("review") );
        names << mainName() << QStringLiteral("A001.M00") << QStringLiteral("A001.M01");
        for( const QString &n : names ) writeFile( QDir( input ).filePath( n ), content( n ) );
    }
    QString in( const QString &n ) const { return QDir( input ).filePath( n ); }
    QString out( const QString &n ) const { return QDir( roots.processed ).filePath( n ); }
    BatchClipFileSet set() const { return BatchWatchRules::buildClipFileSet( in( mainName() ) ); }
    bool allIn( const QString &folder ) const
    {
        for( const QString &n : names )
            if( readFile( QDir( folder ).filePath( n ) ) != content( n ) ) return false;
        return true;
    }
    bool noneIn( const QString &folder ) const
    {
        for( const QString &n : names )
            if( QFile::exists( QDir( folder ).filePath( n ) ) ) return false;
        return true;
    }
    QString onlyJournal() const
    {
        const QStringList all = BatchMoveJournal::listJournals( journal );
        return all.size() == 1 ? all.first() : QString();
    }
};

int st( BatchRouteStatus s ) { return static_cast<int>( s ); }
int fs( BatchFileMoveStatus s ) { return static_cast<int>( s ); }
int ra( BatchRepairAction a ) { return static_cast<int>( a ); }
int term( BatchJournalTerminal t ) { return static_cast<int>( t ); }

} // namespace

TEST(BatchFileRouter, RoutesTheWholeSetToProcessed)
{
    Fixture fx;
    ASSERT_TRUE(fx.dir.isValid());
    BatchClipFileSet set = fx.set();
    ASSERT_EQ(2, set.spanPaths.size());

    BatchFileRouter router(fx.journal);
    const BatchRouteResult r = router.route(set, BatchRouteOutcome::Processed, fx.roots, QStringLiteral("worker_success"));
    ASSERT_EQ(st(BatchRouteStatus::Routed), st(r.status));
    ASSERT_TRUE(fx.allIn(fx.roots.processed));
    ASSERT_TRUE(fx.noneIn(fx.input));
    ASSERT_EQ(3, r.files.size());
    for (const BatchFileMoveResult &f : r.files) ASSERT_EQ(fs(BatchFileMoveStatus::Moved), fs(f.status));
    ASSERT_EQ(fx.out(mainName()).toStdString(), set.mainPath.toStdString());
    ASSERT_TRUE(!r.summary.isEmpty());

    const BatchJournalRead j = BatchMoveJournal::read(r.journalPath);
    ASSERT_TRUE(j.readable);
    ASSERT_EQ(term(BatchJournalTerminal::Committed), term(j.terminal));
    ASSERT_EQ(3, j.files.size());
    ASSERT_EQ(0, router.repairOnStart().items.size());
}

TEST(BatchFileRouter, CrossVolumeMoveCopiesVerifiesThenRemovesTheOriginal)
{
    Fixture fx;
    FakeOps ops;
    ops.forceCrossVolume = true;
    BatchClipFileSet set = fx.set();
    BatchFileRouter router(fx.journal, &ops);
    const BatchRouteResult r = router.route(set, BatchRouteOutcome::Review, fx.roots);
    ASSERT_EQ(st(BatchRouteStatus::Routed), st(r.status));
    ASSERT_TRUE(fx.allIn(fx.roots.review));
    ASSERT_TRUE(fx.noneIn(fx.input));
    ASSERT_EQ(3, ops.copies);
    for (const BatchFileMoveResult &f : r.files) ASSERT_TRUE(f.copied);
    const QStringList left = QDir(fx.roots.review).entryList(QDir::Files);
    ASSERT_EQ(3, left.size()); /* no partial copy left behind */
}

TEST(BatchFileRouter, CollisionNeverOverwritesAndMovesNothing)
{
    Fixture fx;
    const QByteArray theirs("someone else's file");
    writeFile(fx.out(QStringLiteral("A001.M01")), theirs);
    BatchClipFileSet set = fx.set();
    BatchFileRouter router(fx.journal);
    const BatchRouteResult r = router.route(set, BatchRouteOutcome::Processed, fx.roots);
    ASSERT_EQ(st(BatchRouteStatus::Blocked), st(r.status));
    ASSERT_TRUE(fx.allIn(fx.input));
    ASSERT_EQ(std::string(theirs.constData()), std::string(readFile(fx.out(QStringLiteral("A001.M01"))).constData()));
    ASSERT_TRUE(!QFile::exists(fx.out(mainName())));
    ASSERT_TRUE(!QFile::exists(fx.out(QStringLiteral("A001.M00"))));
    ASSERT_TRUE(r.summary.contains(QStringLiteral("already exists")));
    ASSERT_EQ(fx.in(mainName()).toStdString(), set.mainPath.toStdString());
}

TEST(BatchFileRouter, FailureOnTheThirdFileRollsBackTheFirstTwo)
{
    Fixture fx;
    FakeOps ops;
    ops.failRenameAt = 3;
    BatchClipFileSet set = fx.set();
    BatchFileRouter router(fx.journal, &ops);
    const BatchRouteResult r = router.route(set, BatchRouteOutcome::Failed, fx.roots);
    ASSERT_EQ(st(BatchRouteStatus::RolledBack), st(r.status));
    ASSERT_TRUE(fx.allIn(fx.input));
    ASSERT_TRUE(fx.noneIn(fx.roots.failed));
    ASSERT_EQ(fs(BatchFileMoveStatus::RolledBack), fs(r.files.at(0).status));
    ASSERT_EQ(fs(BatchFileMoveStatus::RolledBack), fs(r.files.at(1).status));
    ASSERT_EQ(fs(BatchFileMoveStatus::Failed), fs(r.files.at(2).status));
    ASSERT_EQ(5, ops.renames); /* two forward, the failed third, two back */
    ASSERT_EQ(term(BatchJournalTerminal::RolledBack), term(BatchMoveJournal::read(r.journalPath).terminal));
    ASSERT_EQ(fx.in(mainName()).toStdString(), set.mainPath.toStdString());
}

TEST(BatchFileRouter, CrashMidMoveIsFinishedOnRestart)
{
    Fixture fx;
    {
        FakeOps ops;
        ops.crashRenameAt = 3;
        BatchClipFileSet set = fx.set();
        BatchFileRouter router(fx.journal, &ops);
        bool crashed = false;
        try { router.route(set, BatchRouteOutcome::Processed, fx.roots); } catch (const SimulatedCrash &) { crashed = true; }
        ASSERT_TRUE(crashed);
    }
    ASSERT_TRUE(QFile::exists(fx.out(mainName())));
    ASSERT_TRUE(QFile::exists(fx.in(QStringLiteral("A001.M01"))));
    const QString path = fx.onlyJournal();
    ASSERT_TRUE(!path.isEmpty());
    ASSERT_EQ(term(BatchJournalTerminal::None), term(BatchMoveJournal::read(path).terminal));

    BatchFileRouter restarted(fx.journal);
    const BatchRepairReport report = restarted.repairOnStart();
    ASSERT_EQ(1, report.items.size());
    ASSERT_EQ(ra(BatchRepairAction::Completed), ra(report.items.at(0).action));
    ASSERT_EQ(0, report.needsAttention);
    ASSERT_TRUE(!report.summary.isEmpty());
    ASSERT_TRUE(fx.allIn(fx.roots.processed));
    ASSERT_TRUE(fx.noneIn(fx.input));
    ASSERT_EQ(term(BatchJournalTerminal::Committed), term(BatchMoveJournal::read(path).terminal));
    ASSERT_EQ(0, restarted.repairOnStart().items.size());
}

TEST(BatchFileRouter, CrashMidCrossVolumeCopyDiscardsThePartialAndFinishes)
{
    Fixture fx;
    {
        FakeOps ops;
        ops.forceCrossVolume = true;
        ops.crashCopyAt = 2;
        BatchClipFileSet set = fx.set();
        BatchFileRouter router(fx.journal, &ops);
        bool crashed = false;
        try { router.route(set, BatchRouteOutcome::Processed, fx.roots); } catch (const SimulatedCrash &) { crashed = true; }
        ASSERT_TRUE(crashed);
    }
    const QString partial = fx.out(QStringLiteral("A001.M00")) + BatchMoveJournal::partialSuffix();
    ASSERT_TRUE(QFile::exists(partial));
    ASSERT_TRUE(QFile::exists(fx.in(QStringLiteral("A001.M00")))); /* the original is never removed before the copy is proven */

    FakeOps ops;
    ops.forceCrossVolume = true;
    BatchFileRouter restarted(fx.journal, &ops);
    const BatchRepairReport report = restarted.repairOnStart();
    ASSERT_EQ(1, report.items.size());
    ASSERT_EQ(ra(BatchRepairAction::Completed), ra(report.items.at(0).action));
    ASSERT_TRUE(!QFile::exists(partial));
    ASSERT_TRUE(fx.allIn(fx.roots.processed));
    ASSERT_TRUE(fx.noneIn(fx.input));
}

TEST(BatchFileRouter, CrashMidRollbackIsRolledBackOnRestart)
{
    Fixture fx;
    {
        FakeOps ops;
        ops.failRenameAt = 3;
        ops.crashRenameAt = 4; /* the first rename back */
        BatchClipFileSet set = fx.set();
        BatchFileRouter router(fx.journal, &ops);
        bool crashed = false;
        try { router.route(set, BatchRouteOutcome::Processed, fx.roots); } catch (const SimulatedCrash &) { crashed = true; }
        ASSERT_TRUE(crashed);
    }
    const QString path = fx.onlyJournal();
    ASSERT_TRUE(BatchMoveJournal::read(path).rollbackBegun);

    BatchFileRouter restarted(fx.journal);
    const BatchRepairReport report = restarted.repairOnStart();
    ASSERT_EQ(1, report.items.size());
    ASSERT_EQ(ra(BatchRepairAction::RolledBack), ra(report.items.at(0).action));
    ASSERT_TRUE(fx.allIn(fx.input));
    ASSERT_TRUE(fx.noneIn(fx.roots.processed));
    ASSERT_EQ(term(BatchJournalTerminal::RolledBack), term(BatchMoveJournal::read(path).terminal));
}

TEST(BatchFileRouter, AmbiguousLayoutIsLeftForTheOperatorUntilAcknowledged)
{
    Fixture fx;
    {
        FakeOps ops;
        ops.crashRenameAt = 2;
        BatchClipFileSet set = fx.set();
        BatchFileRouter router(fx.journal, &ops);
        try { router.route(set, BatchRouteOutcome::Processed, fx.roots); } catch (const SimulatedCrash &) {}
    }
    /* The main file reached Processed; a different file with its name now sits in the input folder too. */
    const QByteArray other("a different take");
    writeFile(fx.in(mainName()), other);

    BatchFileRouter restarted(fx.journal);
    const BatchRepairReport first = restarted.repairOnStart();
    ASSERT_EQ(1, first.items.size());
    ASSERT_EQ(ra(BatchRepairAction::NeedsAttention), ra(first.items.at(0).action));
    ASSERT_EQ(1, first.needsAttention);
    ASSERT_EQ(std::string(other.constData()), std::string(readFile(fx.in(mainName())).constData()));
    ASSERT_TRUE(readFile(fx.out(mainName())) == content(mainName()));
    ASSERT_TRUE(QFile::exists(fx.in(QStringLiteral("A001.M00"))));
    ASSERT_TRUE(!QFile::exists(fx.out(QStringLiteral("A001.M00"))));

    const BatchRepairReport second = restarted.repairOnStart();
    ASSERT_EQ(1, second.items.size());
    ASSERT_EQ(ra(BatchRepairAction::StillNeedsAttention), ra(second.items.at(0).action));

    QString error;
    ASSERT_TRUE(BatchMoveJournal::acknowledge(first.items.at(0).journalPath, QStringLiteral("sorted by hand"), &error));
    ASSERT_EQ(0, restarted.repairOnStart().items.size());
}

TEST(BatchFileRouter, LateSpanBeforeTheMoveBlocksItAndJoinsTheSet)
{
    Fixture fx;
    BatchClipFileSet set = fx.set();
    writeFile(fx.in(QStringLiteral("A001.M02")), content(QStringLiteral("A001.M02")));
    BatchFileRouter router(fx.journal);
    const BatchRouteResult r = router.route(set, BatchRouteOutcome::Processed, fx.roots);
    ASSERT_EQ(st(BatchRouteStatus::Blocked), st(r.status));
    ASSERT_EQ(1, r.lateSpansBefore.size());
    ASSERT_EQ(std::string("A001.M02"), QFileInfo(r.lateSpansBefore.first()).fileName().toStdString());
    ASSERT_EQ(3, set.spanPaths.size());
    ASSERT_TRUE(fx.allIn(fx.input));
    ASSERT_TRUE(fx.noneIn(fx.roots.processed));
    ASSERT_TRUE(BatchMoveJournal::listJournals(fx.journal).isEmpty());

    const BatchRouteResult again = router.route(set, BatchRouteOutcome::Processed, fx.roots);
    ASSERT_EQ(st(BatchRouteStatus::Routed), st(again.status));
    ASSERT_TRUE(QFile::exists(fx.out(QStringLiteral("A001.M02"))));
}

TEST(BatchFileRouter, LateSpanDuringTheMoveIsReportedAndLeftInPlace)
{
    Fixture fx;
    FakeOps ops;
    ops.hookRenameAt = 1;
    const QString late = fx.in(QStringLiteral("A001.M02"));
    ops.hook = [&]() { writeFile(late, content(QStringLiteral("A001.M02"))); };
    BatchClipFileSet set = fx.set();
    BatchFileRouter router(fx.journal, &ops);
    const BatchRouteResult r = router.route(set, BatchRouteOutcome::Processed, fx.roots);
    ASSERT_EQ(st(BatchRouteStatus::Routed), st(r.status));
    ASSERT_TRUE(fx.allIn(fx.roots.processed));
    ASSERT_EQ(1, r.lateSpansAfter.size());
    ASSERT_TRUE(QFile::exists(late));
    ASSERT_TRUE(r.summary.contains(QStringLiteral("A001.M02")));
}

TEST(BatchMoveJournal, TornLastLineIsIgnored)
{
    Fixture fx;
    BatchClipFileSet set = fx.set();
    BatchFileRouter router(fx.journal);
    const BatchRouteResult r = router.route(set, BatchRouteOutcome::Processed, fx.roots);
    ASSERT_EQ(st(BatchRouteStatus::Routed), st(r.status));
    QFile f(r.journalPath);
    ASSERT_TRUE(f.open(QIODevice::WriteOnly | QIODevice::Append));
    f.write("{\"t\":\"intent\",\"step\":\"mo");
    f.close();
    const BatchJournalRead j = BatchMoveJournal::read(r.journalPath);
    ASSERT_TRUE(j.readable);
    ASSERT_EQ(term(BatchJournalTerminal::Committed), term(j.terminal));
}
