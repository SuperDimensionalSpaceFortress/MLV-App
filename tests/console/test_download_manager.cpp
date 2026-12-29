#include "../common/minitest.h"
#include "../../platform/qt/DownloadManager.h"
#include "../../platform/qt/SyncDownloadWaiter.h"

#include <QByteArray>
#include <QCoreApplication>
#include <QDir>
#include <QEventLoop>
#include <QFile>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QTemporaryDir>
#include <QTimer>
#include <QUrl>

#include <functional>
#include <vector>

namespace {

// The result of an operation arrives on the next turn of the event loop. This runs what is due there, and deletes nothing.
void nextTurn() { QCoreApplication::sendPostedEvents(nullptr, QEvent::MetaCall); }

// Scoped current-directory switch so saveToDisk's relative basename writes
// land in a QTemporaryDir instead of wherever the test binary runs from,
// proving the real production save path without touching real map dirs.
class ScopedCurrentDir
{
public:
    explicit ScopedCurrentDir(const QString &path) : m_previous(QDir::currentPath())
    {
        QDir::setCurrent(path);
    }
    ~ScopedCurrentDir() { QDir::setCurrent(m_previous); }

private:
    QString m_previous;
};

// A controllable fake QNetworkReply: emits finished()/errorOccurred() only
// when told to, and can synchronously re-emit finished() from inside its
// abort() override to exercise the reentrancy ordering guarantees.
class FakeReply : public QNetworkReply
{
    Q_OBJECT
public:
    explicit FakeReply(const QNetworkRequest &request, QObject *parent = nullptr)
        : QNetworkReply(parent)
    {
        setRequest(request);
        setUrl(request.url());
        setOperation(QNetworkAccessManager::GetOperation);
        open(QIODevice::ReadOnly);
    }

    void abort() override
    {
        if (m_finished) {
            return;
        }
        if (m_finishSynchronouslyOnAbort) {
            finishNow(false, QByteArray());
        }
    }

    void succeedAfter(int ms, const QByteArray &payload)
    {
        QTimer::singleShot(ms, this, [this, payload]() { finishNow(true, payload); });
    }

    void succeedNow(const QByteArray &payload) { finishNow(true, payload); }

    void failNow() { finishNow(false, QByteArray()); }

    // If a late finished() must simulate arriving AFTER abort()/timeout
    // already gave up on this reply, call this directly without going
    // through DownloadManager's tracking (it already removed the reply).
    void emitLateFinishedIgnoringState(const QByteArray &payload)
    {
        m_payload = payload;
        setError(QNetworkReply::NoError, QString());
        setFinished(true);
        emit finished();
    }

    bool m_finishSynchronouslyOnAbort = true;

protected:
    qint64 readData(char *data, qint64 maxSize) override
    {
        const qint64 available = m_payload.size() - m_pos;
        if (available <= 0) {
            return -1;
        }
        const qint64 n = qMin(available, maxSize);
        memcpy(data, m_payload.constData() + m_pos, static_cast<size_t>(n));
        m_pos += n;
        return n;
    }

    qint64 bytesAvailable() const override
    {
        return (m_payload.size() - m_pos) + QIODevice::bytesAvailable();
    }

    bool isSequential() const override { return true; }

private:
    void finishNow(bool success, const QByteArray &payload)
    {
        if (m_finished) {
            return;
        }
        m_finished = true;
        m_payload = payload;
        if (!success) {
            setError(QNetworkReply::OperationCanceledError, QStringLiteral("fake failure"));
        } else {
            setError(QNetworkReply::NoError, QString());
        }
        setFinished(true);
        emit finished();
    }

