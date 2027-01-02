/* IN-APP-BATCH-PROCESSING-1 (sol r1 adversary): the Batch panel's conductor, driven without a window.
 *
 *  - A2: a job whose output name another queued job already writes into the same destination is refused
 *    (case and separators ignored); the same name in another destination is fine;
 *  - A4: when queue.json cannot be written, addJob fails with the reason and the job is not kept;
 *  - A5: a second manager on the same queue directory loads it read-only and refuses changes;
 *  - A9: a CDNG job that was running when the window closed comes back Paused and resumes with --resume;
 *  - A10: a rendered job read from queue.json is refused at launch while rendered jobs are off;
 *  - r3 A2: destinations compare as the child resolves them (relative to its working directory), and two
 *    jobs read from queue.json with one output refuse the later one at launch;
 *  - r3 A3: a removal whose save fails keeps the job, its document and its receipts.
 *
 * Settings are isolated to a temporary store, so renderedJobsAllowed() reads false and nothing touches the
 * user's own MLV App settings. No child process is started by any of these tests. */

#include "../common/minitest.h"
#include "../common/repo_paths.h"

#include "../../platform/qt/AutomationSettings.h"
#include "../../platform/qt/BatchManager.h"
#include "../../src/batch/BatchProgressJson.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QTemporaryDir>

#include <string>

#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace {

struct IsolatedSettings
{
    QTemporaryDir dir;
    IsolatedSettings() { automation_settings::isolate( dir.path() ); }
    ~IsolatedSettings() { automation_settings::releaseForTest(); }
};

BatchJob cdngJob( const QString &id, const QString &clip, const QString &outputName, const QString &output )
{
    BatchJob job;
    job.id = id;
    job.name = id;
    job.exportFormat = QStringLiteral("cdng");
    job.outputPath = output;
    BatchJobClip c;
    c.path = clip;
    c.outputName = outputName;
    job.clips << c;
    return job;
}

void writeQueue( const QString &dir, const QByteArray &json )
{
    QDir().mkpath( dir );
    QFile f( QDir( dir ).filePath( QStringLiteral("queue.json") ) );
    f.open( QIODevice::WriteOnly );
    f.write( json );
}

const QueuedJob *findJob( const BatchManager &m, const QString &id )
{
    for( const QueuedJob &q : m.store().jobs() ) if( q.job.id == id ) return &q;
    return nullptr;
}

} // namespace

TEST(BatchManager, RefusesAnOutputNameAnotherJobWritesToTheSameDestination)
{
    IsolatedSettings settings;
    QTemporaryDir store;
    BatchManager m( store.path() );
    QString error;
    ASSERT_TRUE(m.loadQueue( &error ));
    ASSERT_TRUE(m.addJob( cdngJob( QStringLiteral("a"), QStringLiteral("C:/c/A"), QStringLiteral("001"), QStringLiteral("D:/out") ), 0, &error ));
    error.clear();
    ASSERT_TRUE(!m.addJob( cdngJob( QStringLiteral("b"), QStringLiteral("C:/c/B"), QStringLiteral("001"), QStringLiteral("D:/out") ), 0, &error ));
    ASSERT_TRUE(error.contains( QStringLiteral("001") ));
    error.clear();
#ifdef Q_OS_WIN
    const QString sameDestination = QStringLiteral("d:\\OUT\\");
#else
    const QString sameDestination = QStringLiteral("d:/OUT/");
#endif
    ASSERT_TRUE(!m.addJob( cdngJob( QStringLiteral("c"), QStringLiteral("C:/c/C"), QStringLiteral("001"), sameDestination ), 0, &error ));
    ASSERT_TRUE(m.addJob( cdngJob( QStringLiteral("d"), QStringLiteral("C:/c/D"), QStringLiteral("001"), QStringLiteral("E:/out") ), 0, &error ));
    ASSERT_EQ(2, m.store().jobs().size());
}

TEST(BatchManager, AJobThatCannotBeSavedIsNotKept)
{
    IsolatedSettings settings;
    QTemporaryDir store;
    BatchManager m( store.path() );
    QString error;
    ASSERT_TRUE(m.loadQueue( &error ));
    /* A directory where queue.json should be: every save fails. */
    ASSERT_TRUE(QDir( store.path() ).mkpath( QStringLiteral("queue.json") ));
    int signalled = 0;
    QObject::connect( &m, &BatchManager::persistFailed, [&]( const QString & ) { ++signalled; } );
    ASSERT_TRUE(!m.addJob( cdngJob( QStringLiteral("a"), QStringLiteral("C:/c/A"), QString(), QStringLiteral("D:/out") ), 0, &error ));
    ASSERT_TRUE(error.contains( QStringLiteral("could not be saved") ));
    ASSERT_TRUE(signalled >= 1);
    ASSERT_EQ(0, m.store().jobs().size());
}

TEST(BatchManager, ASecondWindowOpensTheQueueReadOnly)
{
    IsolatedSettings settings;
    QTemporaryDir store;
    BatchManager first( store.path() );
    QString error;
    ASSERT_TRUE(first.loadQueue( &error ));
    ASSERT_TRUE(!first.readOnly());

    BatchManager second( store.path() );
    error.clear();
    ASSERT_TRUE(!second.loadQueue( &error ));
    ASSERT_TRUE(second.readOnly());
    ASSERT_TRUE(error.contains( QStringLiteral("another MLV App window") ));
    error.clear();
    ASSERT_TRUE(!second.addJob( cdngJob( QStringLiteral("b"), QStringLiteral("C:/c/B"), QString(), QStringLiteral("D:/out") ), 0, &error ));
    ASSERT_TRUE(first.addJob( cdngJob( QStringLiteral("a"), QStringLiteral("C:/c/A"), QString(), QStringLiteral("D:/out") ), 0, &error ));
    ASSERT_EQ(1, first.store().jobs().size());
    ASSERT_EQ(0, second.store().jobs().size());
}

TEST(BatchManager, AnInterruptedCdngJobResumesWithResume)
{
    IsolatedSettings settings;
    QTemporaryDir store;
    writeQueue( store.path(), QByteArray(
        "{\"schema\":\"mlvapp.batch-queue/1\",\"jobs\":[{\"state\":\"running\",\"framesDone\":0,"
        "\"job\":{\"id\":\"j\",\"clips\":[\"C:/c/A\"],\"output\":\"D:/out\",\"format\":\"cdng\"}}]}") );
    BatchManager m( store.path() );
    QString error;
    ASSERT_TRUE(m.loadQueue( &error ));
    const QueuedJob *q = findJob( m, QStringLiteral("j") );
    ASSERT_TRUE(q != nullptr);
    ASSERT_TRUE(q->state == QueuedJobState::Paused);
    ASSERT_TRUE(!q->job.resume);
    m.resumeJob( QStringLiteral("j") );
    q = findJob( m, QStringLiteral("j") );
    ASSERT_TRUE(q->state == QueuedJobState::Queued);
    ASSERT_TRUE(q->job.resume);
}

TEST(BatchManager, ARenderedJobFromTheQueueFileIsRefusedAtLaunch)
{
    IsolatedSettings settings;
    ASSERT_TRUE(!BatchManager::renderedJobsAllowed());
    QTemporaryDir store;
    writeQueue( store.path(), QByteArray(
        "{\"schema\":\"mlvapp.batch-queue/1\",\"jobs\":[{\"state\":\"queued\",\"job\":{\"id\":\"r\","
        "\"clips\":[\"C:/c/A\"],\"output\":\"D:/out\",\"format\":\"rendered\","
        "\"rendered\":{\"codec\":\"h264\",\"container\":\"mp4\"}}}]}") );
    BatchManager m( store.path() );
    QString error;
    ASSERT_TRUE(m.loadQueue( &error ));
    ASSERT_EQ(1, m.store().jobs().size());
    m.startQueue();
    const QueuedJob *q = findJob( m, QStringLiteral("r") );
    ASSERT_TRUE(q != nullptr);
    ASSERT_TRUE(q->state == QueuedJobState::Failed);
    ASSERT_TRUE(q->message.contains( QStringLiteral("Rendered") ));
    ASSERT_EQ(0, m.pool().runningCount());
}

TEST(BatchManager, ARelativeDestinationIsTheChildsWorkingDirectory)
{
    IsolatedSettings settings;
    QTemporaryDir store;
    QTemporaryDir appDir;
    BatchManager m( store.path() );
    m.pool().setProgram( QDir( appDir.path() ).filePath( QStringLiteral("MLVApp.exe") ) );
    QString error;
    ASSERT_TRUE(m.loadQueue( &error ));
    ASSERT_TRUE(m.addJob( cdngJob( QStringLiteral("a"), QStringLiteral("C:/c/A"), QStringLiteral("same"), QStringLiteral("out") ), 0, &error ));
    error.clear();
    const QString absolute = QDir( appDir.path() ).filePath( QStringLiteral("out") );
    ASSERT_TRUE(!m.addJob( cdngJob( QStringLiteral("b"), QStringLiteral("C:/c/B"), QStringLiteral("same"), absolute ), 0, &error ));
    ASSERT_TRUE(error.contains( QStringLiteral("same") ));
    /* the same once the folder exists (canonical path) */
    ASSERT_TRUE(QDir().mkpath( absolute ));
    error.clear();
    ASSERT_TRUE(!m.addJob( cdngJob( QStringLiteral("c"), QStringLiteral("C:/c/C"), QStringLiteral("same"), absolute + QStringLiteral("/./") ), 0, &error ));
    ASSERT_EQ(1, m.store().jobs().size());
}

TEST(BatchManager, TwoQueuedJobsWithOneOutputRefuseTheLaterAtLaunch)
{
    IsolatedSettings settings;
    QTemporaryDir store;
    writeQueue( store.path(), QByteArray(
        "{\"schema\":\"mlvapp.batch-queue/1\",\"jobs\":["
        "{\"state\":\"queued\",\"job\":{\"id\":\"j1\",\"clips\":[{\"path\":\"C:/c/A\",\"outputName\":\"same\"}],\"output\":\"D:/out\",\"format\":\"cdng\"}},"
        "{\"state\":\"queued\",\"job\":{\"id\":\"j2\",\"clips\":[{\"path\":\"C:/c/B\",\"outputName\":\"same\"}],\"output\":\"d:/OUT\",\"format\":\"cdng\"}}]}") );
    BatchManager m( store.path() );
    /* No child may start in a test: j1 gets a program that does not exist. */
    m.pool().setProgram( QDir( store.path() ).filePath( QStringLiteral("no-such-program.exe") ) );
    QString error;
    ASSERT_TRUE(m.loadQueue( &error ));
    ASSERT_EQ(2, m.store().jobs().size());
    m.startQueue();
    const QueuedJob *j1 = findJob( m, QStringLiteral("j1") );
    const QueuedJob *j2 = findJob( m, QStringLiteral("j2") );
    ASSERT_TRUE(j1 != nullptr && j2 != nullptr);
    ASSERT_TRUE(!j1->message.contains( QStringLiteral("also the output") ));
    ASSERT_TRUE(j2->state == QueuedJobState::Failed);
    ASSERT_TRUE(j2->message.contains( QStringLiteral("also the output") ));
    ASSERT_EQ(0, m.pool().runningCount());
}

TEST(BatchManager, ARemovalThatCannotBeSavedKeepsTheJobAndItsReceipt)
{
    IsolatedSettings settings;
    QTemporaryDir store;
    BatchManager m( store.path() );
    QString error;
    ASSERT_TRUE(m.loadQueue( &error ));
    BatchJob job = cdngJob( QStringLiteral("j"), QStringLiteral("C:/c/A"), QString(), QStringLiteral("D:/out") );
    const QString receipt = m.store().receiptPathFor( job.id, 0 );
    ASSERT_TRUE(QDir().mkpath( QFileInfo( receipt ).absolutePath() ));
    {
        QFile f( receipt );
        ASSERT_TRUE(f.open( QIODevice::WriteOnly ));
        f.write( "<receipt/>" );
    }
    job.clips[0].receiptPath = receipt;
    ASSERT_TRUE(m.addJob( job, 0, &error ));
    const QString jobFile = m.store().jobFilePath( job.id );
    ASSERT_TRUE(QFileInfo( jobFile ).isFile());

    /* queue.json replaced by a directory: the save fails. */
    const QString queueFile = QDir( store.path() ).filePath( QStringLiteral("queue.json") );
    ASSERT_TRUE(QFile::remove( queueFile ));
    ASSERT_TRUE(QDir().mkpath( queueFile ));
    m.removeJob( job.id );
    ASSERT_TRUE(findJob( m, job.id ) != nullptr);
    ASSERT_TRUE(QFileInfo( receipt ).isFile());
    ASSERT_TRUE(QFileInfo( jobFile ).isFile());

    /* Once the queue can be saved, the removal deletes the files too. */
    ASSERT_TRUE(QDir( queueFile ).removeRecursively());
    m.removeJob( job.id );
    ASSERT_TRUE(findJob( m, job.id ) == nullptr);
    ASSERT_TRUE(!QFileInfo( receipt ).exists());
    ASSERT_TRUE(!QFileInfo( jobFile ).exists());
}

/* sol r4b A4: a queue.json that exists but cannot be read (here: a schema this build does not know) makes the
 * window read-only; adding a job is refused and the file keeps its bytes. */
TEST(BatchManager, AQueueThatCannotBeReadIsNeverOverwritten)
{
    IsolatedSettings settings;
    QTemporaryDir store;
    const QByteArray unreadable = "{\"schema\":\"mlvapp.batch-queue/9\",\"jobs\":[{\"job\":{\"id\":\"old\"}}]}";
    writeQueue( store.path(), unreadable );
    BatchManager m( store.path() );
    QString error;
    ASSERT_TRUE(!m.loadQueue( &error ));
    ASSERT_TRUE(m.readOnly());
    error.clear();
    ASSERT_TRUE(!m.addJob( cdngJob( QStringLiteral("new"), QStringLiteral("C:/c/N"), QStringLiteral("N"), QStringLiteral("D:/out") ), 0, &error ));
    ASSERT_TRUE(!error.isEmpty());
    QFile f( QDir( store.path() ).filePath( QStringLiteral("queue.json") ) );
    ASSERT_TRUE(f.open( QIODevice::ReadOnly ));
    ASSERT_EQ(std::string( unreadable.constData() ), f.readAll().toStdString());
}

/* sol r4b A6: the queue lock is still held while the worker pool is torn down (its destructor kills the
 * children), so another window cannot take the queue and start the same job before they are gone. */
TEST(BatchManager, TheQueueLockIsHeldUntilTheWorkersAreGone)
{
    IsolatedSettings settings;
    QTemporaryDir store;
    const QString lockPath = QDir( store.path() ).filePath( QStringLiteral("queue.lock") );
    BatchManager *m = new BatchManager( store.path() );
    QString error;
    ASSERT_TRUE(m->loadQueue( &error ));
    bool heldWhileWorkersStop = false;
    QObject::connect( &m->pool(), &QObject::destroyed, [&]() {
        QLockFile probe( lockPath );
        probe.setStaleLockTime( 0 );
        heldWhileWorkersStop = !probe.tryLock( 0 );
        if( !heldWhileWorkersStop ) probe.unlock();
    } );
    delete m;
    ASSERT_TRUE(heldWhileWorkersStop);
    QLockFile after( lockPath );
    ASSERT_TRUE(after.tryLock( 0 ));
    after.unlock();
}

/* sol r4b A10: the window writes a job's receipt before addJob decides. A refusal (here: no destination, and a
 * read-only window) deletes it, so the queue folder never holds receipts of jobs it does not list. */
TEST(BatchManager, ARefusedJobLeavesNoReceiptBehind)
{
    IsolatedSettings settings;
    QTemporaryDir store;
    auto writeReceipt = []( const QString &path ) {
        QDir().mkpath( QFileInfo( path ).absolutePath() );
        QFile f( path );
        f.open( QIODevice::WriteOnly );
        f.write( "<receipt/>" );
    };
    BatchManager owner( store.path() );
    QString error;
    ASSERT_TRUE(owner.loadQueue( &error ));
    BatchJob noDestination = cdngJob( owner.newJobId(), QStringLiteral("C:/c/A"), QStringLiteral("A"), QString() );
    noDestination.clips[0].receiptPath = owner.store().receiptPathFor( noDestination.id, 0 );
    writeReceipt( noDestination.clips[0].receiptPath );
    ASSERT_TRUE(QFileInfo::exists( noDestination.clips[0].receiptPath ));
    ASSERT_TRUE(!owner.addJob( noDestination, 0, &error ));
    ASSERT_TRUE(!QFileInfo::exists( noDestination.clips[0].receiptPath ));

    BatchManager reader( store.path() );
    ASSERT_TRUE(!reader.loadQueue( &error ));
    BatchJob fromReader = cdngJob( reader.newJobId(), QStringLiteral("C:/c/B"), QStringLiteral("B"), QStringLiteral("D:/out") );
    fromReader.clips[0].receiptPath = reader.store().receiptPathFor( fromReader.id, 0 );
    writeReceipt( fromReader.clips[0].receiptPath );
    ASSERT_TRUE(!reader.addJob( fromReader, 0, &error ));
    ASSERT_TRUE(!QFileInfo::exists( fromReader.clips[0].receiptPath ));
}

/* sol r6 A2, the json's input: jobs a and b, different clips, one output name and destination. a ran (here:
 * read back Done), then b was moved ahead of it. b now launches first in queue order and must still be refused,
 * because a already wrote that output. A later job that never wrote anything (cancelled with no frames) does
 * not block. */
