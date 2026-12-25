#include "../common/minitest.h"
#include "../../platform/qt/Updater/Updater.h"

#include <QByteArray>
#include <QCoreApplication>
#include <QDir>
#include <QEventLoop>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QTemporaryDir>
#include <QTimer>
#include <QUrl>
#include <QVector>

namespace {

class ScopedUpdaterCurrentDir
{
public:
    explicit ScopedUpdaterCurrentDir(const QString &path) : m_previous(QDir::currentPath())
    {
        QDir::setCurrent(path);
    }
    ~ScopedUpdaterCurrentDir() { QDir::setCurrent(m_previous); }

private:
    QString m_previous;
};

class UpdaterFakeReply : public QNetworkReply
{
    Q_OBJECT
public:
    explicit UpdaterFakeReply(const QNetworkRequest &request, QObject *parent = nullptr)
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
        m_aborted = true;
        finishNow(false, QByteArray());
    }

    void finishNow(bool ok, const QByteArray &payload)
    {
        if (m_finished) {
            return;
        }
        m_finished = true;
        m_payload = payload;
        m_offset = 0;
        if (ok) {
            setError(QNetworkReply::NoError, QString());
        } else {
            setError(QNetworkReply::OperationCanceledError, QStringLiteral("failed"));
        }
        setFinished(true);
        if (!ok) {
            emit errorOccurred(error());
        }
        emit finished();
    }

    bool isAborted() const { return m_aborted; }

    qint64 bytesAvailable() const override
    {
        return (m_payload.size() - m_offset) + QNetworkReply::bytesAvailable();
    }

protected:
    qint64 readData(char *data, qint64 maxSize) override
    {
        if (m_offset >= m_payload.size()) {
            return 0;
        }
        const qint64 n = qMin(maxSize, static_cast<qint64>(m_payload.size() - m_offset));
        memcpy(data, m_payload.constData() + m_offset, static_cast<size_t>(n));
        m_offset += static_cast<int>(n);
        return n;
    }

private:
    QByteArray m_payload;
    int m_offset = 0;
    bool m_finished = false;
    bool m_aborted = false;
};

class UpdaterFakeNetworkManager : public QNetworkAccessManager
{
    Q_OBJECT
public:
    explicit UpdaterFakeNetworkManager(QObject *parent = nullptr)
        : QNetworkAccessManager(parent)
    {
    }

    QVector<UpdaterFakeReply *> replies;

protected:
    QNetworkReply *createRequest(Operation op,
                                 const QNetworkRequest &request,
                                 QIODevice *outgoingData = nullptr) override
    {
        Q_UNUSED(op);
        Q_UNUSED(outgoingData);
        auto *reply = new UpdaterFakeReply(request, this);
        replies.append(reply);
        return reply;
    }
};

struct UpdaterSignalResult {
    int count = 0;
    bool lastAvailable = false;
    bool lastSuccess = false;
};

void pumpUntil(int timeoutMs, const std::function<bool()> &pred)
{
    QEventLoop loop;
    QTimer timer;
    timer.setSingleShot(true);
    QObject::connect(&timer, &QTimer::timeout, &loop, &QEventLoop::quit);
    timer.start(timeoutMs);
    QTimer poll;
    QObject::connect(&poll, &QTimer::timeout, &loop, [&]() {
        if (pred()) {
            loop.quit();
        }
    });
    poll.start(2);
    if (!pred()) {
        loop.exec();
    }
}

} // namespace

TEST(UpdaterAsync, DelayedSuccessAndResponsiveEventLoop)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ScopedUpdaterCurrentDir cwd(dir.path());
    const QString releasesPath = dir.filePath(QStringLiteral("releases"));

    UpdaterFakeNetworkManager nam;
    Updater updater(nullptr,
                    QUrl(QStringLiteral("https://example.invalid/releases")),
                    QStringLiteral("1.0.0"),
                    &nam,
                    releasesPath);

    UpdaterSignalResult res;
    QObject::connect(&updater, &Updater::checkFinished, &updater, [&](bool available, bool success) {
        ++res.count;
        res.lastAvailable = available;
        res.lastSuccess = success;
    });

    updater.checkForUpdatesAsync();
    ASSERT_TRUE(updater.isChecking());
    ASSERT_EQ(nam.replies.size(), 1);
    ASSERT_EQ(res.count, 0);

    // Event loop must keep dispatching other events while the network reply is pending.
    bool uiTickFired = false;
    QTimer::singleShot(5, &updater, [&]() { uiTickFired = true; });
    pumpUntil(500, [&]() { return uiTickFired; });
    ASSERT_TRUE(uiTickFired);
    ASSERT_EQ(res.count, 0);

    const QByteArray json =
        R"([{"tag_name":"1.2.0","body":"Fixes","html_url":"https://example.invalid/r/1.2.0"}])";
    nam.replies.first()->finishNow(true, json);

    ASSERT_EQ(res.count, 1);
    ASSERT_TRUE(res.lastSuccess);
    ASSERT_TRUE(res.lastAvailable);
    ASSERT_FALSE(updater.isChecking());
    ASSERT_TRUE(updater.getDownloadUrl() == QStringLiteral("https://example.invalid/r/1.2.0"));
    ASSERT_EQ(updater.getUpdateChangelog().size(), static_cast<size_t>(1));
}