    QByteArray m_payload;
    qint64 m_pos = 0;
    bool m_finished = false;
};

class FakeNetworkAccessManager : public QNetworkAccessManager
{
    Q_OBJECT
public:
    QList<FakeReply *> createdReplies;
    // When true, the created reply is finished synchronously before
    // createRequest() returns -- simulates a reply that is already in the
    // "finished" state at the moment DownloadManager registers/tracks it.
    bool finishSynchronouslyOnCreate = false;

protected:
    QNetworkReply * createRequest(Operation, const QNetworkRequest &request, QIODevice *) override
    {
        FakeReply *reply = new FakeReply(request, this);
        createdReplies.append(reply);
        if (finishSynchronouslyOnCreate) {
            reply->succeedNow(QByteArray("[]"));
        }
        return reply;
    }
};

// Runs a local bounded event loop until DownloadManager::downloadsFinished
// fires or timeoutMs elapses. Returns true if the signal fired.
bool waitForCompletion(DownloadManager &manager, bool *outSuccess, int timeoutMs = 2000)
{
    QEventLoop loop;
    bool fired = false;
    QMetaObject::Connection c = QObject::connect(&manager, &DownloadManager::downloadsFinished,
        [&](bool success) {
            fired = true;
            if (outSuccess) {
                *outSuccess = success;
            }
            loop.quit();
        });
    QTimer::singleShot(timeoutMs, &loop, &QEventLoop::quit);
    loop.exec();
    QObject::disconnect(c);
    return fired;
}

} // namespace

TEST(DownloadManager, NormalDelayedSuccessWritesFileToDisk)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ScopedCurrentDir cwd(dir.path());

    FakeNetworkAccessManager net;
    DownloadManager manager(&net);

    manager.doDownload(QUrl("https://example.invalid/pixel_maps"));
    ASSERT_EQ(1, net.createdReplies.size());
    net.createdReplies.last()->succeedAfter(10, QByteArray("[]"));

    bool success = false;
    ASSERT_TRUE(waitForCompletion(manager, &success));
    ASSERT_TRUE(success);
    ASSERT_TRUE(manager.downloadSuccess());
    ASSERT_TRUE(QFile::exists(dir.filePath("pixel_maps")));
}

TEST(DownloadManager, AlreadyFinishedReplyIsHandledOnceNotDouble)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ScopedCurrentDir cwd(dir.path());

    FakeNetworkAccessManager net;
    net.finishSynchronouslyOnCreate = true; // reply is already finished by the time get() returns
    DownloadManager manager(&net);

    manager.doDownload(QUrl("https://example.invalid/pixel_maps"));
    nextTurn();
    ASSERT_TRUE(manager.isDownloadReady()); // doDownload() handled it inline, not double-processed
    ASSERT_TRUE(manager.downloadSuccess());
    ASSERT_TRUE(QFile::exists(dir.filePath("pixel_maps")));

    // A duplicate finished() dispatch for the same (already-finalized) reply
    // must not crash or reprocess.
    FakeReply *reply = net.createdReplies.last();
    emit reply->finished();
    ASSERT_TRUE(manager.isDownloadReady());
}

TEST(DownloadManager, TimeoutPathAbortMarksOperationFailed)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ScopedCurrentDir cwd(dir.path());

    FakeNetworkAccessManager net;
    DownloadManager manager(&net);

    manager.doDownload(QUrl("https://example.invalid/pixel_maps"));
    FakeReply *reply = net.createdReplies.last();

    bool success = true;
    bool fired = false;
    QEventLoop loop;
    QMetaObject::Connection c = QObject::connect(&manager, &DownloadManager::downloadsFinished,
        [&](bool s) { success = s; fired = true; loop.quit(); });
    manager.abortDownloads();
    // abortDownloads() emits synchronously (direct connection, same thread),
    // which can happen before this local loop is ever entered -- a quit()
    // call before exec() would otherwise be lost and hang forever. Only run
    // the loop if the signal has not already fired.
    if (!fired) {
        loop.exec();
    }
    QObject::disconnect(c);

    ASSERT_TRUE(fired);
    ASSERT_FALSE(success);
    ASSERT_FALSE(QFile::exists(dir.filePath("pixel_maps")));
    Q_UNUSED(reply);
}