TEST(BatchManager, AJobMovedAheadOfOneThatAlreadyWroteItsOutputIsRefusedAtLaunch)
{
    IsolatedSettings settings;
    QTemporaryDir store;
    writeQueue( store.path(), QByteArray(
        "{\"schema\":\"mlvapp.batch-queue/1\",\"jobs\":["
        "{\"state\":\"done\",\"framesDone\":10,\"framesTotal\":10,\"job\":{\"id\":\"a\",\"clips\":[{\"path\":\"C:/c/A\",\"outputName\":\"same\"}],\"output\":\"D:/out\",\"format\":\"cdng\"}},"
        "{\"state\":\"queued\",\"job\":{\"id\":\"b\",\"clips\":[{\"path\":\"C:/c/B\",\"outputName\":\"same\"}],\"output\":\"D:/out\",\"format\":\"cdng\"}},"
        "{\"state\":\"cancelled\",\"framesDone\":0,\"job\":{\"id\":\"c\",\"clips\":[{\"path\":\"C:/c/C\",\"outputName\":\"other\"}],\"output\":\"D:/out\",\"format\":\"cdng\"}},"
        "{\"state\":\"queued\",\"job\":{\"id\":\"d\",\"clips\":[{\"path\":\"C:/c/D\",\"outputName\":\"other\"}],\"output\":\"D:/out\",\"format\":\"cdng\"}}]}") );
    BatchManager m( store.path() );
    /* No child may start in a test: a program that does not exist. */
    m.pool().setProgram( QDir( store.path() ).filePath( QStringLiteral("no-such-program.exe") ) );
    QString error;
    ASSERT_TRUE(m.loadQueue( &error ));
    ASSERT_EQ(4, m.store().jobs().size());
    m.moveJob( QStringLiteral("b"), -1 );
    m.moveJob( QStringLiteral("d"), -1 );
    ASSERT_TRUE(m.store().jobs().at( 0 ).job.id == QStringLiteral("b"));
    ASSERT_TRUE(m.store().jobs().at( 2 ).job.id == QStringLiteral("d"));
    m.startQueue();
    const QueuedJob *a = findJob( m, QStringLiteral("a") );
    const QueuedJob *b = findJob( m, QStringLiteral("b") );
    const QueuedJob *d = findJob( m, QStringLiteral("d") );
    ASSERT_TRUE(a != nullptr && b != nullptr && d != nullptr);
    ASSERT_TRUE(a->state == QueuedJobState::Done);
    ASSERT_TRUE(b->state == QueuedJobState::Failed);
    ASSERT_TRUE(b->message.contains( QStringLiteral("also the output") ));
    /* d failed only because its program does not exist, not on c's name: c wrote nothing */
    ASSERT_TRUE(!d->message.contains( QStringLiteral("also the output") ));
    ASSERT_EQ(0, m.pool().runningCount());
}

/* sol r6 A4, the json's input (clip path replaced by this suite's placeholder): "jobs" is an object, not a list.
 * The queue cannot be interpreted, so the window is read-only, adding a job is refused, and the file keeps its
 * bytes. */
TEST(BatchManager, AQueueWhoseJobsAreNotAListIsNeverOverwritten)
{
    IsolatedSettings settings;
    QTemporaryDir store;
    const QByteArray notAList = "{\"schema\":\"mlvapp.batch-queue/1\",\"jobs\":{\"job\":{\"id\":\"old\",\"clips\":[\"C:/c/A\"],"
                                "\"output\":\"D:/out\"},\"state\":\"paused\"}}";
    writeQueue( store.path(), notAList );
    BatchManager m( store.path() );
    QString error;
    ASSERT_TRUE(!m.loadQueue( &error ));
    ASSERT_TRUE(m.readOnly());
    error.clear();
    ASSERT_TRUE(!m.addJob( cdngJob( QStringLiteral("new"), QStringLiteral("C:/c/N"), QStringLiteral("N"), QStringLiteral("D:/out") ), 0, &error ));
    ASSERT_TRUE(!error.isEmpty());
    QFile f( QDir( store.path() ).filePath( QStringLiteral("queue.json") ) );
    ASSERT_TRUE(f.open( QIODevice::ReadOnly ));
    ASSERT_EQ(std::string( notAList.constData() ), f.readAll().toStdString());

    /* the same for a missing "jobs" and for jobs that is a string */
    for( const QByteArray &bad : { QByteArray( "{\"schema\":\"mlvapp.batch-queue/1\"}" ),
                                   QByteArray( "{\"schema\":\"mlvapp.batch-queue/1\",\"jobs\":\"x\"}" ) } )
    {
        QTemporaryDir other;
        writeQueue( other.path(), bad );
        BatchManager n( other.path() );
        ASSERT_TRUE(!n.loadQueue( &error ));
        ASSERT_TRUE(n.readOnly());
    }
}

/* INAPP-BATCH-SPLIT-C-GUI-1 (sol r8b A3, the json's input with placeholder clip paths): queue order b Queued, then a
 * Paused with framesDone 10 of 20; both write output name "same" into D:/out, and a's first ten DNGs exist. With the
 * queue stopped, Resume a, then Start queue: b launches first and must be refused, because a has written that output
 * and still owns it (a resumed job is Queued again, but its frames are on disk). Sibling: Retry of a Failed or
 * Cancelled job that had exported frames clears its run progress, and must not clear its claim either. No child
 * starts: the program does not exist. */
TEST(BatchManager, AResumedOrRetriedJobKeepsItsClaimOnTheOutputItWrote)
{
    IsolatedSettings settings;
    for( const char *previous : { "paused", "failed", "cancelled" } )
    {
        QTemporaryDir store;
        writeQueue( store.path(), QByteArray(
            "{\"schema\":\"mlvapp.batch-queue/1\",\"jobs\":["
            "{\"state\":\"queued\",\"job\":{\"id\":\"b\",\"clips\":[{\"path\":\"C:/clips/B\",\"outputName\":\"same\"}],\"output\":\"D:/out\",\"format\":\"cdng\"}},"
            "{\"state\":\"" ) + QByteArray( previous ) + QByteArray( "\",\"framesDone\":10,\"framesTotal\":20,"
            "\"job\":{\"id\":\"a\",\"clips\":[{\"path\":\"C:/clips/A\",\"outputName\":\"same\"}],\"output\":\"D:/out\",\"format\":\"cdng\"}}]}") );
        BatchManager m( store.path() );
        m.pool().setProgram( QDir( store.path() ).filePath( QStringLiteral("no-such-program.exe") ) );
        QString error;
        ASSERT_TRUE(m.loadQueue( &error ));
        ASSERT_EQ(2, m.store().jobs().size());
        if( QByteArray( previous ) == "paused" ) m.resumeJob( QStringLiteral("a") );
        else m.retryJob( QStringLiteral("a") );
        const QueuedJob *a = findJob( m, QStringLiteral("a") );
        ASSERT_TRUE(a != nullptr);
        ASSERT_TRUE(a->state == QueuedJobState::Queued);
        m.startQueue();
        const QueuedJob *b = findJob( m, QStringLiteral("b") );
        ASSERT_TRUE(b != nullptr);
        ASSERT_TRUE(b->state == QueuedJobState::Failed);
        ASSERT_TRUE(b->message.contains( QStringLiteral("also the output") ));
        ASSERT_EQ(0, m.pool().runningCount());
    }
}

/* INAPP-BATCH-SPLIT-C-GUI-1 r4 B2 (adversary r2 A1, sol r3 B2): Windows makes one folder of "shot", "shot." and
 * "SHOT. ." (it drops a name's trailing dots and spaces and ignores case), so two jobs with those output names in one
 * destination export into one folder. Compared with the engine's own windowsFolderKey, they are refused at add and
 * at launch; the same for a destination spelled with a trailing dot. "shot2" is another folder. No child starts. */
TEST(BatchManager, OutputNamesWindowsMakesOneFolderOfCollide)
{
    IsolatedSettings settings;
    QTemporaryDir store;
    BatchManager m( store.path() );
    QString error;
    ASSERT_TRUE(m.loadQueue( &error ));
    ASSERT_TRUE(m.addJob( cdngJob( QStringLiteral("a"), QStringLiteral("C:/c/A"), QStringLiteral("shot"), QStringLiteral("D:/out") ), 0, &error ));
    int n = 0;
    for( const char *same : { "shot.", "shot. ", "SHOT. .", "shot.." } )
    {
        error.clear();
        const QString id = QStringLiteral("s%1").arg( n++ );
        ASSERT_TRUE(!m.addJob( cdngJob( id, QStringLiteral("C:/c/%1").arg( id ), QString::fromLatin1( same ), QStringLiteral("D:/out") ), 0, &error ));
        ASSERT_TRUE(error.contains( QStringLiteral("already the output") ));
    }
    error.clear();
    ASSERT_TRUE(!m.addJob( cdngJob( QStringLiteral("dot"), QStringLiteral("C:/c/D"), QStringLiteral("shot"), QStringLiteral("D:/out.") ), 0, &error ));
    ASSERT_TRUE(error.contains( QStringLiteral("already the output") ));
    ASSERT_TRUE(m.addJob( cdngJob( QStringLiteral("two"), QStringLiteral("C:/c/T"), QStringLiteral("shot2"), QStringLiteral("D:/out") ), 0, &error ));
    ASSERT_EQ(2, m.store().jobs().size());

    QTemporaryDir launchStore;
    writeQueue( launchStore.path(), QByteArray(
        "{\"schema\":\"mlvapp.batch-queue/1\",\"jobs\":["
        "{\"state\":\"queued\",\"job\":{\"id\":\"j1\",\"clips\":[{\"path\":\"C:/c/A\",\"outputName\":\"shot\"}],\"output\":\"D:/out\",\"format\":\"cdng\"}},"
        "{\"state\":\"queued\",\"job\":{\"id\":\"j2\",\"clips\":[{\"path\":\"C:/c/B\",\"outputName\":\"shot.\"}],\"output\":\"D:/out\",\"format\":\"cdng\"}},"
        "{\"state\":\"queued\",\"job\":{\"id\":\"j3\",\"clips\":[{\"path\":\"C:/c/C\",\"outputName\":\"shot\"}],\"output\":\"D:/out. \",\"format\":\"cdng\"}}]}") );
    BatchManager l( launchStore.path() );
    l.pool().setProgram( QDir( launchStore.path() ).filePath( QStringLiteral("no-such-program.exe") ) );
    ASSERT_TRUE(l.loadQueue( &error ));
    ASSERT_EQ(3, l.store().jobs().size());
    l.startQueue();
    for( const char *later : { "j2", "j3" } )
    {
        const QueuedJob *q = findJob( l, QString::fromLatin1( later ) );
        ASSERT_TRUE(q != nullptr);
        ASSERT_TRUE(q->state == QueuedJobState::Failed);
        ASSERT_TRUE(q->message.contains( QStringLiteral("also the output") ));
    }
    ASSERT_EQ(0, l.pool().runningCount());
}

/* INAPP-BATCH-SPLIT-C-GUI-1 r4 B1 (adversary r2 A3, sol r3 B1): queue.json cannot be replaced while job documents
 * can be written. Adding job b fails to save; the warning the window shows runs an event loop, in which a running
 * job finishing calls the scheduler (modelled here: the persistFailed handler starts the queue). b was never
 * accepted, so by the time anyone hears of the failure it is gone: the scheduler never sees it, it is never
 * launched, and its job document is removed. Sibling (removal, reorder): a removal or a move whose save fails is
 * already undone when the warning comes, so nobody ever sees the queue without the job or in the new order. */
TEST(BatchManager, AChangeThatCannotBeSavedIsUndoneBeforeAnyoneHearsOfIt)
{
    IsolatedSettings settings;
    QTemporaryDir store;
    BatchManager m( store.path() );
    m.pool().setProgram( QDir( store.path() ).filePath( QStringLiteral("no-such-program.exe") ) );
    QString error;
    ASSERT_TRUE(m.loadQueue( &error ));
    ASSERT_TRUE(m.addJob( cdngJob( QStringLiteral("a"), QStringLiteral("C:/c/A"), QStringLiteral("A"), QStringLiteral("D:/out") ), 0, &error ));
    const QString queueFile = QDir( store.path() ).filePath( QStringLiteral("queue.json") );
    ASSERT_TRUE(QFile::remove( queueFile ));
    ASSERT_TRUE(QDir().mkpath( queueFile ));

    int warnings = 0;
    bool inHandler = false;
    bool startScheduler = true;
    QStringList seenOrders;
    int bChanges = 0;
    auto order = [&m]() {
        QStringList ids;
        for( const QueuedJob &q : m.store().jobs() ) ids << q.job.id;
        return ids.join( QLatin1Char(',') );
    };
    QObject::connect( &m, &BatchManager::jobChanged, [&]( const QString &id ) { if( id == QStringLiteral("b") ) ++bChanges; } );
    QObject::connect( &m, &BatchManager::persistFailed, [&]( const QString & ) {
        ++warnings;
        if( inHandler ) return;
        inHandler = true;
        seenOrders << order();
        if( startScheduler ) m.startQueue(); /* a running job finished while the warning was open */
        inHandler = false;
    } );
    const QString bFile = m.store().jobFilePath( QStringLiteral("b") );
    ASSERT_TRUE(!m.addJob( cdngJob( QStringLiteral("b"), QStringLiteral("C:/c/B"), QStringLiteral("B"), QStringLiteral("D:/out") ), 0, &error ));
    ASSERT_TRUE(error.contains( QStringLiteral("could not be saved") ));
    ASSERT_TRUE(warnings >= 1);
    ASSERT_TRUE(seenOrders.size() == 1 && seenOrders.at( 0 ) == QStringLiteral("a"));
    ASSERT_EQ(0, bChanges);
    ASSERT_TRUE(findJob( m, QStringLiteral("b") ) == nullptr);
    ASSERT_TRUE(!QFileInfo::exists( bFile ));

    /* removal and reorder of queued jobs whose save fails (the queue stays stopped: a and c only wait) */
    m.pauseQueue();
    startScheduler = false;
    ASSERT_TRUE(QDir( queueFile ).removeRecursively());
    m.store().find( QStringLiteral("a") )->state = QueuedJobState::Queued;
    m.store().find( QStringLiteral("a") )->message.clear();
    ASSERT_TRUE(m.addJob( cdngJob( QStringLiteral("c"), QStringLiteral("C:/c/C"), QStringLiteral("C"), QStringLiteral("D:/out") ), 0, &error ));
    ASSERT_TRUE(QFile::remove( queueFile ));
    ASSERT_TRUE(QDir().mkpath( queueFile ));
    seenOrders.clear();
    m.removeJob( QStringLiteral("c") );
    m.moveJob( QStringLiteral("c"), -1 );
    ASSERT_TRUE(seenOrders == QStringList() << QStringLiteral("a,c") << QStringLiteral("a,c"));
    ASSERT_TRUE(order() == QStringLiteral("a,c"));
    ASSERT_TRUE(QFileInfo::exists( m.store().jobFilePath( QStringLiteral("c") ) ));
}

namespace {

QJsonObject event( const char *kind, double frame = -1, double total = -1 )
{
    QJsonObject o;
    o.insert( QStringLiteral("event"), QString::fromLatin1( kind ) );
    o.insert( QStringLiteral("clip"), QStringLiteral("A") );
    if( frame >= 0 ) o.insert( QStringLiteral("frame"), frame );
    if( total >= 0 ) o.insert( QStringLiteral("total"), total );
    o.insert( QStringLiteral("ms"), 100.0 );
    return o;
}

} // namespace

/* INAPP-BATCH-SPLIT-C-GUI-1 r4 B4 (adversary r2 A4, sol r3 B4): FRAME events are provisional (the async CDNG writer
 * reports a frame when it is queued). A one-frame job says FILE, FRAME 1/1 and crashes before any DNG is committed
 * and before any FAIL line: the job is Failed with 0 frames done and the queue reads 0/1, not 100%. The same for a
 * non-zero exit without FAIL, and for pause and cancel (the child is killed mid-clip). A clip settled by DONE keeps
 * its count, and a resumed clip keeps its credit (frames an earlier run committed). */
TEST(BatchManager, AnAbnormalEndCountsOnlyCommittedFrames)
{
    IsolatedSettings settings;
    struct Case { const char *how; int exitCode; bool stopped; QueuedJobState state; };
    const Case cases[] = {
        { "crash", -1, false, QueuedJobState::Failed },
        { "exit", 3, false, QueuedJobState::Failed },
        { "pause", -1, true, QueuedJobState::Paused },
        { "cancel", -1, true, QueuedJobState::Cancelled },
    };
    for( const Case &c : cases )
    {
        QTemporaryDir store;
        BatchManager m( store.path() );
        QString error;
        ASSERT_TRUE(m.loadQueue( &error ));
        ASSERT_TRUE(m.addJob( cdngJob( QStringLiteral("one"), QStringLiteral("C:/c/A"), QStringLiteral("A"), QStringLiteral("D:/out") ), 1, &error ));
        m.store().find( QStringLiteral("one") )->state = QueuedJobState::Running;
        emit m.pool().jobEvent( QStringLiteral("one"), event( "file" ) );
        emit m.pool().jobEvent( QStringLiteral("one"), event( "frame", 1, 1 ) );
        ASSERT_EQ(1, (int)findJob( m, QStringLiteral("one") )->framesDone);
        /* sibling: saved while running (the window closes), it comes back Paused at its committed 0 frames */
        ASSERT_TRUE(m.store().save( &error ));
        {
            BatchJobStore reread( store.path() );
            ASSERT_TRUE(reread.load( &error ));
            ASSERT_TRUE(reread.at( 0 ).state == QueuedJobState::Paused);
            ASSERT_EQ(0, (int)reread.at( 0 ).framesDone);
        }
        if( QByteArray( c.how ) == "pause" ) m.pauseJob( QStringLiteral("one") );
        if( QByteArray( c.how ) == "cancel" ) m.cancelJob( QStringLiteral("one") );
        emit m.pool().jobFinished( QStringLiteral("one"), c.exitCode, c.stopped );
        const QueuedJob *q = findJob( m, QStringLiteral("one") );
        ASSERT_TRUE(q != nullptr);
        ASSERT_TRUE(q->state == c.state);
        ASSERT_EQ(0, (int)q->framesDone);
        if( c.state == QueuedJobState::Failed )
        {
            ASSERT_EQ(0, (int)BatchJobStore::cumulativeFramesDone( m.store().jobs() ));
            ASSERT_TRUE(BatchJobStore::cumulativeFraction( m.store().jobs() ) < 1.0);
        }
        else
        {
            ASSERT_EQ(0, (int)BatchJobStore::cumulativeFramesDone( m.store().jobs() ));
            ASSERT_NEAR(0.0, BatchJobStore::cumulativeFraction( m.store().jobs() ), 1e-12);
        }
    }

    /* two clips: A settled by DONE exported=10; B resumed with 4 frames credited, FRAME 2/6, then a crash: 10 + 4 */
    QTemporaryDir store;
    BatchManager m( store.path() );
    QString error;
    ASSERT_TRUE(m.loadQueue( &error ));
    BatchJob two = cdngJob( QStringLiteral("two"), QStringLiteral("C:/c/A"), QStringLiteral("A"), QStringLiteral("D:/out") );
    BatchJobClip b;
    b.path = QStringLiteral("C:/c/B");
    b.outputName = QStringLiteral("B");
    two.clips << b;
    ASSERT_TRUE(m.addJob( two, 20, &error ));
    m.store().find( QStringLiteral("two") )->state = QueuedJobState::Running;
    QJsonObject done = event( "done" );
    done.insert( QStringLiteral("exported"), 10.0 );
    done.insert( QStringLiteral("skipped"), 0.0 );
    QJsonObject resume = event( "resume" );
    resume.insert( QStringLiteral("credit"), 4.0 );
    emit m.pool().jobEvent( QStringLiteral("two"), event( "file" ) );
    emit m.pool().jobEvent( QStringLiteral("two"), event( "frame", 10, 10 ) );
    emit m.pool().jobEvent( QStringLiteral("two"), done );
    emit m.pool().jobEvent( QStringLiteral("two"), event( "file" ) );
    emit m.pool().jobEvent( QStringLiteral("two"), resume );
    emit m.pool().jobEvent( QStringLiteral("two"), event( "frame", 2, 6 ) );
    ASSERT_EQ(16, (int)findJob( m, QStringLiteral("two") )->framesDone);
    emit m.pool().jobFinished( QStringLiteral("two"), -1, false );
    const QueuedJob *q = findJob( m, QStringLiteral("two") );
    ASSERT_TRUE(q->state == QueuedJobState::Failed);
    ASSERT_EQ(14, (int)q->framesDone);
    ASSERT_EQ(14, (int)BatchJobStore::cumulativeFramesDone( m.store().jobs() ));
}

