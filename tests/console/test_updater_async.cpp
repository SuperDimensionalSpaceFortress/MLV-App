#include "../common/minitest.h"
#include "../../platform/qt/ModalPromptHold.h"
#include "../../platform/qt/Updater/StartupUpdateCheck.h"
#include "../../platform/qt/Updater/Updater.h"

#include <QByteArray>
#include <QCoreApplication>
#include <QDate>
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

namespace {

struct CheckedAnswer {
    UpdaterSignalResult signal;
    bool succeeded = false;
    QDate answeredOn;
    QString downloadUrl;
};

// One check by QTv1.16 against the real address, answered by the injected network manager with HTTP 200 and this body.
CheckedAnswer answerOf(const QByteArray &payload, const QString &releasesPath)
{
    UpdaterFakeNetworkManager nam;
    Updater updater(nullptr,
                    QUrl(QStringLiteral("https://api.github.com/repos/ilia3101/MLV-App/releases")),
                    QStringLiteral("QTv1.16"),
                    &nam,
                    releasesPath);
    CheckedAnswer answer;
    QObject::connect(&updater, &Updater::checkFinished, &updater, [&](bool available, bool success) {
        ++answer.signal.count;
        answer.signal.lastAvailable = available;
        answer.signal.lastSuccess = success;
    });
    updater.checkForUpdatesAsync();
    nam.replies.last()->finishNow(true, payload);
    answer.succeeded = updater.checkSucceeded();
    answer.answeredOn = updater.answeredOn();
    answer.downloadUrl = updater.getDownloadUrl();
    return answer;
}

} // namespace

TEST(UpdaterAsync, ReleasesWithoutAnyUsableTagAreNotASuccessfulCheck)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString path = dir.filePath(QStringLiteral("releases"));
    const QList<QByteArray> unusable = {
        R"([{"tag_name":null,"body":"Fixes","html_url":"https://example.invalid/r/1.17"}])",
        R"([{"body":"Fixes","html_url":"https://example.invalid/r/1.17"}])",
        R"([{"tag_name":""}])",
        R"([{"tag_name":"  "}])",
        R"([{"tag_name":117}])",
        R"([{"tag_name":null},{"tag_name":""}])"
    };
    for (const QByteArray &payload : unusable) {
        const CheckedAnswer answer = answerOf(payload, path);
        ASSERT_EQ(answer.signal.count, 1);
        ASSERT_FALSE(answer.signal.lastSuccess);
        ASSERT_FALSE(answer.signal.lastAvailable);
        ASSERT_FALSE(answer.succeeded);
        ASSERT_FALSE(answer.answeredOn.isValid());
    }
}

// An empty list, a list with one usable tag among others, and a list of another product line's tags are answers.
TEST(UpdaterAsync, AnEmptyListOrOneUsableTagStaysASuccessfulCheck)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString path = dir.filePath(QStringLiteral("releases"));
    struct Row { QByteArray payload; bool available; };
    const QList<Row> rows = {
        {"[]", false},
        {R"([{"tag_name":null},{"tag_name":"QTv1.15"}])", false},
        {R"([{"tag_name":null},{"tag_name":"QTv1.17"}])", true},
        {R"([{"tag_name":"v0.9"}])", false}
    };
    for (const Row &row : rows) {
        const CheckedAnswer answer = answerOf(row.payload, path);
        ASSERT_EQ(answer.signal.count, 1);
        ASSERT_TRUE(answer.signal.lastSuccess);
        ASSERT_EQ(answer.signal.lastAvailable, row.available);
        ASSERT_TRUE(answer.succeeded);
        ASSERT_TRUE(answer.answeredOn.isValid());
    }
}