TEST(DownloadManager, SynchronousFinishDuringAbortStaysFailed)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ScopedCurrentDir cwd(dir.path());

    FakeNetworkAccessManager net;
    DownloadManager manager(&net);

    manager.doDownload(QUrl("https://example.invalid/pixel_maps"));
    FakeReply *reply = net.createdReplies.last();
    reply->m_finishSynchronouslyOnAbort = true; // abort() re-emits finished() synchronously

    bool success = true;
    bool fired = false;
    QEventLoop loop;
    QMetaObject::Connection c = QObject::connect(&manager, &DownloadManager::downloadsFinished,
        [&](bool s) { success = s; fired = true; loop.quit(); });
    manager.abortDownloads();
    if (!fired) {
        loop.exec();
    }
    QObject::disconnect(c);

    ASSERT_TRUE(fired);
    ASSERT_FALSE(success);
    ASSERT_FALSE(QFile::exists(dir.filePath("pixel_maps")));
}

TEST(DownloadManager, StaleLateFinishedAfterAbortDoesNotWriteFile)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ScopedCurrentDir cwd(dir.path());

    FakeNetworkAccessManager net;
    DownloadManager manager(&net);

    manager.doDownload(QUrl("https://example.invalid/pixel_maps"));
    FakeReply *reply = net.createdReplies.last();
    reply->m_finishSynchronouslyOnAbort = false; // abort() does NOT finish it now

    manager.abortDownloads(); // snapshots + clears tracking, then calls abort()

    // Simulate a queued finished() arriving late, after abort() already
    // removed this reply from tracking.
    reply->emitLateFinishedIgnoringState(QByteArray("[]"));

    ASSERT_FALSE(QFile::exists(dir.filePath("pixel_maps")));
}

TEST(DownloadManager, RejectedBasenamePropagatesFailureWithoutWrite)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ScopedCurrentDir cwd(dir.path());

    FakeNetworkAccessManager net;
    DownloadManager manager(&net);

    manager.doDownload(QUrl("https://example.invalid/not-on-the-allowlist.exe"));
    net.createdReplies.last()->succeedAfter(5, QByteArray("payload"));

    bool success = true;
    ASSERT_TRUE(waitForCompletion(manager, &success));
    ASSERT_FALSE(success);
    ASSERT_FALSE(manager.downloadSuccess());
    ASSERT_TRUE(QDir(dir.path()).entryList(QDir::Files).isEmpty());
}

TEST(DownloadManager, MultiRequestOneFailsOneLaterSucceedsAggregateStaysFailed)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ScopedCurrentDir cwd(dir.path());

    FakeNetworkAccessManager net;
    DownloadManager manager(&net);

    manager.doDownload(QUrl("https://example.invalid/pixel_maps"));
    manager.doDownload(QUrl("https://example.invalid/releases"));
    ASSERT_EQ(2, net.createdReplies.size());

    net.createdReplies.at(0)->failNow();
    net.createdReplies.at(1)->succeedAfter(5, QByteArray("[]"));

    bool success = true;
    ASSERT_TRUE(waitForCompletion(manager, &success));
    ASSERT_FALSE(success);
}

TEST(DownloadManager, FailFirstSucceedLastKeepsGetterAndSignalConsistent)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ScopedCurrentDir cwd(dir.path());

    FakeNetworkAccessManager net;
    DownloadManager manager(&net);

    manager.doDownload(QUrl("https://example.invalid/pixel_maps"));
    manager.doDownload(QUrl("https://example.invalid/releases"));
    ASSERT_EQ(2, net.createdReplies.size());

    // Fail first, succeed last: the LAST reply to finish must not flip the
    // aggregate back to success in either the signal or the getter.
    net.createdReplies.at(0)->failNow();
    net.createdReplies.at(1)->succeedAfter(5, QByteArray("[]"));

    bool signalSuccess = true;
    ASSERT_TRUE(waitForCompletion(manager, &signalSuccess));
    ASSERT_FALSE(signalSuccess);
    ASSERT_FALSE(manager.downloadSuccess()); // getter must agree with the signal
}