/* INAPP-BATCH-SPLIT-C-GUI-1 r5 (adversary 09c50a6c A1, the json's input): a 200-frame resumed job with 90 frames
 * already on disk. The child says FILE A frames=200 and RESUME A credit=90, and is paused before its first FRAME. The
 * credit is committed work: the row reads 90 at once, a save while it runs keeps 90, and the Paused row and its saved
 * framesDone stay 90 after the stop, never 0. Sibling: a crash at the same point fails the job at 90 too. */
TEST(BatchManager, AResumeCreditSurvivesAStopBeforeTheFirstFrame)
{
    IsolatedSettings settings;
    for( const char *how : { "pause", "crash" } )
    {
        QTemporaryDir store;
        BatchManager m( store.path() );
        QString error;
        ASSERT_TRUE(m.loadQueue( &error ));
        BatchJob job = cdngJob( QStringLiteral("r"), QStringLiteral("C:/clips/A"), QStringLiteral("A"), QStringLiteral("D:/out") );
        job.resume = true;
        ASSERT_TRUE(m.addJob( job, 200, &error ));
        m.store().find( QStringLiteral("r") )->state = QueuedJobState::Running;
        QJsonObject file = event( "file" );
        file.insert( QStringLiteral("frames"), 200.0 );
        QJsonObject resume = event( "resume" );
        resume.insert( QStringLiteral("credit"), 90.0 );
        emit m.pool().jobEvent( QStringLiteral("r"), file );
        emit m.pool().jobEvent( QStringLiteral("r"), resume );
        ASSERT_EQ(90, (int)findJob( m, QStringLiteral("r") )->framesDone);
        ASSERT_TRUE(m.store().save( &error ));
        {
            BatchJobStore reread( store.path() );
            ASSERT_TRUE(reread.load( &error ));
            ASSERT_EQ(90, (int)reread.at( 0 ).framesDone);
        }
        const bool pause = QByteArray( how ) == "pause";
        if( pause ) m.pauseJob( QStringLiteral("r") );
        emit m.pool().jobFinished( QStringLiteral("r"), -1, pause );
        const QueuedJob *q = findJob( m, QStringLiteral("r") );
        ASSERT_TRUE(q != nullptr);
        ASSERT_TRUE(q->state == ( pause ? QueuedJobState::Paused : QueuedJobState::Failed ));
        ASSERT_EQ(90, (int)q->framesDone);
        ASSERT_EQ(90, (int)BatchJobStore::cumulativeFramesDone( m.store().jobs() ));
        BatchJobStore reread( store.path() );
        ASSERT_TRUE(reread.load( &error ));
        ASSERT_EQ(90, (int)reread.at( 0 ).framesDone);
    }
}

/* INAPP-BATCH-SPLIT-C-GUI-1 r10 (adversary 27cc02ae A2, the json's shape with placeholder clip paths): a resumed
 * 100-frame CDNG job whose frames are all on disk. The child says FILE A frames=100, then RESUME A already_complete
 * existing=100 (that record carries no credit=), and is stopped before its DONE. Those 100 frames are on disk: the row
 * reads 100 at once, a save while it runs keeps 100, and the Paused (or crashed) row and queue.json stay at 100.
 * Control: the DONE exported=0 skipped=100 that follows in a full run settles the clip at 100, never 200. */
TEST(BatchManager, AResumedClipFoundCompleteCountsBeforeItsDone)
{
    IsolatedSettings settings;
    for( const char *how : { "pause", "crash", "done" } )
    {
        QTemporaryDir store;
        BatchManager m( store.path() );
        QString error;
        ASSERT_TRUE(m.loadQueue( &error ));
        BatchJob job = cdngJob( QStringLiteral("r"), QStringLiteral("C:/clips/A"), QStringLiteral("A"), QStringLiteral("D:/out") );
        job.resume = true;
        ASSERT_TRUE(m.addJob( job, 100, &error ));
        m.store().find( QStringLiteral("r") )->state = QueuedJobState::Running;
        QJsonObject file = event( "file" );
        file.insert( QStringLiteral("frames"), 100.0 );
        QJsonObject resume = event( "resume" );
        resume.insert( QStringLiteral("state"), QStringLiteral("already_complete") );
        resume.insert( QStringLiteral("existing"), 100.0 );
        resume.insert( QStringLiteral("highestSuffix"), 99.0 );
        emit m.pool().jobEvent( QStringLiteral("r"), file );
        emit m.pool().jobEvent( QStringLiteral("r"), resume );
        ASSERT_EQ(100, (int)findJob( m, QStringLiteral("r") )->framesDone);
        ASSERT_TRUE(m.store().save( &error ));
        {
            BatchJobStore reread( store.path() );
            ASSERT_TRUE(reread.load( &error ));
            ASSERT_EQ(100, (int)reread.at( 0 ).framesDone);
        }
        const QByteArray mode( how );
        if( mode == "done" )
        {
            QJsonObject done = event( "done" );
            done.insert( QStringLiteral("exported"), 0.0 );
            done.insert( QStringLiteral("skipped"), 100.0 );
            emit m.pool().jobEvent( QStringLiteral("r"), done );
            ASSERT_EQ(100, (int)findJob( m, QStringLiteral("r") )->framesDone);
            ASSERT_EQ(100, (int)findJob( m, QStringLiteral("r") )->framesTotal);
            continue;
        }
        const bool pause = mode == "pause";
        if( pause ) m.pauseJob( QStringLiteral("r") );
        emit m.pool().jobFinished( QStringLiteral("r"), -1, pause );
        const QueuedJob *q = findJob( m, QStringLiteral("r") );
        ASSERT_TRUE(q != nullptr);
        ASSERT_TRUE(q->state == ( pause ? QueuedJobState::Paused : QueuedJobState::Failed ));
        ASSERT_EQ(100, (int)q->framesDone);
        BatchJobStore reread( store.path() );
        ASSERT_TRUE(reread.load( &error ));
        ASSERT_EQ(100, (int)reread.at( 0 ).framesDone);
    }
}

/* INAPP-BATCH-SPLIT-C-GUI-1 r5 (adversary 09c50a6c A3, the json's input with placeholder clip paths): queue.json holds
 * paused jobs "a" and "A". On Windows both names are one folder, jobs/a, so they are one job id: the second is not
 * listed (it is kept verbatim in the file, like any entry this build cannot take) and removing "a" deletes nothing
 * the kept "A" entry still names (its receipt stays). Sibling: add refuses an id that differs from a queued one only
 * in case, and its receipt (the queued job's folder) is not deleted by that refusal. */
TEST(BatchManager, JobIdsThatDifferOnlyInCaseAreOneJob)
{
    IsolatedSettings settings;
    QTemporaryDir store;
    const QString receiptA = QDir( store.path() ).filePath( QStringLiteral("jobs/A/clip1.marxml") );
    ASSERT_TRUE(QDir().mkpath( QFileInfo( receiptA ).absolutePath() ));
    {
        QFile f( receiptA );
        ASSERT_TRUE(f.open( QIODevice::WriteOnly ));
        f.write( "<receipt/>" );
    }
    const QString receipta = QDir( store.path() ).filePath( QStringLiteral("jobs/a/clip1.marxml") );
    writeQueue( store.path(), QStringLiteral(
        "{\"schema\":\"mlvapp.batch-queue/1\",\"jobs\":["
        "{\"state\":\"paused\",\"job\":{\"id\":\"a\",\"clips\":[{\"path\":\"C:/clips/A\",\"receipt\":\"%1\",\"outputName\":\"A\"}],\"output\":\"D:/out\"}},"
        "{\"state\":\"paused\",\"job\":{\"id\":\"A\",\"clips\":[{\"path\":\"C:/clips/B\",\"receipt\":\"%2\",\"outputName\":\"B\"}],\"output\":\"D:/out\"}}]}" )
        .arg( receipta, receiptA ).toUtf8() );
    BatchManager m( store.path() );
    m.pool().setProgram( QDir( store.path() ).filePath( QStringLiteral("no-such-program.exe") ) );
    QString error;
    ASSERT_TRUE(m.loadQueue( &error ));
    /* r8 (adversary 7bc39e61 A1): the two entries name one document, so neither is listed; both are kept */
    ASSERT_EQ(0, m.store().jobs().size());
    ASSERT_TRUE(m.store().idInUse( QStringLiteral("a") ));

    /* add: "A" and "a" are taken; the refusal leaves the folder both share alone */
    BatchJob upper = cdngJob( QStringLiteral("A"), QStringLiteral("C:/clips/C"), QStringLiteral("C"), QStringLiteral("D:/out") );
    error.clear();
    ASSERT_TRUE(!m.addJob( upper, 0, &error ));
    ASSERT_TRUE(!error.isEmpty());
    ASSERT_TRUE(QFileInfo::exists( receiptA ));
    {
        BatchJobStore direct( QDir( store.path() ).filePath( QStringLiteral("direct") ) );
        ASSERT_TRUE(direct.add( cdngJob( QStringLiteral("x"), QStringLiteral("C:/clips/A"), QStringLiteral("A"), QStringLiteral("D:/out") ), 0, &error ));
        ASSERT_TRUE(!direct.add( cdngJob( QStringLiteral("X"), QStringLiteral("C:/clips/B"), QStringLiteral("B"), QStringLiteral("D:/out") ), 0, &error ));
        ASSERT_EQ(1, direct.count());
    }

    /* remove "a" is a no-op (not listed): both entries and the receipt survive a save */
    m.removeJob( QStringLiteral("a") );
    ASSERT_TRUE(QFileInfo::exists( receiptA ));
    ASSERT_TRUE(m.store().save( &error ));
    QFile saved( QDir( store.path() ).filePath( QStringLiteral("queue.json") ) );
    ASSERT_TRUE(saved.open( QIODevice::ReadOnly ));
    const QByteArray bytes = saved.readAll();
    ASSERT_TRUE(bytes.contains( "\"id\":\"A\"" ) || bytes.contains( "\"id\": \"A\"" ));
    ASSERT_TRUE(bytes.contains( "\"id\":\"a\"" ) || bytes.contains( "\"id\": \"a\"" ));
}

/* INAPP-BATCH-SPLIT-C-GUI-1 r9 (pass-8 A1: two queue entries share one job id; placeholder paths): both entries name
 * jobs/hold.json, so neither is listed, and Resume cannot rewrite the document the second entry still names. */
TEST(BatchManager, TwoEntriesThatShareAJobIdAreNeitherListed)
{
    IsolatedSettings settings;
    QTemporaryDir store;
    const QString doc = QDir( store.path() ).filePath( QStringLiteral("jobs/hold.json") );
    ASSERT_TRUE(QDir().mkpath( QFileInfo( doc ).absolutePath() ));
    const QByteArray docB( "{\"id\":\"hold\",\"clips\":[\"C:/c/B\"],\"output\":\"D:/b\"}" );
    {
        QFile f( doc );
        ASSERT_TRUE(f.open( QIODevice::WriteOnly ));
        f.write( docB );
    }
    writeQueue( store.path(), QByteArray(
        "{\"schema\":\"mlvapp.batch-queue/1\",\"jobs\":["
        "{\"state\":\"paused\",\"job\":{\"id\":\"hold\",\"clips\":[\"C:/c/A\"],\"output\":\"D:/a\"}},"
        "{\"state\":\"paused\",\"job\":{\"id\":\"hold\",\"clips\":[\"C:/c/B\"],\"output\":\"D:/b\"}}]}") );
    BatchManager m( store.path() );
    m.pool().setProgram( QDir( store.path() ).filePath( QStringLiteral("no-such-program.exe") ) );
    QString error;
    ASSERT_TRUE(m.loadQueue( &error ));
    ASSERT_EQ(0, m.store().jobs().size());
    ASSERT_TRUE(m.store().idInUse( QStringLiteral("hold") ));
    m.resumeJob( QStringLiteral("hold") );
    QFile after( doc );
    ASSERT_TRUE(after.open( QIODevice::ReadOnly ));
    ASSERT_TRUE(after.readAll() == docB);
}

/* INAPP-BATCH-SPLIT-C-GUI-1 r6 (adversary b5b3d699 A4, the json's input with placeholder paths): a job whose id is "."
 * is refused, and the cleanup after that refusal must not delete jobs/. (every queued job's document and receipts). */
TEST(BatchManager, ARefusedJobWithAnUnsafeIdDeletesNothing)
{
    IsolatedSettings settings;
    QTemporaryDir store;
    BatchManager m( store.path() );
    QString error;
    ASSERT_TRUE(m.loadQueue( &error ));
    ASSERT_TRUE(m.addJob( cdngJob( QStringLiteral("a"), QStringLiteral("C:/clips/A"), QStringLiteral("A"), QStringLiteral("D:/out") ), 0, &error ));
    const QString document = m.store().jobFilePath( QStringLiteral("a") );
    const QString receipt = QDir( store.path() ).filePath( QStringLiteral("jobs/a/clip1.marxml") );
    ASSERT_TRUE(QDir().mkpath( QFileInfo( receipt ).absolutePath() ));
    {
        QFile f( receipt );
        ASSERT_TRUE(f.open( QIODevice::WriteOnly ));
        f.write( "<receipt/>" );
    }
    for( const QString &id : { QStringLiteral("."), QStringLiteral(".."), QStringLiteral("a/..") } )
    {
        error.clear();
        ASSERT_TRUE(!m.addJob( cdngJob( id, QStringLiteral("C:/clips/B"), QStringLiteral("B"), QStringLiteral("D:/out") ), 0, &error ));
        ASSERT_TRUE(!error.isEmpty());
        ASSERT_TRUE(QFileInfo::exists( document ));
        ASSERT_TRUE(QFileInfo::exists( receipt ));
    }
}

namespace {

/* A folder link: a junction on Windows (needs no special rights), a symlink elsewhere. */
bool makeFolderLink( const QString &link, const QString &target )
{
#ifdef Q_OS_WIN
    QProcess mklink;
    mklink.start( QStringLiteral("cmd.exe"),
                  { QStringLiteral("/c"), QStringLiteral("mklink"), QStringLiteral("/J"),
                    QDir::toNativeSeparators( link ), QDir::toNativeSeparators( target ) } );
    return mklink.waitForFinished( 30000 ) && mklink.exitStatus() == QProcess::NormalExit && mklink.exitCode() == 0;
#else
    return QFile::link( target, link );
#endif
}

/* Removes the link itself, so the temporary folder is never cleaned up through it. */
struct FolderLink
{
    QString path;
    bool made;
    FolderLink( const QString &link, const QString &target ) : path( link ), made( makeFolderLink( link, target ) ) {}
    ~FolderLink()
    {
#ifdef Q_OS_WIN
        QDir().rmdir( path );
#else
        QFile::remove( path );
#endif
    }
};

/* Can one queue hold two jobs with output name "clip", the first writing to `first` and the second to `second`? */
bool bothAccepted( const QString &first, const QString &second )
{
    QTemporaryDir store;
    BatchManager m( store.path() );
    QString error;
    if( !m.loadQueue( &error ) ) return false;
    if( !m.addJob( cdngJob( QStringLiteral("one"), QStringLiteral("C:/clips/A"), QStringLiteral("clip"), first ), 0, &error ) ) return false;
    return m.addJob( cdngJob( QStringLiteral("two"), QStringLiteral("C:/clips/B"), QStringLiteral("clip"), second ), 0, &error );
}

} // namespace

/* INAPP-BATCH-SPLIT-C-GUI-1 r7 (adversary ef38a20a A1, the json's input): renders-link is a junction to renders-real,
 * and the destination folder "new" does not exist yet. Both spellings write to one folder, so the second job is
 * refused. The same when several folders are missing, when the missing part differs in case or ends in a dot, and
 * when the folder exists. Folders that really differ are still accepted. */