TEST(UpdaterAsync, UpToDateSuccess)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ScopedUpdaterCurrentDir cwd(dir.path());
    const QString releasesPath = dir.filePath(QStringLiteral("releases"));

    UpdaterFakeNetworkManager nam;
    Updater updater(nullptr,
                    QUrl(QStringLiteral("https://example.invalid/releases")),
                    QStringLiteral("2.0.0"),
                    &nam,
                    releasesPath);

    UpdaterSignalResult res;
    QObject::connect(&updater, &Updater::checkFinished, &updater, [&](bool available, bool success) {
        ++res.count;
        res.lastAvailable = available;
        res.lastSuccess = success;
    });

    updater.checkForUpdatesAsync();
    ASSERT_EQ(nam.replies.size(), 1);
    nam.replies.first()->finishNow(true, R"([{"tag_name":"1.9.0","body":"Old","html_url":"https://example.invalid/r/1.9.0"}])");

    ASSERT_EQ(res.count, 1);
    ASSERT_TRUE(res.lastSuccess);
    ASSERT_FALSE(res.lastAvailable);
    ASSERT_TRUE(updater.getUpdateChangelog().empty());
}

TEST(UpdaterAsync, FailedNetworkRequest)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ScopedUpdaterCurrentDir cwd(dir.path());
    const QString releasesPath = dir.filePath(QStringLiteral("releases"));

    UpdaterFakeNetworkManager nam;
    Updater updater(nullptr,
                    QUrl(QStringLiteral("https://example.invalid/releases")),
                    QStringLiteral("1.0.0"),
                    &nam,
                    releasesPath);

    UpdaterSignalResult res;
    QObject::connect(&updater, &Updater::checkFinished, &updater, [&](bool available, bool success) {
        ++res.count;
        res.lastAvailable = available;
        res.lastSuccess = success;
    });

    updater.checkForUpdatesAsync();
    ASSERT_EQ(nam.replies.size(), 1);
    nam.replies.first()->finishNow(false, QByteArray());

    ASSERT_EQ(res.count, 1);
    ASSERT_FALSE(res.lastSuccess);
    ASSERT_FALSE(res.lastAvailable);
    ASSERT_FALSE(updater.isChecking());
}

TEST(UpdaterAsync, MalformedJsonResponse)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ScopedUpdaterCurrentDir cwd(dir.path());
    const QString releasesPath = dir.filePath(QStringLiteral("releases"));

    UpdaterFakeNetworkManager nam;
    Updater updater(nullptr,
                    QUrl(QStringLiteral("https://example.invalid/releases")),
                    QStringLiteral("1.0.0"),
                    &nam,
                    releasesPath);

    UpdaterSignalResult res;
    QObject::connect(&updater, &Updater::checkFinished, &updater, [&](bool available, bool success) {
        ++res.count;
        res.lastAvailable = available;
        res.lastSuccess = success;
    });

    updater.checkForUpdatesAsync();
    ASSERT_EQ(nam.replies.size(), 1);
    nam.replies.first()->finishNow(true, QByteArray("{not-valid-json"));

    ASSERT_EQ(res.count, 1);
    ASSERT_FALSE(res.lastSuccess);
    ASSERT_FALSE(res.lastAvailable);
}

