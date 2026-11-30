/* IN-APP-BATCH-PROCESSING-1 (sol r1 adversary): the Batch panel's conductor, driven without a window.
 *
 *  - A2: a job whose output name another queued job already writes into the same destination is refused
 *    (case and separators ignored); the same name in another destination is fine;
 *  - A4: when queue.json cannot be written, addJob fails with the reason and the job is not kept;
 *  - A5: a second manager on the same queue directory loads it read-only and refuses changes;
 *  - A9: a CDNG job that was running when the window closed comes back Paused and resumes with --resume;
 *  - A10: a rendered job read from queue.json is refused at launch while rendered jobs are off.
 *
 * Settings are isolated to a temporary store, so renderedJobsAllowed() reads false and nothing touches the
 * user's own MLV App settings. No child process is started by any of these tests. */

#include "../common/minitest.h"

#include "../../platform/qt/AutomationSettings.h"
#include "../../platform/qt/BatchManager.h"

#include <QDir>
#include <QFile>
#include <QTemporaryDir>

#include <string>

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
    ASSERT_TRUE(!m.addJob( cdngJob( QStringLiteral("c"), QStringLiteral("C:/c/C"), QStringLiteral("001"), QStringLiteral("d:\\OUT\\") ), 0, &error ));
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