TEST(BatchManager, DestinationsThatMeetThroughALinkAreOneFolder)
{
    IsolatedSettings settings;
    QTemporaryDir root;
    const QString real = root.filePath( QStringLiteral("renders-real") );
    const QString other = root.filePath( QStringLiteral("renders-other") );
    const QString link = root.filePath( QStringLiteral("renders-link") );
    ASSERT_TRUE(QDir().mkpath( real ));
    ASSERT_TRUE(QDir().mkpath( other ));
    const FolderLink made( link, real );
    ASSERT_TRUE(made.made);

    /* missing below the link: both orders, one and three levels, case and trailing dot in the missing part */
    ASSERT_TRUE(!bothAccepted( link + QStringLiteral("/new"), real + QStringLiteral("/new") ));
    ASSERT_TRUE(!bothAccepted( real + QStringLiteral("/new"), link + QStringLiteral("/new") ));
    ASSERT_TRUE(!bothAccepted( link + QStringLiteral("/a/b/c"), real + QStringLiteral("/a/b/c") ));
    ASSERT_TRUE(!bothAccepted( link + QStringLiteral("/a/../NEW."), real + QStringLiteral("/new") ));
    /* the folder exists */
    ASSERT_TRUE(!bothAccepted( link, real ));
    ASSERT_TRUE(QDir().mkpath( real + QStringLiteral("/made") ));
    ASSERT_TRUE(!bothAccepted( link + QStringLiteral("/made"), real + QStringLiteral("/made") ));
    ASSERT_TRUE(!bothAccepted( link + QStringLiteral("/made/x"), real + QStringLiteral("/made/x") ));
    /* a link inside a linked folder */
    const FolderLink second( real + QStringLiteral("/hop"), other );
    ASSERT_TRUE(second.made);
    ASSERT_TRUE(!bothAccepted( link + QStringLiteral("/hop/new"), other + QStringLiteral("/new") ));
    /* really different folders */
    ASSERT_TRUE(bothAccepted( link + QStringLiteral("/new"), other + QStringLiteral("/new") ));
    ASSERT_TRUE(bothAccepted( link + QStringLiteral("/new"), real + QStringLiteral("/new2") ));
    ASSERT_TRUE(bothAccepted( link + QStringLiteral("/new"), real ));
    ASSERT_TRUE(bothAccepted( link + QStringLiteral("/new/x"), real + QStringLiteral("/new") ));
    /* the check itself creates nothing */
    ASSERT_TRUE(!QFileInfo::exists( real + QStringLiteral("/new") ));
}

/* INAPP-BATCH-SPLIT-C-GUI-1 r10 (adversary 3f4120a7 A1, the json's shape with placeholder paths): out-A and out-B are two
 * ordinary folders, and out-B/clip is a link to out-A/clip. Jobs writing output name "clip" to out-A and to out-B write
 * one folder, so the second is refused, in both orders. Controls: out-B/clip linked to another folder, and a link
 * under another output name, are still accepted. */
TEST(BatchManager, ClipFoldersThatMeetThroughALinkAreOneFolder)
{
    IsolatedSettings settings;
    QTemporaryDir root;
    const QString outA = root.filePath( QStringLiteral("out-A") );
    const QString outB = root.filePath( QStringLiteral("out-B") );
    const QString outC = root.filePath( QStringLiteral("out-C") );
    ASSERT_TRUE(QDir().mkpath( outA + QStringLiteral("/clip") ));
    ASSERT_TRUE(QDir().mkpath( outA + QStringLiteral("/elsewhere") ));
    ASSERT_TRUE(QDir().mkpath( outC ));
    /* r11: the link's parent must exist, or no link is made (r10's GREEN failed here, so its RED proved nothing) */
    ASSERT_TRUE(QDir().mkpath( outB ));
    const FolderLink joined( outB + QStringLiteral("/clip"), outA + QStringLiteral("/clip") );
    ASSERT_TRUE(joined.made);
    ASSERT_TRUE(!bothAccepted( outA, outB ));
    ASSERT_TRUE(!bothAccepted( outB, outA ));
    /* controls */
    const FolderLink apart( outC + QStringLiteral("/clip"), outA + QStringLiteral("/elsewhere") );
    ASSERT_TRUE(apart.made);
    ASSERT_TRUE(bothAccepted( outA, outC ));
    const FolderLink otherName( outC + QStringLiteral("/other"), outA + QStringLiteral("/clip") );
    ASSERT_TRUE(otherName.made);
    ASSERT_TRUE(bothAccepted( outA, outC ));
}

/* r7 A1: the same input reaching the queue through queue.json. At launch the later job is refused; an add after a
 * load is refused too. No child starts: the program does not exist. */
TEST(BatchManager, LoadedJobsThatMeetThroughALinkAreRefusedAtLaunchAndAtAdd)
{
    IsolatedSettings settings;
    QTemporaryDir root;
    const QString real = root.filePath( QStringLiteral("renders-real") );
    const QString link = root.filePath( QStringLiteral("renders-link") );
    ASSERT_TRUE(QDir().mkpath( real ));
    const FolderLink made( link, real );
    ASSERT_TRUE(made.made);
    QTemporaryDir store;
    writeQueue( store.path(), QStringLiteral(
        "{\"schema\":\"mlvapp.batch-queue/1\",\"jobs\":["
        "{\"state\":\"queued\",\"job\":{\"id\":\"j1\",\"clips\":[{\"path\":\"C:/clips/A\",\"outputName\":\"clip\"}],\"output\":\"%1/new\",\"format\":\"cdng\"}},"
        "{\"state\":\"queued\",\"job\":{\"id\":\"j2\",\"clips\":[{\"path\":\"C:/clips/B\",\"outputName\":\"clip\"}],\"output\":\"%2/new\",\"format\":\"cdng\"}}]}" )
        .arg( link, real ).toUtf8() );
    BatchManager m( store.path() );
    m.pool().setProgram( QDir( store.path() ).filePath( QStringLiteral("no-such-program.exe") ) );
    QString error;
    ASSERT_TRUE(m.loadQueue( &error ));
    ASSERT_EQ(2, m.store().jobs().size());
    error.clear();
    ASSERT_TRUE(!m.addJob( cdngJob( QStringLiteral("j3"), QStringLiteral("C:/clips/C"), QStringLiteral("CLIP"), real + QStringLiteral("/new") ), 0, &error ));
    ASSERT_TRUE(error.contains( QStringLiteral("'j1'") ));
    m.startQueue();
    const QueuedJob *j1 = findJob( m, QStringLiteral("j1") );
    const QueuedJob *j2 = findJob( m, QStringLiteral("j2") );
    ASSERT_TRUE(j1 != nullptr && j2 != nullptr);
    ASSERT_TRUE(!j1->message.contains( QStringLiteral("also the output") ));
    ASSERT_TRUE(j2->state == QueuedJobState::Failed);
    ASSERT_TRUE(j2->message.contains( QStringLiteral("also the output") ));
    ASSERT_EQ(0, m.pool().runningCount());
}

/* r7 A1 sibling: the link is there but the folder it points to is not yet (another job will create it). */
TEST(BatchManager, ALinkToAFolderThatDoesNotExistYetIsFollowed)
{
    IsolatedSettings settings;
    QTemporaryDir root;
    const QString real = root.filePath( QStringLiteral("later-real") );
    const QString link = root.filePath( QStringLiteral("later-link") );
    ASSERT_TRUE(QDir().mkpath( real ));
    const FolderLink made( link, real );
    ASSERT_TRUE(made.made);
    ASSERT_TRUE(QDir().rmdir( real ));
    ASSERT_TRUE(!bothAccepted( link + QStringLiteral("/new"), real + QStringLiteral("/new") ));
    ASSERT_TRUE(!bothAccepted( link, real ));
    ASSERT_TRUE(bothAccepted( link + QStringLiteral("/new"), root.filePath( QStringLiteral("other/new") ) ));
}

#ifdef Q_OS_WIN
/* r7 A1 siblings: other Windows spellings of one existing folder above a missing one. An 8.3 short name (skipped
 * where the volume makes none), and a junction whose own path is longer than 260 characters. */
TEST(BatchManager, ShortNamesAndLongPathsAboveAMissingFolderAreOneFolder)
{
    IsolatedSettings settings;
    QTemporaryDir root;
    const QString real = root.filePath( QStringLiteral("a folder with a long name") );
    ASSERT_TRUE(QDir().mkpath( real ));
    wchar_t shortName[1024] = {};
    const std::wstring nativeReal = QDir::toNativeSeparators( real ).toStdWString();
    const DWORD length = GetShortPathNameW( nativeReal.c_str(), shortName, 1024 );
    if( length > 0 && length < 1024 )
    {
        const QString shortSpelling = QString::fromWCharArray( shortName, int( length ) );
        ASSERT_TRUE(!bothAccepted( shortSpelling + QStringLiteral("\\new"), real + QStringLiteral("/new") ));
    }

    /* the junction is made at a short path, then its parent is moved to a deep one */
    const QString holder = root.filePath( QStringLiteral("holder") );
    ASSERT_TRUE(QDir().mkpath( holder ));
    ASSERT_TRUE(makeFolderLink( holder + QStringLiteral("/link"), real ));
    QString deep = root.path();
    while( deep.size() < 300 ) deep += QStringLiteral("/") + QString( 40, QLatin1Char('d') );
    ASSERT_TRUE(QDir().mkpath( deep ));
    ASSERT_TRUE(QDir().rename( holder, deep + QStringLiteral("/holder") ));
    const QString deepLink = deep + QStringLiteral("/holder/link");
    const bool refused = !bothAccepted( deepLink + QStringLiteral("/new"), real + QStringLiteral("/new") );
    ASSERT_TRUE(QDir().rmdir( deepLink ));
    ASSERT_TRUE(refused);
}
#endif

namespace {

void writeFile( const QString &path, const QByteArray &bytes )
{
    QDir().mkpath( QFileInfo( path ).absolutePath() );
    QFile f( path );
    f.open( QIODevice::WriteOnly );
    f.write( bytes );
}

QByteArray readFile( const QString &path )
{
    QFile f( path );
    return f.open( QIODevice::ReadOnly ) ? f.readAll() : QByteArray();
}

} // namespace

/* INAPP-BATCH-SPLIT-C-GUI-1 r8 (adversary 15437f24 A1, the json's input with a temporary folder for C:/keep): the
 * valid paused job j is loaded, jobs/j is a folder link to a folder of unrelated files, and Remove is pressed. The
 * job stays listed (in the window and in queue.json), its row says why, and nothing behind the link is deleted.
 * Siblings: a refused add whose new id names a linked folder, and a link inside the job's own folder, delete nothing
 * behind the link either. */
TEST(BatchManager, RemovingAJobNeverDeletesThroughALink)
{
    IsolatedSettings settings;
    QTemporaryDir root;
    const QString keep = root.filePath( QStringLiteral("keep") );
    const QString keepFile = keep + QStringLiteral("/keep.txt");
    writeFile( keepFile, "keep" );
    QTemporaryDir store;
    writeQueue( store.path(),
        "{\"schema\":\"mlvapp.batch-queue/1\",\"jobs\":["
        "{\"state\":\"paused\",\"job\":{\"id\":\"j\",\"clips\":[{\"path\":\"C:/clips/A\",\"outputName\":\"A\"}],\"output\":\"D:/out\",\"format\":\"cdng\"}},"
        "{\"state\":\"paused\",\"job\":{\"id\":\"k\",\"clips\":[{\"path\":\"C:/clips/B\",\"outputName\":\"B\"}],\"output\":\"D:/out2\",\"format\":\"cdng\"}}]}" );
    ASSERT_TRUE(QDir().mkpath( store.filePath( QStringLiteral("jobs/k") ) ));
    writeFile( store.filePath( QStringLiteral("jobs/k/clip1.marxml") ), "<receipt/>" );
    const FolderLink jobFolder( store.filePath( QStringLiteral("jobs/j") ), keep );
    ASSERT_TRUE(jobFolder.made);
    const FolderLink inner( store.filePath( QStringLiteral("jobs/k/inner") ), keep );
    ASSERT_TRUE(inner.made);
    BatchManager m( store.path() );
    m.pool().setProgram( QDir( store.path() ).filePath( QStringLiteral("no-such-program.exe") ) );
    QString error;
    ASSERT_TRUE(m.loadQueue( &error ));
    ASSERT_EQ(2, m.store().jobs().size());

    m.removeJob( QStringLiteral("j") );
    ASSERT_TRUE(QFileInfo::exists( keepFile ));
    const QueuedJob *q = findJob( m, QStringLiteral("j") );
    ASSERT_TRUE(q != nullptr);
    ASSERT_TRUE(q->message.contains( QStringLiteral("link") ));
    {
        BatchJobStore reread( store.path() );
        ASSERT_TRUE(reread.load( &error ));
        ASSERT_TRUE(reread.find( QStringLiteral("j") ) != nullptr);
    }

    /* a link inside the job's own folder: the job goes, its receipt goes, the linked folder's files stay */
    m.removeJob( QStringLiteral("k") );
    ASSERT_TRUE(findJob( m, QStringLiteral("k") ) == nullptr);
    ASSERT_TRUE(!QFileInfo::exists( store.filePath( QStringLiteral("jobs/k/clip1.marxml") ) ));
    ASSERT_TRUE(QFileInfo::exists( keepFile ));

    /* a refused new job (no destination) whose id names a linked folder */
    const FolderLink newFolder( store.filePath( QStringLiteral("jobs/n") ), keep );
    ASSERT_TRUE(newFolder.made);
    error.clear();
    ASSERT_TRUE(!m.addJob( cdngJob( QStringLiteral("n"), QStringLiteral("C:/clips/C"), QStringLiteral("C"), QString() ), 0, &error ));
    ASSERT_TRUE(QFileInfo::exists( keepFile ));
}

/* INAPP-BATCH-SPLIT-C-GUI-1 r10 (adversary 27cc02ae A1, the json's shape with placeholder clip paths and a temporary
 * folder for C:/keep): the store's jobs folder itself is a link to keep, which holds j.json and j/unrelated.txt. The
 * paused job j is loaded and Remove is pressed: it stays listed (in the window and in queue.json), its row says why,
 * and nothing behind the link is deleted. Sibling: a refused add whose new id n has files behind that link deletes
 * none of them. */
TEST(BatchManager, RemovingAJobNeverDeletesThroughALinkedJobsFolder)
{
    IsolatedSettings settings;
    QTemporaryDir root;
    const QString keep = root.filePath( QStringLiteral("keep") );
    writeFile( keep + QStringLiteral("/j.json"), "{}" );
    writeFile( keep + QStringLiteral("/j/unrelated.txt"), "keep" );
    writeFile( keep + QStringLiteral("/n.json"), "{}" );
    writeFile( keep + QStringLiteral("/n/unrelated.txt"), "keep" );
    QTemporaryDir store;
    writeQueue( store.path(),
        "{\"schema\":\"mlvapp.batch-queue/1\",\"jobs\":["
        "{\"state\":\"paused\",\"job\":{\"id\":\"j\",\"clips\":[{\"path\":\"C:/clips/A\",\"outputName\":\"A\"}],\"output\":\"D:/out\",\"format\":\"cdng\"}}]}" );
    const FolderLink jobs( store.filePath( QStringLiteral("jobs") ), keep );
    ASSERT_TRUE(jobs.made);
    BatchManager m( store.path() );
    m.pool().setProgram( QDir( store.path() ).filePath( QStringLiteral("no-such-program.exe") ) );
    QString error;
    ASSERT_TRUE(m.loadQueue( &error ));
    ASSERT_EQ(1, m.store().jobs().size());

    m.removeJob( QStringLiteral("j") );
    ASSERT_TRUE(QFileInfo::exists( keep + QStringLiteral("/j.json") ));
    ASSERT_TRUE(QFileInfo::exists( keep + QStringLiteral("/j/unrelated.txt") ));
    const QueuedJob *q = findJob( m, QStringLiteral("j") );
    ASSERT_TRUE(q != nullptr);
    ASSERT_TRUE(q->message.contains( QStringLiteral("link") ));
    {
        BatchJobStore reread( store.path() );
        ASSERT_TRUE(reread.load( &error ));
        ASSERT_TRUE(reread.find( QStringLiteral("j") ) != nullptr);
    }

    /* a refused new job (no destination) whose id has files behind the linked jobs folder */
    error.clear();
    ASSERT_TRUE(!m.addJob( cdngJob( QStringLiteral("n"), QStringLiteral("C:/clips/C"), QStringLiteral("C"), QString() ), 0, &error ));
    ASSERT_TRUE(QFileInfo::exists( keep + QStringLiteral("/n.json") ));
    ASSERT_TRUE(QFileInfo::exists( keep + QStringLiteral("/n/unrelated.txt") ));
}

namespace {

/* bothAccepted with a given output name for both jobs */
bool bothAcceptedNamed( const QString &first, const QString &second, const QString &name )
{
    QTemporaryDir store;
    BatchManager m( store.path() );
    QString error;
    if( !m.loadQueue( &error ) ) return false;
    if( !m.addJob( cdngJob( QStringLiteral("one"), QStringLiteral("C:/clips/A"), name, first ), 0, &error ) ) return false;
    return m.addJob( cdngJob( QStringLiteral("two"), QStringLiteral("C:/clips/B"), name, second ), 0, &error );
}

} // namespace

/* INAPP-BATCH-SPLIT-C-GUI-1 r12 (adversary 43d3a7f3 A1): a clip's folder is asked on disk by the job's own output
 * name, never by its folded key. NTFS keeps KELVIN SIGN (U+212A) and "k" apart while the key folds both to "k", so a
 * link at out-B/<U+212A>lip to out-A/<U+212A>lip was missed (the key probe asks for out-b/klip, which does not exist)
 * and both jobs were accepted: the json's case-sensitive-volume input, reproduced on Windows. The json's own
 * uppercase name (CLIP) is checked as well. Control: the same name linked to another folder is still accepted. */
TEST(BatchManager, ClipFoldersAreAskedByTheirOwnNameNotTheirKey)
{
    IsolatedSettings settings;
    QTemporaryDir root;
    const QString kelvin = QString( QChar( 0x212A ) ) + QStringLiteral("lip");
    const QString outA = root.filePath( QStringLiteral("out-A") );
    const QString outB = root.filePath( QStringLiteral("out-B") );
    const QString outC = root.filePath( QStringLiteral("out-C") );
    ASSERT_TRUE(QDir().mkpath( outA + QStringLiteral("/") + kelvin ));
    ASSERT_TRUE(QDir().mkpath( outA + QStringLiteral("/CLIP") ));
    ASSERT_TRUE(QDir().mkpath( outA + QStringLiteral("/elsewhere") ));
    ASSERT_TRUE(QDir().mkpath( outB ));
    ASSERT_TRUE(QDir().mkpath( outC ));
    const FolderLink joined( outB + QStringLiteral("/") + kelvin, outA + QStringLiteral("/") + kelvin );
    ASSERT_TRUE(joined.made);
    ASSERT_TRUE(!bothAcceptedNamed( outA, outB, kelvin ));
    ASSERT_TRUE(!bothAcceptedNamed( outB, outA, kelvin ));
    const FolderLink upper( outB + QStringLiteral("/CLIP"), outA + QStringLiteral("/CLIP") );
    ASSERT_TRUE(upper.made);
    ASSERT_TRUE(!bothAcceptedNamed( outA, outB, QStringLiteral("CLIP") ));
    ASSERT_TRUE(!bothAcceptedNamed( outB, outA, QStringLiteral("CLIP") ));
    /* control */
    const FolderLink apart( outC + QStringLiteral("/") + kelvin, outA + QStringLiteral("/elsewhere") );
    ASSERT_TRUE(apart.made);
    ASSERT_TRUE(bothAcceptedNamed( outA, outC, kelvin ));
}