TEST(UpdaterAsync, NonObjectReleaseListEntriesFail)
{
    const QList<QByteArray> payloads = {
        QByteArray("[null]"),
        QByteArray("[{\"tag_name\":\"2.1.0\",\"html_url\":\"https://example.invalid/r\"},\"oops\"]")
    };

    for (const QByteArray &payload : payloads)
    {
        QTemporaryDir dir;
        ASSERT_TRUE(dir.isValid());
        ScopedUpdaterCurrentDir cwd(dir.path());
        const QString releasesPath = dir.filePath(QStringLiteral("releases"));

        UpdaterFakeNetworkManager nam;
        Updater updater(nullptr,
                        QUrl(QStringLiteral("https://example.invalid/releases")),
                        QStringLiteral("2.0.0"),
                        &nam,
                        releasesPath);

        UpdaterSignalResult res;
        QObject::connect(&updater, &Updater::checkFinished, &updater, [&](bool available, bool success) {
            ++res.count;
            res.lastAvailable = available;
            res.lastSuccess = success;
        });

        updater.checkForUpdatesAsync();
        ASSERT_EQ(nam.replies.size(), 1);
        nam.replies.first()->finishNow(true, payload);

        ASSERT_EQ(res.count, 1);
        ASSERT_FALSE(res.lastSuccess);
        ASSERT_FALSE(res.lastAvailable);
    }
}

TEST(UpdaterAsync, RepeatedRequestsCancelPrior)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ScopedUpdaterCurrentDir cwd(dir.path());
    const QString releasesPath = dir.filePath(QStringLiteral("releases"));

    UpdaterFakeNetworkManager nam;
    Updater updater(nullptr,
                    QUrl(QStringLiteral("https://example.invalid/releases")),
                    QStringLiteral("1.0.0"),
                    &nam,
                    releasesPath);

    UpdaterSignalResult res;
    QObject::connect(&updater, &Updater::checkFinished, &updater, [&](bool available, bool success) {
        ++res.count;
        res.lastAvailable = available;
        res.lastSuccess = success;
    });

    updater.checkForUpdatesAsync();
    updater.checkForUpdatesAsync();
    ASSERT_EQ(nam.replies.size(), 2);
    ASSERT_TRUE(nam.replies[0]->isAborted());
    ASSERT_EQ(res.count, 0);

    nam.replies[1]->finishNow(true, R"([{"tag_name":"1.5.0","body":"New","html_url":"https://example.invalid/r/1.5.0"}])");
    ASSERT_EQ(res.count, 1);
    ASSERT_TRUE(res.lastSuccess);
    ASSERT_TRUE(res.lastAvailable);
}

TEST(UpdaterAsync, CancelSuppressesLateCallback)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ScopedUpdaterCurrentDir cwd(dir.path());
    const QString releasesPath = dir.filePath(QStringLiteral("releases"));

    UpdaterFakeNetworkManager nam;
    Updater updater(nullptr,
                    QUrl(QStringLiteral("https://example.invalid/releases")),
                    QStringLiteral("1.0.0"),
                    &nam,
                    releasesPath);

    UpdaterSignalResult res;
    QObject::connect(&updater, &Updater::checkFinished, &updater, [&](bool available, bool success) {
        ++res.count;
        res.lastAvailable = available;
        res.lastSuccess = success;
    });

    updater.checkForUpdatesAsync();
    ASSERT_EQ(nam.replies.size(), 1);
    updater.cancel();
    ASSERT_FALSE(updater.isChecking());
    ASSERT_TRUE(nam.replies[0]->isAborted());
    ASSERT_EQ(res.count, 0);
}