// Two copies of the app share the file beside it. The second one writes its list after the first one has written its own
// and before the first one decides.
TEST(UpdaterAsync, ACheckDecidesFromItsOwnAnswerWhenAnotherCopyWritesTheSharedFile)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString path = dir.filePath(QStringLiteral("releases"));
    const QUrl url(QStringLiteral("https://example.invalid/releases"));
    const QByteArray newer = R"([{"tag_name":"QTv1.17","body":"Fixes","html_url":"https://example.invalid/r/1.17"}])";

    for (const bool firstHasTheUpdate : {true, false}) {
        UpdaterFakeNetworkManager firstNam;
        UpdaterFakeNetworkManager secondNam;
        Updater first(nullptr, url, QStringLiteral("QTv1.16"), &firstNam, path);
        Updater second(nullptr, url, QStringLiteral("QTv1.16"), &secondNam, path);
        UpdaterSignalResult res;
        QObject::connect(&first, &Updater::checkFinished, &first, [&](bool available, bool success) {
            ++res.count;
            res.lastAvailable = available;
            res.lastSuccess = success;
        });
        DownloadManager *firstDownload = first.findChild<DownloadManager *>();
        ASSERT_TRUE(firstDownload != nullptr);

        first.checkForUpdatesAsync();
        second.checkForUpdatesAsync();
        firstDownload->blockSignals(true);
        firstNam.replies[0]->finishNow(true, firstHasTheUpdate ? newer : QByteArray("[]"));
        firstDownload->blockSignals(false);
        ASSERT_EQ(res.count, 0);
        secondNam.replies[0]->finishNow(true, firstHasTheUpdate ? QByteArray("[]") : newer);
        emit firstDownload->downloadsFinished(true);

        ASSERT_EQ(res.count, 1);
        ASSERT_TRUE(res.lastSuccess);
        ASSERT_EQ(res.lastAvailable, firstHasTheUpdate);
        ASSERT_EQ(second.getUpdateChangelog().empty(), firstHasTheUpdate);
    }
}

// The app can stand in a folder it may not write to.
TEST(UpdaterAsync, AFileThatCannotBeWrittenDoesNotFailTheCheck)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const CheckedAnswer answer = answerOf(
        R"([{"tag_name":"QTv1.17","body":"Fixes","html_url":"https://example.invalid/r/1.17"}])",
        dir.filePath(QStringLiteral("no-such-folder/releases")));
    ASSERT_EQ(answer.signal.count, 1);
    ASSERT_TRUE(answer.signal.lastSuccess);
    ASSERT_TRUE(answer.signal.lastAvailable);
    ASSERT_TRUE(answer.downloadUrl == QStringLiteral("https://example.invalid/r/1.17"));
}