/* r12 (adversary 43d3a7f3 A2, the json's shape with temporary folders): jobs/j passed the caller's link check and
 * was then swapped for a link to keep before the walk. removeFolderKeepingLinks, handed that link, deletes nothing
 * behind it. Controls: an ordinary folder is removed whole, and a link inside one goes while its target's files stay. */
TEST(BatchManager, AJobFolderSwappedForALinkAfterTheCheckDeletesNothing)
{
    IsolatedSettings settings;
    QTemporaryDir root;
    const QString keep = root.filePath( QStringLiteral("keep") );
    writeFile( keep + QStringLiteral("/keep.txt"), "KEEP" );
    writeFile( keep + QStringLiteral("/sub/inner.txt"), "KEEP" );
    QTemporaryDir store;
    ASSERT_TRUE(QDir().mkpath( store.filePath( QStringLiteral("jobs") ) ));
    {
        const FolderLink swapped( store.filePath( QStringLiteral("jobs/j") ), keep );
        ASSERT_TRUE(swapped.made);
        BatchManager::removeFolderKeepingLinks( store.filePath( QStringLiteral("jobs/j") ) );
        ASSERT_TRUE(QFileInfo::exists( keep + QStringLiteral("/keep.txt") ));
        ASSERT_TRUE(QFileInfo::exists( keep + QStringLiteral("/sub/inner.txt") ));
    }
    /* controls */
    const QString plain = store.filePath( QStringLiteral("jobs/p") );
    writeFile( plain + QStringLiteral("/a.txt"), "x" );
    writeFile( plain + QStringLiteral("/deep/b.txt"), "x" );
    BatchManager::removeFolderKeepingLinks( plain );
    ASSERT_TRUE(!QFileInfo::exists( plain ));
    const QString holder = store.filePath( QStringLiteral("jobs/h") );
    writeFile( holder + QStringLiteral("/c.txt"), "x" );
    {
        const FolderLink inner( holder + QStringLiteral("/inner"), keep );
        ASSERT_TRUE(inner.made);
        BatchManager::removeFolderKeepingLinks( holder );
        ASSERT_TRUE(!QFileInfo::exists( holder + QStringLiteral("/c.txt") ));
        ASSERT_TRUE(QFileInfo::exists( keep + QStringLiteral("/keep.txt") ));
        ASSERT_TRUE(QFileInfo::exists( keep + QStringLiteral("/sub/inner.txt") ));
    }
}

namespace {

QStringList g_batchWarnings;

void captureBatchWarning( QtMsgType type, const QMessageLogContext &, const QString &message )
{
    if( type == QtWarningMsg ) g_batchWarnings << message;
}

/* Collects qWarning lines while it lives (the log the window's crash-forensics sink writes to a file). */
struct CapturedWarnings
{
    QtMessageHandler previous;
    CapturedWarnings() { g_batchWarnings.clear(); previous = qInstallMessageHandler( captureBatchWarning ); }
    ~CapturedWarnings() { qInstallMessageHandler( previous ); }
    bool mention( const QString &path ) const
    {
        for( const QString &line : g_batchWarnings ) if( line.contains( QDir::toNativeSeparators( path ) ) ) return true;
        return false;
    }
};

} // namespace

/* INAPP-BATCH-SPLIT-C-GUI-1 r13 (CoS G4 on PR 970): a refused delete leaves a visible trace. removeFolderKeepingLinks
 * handed a folder swapped for a link returns false, names it in *refused and logs a warning naming it. On Windows,
 * Remove of a job whose folder another program holds open for writing (a scanner or an indexer) keeps the folder,
 * emits jobFilesKept with the job and the folder, and logs it. Controls: an ordinary folder and a missing one return
 * true with nothing logged, and an ordinary Remove emits nothing. Platforms exercised: the link part runs wherever
 * this suite builds; the held-folder part is Windows only (a POSIX folder cannot be held that way). */
TEST(BatchManager, ARefusedDeleteLeavesAVisibleTrace)
{
    IsolatedSettings settings;
    QTemporaryDir root;
    const QString keep = root.filePath( QStringLiteral("keep") );
    writeFile( keep + QStringLiteral("/keep.txt"), "KEEP" );
    QTemporaryDir store;
    ASSERT_TRUE(QDir().mkpath( store.filePath( QStringLiteral("jobs") ) ));
    {
        const QString link = store.filePath( QStringLiteral("jobs/j") );
        const FolderLink swapped( link, keep );
        ASSERT_TRUE(swapped.made);
        const CapturedWarnings warnings;
        QString refused;
        const bool whole = BatchManager::removeFolderKeepingLinks( link, &refused );
        ASSERT_TRUE(!whole);
        ASSERT_TRUE(QDir::cleanPath( refused ) == QDir::cleanPath( link ));
        ASSERT_TRUE(warnings.mention( link ));
        ASSERT_TRUE(QFileInfo::exists( keep + QStringLiteral("/keep.txt") ));
    }
    /* controls: an ordinary folder, and a missing one */
    {
        const QString plain = store.filePath( QStringLiteral("jobs/p") );
        writeFile( plain + QStringLiteral("/a.txt"), "x" );
        const CapturedWarnings warnings;
        QString refused;
        ASSERT_TRUE(BatchManager::removeFolderKeepingLinks( plain, &refused ));
        ASSERT_TRUE(BatchManager::removeFolderKeepingLinks( store.filePath( QStringLiteral("jobs/missing") ), &refused ));
        ASSERT_TRUE(refused.isEmpty());
        ASSERT_TRUE(g_batchWarnings.isEmpty());
        ASSERT_TRUE(!QFileInfo::exists( plain ));
    }
#ifdef Q_OS_WIN
    writeQueue( store.path(),
        "{\"schema\":\"mlvapp.batch-queue/1\",\"jobs\":["
        "{\"state\":\"paused\",\"job\":{\"id\":\"h\",\"clips\":[{\"path\":\"C:/clips/A\",\"outputName\":\"A\"}],\"output\":\"D:/out\",\"format\":\"cdng\"}},"
        "{\"state\":\"paused\",\"job\":{\"id\":\"c\",\"clips\":[{\"path\":\"C:/clips/B\",\"outputName\":\"B\"}],\"output\":\"D:/out2\",\"format\":\"cdng\"}}]}" );
    const QString held = store.filePath( QStringLiteral("jobs/h") );
    writeFile( held + QStringLiteral("/clip1.marxml"), "<receipt/>" );
    writeFile( store.filePath( QStringLiteral("jobs/c/clip1.marxml") ), "<receipt/>" );
    BatchManager m( store.path() );
    m.pool().setProgram( QDir( store.path() ).filePath( QStringLiteral("no-such-program.exe") ) );
    QString error;
    ASSERT_TRUE(m.loadQueue( &error ));
    QStringList kept;
    QObject::connect( &m, &BatchManager::jobFilesKept, [&]( const QString &id, const QString &message ) {
        kept << id + QStringLiteral("|") + message;
    } );
    const std::wstring heldNative = QDir::toNativeSeparators( held ).toStdWString();
    HANDLE writer = CreateFileW( heldNative.c_str(), FILE_ADD_FILE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                 nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr );
    ASSERT_TRUE(writer != INVALID_HANDLE_VALUE);
    bool mentioned = false;
    {
        const CapturedWarnings warnings;
        m.removeJob( QStringLiteral("h") );
        mentioned = warnings.mention( held );
    }
    CloseHandle( writer );
    ASSERT_TRUE(findJob( m, QStringLiteral("h") ) == nullptr);
    ASSERT_EQ(1, static_cast<int>( kept.size() ));
    ASSERT_TRUE(kept.first().startsWith( QStringLiteral("h|") ));
    ASSERT_TRUE(kept.first().contains( QDir::toNativeSeparators( held ) ));
    ASSERT_TRUE(mentioned);
    ASSERT_TRUE(QFileInfo::exists( held + QStringLiteral("/clip1.marxml") ));
    /* control: an ordinary Remove */
    m.removeJob( QStringLiteral("c") );
    ASSERT_EQ(1, static_cast<int>( kept.size() ));
    ASSERT_TRUE(!QFileInfo::exists( store.filePath( QStringLiteral("jobs/c") ) ));
#endif
}

/* r13 (adversary 87c40814 A2, the json's input with temporary folders): a link inside an ordinary job folder is kept
 * with its folder, and that is said. Remove of job n, whose jobs/n holds inner (a link to unrelated files), emits
 * jobFilesKept naming inner and logs it; the receipt goes and nothing behind the link is deleted; the walk itself
 * returns false and names inner. Sibling (the same silence): on Windows a receipt another program holds open without
 * delete sharing is kept and said the same way. The json's A1 input (a POSIX swap during the walk) cannot run on this
 * Windows host; on Linux and macOS the walk keeps r12's one-time lstat check (r14: OPEN, card=BATCH-POSIX-FOLDER-WALK-BY-FD-1). */
TEST(BatchManager, AKeptLinkOrFileInsideAJobFolderIsSaid)
{
    IsolatedSettings settings;
    QTemporaryDir root;
    const QString keep = root.filePath( QStringLiteral("keep") );
    writeFile( keep + QStringLiteral("/keep.txt"), "KEEP" );
    QTemporaryDir store;
    writeQueue( store.path(),
        "{\"schema\":\"mlvapp.batch-queue/1\",\"jobs\":["
        "{\"state\":\"paused\",\"job\":{\"id\":\"n\",\"clips\":[{\"path\":\"C:/clips/A\",\"outputName\":\"A\"}],\"output\":\"D:/out\",\"format\":\"cdng\"}},"
        "{\"state\":\"paused\",\"job\":{\"id\":\"u\",\"clips\":[{\"path\":\"C:/clips/B\",\"outputName\":\"B\"}],\"output\":\"D:/out2\",\"format\":\"cdng\"}}]}" );
    const QString nested = store.filePath( QStringLiteral("jobs/n") );
    writeFile( nested + QStringLiteral("/clip1.marxml"), "<receipt/>" );
    const FolderLink inner( nested + QStringLiteral("/inner"), keep );
    ASSERT_TRUE(inner.made);
    BatchManager m( store.path() );
    m.pool().setProgram( QDir( store.path() ).filePath( QStringLiteral("no-such-program.exe") ) );
    QString error;
    ASSERT_TRUE(m.loadQueue( &error ));
    QStringList kept;
    QObject::connect( &m, &BatchManager::jobFilesKept, [&]( const QString &id, const QString &message ) {
        kept << id + QStringLiteral("|") + message;
    } );
    bool mentioned = false;
    {
        const CapturedWarnings warnings;
        m.removeJob( QStringLiteral("n") );
        mentioned = warnings.mention( inner.path );
    }
    ASSERT_TRUE(findJob( m, QStringLiteral("n") ) == nullptr);
    ASSERT_EQ(1, static_cast<int>( kept.size() ));
    ASSERT_TRUE(kept.first().startsWith( QStringLiteral("n|") ));
    ASSERT_TRUE(kept.first().contains( QDir::toNativeSeparators( inner.path ) ));
    ASSERT_TRUE(mentioned);
    ASSERT_TRUE(!QFileInfo::exists( nested + QStringLiteral("/clip1.marxml") ));
    ASSERT_TRUE(QFileInfo::exists( keep + QStringLiteral("/keep.txt") ));
    {
        QString refused;
        const bool whole = BatchManager::removeFolderKeepingLinks( nested, &refused );
        ASSERT_TRUE(!whole);
        ASSERT_TRUE(QDir::cleanPath( refused ) == QDir::cleanPath( inner.path ));
        ASSERT_TRUE(QFileInfo::exists( keep + QStringLiteral("/keep.txt") ));
    }
#ifdef Q_OS_WIN
    const QString locked = store.filePath( QStringLiteral("jobs/u/clip1.marxml") );
    writeFile( locked, "<receipt/>" );
    const std::wstring lockedNative = QDir::toNativeSeparators( locked ).toStdWString();
    HANDLE reader = CreateFileW( lockedNative.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                 FILE_ATTRIBUTE_NORMAL, nullptr );
    ASSERT_TRUE(reader != INVALID_HANDLE_VALUE);
    bool lockedMentioned = false;
    {
        const CapturedWarnings warnings;
        m.removeJob( QStringLiteral("u") );
        lockedMentioned = warnings.mention( locked );
    }
    CloseHandle( reader );
    ASSERT_TRUE(findJob( m, QStringLiteral("u") ) == nullptr);
    ASSERT_EQ(2, static_cast<int>( kept.size() ));
    ASSERT_TRUE(kept.last().startsWith( QStringLiteral("u|") ));
    ASSERT_TRUE(kept.last().contains( QDir::toNativeSeparators( locked ) ));
    ASSERT_TRUE(lockedMentioned);
    ASSERT_TRUE(QFileInfo::exists( locked ));
#endif
}

/* r13 (adversary bf5cedd3 A1, the json's input with temporary folders): the store folder is renamed after the queue
 * was loaded and its path replaced by a link to a victim folder holding jobs/j.json and jobs/j/. Remove j then deletes
 * nothing in the victim. Platforms exercised: Windows only. There the swap itself is refused (queue.lock is held open
 * inside the store, so the folder cannot be renamed). r14 (hub ruling 2026-12-05): on Linux and macOS nothing holds the
 * store, so this swap is not stopped there; that half is OPEN under card=BATCH-POSIX-FOLDER-WALK-BY-FD-1 and asserts
 * nothing here. */
TEST(BatchManager, AStoreSwappedForALinkAfterLoadDeletesNothingBehindIt)
{
    IsolatedSettings settings;
    QTemporaryDir root;
    const QString storePath = root.filePath( QStringLiteral("store") );
    const QString moved = root.filePath( QStringLiteral("moved") );
    const QString victim = root.filePath( QStringLiteral("victim") );
    writeQueue( storePath,
        "{\"schema\":\"mlvapp.batch-queue/1\",\"jobs\":["
        "{\"state\":\"paused\",\"job\":{\"id\":\"j\",\"clips\":[{\"path\":\"C:/clips/A\",\"outputName\":\"A\"}],\"output\":\"D:/out\",\"format\":\"cdng\"}}]}" );
    writeFile( storePath + QStringLiteral("/jobs/j/clip1.marxml"), "<receipt/>" );
    writeFile( victim + QStringLiteral("/jobs/j.json"), "VICTIM" );
    writeFile( victim + QStringLiteral("/jobs/j/keep.txt"), "VICTIM" );
    {
        BatchManager m( storePath );
        m.pool().setProgram( QDir( storePath ).filePath( QStringLiteral("no-such-program.exe") ) );
        QString error;
        ASSERT_TRUE(m.loadQueue( &error ));
        const bool swappedAway = QDir().rename( storePath, moved );
#ifdef Q_OS_WIN
        ASSERT_TRUE(!swappedAway);
#else
        if( swappedAway ) QDir().rename( moved, storePath ); /* card=BATCH-POSIX-FOLDER-WALK-BY-FD-1 */
#endif
    }
}

/* r14 (adversary 734e7bc0 A4, CoS G4 on PR 970; the json's input with temporary folders): a loaded paused job j whose
 * jobs/j is already a link is not removed, and that refusal is logged and announced like every other one: a warning
 * names jobs/j and jobFilesKept(j, message naming jobs/j) is emitted, besides the row's own message. Nothing behind the
 * link is deleted. Control: an ordinary Remove logs and emits nothing. Platforms exercised: wherever the suite builds
 * (FolderLink is a junction on Windows, a symlink elsewhere); run on Windows only. */
TEST(BatchManager, ARemoveRefusedAtALinkIsLoggedAndAnnounced)
{
    IsolatedSettings settings;
    QTemporaryDir root;
    const QString keep = root.filePath( QStringLiteral("keep") );
    writeFile( keep + QStringLiteral("/keep.txt"), "KEEP" );
    QTemporaryDir store;
    writeQueue( store.path(),
        "{\"schema\":\"mlvapp.batch-queue/1\",\"jobs\":["
        "{\"state\":\"paused\",\"job\":{\"id\":\"j\",\"clips\":[{\"path\":\"C:/clips/A\",\"outputName\":\"A\"}],\"output\":\"D:/out\",\"format\":\"cdng\"}},"
        "{\"state\":\"paused\",\"job\":{\"id\":\"c\",\"clips\":[{\"path\":\"C:/clips/B\",\"outputName\":\"B\"}],\"output\":\"D:/out2\",\"format\":\"cdng\"}}]}" );
    writeFile( store.filePath( QStringLiteral("jobs/c/clip1.marxml") ), "<receipt/>" );
    const QString linked = store.filePath( QStringLiteral("jobs/j") );
    const FolderLink jobFolder( linked, keep );
    ASSERT_TRUE(jobFolder.made);
    BatchManager m( store.path() );
    m.pool().setProgram( QDir( store.path() ).filePath( QStringLiteral("no-such-program.exe") ) );
    QString error;
    ASSERT_TRUE(m.loadQueue( &error ));
    QStringList kept;
    QObject::connect( &m, &BatchManager::jobFilesKept, [&]( const QString &id, const QString &message ) {
        kept << id + QStringLiteral("|") + message;
    } );
    bool mentioned = false;
    {
        const CapturedWarnings warnings;
        m.removeJob( QStringLiteral("j") );
        mentioned = warnings.mention( linked );
    }
    ASSERT_TRUE(findJob( m, QStringLiteral("j") ) != nullptr);
    ASSERT_TRUE(QFileInfo::exists( keep + QStringLiteral("/keep.txt") ));
    ASSERT_TRUE(mentioned);
    ASSERT_EQ(1, static_cast<int>( kept.size() ));
    ASSERT_TRUE(kept.first().startsWith( QStringLiteral("j|") ));
    ASSERT_TRUE(kept.first().contains( QDir::toNativeSeparators( linked ) ));
    /* control: an ordinary Remove */
    {
        const CapturedWarnings warnings;
        m.removeJob( QStringLiteral("c") );
        ASSERT_TRUE(g_batchWarnings.isEmpty());
    }
    ASSERT_EQ(1, static_cast<int>( kept.size() ));
    ASSERT_TRUE(findJob( m, QStringLiteral("c") ) == nullptr);
    ASSERT_TRUE(!QFileInfo::exists( store.filePath( QStringLiteral("jobs/c") ) ));
}