TEST(DownloadManager, AbortWithOneSuccessAndOnePendingClearsStaleSuccessGetter)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ScopedCurrentDir cwd(dir.path());

    FakeNetworkAccessManager net;
    DownloadManager manager(&net);

    manager.doDownload(QUrl("https://example.invalid/pixel_maps"));
    manager.doDownload(QUrl("https://example.invalid/releases"));
    ASSERT_EQ(2, net.createdReplies.size());

    // First request succeeds while the second is still pending.
    net.createdReplies.at(0)->succeedNow(QByteArray("[]"));
    ASSERT_TRUE(manager.downloadSuccess());
    ASSERT_FALSE(manager.isDownloadReady()); // second reply still in flight

    net.createdReplies.at(1)->m_finishSynchronouslyOnAbort = false;

    bool success = true;
    bool fired = false;
    QEventLoop loop;
    QMetaObject::Connection c = QObject::connect(&manager, &DownloadManager::downloadsFinished,
        [&](bool s) { success = s; fired = true; loop.quit(); });
    manager.abortDownloads();
    if (!fired) {
        loop.exec();
    }
    QObject::disconnect(c);

    ASSERT_TRUE(fired);
    ASSERT_FALSE(success);
    // The stale true from the earlier successful reply must not survive an
    // abort of the still-pending sibling request.
    ASSERT_FALSE(manager.downloadSuccess());
}

TEST(DownloadManager, InitialAndFreshPendingRequestDoNotReportSuccess)
{
    FakeNetworkAccessManager net;
    DownloadManager manager(&net);
    ASSERT_TRUE(manager.isDownloadReady());
    ASSERT_FALSE(manager.downloadSuccess());
    manager.doDownload(QUrl("https://example.invalid/pixel_maps"));
    ASSERT_FALSE(manager.isDownloadReady());
    ASSERT_FALSE(manager.downloadSuccess());
    manager.abortDownloads();
}

TEST(DownloadManager, NewRequestClearsPriorCompletedSuccess)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ScopedCurrentDir cwd(dir.path());
    FakeNetworkAccessManager net;
    DownloadManager manager(&net);
    manager.doDownload(QUrl("https://example.invalid/pixel_maps"));
    net.createdReplies.at(0)->succeedNow(QByteArray("[]"));
    nextTurn();
    ASSERT_TRUE(manager.isDownloadReady());
    ASSERT_TRUE(manager.downloadSuccess());
    manager.doDownload(QUrl("https://example.invalid/releases"));
    ASSERT_FALSE(manager.isDownloadReady());
    ASSERT_FALSE(manager.downloadSuccess());
    manager.abortDownloads();
}

TEST(DownloadManager, AbortWhenIdleDoesNotEmit)
{
    FakeNetworkAccessManager net;
    DownloadManager manager(&net);

    bool fired = false;
    QMetaObject::Connection c = QObject::connect(&manager, &DownloadManager::downloadsFinished,
        [&](bool) { fired = true; });
    manager.abortDownloads(); // no active operation at all
    QObject::disconnect(c);

    ASSERT_FALSE(fired);
}

TEST(DownloadManager, RepeatedAbortEmitsExactlyOnce)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ScopedCurrentDir cwd(dir.path());

    FakeNetworkAccessManager net;
    DownloadManager manager(&net);

    manager.doDownload(QUrl("https://example.invalid/pixel_maps"));
    net.createdReplies.last()->m_finishSynchronouslyOnAbort = false;

    int fireCount = 0;
    QMetaObject::Connection c = QObject::connect(&manager, &DownloadManager::downloadsFinished,
        [&](bool) { fireCount++; });
    manager.abortDownloads();      // active -> emits once
    manager.abortDownloads();      // already idle -> must not emit again
    QObject::disconnect(c);

    ASSERT_EQ(1, fireCount);
}