TEST(UpdaterAsync, WritesAndReadsConfiguredReleasesPathWhenCwdDiffers)
{
    QTemporaryDir workDir;
    QTemporaryDir cacheDir;
    ASSERT_TRUE(workDir.isValid());
    ASSERT_TRUE(cacheDir.isValid());
    ScopedUpdaterCurrentDir cwd(workDir.path());

    const QString releasesPath = cacheDir.filePath(QStringLiteral("releases"));
    {
        QFile stale(releasesPath);
        ASSERT_TRUE(stale.open(QIODevice::WriteOnly | QIODevice::Truncate));
        stale.write(R"([{"tag_name":"1.9.0","body":"Old","html_url":"https://example.invalid/r/1.9.0"}])");
    }

    UpdaterFakeNetworkManager nam;
    Updater updater(nullptr,
                    QUrl(QStringLiteral("https://example.invalid/releases")),
                    QStringLiteral("2.0.0"),
                    &nam,
                    releasesPath);

    UpdaterSignalResult res;
    QObject::connect(&updater, &Updater::checkFinished, &updater, [&](bool available, bool success) {
        ++res.count;
        res.lastAvailable = available;
        res.lastSuccess = success;
    });

    updater.checkForUpdatesAsync();
    ASSERT_EQ(nam.replies.size(), 1);
    nam.replies[0]->finishNow(true, R"([{"tag_name":"2.1.0","body":"New","html_url":"https://example.invalid/r/2.1.0"}])");
    ASSERT_EQ(res.count, 1);
    ASSERT_TRUE(res.lastSuccess);
    ASSERT_TRUE(res.lastAvailable);
    ASSERT_TRUE(updater.getDownloadUrl() == QStringLiteral("https://example.invalid/r/2.1.0"));
    ASSERT_FALSE(QFile::exists(workDir.filePath(QStringLiteral("releases"))));
}

// The startup check has found a release. The update dialog's own checker reports that result, so a server that fails from
// then on cannot turn the found update into a failure.
TEST(UpdaterAsync, AFinishedResultIsReportedWithoutASecondRequest)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ScopedUpdaterCurrentDir cwd(dir.path());
    const QString releasesPath = dir.filePath(QStringLiteral("releases"));
    const QUrl url(QStringLiteral("https://example.invalid/releases"));

    UpdaterFakeNetworkManager nam;
    Updater startup(nullptr, url, QStringLiteral("1.0.0"), &nam, releasesPath);
    startup.checkForUpdatesAsync();
    ASSERT_EQ(nam.replies.size(), 1);
    nam.replies[0]->finishNow(true, R"([{"tag_name":"1.2.0","body":"Fixes","html_url":"https://example.invalid/r/1.2.0"}])");
    ASSERT_EQ(startup.getUpdateChangelog().size(), static_cast<size_t>(1));

    Updater dialogUpdater(nullptr, url, QStringLiteral("1.0.0"), &nam, releasesPath);
    UpdaterSignalResult res;
    QObject::connect(&dialogUpdater, &Updater::checkFinished, &dialogUpdater, [&](bool available, bool success) {
        ++res.count;
        res.lastAvailable = available;
        res.lastSuccess = success;
    });
    dialogUpdater.setFinishedResult(startup.getUpdateChangelog(), startup.getDownloadUrl());
    dialogUpdater.checkForUpdatesAsync();
    if (nam.replies.size() > 1) {
        nam.replies[1]->finishNow(false, QByteArray());
    }

    ASSERT_EQ(res.count, 1);
    ASSERT_TRUE(res.lastSuccess);
    ASSERT_TRUE(res.lastAvailable);
    ASSERT_EQ(nam.replies.size(), 1);
    ASSERT_FALSE(dialogUpdater.isChecking());
    ASSERT_EQ(dialogUpdater.getUpdateChangelog().size(), static_cast<size_t>(1));
    ASSERT_TRUE(dialogUpdater.getUpdateChangelog().front().versionString == QStringLiteral("1.2.0"));
    ASSERT_TRUE(dialogUpdater.getUpdateChangelog().front().versionChanges == QStringLiteral("Fixes"));
    ASSERT_TRUE(dialogUpdater.getDownloadUrl() == QStringLiteral("https://example.invalid/r/1.2.0"));

    // The result is reported once. The next check asks the server again.
    dialogUpdater.checkForUpdatesAsync();
    ASSERT_EQ(nam.replies.size(), 2);
    nam.replies[1]->finishNow(false, QByteArray());
    ASSERT_EQ(res.count, 2);
    ASSERT_FALSE(res.lastSuccess);
}

// The menu entry hands over an empty result: its check asks the server and reports the failure as before.
TEST(UpdaterAsync, AnEmptyFinishedResultLeavesTheCheckItsOwnRequest)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ScopedUpdaterCurrentDir cwd(dir.path());

    UpdaterFakeNetworkManager nam;
    Updater updater(nullptr,
                    QUrl(QStringLiteral("https://example.invalid/releases")),
                    QStringLiteral("1.0.0"),
                    &nam,
                    dir.filePath(QStringLiteral("releases")));
    UpdaterSignalResult res;
    QObject::connect(&updater, &Updater::checkFinished, &updater, [&](bool available, bool success) {
        ++res.count;
        res.lastAvailable = available;
        res.lastSuccess = success;
    });
    updater.setFinishedResult(Updater::ChangeLog(), QString());
    updater.checkForUpdatesAsync();
    ASSERT_EQ(nam.replies.size(), 1);
    nam.replies[0]->finishNow(false, QByteArray());
    ASSERT_EQ(res.count, 1);
    ASSERT_FALSE(res.lastSuccess);
}

#include "test_updater_async.moc"