/* r12 (adversary 43d3a7f3 A3, the json's shape with an extension-less clip placeholder): a child is started only after
 * Running and the output claim are saved, so a window killed right after the start reopens the job Paused and Resume
 * adds --resume. Here queue.json is replaced by a folder before Start queue: the save fails, so the job ends Failed with
 * the save message, holds no claim, and no child is started. Control: with a writable queue the start is tried and its
 * own error (no such program) is kept. */
TEST(BatchManager, AChildStartsOnlyAfterRunningIsSaved)
{
    IsolatedSettings settings;
    const QByteArray queue =
        "{\"schema\":\"mlvapp.batch-queue/1\",\"jobs\":["
        "{\"state\":\"queued\",\"job\":{\"id\":\"j\",\"clips\":[{\"path\":\"C:/clips/A\",\"outputName\":\"A\"}],\"output\":\"C:/renders\",\"format\":\"cdng\"}}]}";
    for( int writable = 0; writable < 2; ++writable )
    {
        QTemporaryDir store;
        writeQueue( store.path(), queue );
        BatchManager m( store.path() );
        m.pool().setProgram( QDir( store.path() ).filePath( QStringLiteral("no-such-program.exe") ) );
        QString error;
        ASSERT_TRUE(m.loadQueue( &error ));
        const QString queueFile = QDir( store.path() ).filePath( QStringLiteral("queue.json") );
        if( !writable )
        {
            ASSERT_TRUE(QFile::remove( queueFile ));
            ASSERT_TRUE(QDir().mkpath( queueFile ));
        }
        m.startQueue();
        const QueuedJob *q = findJob( m, QStringLiteral("j") );
        ASSERT_TRUE(q != nullptr);
        ASSERT_TRUE(q->state == QueuedJobState::Failed);
        ASSERT_EQ(0, m.pool().runningCount());
        if( !writable )
        {
            ASSERT_TRUE(q->message.contains( QStringLiteral("could not be saved") ));
            ASSERT_TRUE(!q->outputClaimed);
        }
        else
        {
            ASSERT_TRUE(!q->message.isEmpty());
            ASSERT_TRUE(!q->message.contains( QStringLiteral("could not be saved") ));
        }
    }
}

/* r8 (adversary 15437f24 A2, the json's input): queue.json holds an entry this build cannot read (job schema
 * mlvapp.batch-job/2) with id "hold" and a readable paused CDNG job "hold"; jobs/hold.json is the future document.
 * The kept entry still owns jobs/hold.json, so the readable one is not listed, whichever comes first, and Resume or a
 * queue start never writes over the document. A save keeps both entries. */
TEST(BatchManager, AnUnreadableEntryReservesItsJobId)
{
    IsolatedSettings settings;
    const QByteArray future = "{\"state\":\"paused\",\"job\":{\"schema\":\"mlvapp.batch-job/2\",\"id\":\"hold\",\"clips\":[{\"path\":\"C:/clips/F\"}],\"output\":\"D:/f\"}}";
    const QByteArray readable = "{\"state\":\"paused\",\"job\":{\"schema\":\"mlvapp.batch-job/1\",\"id\":\"hold\",\"clips\":[{\"path\":\"C:/clips/A\",\"outputName\":\"A\"}],\"output\":\"D:/out\",\"format\":\"cdng\"}}";
    for( int order = 0; order < 2; ++order )
    {
        QTemporaryDir store;
        writeQueue( store.path(), "{\"schema\":\"mlvapp.batch-queue/1\",\"jobs\":["
                                  + ( order == 0 ? future + "," + readable : readable + "," + future ) + "]}" );
        const QString document = store.filePath( QStringLiteral("jobs/hold.json") );
        writeFile( document, "future document" );
        BatchManager m( store.path() );
        m.pool().setProgram( QDir( store.path() ).filePath( QStringLiteral("no-such-program.exe") ) );
        QString error;
        ASSERT_TRUE(m.loadQueue( &error ));
        ASSERT_EQ(0, m.store().jobs().size());
        ASSERT_TRUE(m.store().idInUse( QStringLiteral("HOLD") ));
        m.resumeJob( QStringLiteral("hold") );
        m.startQueue();
        ASSERT_TRUE(readFile( document ) == QByteArray( "future document" ));
        ASSERT_TRUE(m.store().save( &error ));
        ASSERT_EQ(2, (int)readFile( store.filePath( QStringLiteral("queue.json") ) ).count( "\"hold\"" ));
    }
}

/* r8 (adversary 15437f24 A3, the json's input): a dropped 200-frame clip has no estimate (0) and 90 frames on disk.
 * The child says FILE frames=200 and RESUME credit=90, and the job is paused before its first FRAME. 90 frames are
 * done and the rest is unknown, so neither the row nor the queue bar may read 100%, before or after the pause, and
 * not after the queue is read back either. */
TEST(BatchManager, NoEstimateWithFramesPendingIsNeverComplete)
{
    IsolatedSettings settings;
    QTemporaryDir store;
    BatchManager m( store.path() );
    QString error;
    ASSERT_TRUE(m.loadQueue( &error ));
    BatchJob job = cdngJob( QStringLiteral("r"), QStringLiteral("C:/clips/A"), QStringLiteral("A"), QStringLiteral("D:/out") );
    job.resume = true;
    ASSERT_TRUE(m.addJob( job, 0, &error ));
    m.store().find( QStringLiteral("r") )->state = QueuedJobState::Running;
    QJsonObject file = event( "file" );
    file.insert( QStringLiteral("frames"), 200.0 );
    QJsonObject resume = event( "resume" );
    resume.insert( QStringLiteral("credit"), 90.0 );
    emit m.pool().jobEvent( QStringLiteral("r"), file );
    emit m.pool().jobEvent( QStringLiteral("r"), resume );
    auto rowComplete = []( const QueuedJob &q ) { return q.framesTotal > 0 && q.framesDone >= q.framesTotal; };
    const QueuedJob *q = findJob( m, QStringLiteral("r") );
    ASSERT_EQ(90, (int)q->framesDone);
    ASSERT_TRUE(!rowComplete( *q ));
    ASSERT_TRUE(BatchJobStore::cumulativeFraction( m.store().jobs() ) < 1.0);
    m.pauseJob( QStringLiteral("r") );
    emit m.pool().jobFinished( QStringLiteral("r"), -1, true );
    q = findJob( m, QStringLiteral("r") );
    ASSERT_TRUE(q->state == QueuedJobState::Paused);
    ASSERT_EQ(90, (int)q->framesDone);
    ASSERT_TRUE(!rowComplete( *q ));
    ASSERT_TRUE(BatchJobStore::cumulativeFraction( m.store().jobs() ) < 1.0);
    BatchJobStore reread( store.path() );
    ASSERT_TRUE(reread.load( &error ));
    ASSERT_EQ(90, (int)reread.at( 0 ).framesDone);
    ASSERT_TRUE(!rowComplete( reread.at( 0 ) ));
    ASSERT_TRUE(BatchJobStore::cumulativeFraction( reread.jobs() ) < 1.0);
    /* the row and the bar show no percent at all (-1), and the queue has no ETA */
    ASSERT_TRUE(BatchJobStore::frameFraction( reread.at( 0 ) ) < 0.0);
    ASSERT_TRUE(BatchJobStore::cumulativeFraction( reread.jobs() ) < 0.0);
    QList<QueuedJob> running = reread.jobs();
    running[0].state = QueuedJobState::Running;
    running[0].fps = 10.0;
    ASSERT_EQ(-1, (int)BatchJobStore::cumulativeEtaMs( running ));
}

/* r8 A3 property: generated jobs with no estimate, n clips (1..4), of which k (0..n-1) finish with DONE and the next
 * is resumed with a credit and paused before its first FRAME. Frames done equal the exact sum (oracle) and the
 * fraction is never 1 (and is unknown) while a clip is pending. With every clip DONE the job is complete. */
TEST(BatchManager, NoEstimateProgressMatchesTheOracleAndIsNeverCompleteWhilePending)
{
    for( int n = 1; n <= 4; ++n )
        for( int k = 0; k <= n; ++k )
            for( const int credit : { 0, 5, 90 } )
            {
                QueuedJob q;
                q.job.id = QStringLiteral("p");
                for( int c = 0; c < n; ++c ) q.job.clips << BatchJobClip();
                q.state = QueuedJobState::Running;
                qint64 oracle = 0;
                for( int c = 0; c < k; ++c )
                {
                    QJsonObject done = event( "done" );
                    done.insert( QStringLiteral("exported"), double( 10 + c ) );
                    done.insert( QStringLiteral("skipped"), 0.0 );
                    BatchJobStore::applyEvent( &q, event( "file" ) );
                    BatchJobStore::applyEvent( &q, event( "frame", 10 + c, 10 + c ) );
                    BatchJobStore::applyEvent( &q, done );
                    oracle += 10 + c;
                }
                if( k < n )
                {
                    BatchJobStore::applyEvent( &q, event( "file" ) );
                    QJsonObject resume = event( "resume" );
                    resume.insert( QStringLiteral("credit"), double( credit ) );
                    BatchJobStore::applyEvent( &q, resume );
                    oracle += credit;
                }
                BatchJobStore::settleUncommitted( &q );
                q.state = QueuedJobState::Paused;
                ASSERT_EQ((int)oracle, (int)q.framesDone);
                const double fraction = BatchJobStore::frameFraction( q );
                if( k < n )
                {
                    ASSERT_TRUE(fraction < 0.0);
                }
                else
                {
                    ASSERT_NEAR(1.0, fraction, 1e-12);
                }
                ASSERT_TRUE(k == n || BatchJobStore::cumulativeFraction( QList<QueuedJob>{ q } ) < 0.0);
            }
}

/* r8 A2 sibling: a kept entry whose id cannot be read may own any name under jobs, so a new id is never one there. */
TEST(BatchManager, NewJobIdsAreNeverANameAlreadyUnderJobs)
{
    QTemporaryDir store;
    BatchJobStore s( store.path() );
    writeFile( store.filePath( QStringLiteral("jobs/taken/clip1.marxml") ), "<receipt/>" );
    writeFile( store.filePath( QStringLiteral("jobs/doc.json") ), "{}" );
    ASSERT_TRUE(s.idTakenOnDisk( QStringLiteral("taken") ));
    ASSERT_TRUE(s.idTakenOnDisk( QStringLiteral("TAKEN") ));
    ASSERT_TRUE(s.idTakenOnDisk( QStringLiteral("doc") ));
    ASSERT_TRUE(!s.idTakenOnDisk( QStringLiteral("free") ));
    for( int i = 0; i < 20; ++i ) ASSERT_TRUE(!s.idTakenOnDisk( s.newJobId() ));
}

// INAPP-BATCH-SPLIT-C-GUI-1 r15 (adversary c169d8ed A10): Clear finished clears every row the queue itself calls finished
// (BatchJobStore::isFinished: Done, Failed and Cancelled) and keeps every other row. A Failed row was left behind.
TEST(BatchManager, ClearFinishedClearsEveryRowTheQueueCallsFinished)
{
    IsolatedSettings settings;
    QTemporaryDir store;
    BatchManager m( store.path() );
    QString error;
    ASSERT_TRUE(m.loadQueue( &error ));
    struct Row { const char *id; QueuedJobState state; };
    const Row rows[] = { { "done", QueuedJobState::Done }, { "failed", QueuedJobState::Failed },
                         { "cancelled", QueuedJobState::Cancelled }, { "queued", QueuedJobState::Queued },
                         { "paused", QueuedJobState::Paused } };
    for( const Row &r : rows )
    {
        const QString id = QString::fromLatin1( r.id );
        ASSERT_TRUE(m.addJob( cdngJob( id, QStringLiteral("C:/c/") + id, id, QStringLiteral("D:/out") ), 0, &error ));
    }
    for( const Row &r : rows ) m.store().find( QString::fromLatin1( r.id ) )->state = r.state;
    m.clearFinished();
    for( const Row &r : rows )
    {
        const bool kept = findJob( m, QString::fromLatin1( r.id ) ) != nullptr;
        ASSERT_EQ(!BatchJobStore::isFinished( r.state ), kept);
    }
    ASSERT_EQ(2, m.store().jobs().size());
}

namespace {

/* r17: one file in <destination>/<name>, standing for frames an earlier export left there */
void leaveEarlierFrame( const QString &destination, const QString &name )
{
    QDir().mkpath( QDir( destination ).filePath( name ) );
    QFile f( QDir( destination ).filePath( name + QStringLiteral("/shot_000000.dng") ) );
    f.open( QIODevice::WriteOnly );
    f.write( "old" );
}

} // namespace

// INAPP-BATCH-SPLIT-C-GUI-1 r17 (opus key3 B1, never-started variant): a job paused while still Queued has written
// nothing, so Resume must not add --resume (the runner's resume trusts every frame file name already on disk). The same
// for a saved paused entry that never claimed its output. A job that was running when the window closed (saved
// running) still resumes, and so does one that wrote frames.
TEST(BatchManager, AJobPausedBeforeItsFirstLaunchResumesWithoutResume)
{
    IsolatedSettings settings;
    QTemporaryDir store;
    writeQueue( store.path(), QByteArray(
        "{\"schema\":\"mlvapp.batch-queue/1\",\"jobs\":["
        "{\"state\":\"queued\",\"job\":{\"id\":\"q\",\"clips\":[{\"path\":\"C:/c/Q\",\"outputName\":\"q\"}],\"output\":\"D:/out\",\"format\":\"cdng\"}},"
        "{\"state\":\"paused\",\"framesDone\":0,\"job\":{\"id\":\"p\",\"clips\":[{\"path\":\"C:/c/P\",\"outputName\":\"p\"}],\"output\":\"D:/out\",\"format\":\"cdng\"}},"
        "{\"state\":\"running\",\"framesDone\":0,\"job\":{\"id\":\"r\",\"clips\":[{\"path\":\"C:/c/R\",\"outputName\":\"r\"}],\"output\":\"D:/out\",\"format\":\"cdng\"}},"
        "{\"state\":\"paused\",\"framesDone\":7,\"job\":{\"id\":\"w\",\"clips\":[{\"path\":\"C:/c/W\",\"outputName\":\"w\"}],\"output\":\"D:/out\",\"format\":\"cdng\"}},"
        "{\"state\":\"paused\",\"framesDone\":0,\"outputClaimed\":true,\"job\":{\"id\":\"c\",\"clips\":[{\"path\":\"C:/c/C\",\"outputName\":\"c\"}],\"output\":\"D:/out\",\"format\":\"cdng\"}}]}") );
    BatchManager m( store.path() );
    QString error;
    ASSERT_TRUE(m.loadQueue( &error ));
    ASSERT_EQ(5, m.store().jobs().size());
    m.pauseJob( QStringLiteral("q") );
    ASSERT_TRUE(findJob( m, QStringLiteral("q") )->state == QueuedJobState::Paused);
    for( const char *id : { "q", "p", "r", "w", "c" } ) m.resumeJob( QString::fromLatin1( id ) );
    for( const char *id : { "q", "p", "r", "w", "c" } )
        ASSERT_TRUE(findJob( m, QString::fromLatin1( id ) )->state == QueuedJobState::Queued);
    ASSERT_TRUE(!findJob( m, QStringLiteral("q") )->job.resume);
    ASSERT_TRUE(!findJob( m, QStringLiteral("p") )->job.resume);
    ASSERT_TRUE(!findJob( m, QStringLiteral("q") )->outputClaimed);
    ASSERT_TRUE(!findJob( m, QStringLiteral("p") )->outputClaimed);
    ASSERT_TRUE(findJob( m, QStringLiteral("r") )->job.resume);
    ASSERT_TRUE(findJob( m, QStringLiteral("w") )->job.resume);
    ASSERT_TRUE(findJob( m, QStringLiteral("c") )->job.resume);
}

// INAPP-BATCH-SPLIT-C-GUI-1 r17 (opus key3 B1, the repro): the destination already holds <name> from an earlier export
// (Clear finished keeps the frames). A job that never launched is refused at its first launch, with a visible message,
// before any child starts: queued directly, or paused and resumed first. Nothing is deleted. An empty folder is no
// refusal, and a job that already owns that folder (it launched before) is not refused by it.
TEST(BatchManager, AFirstLaunchIntoAClipFolderThatHoldsEarlierFilesIsRefused)
{
    IsolatedSettings settings;
    for( const char *route : { "queued", "paused-then-resumed" } )
    {
        QTemporaryDir store;
        QTemporaryDir destination;
        leaveEarlierFrame( destination.path(), QStringLiteral("shot") );
        QDir().mkpath( QDir( destination.path() ).filePath( QStringLiteral("empty") ) );
        leaveEarlierFrame( destination.path(), QStringLiteral("mine") );
        BatchManager m( store.path() );
        m.pool().setProgram( QDir( store.path() ).filePath( QStringLiteral("no-such-program.exe") ) );
        QString error;
        ASSERT_TRUE(m.loadQueue( &error ));
        ASSERT_TRUE(m.addJob( cdngJob( QStringLiteral("a"), QStringLiteral("C:/c/A"), QStringLiteral("shot"), destination.path() ), 0, &error ));
        ASSERT_TRUE(m.addJob( cdngJob( QStringLiteral("e"), QStringLiteral("C:/c/E"), QStringLiteral("empty"), destination.path() ), 0, &error ));
        ASSERT_TRUE(m.addJob( cdngJob( QStringLiteral("o"), QStringLiteral("C:/c/O"), QStringLiteral("mine"), destination.path() ), 0, &error ));
        QueuedJob *owner = m.store().find( QStringLiteral("o") );
        owner->state = QueuedJobState::Paused;
        owner->framesDone = 1;
        if( QByteArray( route ) == "paused-then-resumed" )
        {
            m.pauseJob( QStringLiteral("a") );
            m.resumeJob( QStringLiteral("a") );
            ASSERT_TRUE(!findJob( m, QStringLiteral("a") )->job.resume);
        }
        m.resumeJob( QStringLiteral("o") );
        m.startQueue();
        const QueuedJob *a = findJob( m, QStringLiteral("a") );
        const QueuedJob *e = findJob( m, QStringLiteral("e") );
        const QueuedJob *o = findJob( m, QStringLiteral("o") );
        ASSERT_TRUE(a != nullptr && e != nullptr && o != nullptr);
        ASSERT_TRUE(a->state == QueuedJobState::Failed);
        ASSERT_TRUE(a->message.contains( QStringLiteral("already holds files") ));
        ASSERT_TRUE(!a->outputClaimed);
        ASSERT_TRUE(!e->message.contains( QStringLiteral("already holds files") ));
        ASSERT_TRUE(!o->message.contains( QStringLiteral("already holds files") ));
        ASSERT_TRUE(QFileInfo::exists( QDir( destination.path() ).filePath( QStringLiteral("shot/shot_000000.dng") ) ));
        ASSERT_EQ(0, m.pool().runningCount());
        /* Retry is refused the same way while the earlier files stay */
        m.retryJob( QStringLiteral("a") );
        m.startQueue();
        a = findJob( m, QStringLiteral("a") );
        ASSERT_TRUE(a->state == QueuedJobState::Failed);
        ASSERT_TRUE(a->message.contains( QStringLiteral("already holds files") ));
    }
}