TEST(UpdaterAsync, AnOfferedUpdateWithoutItsOwnLinkOpensTheReleasesPage)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString path = dir.filePath(QStringLiteral("releases"));
    for (const QByteArray &link : {QByteArray(R"("")"), QByteArray("null"), QByteArray(R"("no link")"), QByteArray(R"("https://")")}) {
        const CheckedAnswer answer = answerOf(R"([{"tag_name":"QTv1.17","body":"Fixes","html_url":)" + link + "}]", path);
        ASSERT_TRUE(answer.signal.lastAvailable);
        ASSERT_TRUE(answer.downloadUrl == QStringLiteral("https://github.com/ilia3101/MLV-App/releases"));
    }
}

// The answer comes just before midnight and waits behind the Transcode dialog, which is closed after midnight. The
// request itself went out the day before the answer.
TEST(StartupUpdateCheck, TheRecordedDayIsTheDayOfTheAnswerHoweverLongItsResultWaits)
{
    const QDate answerDay(2026, 12, 25);
    for (const bool behindADialog : {false, true}) {
        for (const int daysWaited : {0, 1, 2}) {
            QTemporaryDir dir;
            UpdaterFakeNetworkManager nam;
            Updater updater(nullptr,
                            QUrl(QStringLiteral("https://example.invalid/releases")),
                            QStringLiteral("QTv1.16"),
                            &nam,
                            dir.filePath(QStringLiteral("releases")));
            QDate today = answerDay.addDays(-1);
            updater.setToday([&today]() { return today; });

            StartupUpdateCheck startup;
            startup.schedule();
            ModalPromptHold dialogs;
            QDate recorded;
            QObject::connect(&updater, &Updater::checkFinished, &updater, [&](bool, bool success) {
                dialogs.runOrHold([&, success]() {
                    if (startup.answered(success)) recorded = updater.answeredOn();
                });
            });

            if (behindADialog) dialogs.begin();
            updater.checkForUpdatesAsync();
            today = answerDay;
            nam.replies.last()->finishNow(true, "[]");
            ASSERT_EQ(recorded.isValid(), !behindADialog);
            today = answerDay.addDays(daysWaited);
            for (const auto &work : dialogs.end()) work();

            ASSERT_TRUE(recorded == answerDay);
            // The manual dialog reads it after it is closed, which can be a day later too.
            updater.cancel();
            ASSERT_TRUE(updater.answeredOn() == answerDay);
        }
    }
}

// The check that found a handed-over update has recorded its day; the dialog that shows it has no day of its own.
TEST(StartupUpdateCheck, OnlyAnOwnUsableAnswerHasADay)
{
    QTemporaryDir dir;
    UpdaterFakeNetworkManager nam;
    Updater updater(nullptr,
                    QUrl(QStringLiteral("https://example.invalid/releases")),
                    QStringLiteral("QTv1.16"),
                    &nam,
                    dir.filePath(QStringLiteral("releases")));
    ASSERT_FALSE(updater.answeredOn().isValid());
    updater.checkForUpdatesAsync();
    nam.replies.last()->finishNow(true, "[]");
    ASSERT_TRUE(updater.answeredOn().isValid());

    updater.setFinishedResult({{QStringLiteral("QTv1.17"), QStringLiteral("Fixes"), QString()}}, QStringLiteral("https://example.invalid/r/1.17"));
    ASSERT_FALSE(updater.answeredOn().isValid());
    updater.checkForUpdatesAsync();
    ASSERT_TRUE(updater.checkSucceeded());
    ASSERT_FALSE(updater.answeredOn().isValid());

    updater.checkForUpdatesAsync();
    nam.replies.last()->finishNow(true, "[]");
    ASSERT_TRUE(updater.answeredOn().isValid());
    updater.checkForUpdatesAsync();
    ASSERT_FALSE(updater.answeredOn().isValid());
    nam.replies.last()->finishNow(false, QByteArray());
    ASSERT_FALSE(updater.answeredOn().isValid());
}

namespace {

enum class ManualEnd { Failed, ClosedEarly, Succeeded, UpToDate };
struct ManualOutcome {
    bool dayRecorded = false;
    bool runsOverTheDialog = false; // the startup timer, or the result of a startup check that was under way
    bool oldTicketRuns = false;
    bool startupCanStillRun = false;
};

// One manual check with the startup check armed, in MainWindow's order of calls. The dialog is stood in for by the
// checker it owns; closing the dialog cancels that checker, whatever it has reported.
ManualOutcome runManualCheck(ManualEnd end)
{
    QTemporaryDir dir;
    UpdaterFakeNetworkManager nam;
    Updater dialogUpdater(nullptr,
                          QUrl(QStringLiteral("https://example.invalid/releases")),
                          QStringLiteral("1.0.0"),
                          &nam,
                          dir.filePath(QStringLiteral("releases")));
    StartupUpdateCheck startup;
    startup.schedule();
    const quint64 armed = startup.ticket();
    ManualOutcome outcome;

    startup.dialogOpened();
    dialogUpdater.checkForUpdatesAsync();
    outcome.runsOverTheDialog = startup.mayRun(armed) || startup.mayRun(startup.ticket());
    if (end == ManualEnd::Failed) {
        nam.replies.last()->finishNow(false, QByteArray());
    } else if (end == ManualEnd::Succeeded) {
        nam.replies.last()->finishNow(true, R"([{"tag_name":"1.2.0","body":"Fixes","html_url":"https://example.invalid/r/1.2.0"}])");
    } else if (end == ManualEnd::UpToDate) {
        nam.replies.last()->finishNow(true, "[]");
    }
    dialogUpdater.cancel();
    outcome.dayRecorded = startup.dialogClosed(dialogUpdater.checkSucceeded());

    outcome.oldTicketRuns = startup.mayRun(armed);
    outcome.startupCanStillRun = startup.owed() && startup.mayRun(startup.ticket());
    return outcome;
}

} // namespace

TEST(StartupUpdateCheck, OnlyAManualCheckThatSucceededStandsInForTheStartupCheck)
{
    for (const ManualEnd end : {ManualEnd::Failed, ManualEnd::ClosedEarly, ManualEnd::Succeeded, ManualEnd::UpToDate}) {
        const bool succeeded = end == ManualEnd::Succeeded || end == ManualEnd::UpToDate;
        const ManualOutcome outcome = runManualCheck(end);
        ASSERT_EQ(outcome.dayRecorded, succeeded);
        ASSERT_EQ(outcome.startupCanStillRun, !succeeded);
        // The startup check never comes up over the dialog, and the old timer is replaced, not run as well.
        ASSERT_FALSE(outcome.runsOverTheDialog);
        ASSERT_FALSE(outcome.oldTicketRuns);
    }
}

TEST(StartupUpdateCheck, WithNoStartupCheckArmedAFailedManualCheckStartsNone)
{
    StartupUpdateCheck startup;
    startup.dialogOpened();
    ASSERT_FALSE(startup.dialogClosed(false));
    ASSERT_FALSE(startup.owed());
    ASSERT_FALSE(startup.mayRun(startup.ticket()));
}

// The startup check answers once per launch: a failure leaves the day open for the next launch and is not tried again.
TEST(StartupUpdateCheck, AnAnswerEndsTheStartupCheckAndOnlyASuccessRecordsTheDay)
{
    for (const bool success : {false, true}) {
        StartupUpdateCheck startup;
        startup.schedule();
        ASSERT_TRUE(startup.mayRun(startup.ticket()));
        ASSERT_EQ(startup.answered(success), success);
        ASSERT_FALSE(startup.owed());
        startup.dialogOpened();
        startup.dialogClosed(false);
        ASSERT_FALSE(startup.owed());
        ASSERT_FALSE(startup.mayRun(startup.ticket()));
    }
}

// A dialog that shows the startup check's own result has succeeded, even when it is closed before it reports.
TEST(StartupUpdateCheck, AHandedOverResultCountsAsASuccessfulCheck)
{
    QTemporaryDir dir;
    UpdaterFakeNetworkManager nam;
    Updater updater(nullptr,
                    QUrl(QStringLiteral("https://example.invalid/releases")),
                    QStringLiteral("1.0.0"),
                    &nam,
                    dir.filePath(QStringLiteral("releases")));
    ASSERT_FALSE(updater.checkSucceeded());
    updater.setFinishedResult(Updater::ChangeLog(), QString());
    ASSERT_FALSE(updater.checkSucceeded());
    updater.setFinishedResult({{QStringLiteral("1.2.0"), QStringLiteral("Fixes"), QString()}}, QStringLiteral("https://example.invalid/r/1.2.0"));
    ASSERT_TRUE(updater.checkSucceeded());
    updater.checkForUpdatesAsync();
    updater.cancel();
    ASSERT_TRUE(updater.checkSucceeded());

    // A later check stands on its own answer.
    updater.checkForUpdatesAsync();
    ASSERT_FALSE(updater.checkSucceeded());
    nam.replies.last()->finishNow(false, QByteArray());
    ASSERT_FALSE(updater.checkSucceeded());
}

#include "test_updater_async.moc"