// STARTUP-UPDATE-CHECK-CRASH-1: Qt reads the reply once more after the last receiver of its finished signal, so no receiver
// of a result runs in there. Every way in which a request ends by itself, for a file and for an answer kept in memory.
TEST(DownloadManager, TheResultArrivesOnceAndAfterQtHasLeftItsFinishedSignal)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ScopedCurrentDir cwd(dir.path());
    enum class End { AtOnce, Success, Failure };
    int faults = 0;
    for (const bool inMemory : {false, true}) {
        for (const End end : {End::AtOnce, End::Success, End::Failure}) {
            FakeNetworkAccessManager net;
            net.finishSynchronouslyOnCreate = end == End::AtOnce;
            DownloadManager manager(&net, nullptr, inMemory);
            bool insideACall = false;
            int inside = 0, results = 0;
            QObject::connect(&manager, &DownloadManager::downloadsFinished, &manager, [&](bool) { ++results; inside += insideACall; });
            insideACall = true;
            manager.doDownload(QUrl("https://example.invalid/pixel_maps"));
            // Qt's manager emits its own finished signal while the reply emits this one.
            if (end == End::Success) net.createdReplies.last()->succeedNow(QByteArray("[]"));
            if (end == End::Failure) net.createdReplies.last()->failNow();
            insideACall = false;
            const bool waits = results == 0 && !manager.isDownloadReady();
            nextTurn();
            const bool arrived = results == 1 && manager.isDownloadReady();
            emit net.createdReplies.last()->finished();
            nextTurn();
            if (inside == 0 && waits && arrived && results == 1) continue;
            ++faults;
            std::cout << "[finished-signal] in memory=" << inMemory << " end=" << static_cast<int>(end) << " results=" << results
                      << " inside the signal or the call=" << inside << "\n";
        }
    }
    ASSERT_EQ(faults, 0);
}

// The user cancels, or the time is up, when the answer has come but its result still waits. It is a failure, told once.
TEST(DownloadManager, AnAbortTurnsAResultThatWaitsIntoOneFailure)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ScopedCurrentDir cwd(dir.path());
    FakeNetworkAccessManager net;
    DownloadManager manager(&net);
    std::vector<bool> results;
    QObject::connect(&manager, &DownloadManager::downloadsFinished, &manager, [&](bool success) { results.push_back(success); });

    manager.doDownload(QUrl("https://example.invalid/pixel_maps"));
    net.createdReplies.last()->succeedNow(QByteArray("[]"));
    manager.abortDownloads();
    manager.abortDownloads();
    ASSERT_TRUE(results == std::vector<bool>({false}));
    ASSERT_FALSE(manager.downloadSuccess());
    ASSERT_TRUE(manager.isDownloadReady());

    // The turn that the aborted operation had asked for brings nothing, also not to the next one.
    manager.doDownload(QUrl("https://example.invalid/releases"));
    nextTurn();
    ASSERT_TRUE(results == std::vector<bool>({false}));
    net.createdReplies.last()->succeedNow(QByteArray("[]"));
    nextTurn();
    ASSERT_TRUE(results == std::vector<bool>({false, true}));
}