// INAPP-BATCH-SPLIT-C-GUI-1 r17 (sol S2, pass17-A2; the json's input with placeholder clip paths): queue [b Queued with no
// frames, a Paused/Failed/Cancelled with 10 frames], one output. Resume or Retry a, Start queue: b is refused because a
// owns the output, and a must not then be refused because of b, which never wrote anything.
TEST(BatchManager, AnEarlierJobThatNeverWroteDoesNotBlockTheOutputsOwner)
{
    IsolatedSettings settings;
    for( const char *previous : { "paused", "failed", "cancelled" } )
    {
        QTemporaryDir store;
        writeQueue( store.path(), QByteArray(
            "{\"schema\":\"mlvapp.batch-queue/1\",\"jobs\":["
            "{\"state\":\"queued\",\"job\":{\"id\":\"b\",\"clips\":[{\"path\":\"C:/clips/B\",\"outputName\":\"same\"}],\"output\":\"D:/out\",\"format\":\"cdng\"}},"
            "{\"state\":\"" ) + QByteArray( previous ) + QByteArray( "\",\"framesDone\":10,\"framesTotal\":20,"
            "\"job\":{\"id\":\"a\",\"clips\":[{\"path\":\"C:/clips/A\",\"outputName\":\"same\"}],\"output\":\"D:/out\",\"format\":\"cdng\"}}]}") );
        BatchManager m( store.path() );
        m.pool().setProgram( QDir( store.path() ).filePath( QStringLiteral("no-such-program.exe") ) );
        QString error;
        ASSERT_TRUE(m.loadQueue( &error ));
        if( QByteArray( previous ) == "paused" ) m.resumeJob( QStringLiteral("a") );
        else m.retryJob( QStringLiteral("a") );
        m.startQueue();
        const QueuedJob *a = findJob( m, QStringLiteral("a") );
        const QueuedJob *b = findJob( m, QStringLiteral("b") );
        ASSERT_TRUE(a != nullptr && b != nullptr);
        ASSERT_TRUE(b->state == QueuedJobState::Failed);
        ASSERT_TRUE(b->message.contains( QStringLiteral("also the output") ));
        ASSERT_TRUE(!a->message.contains( QStringLiteral("also the output") ));
        ASSERT_TRUE(a->outputClaimed);
        ASSERT_EQ(0, m.pool().runningCount());
    }
}

namespace {

/* BATCH-QUEUE-IGNORES-WARNING-EVENTS-1: the event the child sends for one warning line, made by the real translator */
QJsonObject warningEvent( const QString &text )
{
    const QList<QJsonObject> events =
        BatchProgressJson::translateRecord( QStringLiteral("[BATCH] WARNING ") + text + QLatin1Char('\n') );
    return events.size() == 1 ? events.first() : QJsonObject();
}

QJsonObject savedQueue( const QString &directory )
{
    return QJsonDocument::fromJson( readFile( QDir( directory ).filePath( QStringLiteral("queue.json") ) ) ).object();
}

/* one entry of queue.json as it was saved; empty when there is none */
QJsonObject savedEntry( const QString &directory, const QString &id )
{
    const QJsonArray jobs = savedQueue( directory ).value( QStringLiteral("jobs") ).toArray();
    for( const QJsonValue &value : jobs )
    {
        const QJsonObject entry = value.toObject();
        if( entry.value( QStringLiteral("job") ).toObject().value( QStringLiteral("id") ).toString() == id ) return entry;
    }
    return QJsonObject();
}

QString savedEntryText( const QString &directory, const QString &id )
{
    return QString::fromUtf8( QJsonDocument( savedEntry( directory, id ) ).toJson() );
}

const QString kDarkFrameWarning = QStringLiteral("The dark frame could not be read. The clip was exported without it.");

} // namespace

// BATCH-QUEUE-IGNORES-WARNING-EVENTS-1: a job that warns and then ends well is Done, and its row and queue.json say what
// it warned about. The warning changes no state, no frame count and not the message: a twin job that had the same events
// without the warning ends the same.
TEST(BatchManager, AWarningOfAJobIsShownWithTheJobAndSaved)
{
    IsolatedSettings settings;
    QTemporaryDir store;
    BatchManager m( store.path() );
    QString error;
    ASSERT_TRUE(m.loadQueue( &error ));
    const QString warned = QStringLiteral("warned");
    const QString twin = QStringLiteral("twin");
    int changes = 0;
    QObject::connect( &m, &BatchManager::jobChanged, [&]( const QString &id ) { if( id == warned ) ++changes; } );
    QJsonObject done = event( "done" );
    done.insert( QStringLiteral("exported"), 5.0 );
    done.insert( QStringLiteral("skipped"), 0.0 );
    for( const QString &id : { warned, twin } )
    {
        ASSERT_TRUE(m.addJob( cdngJob( id, QStringLiteral("C:/c/A"), id, QStringLiteral("D:/out") ), 5, &error ));
        m.store().find( id )->state = QueuedJobState::Running;
        emit m.pool().jobEvent( id, event( "file" ) );
        emit m.pool().jobEvent( id, event( "frame", 3, 5 ) );
        if( id == warned )
        {
            const int before = changes;
            emit m.pool().jobEvent( id, warningEvent( kDarkFrameWarning ) );
            ASSERT_EQ(before + 1, changes);
            ASSERT_TRUE(findJob( m, id )->state == QueuedJobState::Running);
            ASSERT_EQ(3, (int)findJob( m, id )->framesDone);
        }
        emit m.pool().jobEvent( id, done );
        emit m.pool().jobFinished( id, 0, false );
    }
    const QueuedJob *q = findJob( m, warned );
    const QueuedJob *t = findJob( m, twin );
    ASSERT_TRUE(q != nullptr && t != nullptr);
    ASSERT_TRUE(q->state == QueuedJobState::Done);
    ASSERT_TRUE(t->state == QueuedJobState::Done);
    ASSERT_TRUE(q->message.isEmpty());
    ASSERT_EQ((int)t->framesDone, (int)q->framesDone);
    ASSERT_EQ((int)t->framesTotal, (int)q->framesTotal);
    ASSERT_TRUE(BatchJobStore::rowText( *t ).isEmpty());
    const QString row = BatchJobStore::rowText( *q );
    ASSERT_TRUE(row.contains( QStringLiteral("1 warning") ));
    ASSERT_TRUE(row.contains( kDarkFrameWarning ));
    ASSERT_TRUE(savedEntryText( store.path(), warned ).contains( kDarkFrameWarning ));
    ASSERT_TRUE(!savedEntry( store.path(), twin ).contains( QStringLiteral("warnings") ));
    ASSERT_TRUE(!savedEntry( store.path(), twin ).contains( QStringLiteral("warningCount") ));
    BatchJobStore reread( store.path() );
    ASSERT_TRUE(reread.load( &error ));
    ASSERT_TRUE(reread.find( warned ) != nullptr);
    ASSERT_TRUE(BatchJobStore::rowText( *reread.find( warned ) ) == row);
}

// BATCH-QUEUE-IGNORES-WARNING-EVENTS-1: the reason of a failed job stands first, and its warning is still there.
TEST(BatchManager, AFailedJobShowsItsReasonBeforeItsWarning)
{
    IsolatedSettings settings;
    QTemporaryDir store;
    BatchManager m( store.path() );
    QString error;
    ASSERT_TRUE(m.loadQueue( &error ));
    const QString id = QStringLiteral("f");
    ASSERT_TRUE(m.addJob( cdngJob( id, QStringLiteral("C:/c/A"), QStringLiteral("A"), QStringLiteral("D:/out") ), 5, &error ));
    m.store().find( id )->state = QueuedJobState::Running;
    QJsonObject fail = event( "fail" );
    fail.insert( QStringLiteral("error"), QStringLiteral("disk full") );
    emit m.pool().jobEvent( id, event( "file" ) );
    emit m.pool().jobEvent( id, warningEvent( kDarkFrameWarning ) );
    emit m.pool().jobEvent( id, fail );
    emit m.pool().jobFinished( id, 4, false );
    const QueuedJob *q = findJob( m, id );
    ASSERT_TRUE(q != nullptr);
    ASSERT_TRUE(q->state == QueuedJobState::Failed);
    ASSERT_TRUE(q->message == QStringLiteral("exit 4: disk full"));
    ASSERT_TRUE(BatchJobStore::rowText( *q ).startsWith( QStringLiteral("exit 4: disk full") ));
    ASSERT_TRUE(BatchJobStore::rowText( *q ).contains( kDarkFrameWarning ));
    ASSERT_TRUE(BatchJobStore::rowToolTip( *q ).contains( QStringLiteral("exit 4: disk full") ));
    ASSERT_TRUE(BatchJobStore::rowToolTip( *q ).contains( kDarkFrameWarning ));
}

// BATCH-QUEUE-IGNORES-WARNING-EVENTS-1: a job that warns once per frame neither grows the queue file without end nor
// pushes out the last warning, which names a file left behind. The count stays exact. A text that is too long is cut in
// its middle, so the file name at its end stays.
TEST(BatchManager, AFloodOfWarningsIsBounded)
{
    IsolatedSettings settings;
    QTemporaryDir store;
    BatchManager m( store.path() );
    QString error;
    ASSERT_TRUE(m.loadQueue( &error ));
    const QString flood = QStringLiteral("flood");
    const QString same = QStringLiteral("same");
    for( const QString &id : { flood, same } )
    {
        ASSERT_TRUE(m.addJob( cdngJob( id, QStringLiteral("C:/c/A"), id, QStringLiteral("D:/out") ), 5, &error ));
        m.store().find( id )->state = QueuedJobState::Running;
    }
    for( int frame = 0; frame < 5000; ++frame )
        emit m.pool().jobEvent( flood, warningEvent(
            QStringLiteral("RENDER_DUAL_ISO_UNREADABLE_FRAME clip=A frame=%1 outcome=UNKNOWN submitted=as-master").arg( frame ) ) );
    const QString longPath = QStringLiteral("D:/out/") + QString( 1200, QLatin1Char('x') ) + QStringLiteral("/kept-partial.tmp");
    emit m.pool().jobEvent( flood, warningEvent( QStringLiteral("RENDER_PARTIAL_KEPT path=") + longPath
                                                 + QStringLiteral(" (could not be removed)") ) );
    for( int i = 0; i < 100; ++i ) emit m.pool().jobEvent( same, warningEvent( kDarkFrameWarning ) );
    emit m.pool().jobFinished( flood, 0, false );
    emit m.pool().jobFinished( same, 0, false );

    const QJsonObject floodEntry = savedEntry( store.path(), flood );
    const QJsonArray texts = floodEntry.value( QStringLiteral("warnings") ).toArray();
    ASSERT_EQ(4, (int)texts.size());
    for( const QJsonValue &text : texts ) ASSERT_TRUE(text.toString().size() <= 1000);
    for( int i = 0; i < 3; ++i )
        ASSERT_TRUE(texts.at( i ).toString().contains( QStringLiteral(" frame=%1 ").arg( i ) ));
    ASSERT_TRUE(texts.at( 3 ).toString().startsWith( QStringLiteral("RENDER_PARTIAL_KEPT path=D:/out/") ));
    ASSERT_TRUE(texts.at( 3 ).toString().contains( QStringLiteral("kept-partial.tmp") ));
    ASSERT_TRUE(texts.at( 3 ).toString().contains( QStringLiteral("could not be removed") ));
    ASSERT_EQ(5001, floodEntry.value( QStringLiteral("warningCount") ).toInt());
    ASSERT_TRUE(BatchJobStore::rowText( *findJob( m, flood ) ).startsWith( QStringLiteral("5001 warnings: RENDER_PARTIAL_KEPT") ));

    const QJsonObject sameEntry = savedEntry( store.path(), same );
    ASSERT_EQ(1, (int)sameEntry.value( QStringLiteral("warnings") ).toArray().size());
    ASSERT_EQ(100, sameEntry.value( QStringLiteral("warningCount") ).toInt());
}

// BATCH-QUEUE-IGNORES-WARNING-EVENTS-1: the warnings are those of one run. Retry of a failed job clears them at once, and
// a paused job that is resumed loses them when its child is launched. No child starts: the program does not exist.
TEST(BatchManager, AJobStartedAgainDropsItsWarnings)
{
    IsolatedSettings settings;
    for( const bool paused : { false, true } )
    {
        QTemporaryDir store;
        QTemporaryDir destination;
        BatchManager m( store.path() );
        m.pool().setProgram( QDir( store.path() ).filePath( QStringLiteral("no-such-program.exe") ) );
        QString error;
        ASSERT_TRUE(m.loadQueue( &error ));
        const QString id = QStringLiteral("again");
        ASSERT_TRUE(m.addJob( cdngJob( id, QStringLiteral("C:/c/A"), QStringLiteral("A"), destination.path() ), 5, &error ));
        m.store().find( id )->state = QueuedJobState::Running;
        emit m.pool().jobEvent( id, event( "file" ) );
        emit m.pool().jobEvent( id, warningEvent( kDarkFrameWarning ) );
        if( paused ) m.pauseJob( id );
        emit m.pool().jobFinished( id, paused ? -1 : 1, paused );
        ASSERT_TRUE(findJob( m, id )->state == ( paused ? QueuedJobState::Paused : QueuedJobState::Failed ));
        ASSERT_TRUE(BatchJobStore::rowText( *findJob( m, id ) ).contains( kDarkFrameWarning ));
        ASSERT_TRUE(savedEntryText( store.path(), id ).contains( kDarkFrameWarning ));
        if( paused )
        {
            m.resumeJob( id );
            m.startQueue();
            ASSERT_TRUE(findJob( m, id )->state == QueuedJobState::Failed);
        }
        else
        {
            m.retryJob( id );
            ASSERT_TRUE(findJob( m, id )->state == QueuedJobState::Queued);
        }
        ASSERT_EQ(0, m.pool().runningCount());
        ASSERT_TRUE(!BatchJobStore::rowText( *findJob( m, id ) ).contains( kDarkFrameWarning ));
        ASSERT_TRUE(!savedEntry( store.path(), id ).isEmpty());
        ASSERT_TRUE(!savedEntryText( store.path(), id ).contains( kDarkFrameWarning ));
    }
}

namespace {

/* BATCH-QUEUE-IGNORES-WARNING-EVENTS-1: five jobs: no warning keys, good ones, two kinds of bad ones, and too many */
QByteArray queueWithWarningKeys()
{
    QByteArray many;
    for( int i = 0; i < 1000; ++i ) many += ( i ? ",\"text " : "\"text " ) + QByteArray::number( i ) + '"';
    auto entry = []( const char *state, const char *id, const QByteArray &keys ) -> QByteArray {
        return QByteArray( "{\"state\":\"" ) + state + "\"," + keys + "\"job\":{\"id\":\"" + id
             + "\",\"clips\":[{\"path\":\"C:/c/A\",\"outputName\":\"" + id + "\"}],\"output\":\"D:/out\",\"format\":\"cdng\"}}";
    };
    return "{\"schema\":\"mlvapp.batch-queue/1\",\"jobs\":["
         + entry( "done", "none", "" ) + ","
         + entry( "failed", "good", "\"warnings\":[\"first\",\"second\"],\"warningCount\":7," ) + ","
         + entry( "paused", "types", "\"warnings\":5,\"warningCount\":\"x\"," ) + ","
         + entry( "queued", "mixed", "\"warnings\":[1,{},\"\",null,\" \\t\"],\"warningCount\":-3," ) + ","
         + entry( "cancelled", "many", "\"warnings\":[" + many + "],\"warningCount\":1e300," ) + "]}";
}

} // namespace

// BATCH-QUEUE-IGNORES-WARNING-EVENTS-1: no form of the two warning keys loses a job or changes its state, and the schema
// stays the one that an older app reads. This row also passes without the change: that app reads the newer file.
TEST(BatchManager, AQueueFileWithOrWithoutWarningKeysKeepsItsJobs)
{
    IsolatedSettings settings;
    QTemporaryDir store;
    writeQueue( store.path(), queueWithWarningKeys() );
    BatchManager m( store.path() );
    QString error;
    ASSERT_TRUE(m.loadQueue( &error ));
    ASSERT_TRUE(m.store().save( &error ));
    BatchJobStore reread( store.path() );
    ASSERT_TRUE(reread.load( &error ));
    struct Row { const char *id; QueuedJobState state; };
    const Row rows[] = { { "none", QueuedJobState::Done }, { "good", QueuedJobState::Failed },
                         { "types", QueuedJobState::Paused }, { "mixed", QueuedJobState::Queued },
                         { "many", QueuedJobState::Cancelled } };
    ASSERT_EQ(5, (int)m.store().jobs().size());
    ASSERT_EQ(5, (int)reread.jobs().size());
    for( const Row &r : rows )
    {
        const QString id = QString::fromLatin1( r.id );
        ASSERT_TRUE(findJob( m, id ) != nullptr);
        ASSERT_TRUE(findJob( m, id )->state == r.state);
        ASSERT_TRUE(reread.find( id ) != nullptr);
        ASSERT_TRUE(reread.find( id )->state == r.state);
    }
    ASSERT_TRUE(savedQueue( store.path() ).value( QStringLiteral("schema") ).toString() == QStringLiteral("mlvapp.batch-queue/1"));
}

// BATCH-QUEUE-IGNORES-WARNING-EVENTS-1: what a queue file says about warnings is read within the same bounds as the
// events of a child, good keys survive a save, and keys of another type or with no text are no warning.
TEST(BatchManager, TheWarningsOfAQueueFileAreBounded)
{
    IsolatedSettings settings;
    QTemporaryDir store;
    writeQueue( store.path(), queueWithWarningKeys() );
    BatchManager m( store.path() );
    QString error;
    ASSERT_TRUE(m.loadQueue( &error ));
    ASSERT_TRUE(m.store().save( &error ));
    const QJsonObject many = savedEntry( store.path(), QStringLiteral("many") );
    const QJsonArray texts = many.value( QStringLiteral("warnings") ).toArray();
    ASSERT_EQ(4, (int)texts.size());
    ASSERT_TRUE(texts.at( 0 ).toString() == QStringLiteral("text 0"));
    ASSERT_TRUE(texts.at( 3 ).toString() == QStringLiteral("text 999"));
    ASSERT_NEAR(1e9, many.value( QStringLiteral("warningCount") ).toDouble(), 0.5);
    const QJsonObject good = savedEntry( store.path(), QStringLiteral("good") );
    const QJsonArray kept{ QStringLiteral("first"), QStringLiteral("second") };
    ASSERT_TRUE(good.value( QStringLiteral("warnings") ).toArray() == kept);
    ASSERT_EQ(7, good.value( QStringLiteral("warningCount") ).toInt());
    for( const char *id : { "none", "types", "mixed" } )
    {
        const QJsonObject entry = savedEntry( store.path(), QString::fromLatin1( id ) );
        ASSERT_TRUE(!entry.isEmpty());
        ASSERT_TRUE(!entry.contains( QStringLiteral("warnings") ));
        ASSERT_TRUE(!entry.contains( QStringLiteral("warningCount") ));
    }
}

// BATCH-QUEUE-IGNORES-WARNING-EVENTS-1 r2 (adversary 63ef992a A4): a warning is kept as the child sent it. A path may end
// in a space, and without it the text names another file. A warning with no text but spaces is still none.
TEST(BatchManager, AWarningKeepsThePathThatEndsInASpace)
{
    IsolatedSettings settings;
    QTemporaryDir store;
    BatchManager m( store.path() );
    QString error;
    ASSERT_TRUE(m.loadQueue( &error ));
    const QString id = QStringLiteral("space");
    ASSERT_TRUE(m.addJob( cdngJob( id, QStringLiteral("C:/c/A"), QStringLiteral("A"), QStringLiteral("D:/out") ), 5, &error ));
    m.store().find( id )->state = QueuedJobState::Running;
    const QString text = QStringLiteral("dark frame file not found, subtraction off: /d/dark frame ");
    emit m.pool().jobEvent( id, warningEvent( text ) );
    emit m.pool().jobEvent( id, warningEvent( QStringLiteral("  ") ) );
    emit m.pool().jobFinished( id, 0, false );
    const QJsonObject entry = savedEntry( store.path(), id );
    ASSERT_EQ(1, entry.value( QStringLiteral("warningCount") ).toInt());
    ASSERT_TRUE(entry.value( QStringLiteral("warnings") ).toArray().at( 0 ).toString() == text);
}

// BATCH-QUEUE-IGNORES-WARNING-EVENTS-1 r2 (adversary 63ef992a A5): a file name may hold a line break (POSIX). Texts that
// differ only there stay different in the tooltip, each on one line.
TEST(BatchManager, WarningsThatDifferInALineBreakLookDifferent)
{
    QueuedJob q;
    for( const char *name : { "A B", "A\nB", "A\rB", "A\r\nB" } )
        ASSERT_TRUE(BatchJobStore::applyEvent( &q, warningEvent( QStringLiteral("not found: /d/") + QString::fromLatin1( name ) ) ));
    const QStringList lines = BatchJobStore::rowToolTip( q ).remove( QStringLiteral("</p>") ).split( QLatin1Char('\n') );
    ASSERT_EQ(5, (int)lines.size());
    const QSet<QString> shown( lines.constBegin() + 1, lines.constEnd() );
    ASSERT_EQ(4, (int)shown.size());
}

// BATCH-QUEUE-IGNORES-WARNING-EVENTS-1 r3 (adversary aa331474 A1): a file name may also hold the very sign that the tooltip
// shows for a line break. The sign of a line break is marked and the one of a file name is not, so the two look different.
// r4 (adversary 83232846 A1, A4): the mark is a colour behind the sign, which no font sets, and the row pins the whole line.
TEST(BatchManager, ALineBreakAndItsSignInAFileNameLookDifferent)
{
    const ushort pairs[][2] = { { 0x000A, 0x240A }, { 0x000D, 0x240D }, { 0x2028, 0x21B5 }, { 0x2029, 0x00B6 } };
    for( const auto &pair : pairs )
    {
        QueuedJob q;
        for( const ushort code : pair )
        {
            QJsonObject warning = event( "warning" );
            warning.insert( QStringLiteral("message"), QStringLiteral("not found: /d/A") + QChar( code ) + QStringLiteral("B") );
            ASSERT_TRUE(BatchJobStore::applyEvent( &q, warning ));
        }
        ASSERT_EQ(2, (int)q.warnings.size());
        const QStringList lines = BatchJobStore::rowToolTip( q ).remove( QStringLiteral("</p>") ).split( QLatin1Char('\n') );
        ASSERT_EQ(3, (int)lines.size());
        ASSERT_TRUE(lines.at( 1 ) == QStringLiteral("not found: /d/A<span style=\"background-color:#b00020;color:#ffffff\">")
                                     + QChar( pair[1] ) + QStringLiteral("</span>B"));
        ASSERT_TRUE(lines.at( 2 ) == QStringLiteral("not found: /d/A") + QChar( pair[1] ) + QStringLiteral("B"));
    }
}

// BATCH-QUEUE-IGNORES-WARNING-EVENTS-1 r2 (adversary 63ef992a A6): a tooltip whose first line holds a known tag is read as
// rich text, and then a tag inside a file name is not shown. With warnings the tooltip is rich text with its texts escaped.
TEST(BatchManager, TheToolTipShowsMarkupInAWarningAsText)
{
    QueuedJob q;
    q.message = QStringLiteral("exit 4: cannot open /d/<b>first");
    ASSERT_TRUE(BatchJobStore::applyEvent( &q, warningEvent( QStringLiteral("not found: /d/<b>second & third") ) ));
    const QString tip = BatchJobStore::rowToolTip( q );
    ASSERT_TRUE(!tip.contains( QStringLiteral("<b>") ));
    ASSERT_TRUE(tip.startsWith( QStringLiteral("<p ") ));
    ASSERT_TRUE(tip.contains( QStringLiteral("exit 4: cannot open /d/&lt;b&gt;first\n") ));
    ASSERT_TRUE(tip.contains( QStringLiteral("not found: /d/&lt;b&gt;second &amp; third") ));
    /* the Message cell is plain text and shows the same characters */
    ASSERT_TRUE(BatchJobStore::rowText( q ).endsWith( QStringLiteral("not found: /d/<b>second & third") ));
}

namespace {

/* BATCH-QUEUE-IGNORES-WARNING-EVENTS-1 r7: a text over the limit whose one differing word stands where the text is cut */
QString longWarning( const QString &word )
{
    return QStringLiteral("the same start ").repeated( 30 ) + word + QStringLiteral(" the same end").repeated( 60 );
}

/* the text that a job keeps of one warning */
QString keptWarning( const QString &text )
{
    QueuedJob q;
    QJsonObject warning = event( "warning" );
    warning.insert( QStringLiteral("message"), text );
    BatchJobStore::applyEvent( &q, warning );
    return q.warnings.value( 0 );
}

} // namespace

// BATCH-QUEUE-IGNORES-WARNING-EVENTS-1 r7 (sol r5 blocker 1): two long warnings that differ only in the part that is cut out
// are two texts. The same long text twice is one, and it stays one after a save and a load.
TEST(BatchManager, TwoLongWarningsThatDifferWhereTheyAreCutStayTwo)
{
    IsolatedSettings settings;
    QTemporaryDir store;
    BatchManager m( store.path() );
    QString error;
    ASSERT_TRUE(m.loadQueue( &error ));
    const QString red = longWarning( QStringLiteral("red") );
    const QString blue = longWarning( QStringLiteral("blue") );
    struct Row { const char *id; QString second; int texts; };
    const Row rows[] = { { "same", red, 1 }, { "pair", blue, 2 } };
    for( const Row &r : rows )
    {
        const QString id = QString::fromLatin1( r.id );
        ASSERT_TRUE(m.addJob( cdngJob( id, QStringLiteral("C:/c/A"), id, QStringLiteral("D:/out") ), 5, &error ));
        m.store().find( id )->state = QueuedJobState::Running;
        emit m.pool().jobEvent( id, warningEvent( red ) );
        emit m.pool().jobEvent( id, warningEvent( r.second ) );
        emit m.pool().jobFinished( id, 0, false );
        const QJsonObject entry = savedEntry( store.path(), id );
        ASSERT_EQ(2, entry.value( QStringLiteral("warningCount") ).toInt());
        const QJsonArray texts = entry.value( QStringLiteral("warnings") ).toArray();
        ASSERT_EQ(r.texts, (int)texts.size());
        for( const QJsonValue &text : texts )
        {
            ASSERT_TRUE(text.toString().size() <= 1000);
            ASSERT_TRUE(text.toString().startsWith( QStringLiteral("the same start the same start ") ));
            ASSERT_TRUE(text.toString().endsWith( QStringLiteral(" the same end the same end") ));
        }

        BatchJobStore reread( store.path() );
        ASSERT_TRUE(reread.load( &error ));
        QueuedJob *q = reread.find( id );
        ASSERT_TRUE(q != nullptr);
        ASSERT_TRUE(q->warnings == m.store().find( id )->warnings);
        ASSERT_TRUE(BatchJobStore::applyEvent( q, warningEvent( red ) ));
        ASSERT_TRUE(BatchJobStore::applyEvent( q, warningEvent( r.second ) ));
        ASSERT_EQ(4, q->warningCount);
        ASSERT_TRUE(q->warnings == m.store().find( id )->warnings);
    }
}

// BATCH-QUEUE-IGNORES-WARNING-EVENTS-1 r7 (sol r5 blocker 1): the same for the texts of a queue file. A text that is not
// over the limit is read as it is, also one that was cut before the cut had a mark, and a second load changes nothing.
TEST(BatchManager, TwoLongWarningsOfAQueueFileStayTwo)
{
    IsolatedSettings settings;
    QTemporaryDir store;
    const QString red = longWarning( QStringLiteral("red") );
    const QString blue = longWarning( QStringLiteral("blue") );
    const QString cutWithoutMark = red.left( 300 ) + QStringLiteral("...") + red.right( 697 );
    auto entry = []( const char *id, const QJsonArray &warnings ) -> QJsonObject {
        const QJsonObject clip{ { QStringLiteral("path"), QStringLiteral("C:/c/A") },
                                { QStringLiteral("outputName"), QString::fromLatin1( id ) } };
        const QJsonObject job{ { QStringLiteral("id"), QString::fromLatin1( id ) }, { QStringLiteral("clips"), QJsonArray{ clip } },
                               { QStringLiteral("output"), QStringLiteral("D:/out") }, { QStringLiteral("format"), QStringLiteral("cdng") } };
        return QJsonObject{ { QStringLiteral("state"), QStringLiteral("done") }, { QStringLiteral("job"), job },
                            { QStringLiteral("warnings"), warnings }, { QStringLiteral("warningCount"), 2 } };
    };
    const QJsonArray jobs{ entry( "pair", { red, blue } ), entry( "same", { red, red } ), entry( "old", { cutWithoutMark } ) };
    writeQueue( store.path(), QJsonDocument( QJsonObject{ { QStringLiteral("schema"), QStringLiteral("mlvapp.batch-queue/1") },
                                                          { QStringLiteral("jobs"), jobs } } ).toJson() );
    QString error;
    BatchJobStore first( store.path() );
    ASSERT_TRUE(first.load( &error ));
    ASSERT_EQ(3, (int)first.jobs().size());
    struct Row { const char *id; int texts; };
    for( const Row &r : { Row{ "pair", 2 }, Row{ "same", 1 }, Row{ "old", 1 } } )
    {
        const QueuedJob *q = first.find( QString::fromLatin1( r.id ) );
        ASSERT_TRUE(q != nullptr);
        ASSERT_EQ(r.texts, (int)q->warnings.size());
        ASSERT_EQ(2, q->warningCount);
        for( const QString &text : q->warnings ) ASSERT_TRUE(text.size() <= 1000);
    }
    ASSERT_TRUE(first.find( QStringLiteral("old") )->warnings.first() == cutWithoutMark);
    ASSERT_TRUE(first.save( &error ));
    BatchJobStore second( store.path() );
    ASSERT_TRUE(second.load( &error ));
    for( const char *id : { "pair", "same", "old" } )
        ASSERT_TRUE(second.find( QString::fromLatin1( id ) )->warnings == first.find( QString::fromLatin1( id ) )->warnings);
}

// BATCH-QUEUE-IGNORES-WARNING-EVENTS-1 r7 (sol r5 blocker 1): generated texts, with the whole text as the oracle. All of them
// are different, by one character at every place and by their length, so all kept texts are different and within the limit.
TEST(BatchManager, DifferentLongWarningsAreKeptAsDifferentTexts)
{
    for( const int size : { 999, 1000, 1001, 1002, 1300 } )
    {
        QSet<QString> whole;
        QSet<QString> kept;
        for( int place = 0; place < size; ++place )
        {
            QString text( size, QLatin1Char('x') );
            text[place] = QLatin1Char('y');
            whole.insert( text );
            const QString shown = keptWarning( text );
            ASSERT_TRUE(shown.size() <= 1000);
            ASSERT_TRUE(( size <= 1000 ) == ( shown == text ));
            kept.insert( shown );
        }
        ASSERT_EQ((int)whole.size(), (int)kept.size());
    }
    QSet<QString> lengths;
    for( int size = 900; size < 2500; ++size ) lengths.insert( keptWarning( QString( size, QLatin1Char('x') ) ) );
    ASSERT_EQ(1600, (int)lengths.size());
}

// BATCH-QUEUE-IGNORES-WARNING-EVENTS-1 r7: a character of two units is not cut in half. Half of one does not survive the
// save, so the loaded text would be another one than the same warning gives again.
TEST(BatchManager, ALongWarningIsNotCutInsideACharacter)
{
    const QString pair = QString( QChar( 0xD83D ) ) + QChar( 0xDE00 );
    for( const int before : { 0, 1 } )
    {
        for( const int after : { 0, 1 } )
        {
            QTemporaryDir directory;
            BatchJobStore store( directory.path() );
            QString error;
            const QString id = QStringLiteral("wide");
            ASSERT_TRUE(store.add( cdngJob( id, QStringLiteral("C:/c/A"), id, QStringLiteral("D:/out") ), 5, &error ));
            QJsonObject warning = event( "warning" );
            warning.insert( QStringLiteral("message"), QString( before, QLatin1Char('x') ) + pair.repeated( 700 )
                                                       + QString( after, QLatin1Char('x') ) );
            ASSERT_TRUE(BatchJobStore::applyEvent( store.find( id ), warning ));
            const QString kept = store.find( id )->warnings.first();
            ASSERT_TRUE(kept.size() <= 1000);
            ASSERT_TRUE(kept.isValidUtf16());
            ASSERT_TRUE(store.save( &error ));
            BatchJobStore reread( directory.path() );
            ASSERT_TRUE(reread.load( &error ));
            ASSERT_TRUE(reread.find( id ) != nullptr);
            ASSERT_TRUE(reread.find( id )->warnings.first() == kept);
            ASSERT_TRUE(BatchJobStore::applyEvent( reread.find( id ), warning ));
            ASSERT_EQ(1, (int)reread.find( id )->warnings.size());
            ASSERT_EQ(2, reread.find( id )->warningCount);
        }
    }
}

// BATCH-QUEUE-IGNORES-WARNING-EVENTS-1 r7 (sol r5 hardening): a warning that comes after the error of a job takes nothing
// from the reason and is kept beside it.
TEST(BatchManager, AWarningAfterTheErrorOfAJobLeavesTheReason)
{
    IsolatedSettings settings;
    QTemporaryDir store;
    BatchManager m( store.path() );
    QString error;
    ASSERT_TRUE(m.loadQueue( &error ));
    const QString id = QStringLiteral("late");
    ASSERT_TRUE(m.addJob( cdngJob( id, QStringLiteral("C:/c/A"), QStringLiteral("A"), QStringLiteral("D:/out") ), 5, &error ));
    m.store().find( id )->state = QueuedJobState::Running;
    QJsonObject failure = event( "error" );
    failure.insert( QStringLiteral("message"), QStringLiteral("disk full") );
    emit m.pool().jobEvent( id, failure );
    emit m.pool().jobEvent( id, warningEvent( kDarkFrameWarning ) );
    emit m.pool().jobFinished( id, 4, false );
    const QueuedJob *q = findJob( m, id );
    ASSERT_TRUE(q != nullptr);
    ASSERT_TRUE(q->state == QueuedJobState::Failed);
    ASSERT_TRUE(q->message == QStringLiteral("exit 4: disk full"));
    ASSERT_TRUE(BatchJobStore::rowText( *q ) == QStringLiteral("exit 4: disk full | 1 warning: ") + kDarkFrameWarning);
    ASSERT_TRUE(savedEntryText( store.path(), id ).contains( kDarkFrameWarning ));
}

// BATCH-QUEUE-IGNORES-WARNING-EVENTS-1: a pin of the source text, because the panel needs a window: the Message cell
// takes its text and its tooltip from the job store, and nothing else in updateRow writes that cell.
TEST(BatchManager, ThePanelShowsTheRowTextOfTheStore)
{
    const QString source = QString::fromUtf8( readFile( repo_file_path( QStringLiteral("platform/qt/BatchPanel.cpp") ) ) )
                               .remove( QLatin1Char('\r') );
    const int start = source.indexOf( QStringLiteral("void BatchPanel::updateRow(") );
    ASSERT_TRUE(start >= 0);
    const int end = source.indexOf( QStringLiteral("\n}\n"), start );
    ASSERT_TRUE(end > start);
    const QString body = source.mid( start, end - start );
    ASSERT_TRUE(body.contains( QStringLiteral("item->setText( ColMessage, BatchJobStore::rowText( *q ) );") ));
    ASSERT_TRUE(body.contains( QStringLiteral("item->setToolTip( ColMessage, BatchJobStore::rowToolTip( *q ) );") ));
    ASSERT_EQ(2, (int)body.count( QStringLiteral("ColMessage") ));
}