// A request made while a result waits belongs to the same operation, which has one result when all of it has ended.
TEST(DownloadManager, ARequestMadeWhileAResultWaitsJoinsItsOperation)
{
    for (const bool firstOk : {true, false}) {
        for (const bool secondOk : {true, false}) {
            QTemporaryDir dir;
            ASSERT_TRUE(dir.isValid());
            ScopedCurrentDir cwd(dir.path());
            FakeNetworkAccessManager net;
            DownloadManager manager(&net);
            std::vector<bool> results;
            QObject::connect(&manager, &DownloadManager::downloadsFinished, &manager, [&](bool success) { results.push_back(success); });
            manager.doDownload(QUrl("https://example.invalid/pixel_maps"));
            if (firstOk) net.createdReplies.last()->succeedNow(QByteArray("[]"));
            else net.createdReplies.last()->failNow();
            manager.doDownload(QUrl("https://example.invalid/releases"));
            nextTurn();
            ASSERT_TRUE(results.empty());
            if (secondOk) net.createdReplies.last()->succeedNow(QByteArray("[]"));
            else net.createdReplies.last()->failNow();
            nextTurn();
            ASSERT_TRUE(results == std::vector<bool>({firstOk && secondOk}));
            ASSERT_EQ(manager.downloadSuccess(), firstOk && secondOk);
        }
    }
}

// The three users in FocusPixelMapManager wait like this, one download after the other on one manager: the list, then the
// maps. A reply that is finished at once ends its own wait and not the next one.
TEST(DownloadManager, EachWaitEndsWithItsOwnResultAlsoWhenAReplyIsFinishedAtOnce)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ScopedCurrentDir cwd(dir.path());
    FakeNetworkAccessManager net;
    DownloadManager manager(&net);
    int late = 0;
    for (const bool atOnce : {true, false, true, true, false, false}) {
        net.finishSynchronouslyOnCreate = atOnce;
        SyncDownloadWaiter waiter;
        const SyncDownloadWaiter::Result result = waiter.wait(
            &manager,
            [&](std::function<void()> notify) { return QObject::connect(&manager, &DownloadManager::downloadsFinished, [notify](bool) { notify(); }); },
            [&]() {
                manager.doDownload(QUrl("https://example.invalid/pixel_maps"));
                if (!atOnce) net.createdReplies.last()->succeedAfter(20, QByteArray("[]"));
            },
            [&]() { return manager.isDownloadReady(); },
            [&]() { ++late; manager.abortDownloads(); },
            2000);
        ASSERT_TRUE(result.finished);
        ASSERT_FALSE(result.senderDestroyed);
        ASSERT_TRUE(manager.downloadSuccess());
        ASSERT_TRUE(manager.isDownloadReady());
    }
    ASSERT_EQ(late, 0);
    ASSERT_EQ(6, net.createdReplies.size());
}

// The receiver may delete the manager, as MainWindow does with the checker that owns it. A manager that is gone before its
// result is due sends none.
TEST(DownloadManager, TheManagerMayGoBeforeItsResultAndInTheReceiverOfIt)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ScopedCurrentDir cwd(dir.path());
    for (const bool before : {true, false}) {
        FakeNetworkAccessManager net;
        auto *manager = new DownloadManager(&net);
        int results = 0;
        QObject::connect(manager, &DownloadManager::downloadsFinished, &net, [&](bool) {
            ++results;
            delete manager;
            manager = nullptr;
        });
        manager->doDownload(QUrl("https://example.invalid/pixel_maps"));
        net.createdReplies.last()->succeedNow(QByteArray("[]"));
        ASSERT_EQ(results, 0);
        if (before) {
            delete manager;
            manager = nullptr;
        }
        nextTurn();
        ASSERT_EQ(results, before ? 0 : 1);
        ASSERT_TRUE(manager == nullptr);
    }
}

// The reentrancy guard concept (ScopedOperationGuard) lives on
// FocusPixelMapManager, not on DownloadManager itself -- DownloadManager has
// no single-caller-at-a-time entry point of its own to guard (multiple
// concurrent doDownload() calls are the supported multi-request case above).
// That guard is exercised structurally by
// tools/repo_hygiene/test_fpm_no_process_events.py and covered in intent by
// SyncDownloadWaiter's own ScopedOperationGuard unit test; no separate
// DownloadManager-level guard test is added here.

#include "test_download_manager.moc"
