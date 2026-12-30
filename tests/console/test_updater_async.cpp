#include "../common/minitest.h"
#include "../../platform/qt/HubHostPlaybackGuard.h"
#include "../../platform/qt/ModalPromptHold.h"
#include "../../platform/qt/PromptGates.h"
#include "../../platform/qt/SyncDownloadWaiter.h"
#include "../../platform/qt/Updater/StartupUpdateCheck.h"
#include "../../platform/qt/Updater/Updater.h"

#include <QByteArray>
#include <QCoreApplication>
#include <QDate>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QHostAddress>
#include <QNetworkAccessManager>
#include <QNetworkProxy>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QPointer>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QThread>
#include <QTimer>
#include <QUrl>
#include <QVector>

#include <algorithm>
#include <functional>
#include <iostream>
#include <string>
#include <vector>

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

// A result leaves DownloadManager on the next turn of the event loop. This runs what is due there, and deletes nothing.
void nextTurn() { QCoreApplication::sendPostedEvents(nullptr, QEvent::MetaCall); }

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
        end(false, QByteArray());
    }

    // A part of the answer comes in. The length is named only when it is given.
    void receive(const QByteArray &part, qint64 namedLength = -1)
    {
        if (m_finished) {
            return;
        }
        if (namedLength >= 0) {
            setHeader(QNetworkRequest::ContentLengthHeader, namedLength);
        }
        m_payload += part;
        emit readyRead();
    }

    // Ends the answer, and lets the event loop turn once.
    void finishNow(bool ok, const QByteArray &rest, int status = 200)
    {
        end(ok, rest, status);
        nextTurn();
    }

    // Ends the answer with what is still missing of it. Qt gives no error for some statuses that are no success.
    void end(bool ok, const QByteArray &rest, int status = 200)
    {
        if (m_finished) {
            return;
        }
        m_finished = true;
        m_payload += rest;
        if (ok) {
            setAttribute(QNetworkRequest::HttpStatusCodeAttribute, status);
            setError(QNetworkReply::NoError, QString());
        } else {
            setError(m_failure, QStringLiteral("failed"));
        }
        setFinished(true);
        if (!ok) {
            emit errorOccurred(error());
        }
        emit finished();
    }

    void failWith(QNetworkReply::NetworkError error)
    {
        m_failure = error;
        finishNow(false, QByteArray());
    }

    void headerArrives() { emit metaDataChanged(); }
    void followRedirect(const QUrl &target)
    {
        setUrl(target);
        emit redirected(target);
    }

    // An answer that comes although the request has ended.
    void answerLate(const QByteArray &body)
    {
        m_payload += body;
        setAttribute(QNetworkRequest::HttpStatusCodeAttribute, 200);
        setError(QNetworkReply::NoError, QString());
        emit redirected(url());
        emit metaDataChanged();
        emit readyRead();
        emit finished();
    }

    bool isAborted() const { return m_aborted; }

    // Runs whenever the answer is looked at or read.
    std::function<void()> whenItIsRead;

    qint64 bytesAvailable() const override
    {
        if (whenItIsRead) whenItIsRead();
        return (m_payload.size() - m_offset) + QNetworkReply::bytesAvailable();
    }

protected:
    qint64 readData(char *data, qint64 maxSize) override
    {
        if (whenItIsRead) whenItIsRead();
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
    QNetworkReply::NetworkError m_failure = QNetworkReply::OperationCanceledError;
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
    std::function<void(UpdaterFakeReply &)> beforeItIsReturned;

protected:
    QNetworkReply *createRequest(Operation op,
                                 const QNetworkRequest &request,
                                 QIODevice *outgoingData = nullptr) override
    {
        Q_UNUSED(op);
        Q_UNUSED(outgoingData);
        auto *reply = new UpdaterFakeReply(request, this);
        replies.append(reply);
        if (beforeItIsReturned) beforeItIsReturned(*reply);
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

    UpdaterFakeNetworkManager nam;
    Updater updater(nullptr,
                    QUrl(QStringLiteral("https://example.invalid/releases")),
                    QStringLiteral("1.0.0"),
                    &nam);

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

    UpdaterFakeNetworkManager nam;
    Updater updater(nullptr,
                    QUrl(QStringLiteral("https://example.invalid/releases")),
                    QStringLiteral("2.0.0"),
                    &nam);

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

    UpdaterFakeNetworkManager nam;
    Updater updater(nullptr,
                    QUrl(QStringLiteral("https://example.invalid/releases")),
                    QStringLiteral("1.0.0"),
                    &nam);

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

    UpdaterFakeNetworkManager nam;
    Updater updater(nullptr,
                    QUrl(QStringLiteral("https://example.invalid/releases")),
                    QStringLiteral("1.0.0"),
                    &nam);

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

        UpdaterFakeNetworkManager nam;
        Updater updater(nullptr,
                        QUrl(QStringLiteral("https://example.invalid/releases")),
                        QStringLiteral("2.0.0"),
                        &nam);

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

    UpdaterFakeNetworkManager nam;
    Updater updater(nullptr,
                    QUrl(QStringLiteral("https://example.invalid/releases")),
                    QStringLiteral("1.0.0"),
                    &nam);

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

    UpdaterFakeNetworkManager nam;
    Updater updater(nullptr,
                    QUrl(QStringLiteral("https://example.invalid/releases")),
                    QStringLiteral("1.0.0"),
                    &nam);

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

// The startup check has found a release. The update dialog's own checker reports that result, so a server that fails from
// then on cannot turn the found update into a failure.
TEST(UpdaterAsync, AFinishedResultIsReportedWithoutASecondRequest)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ScopedUpdaterCurrentDir cwd(dir.path());
    const QUrl url(QStringLiteral("https://example.invalid/releases"));

    UpdaterFakeNetworkManager nam;
    Updater startup(nullptr, url, QStringLiteral("1.0.0"), &nam);
    startup.checkForUpdatesAsync();
    ASSERT_EQ(nam.replies.size(), 1);
    nam.replies[0]->finishNow(true, R"([{"tag_name":"1.2.0","body":"Fixes","html_url":"https://example.invalid/r/1.2.0"}])");
    ASSERT_EQ(startup.getUpdateChangelog().size(), static_cast<size_t>(1));

    Updater dialogUpdater(nullptr, url, QStringLiteral("1.0.0"), &nam);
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
    UpdaterFakeNetworkManager nam;
    Updater updater(nullptr,
                    QUrl(QStringLiteral("https://example.invalid/releases")),
                    QStringLiteral("1.0.0"),
                    &nam);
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

// One check by QTv1.16 against the real address, answered as the function says by the injected network manager.
CheckedAnswer answerFrom(const std::function<void(UpdaterFakeReply &)> &reply)
{
    UpdaterFakeNetworkManager nam;
    Updater updater(nullptr,
                    QUrl(QStringLiteral("https://api.github.com/repos/ilia3101/MLV-App/releases")),
                    QStringLiteral("QTv1.16"),
                    &nam);
    CheckedAnswer answer;
    QObject::connect(&updater, &Updater::checkFinished, &updater, [&](bool available, bool success) {
        ++answer.signal.count;
        answer.signal.lastAvailable = available;
        answer.signal.lastSuccess = success;
    });
    updater.checkForUpdatesAsync();
    reply(*nam.replies.last());
    answer.succeeded = updater.checkSucceeded();
    answer.answeredOn = updater.answeredOn();
    answer.downloadUrl = updater.getDownloadUrl();
    return answer;
}

// Answered with this body and this HTTP status.
CheckedAnswer answerOf(const QByteArray &payload, int status = 200)
{
    return answerFrom([&](UpdaterFakeReply &reply) { reply.finishNow(true, payload, status); });
}

QByteArray releaseList(const QString &tag, const QString &link = QStringLiteral("https://example.invalid/r"))
{
    return QJsonDocument(QJsonArray{QJsonObject{{"tag_name", tag}, {"body", "Fixes"}, {"html_url", link}}}).toJson();
}

} // namespace

// A version is a digit somewhere after the prefix. Every prefix is tried without a digit and with one.
TEST(UpdaterAsync, ATagIsUsableOnlyWhenItHoldsAVersion)
{
    const QStringList prefixes = {QString(), "v", "V", "QTv", "QTw", "QT v", "release-", " ", QString(QChar(0x200B)), QString(QChar(0x00B2))};
    for (const QString &prefix : prefixes) {
        for (const QString &rest : {QString(), QStringLiteral("."), QStringLiteral("-beta"), QString(QChar(0x200B))}) {
            const CheckedAnswer without = answerOf(releaseList(prefix + rest));
            ASSERT_EQ(without.signal.count, 1);
            ASSERT_FALSE(without.signal.lastSuccess);
            ASSERT_FALSE(without.signal.lastAvailable);
            ASSERT_FALSE(without.succeeded);
            ASSERT_FALSE(without.answeredOn.isValid());
            for (const QString &digits : {QStringLiteral("0"), QStringLiteral("1.15"), QStringLiteral("007")}) {
                const CheckedAnswer with = answerOf(releaseList(prefix + digits + rest));
                ASSERT_TRUE(with.signal.lastSuccess);
                ASSERT_TRUE(with.succeeded);
                ASSERT_TRUE(with.answeredOn.isValid());
            }
        }
    }
}

TEST(UpdaterAsync, ReleasesWithoutAnyUsableTagAreNotASuccessfulCheck)
{
    const QList<QByteArray> unusable = {
        R"([{"tag_name":null,"body":"Fixes","html_url":"https://example.invalid/r/1.17"}])",
        R"([{"body":"Fixes","html_url":"https://example.invalid/r/1.17"}])",
        R"([{"tag_name":""}])",
        R"([{"tag_name":"  "}])",
        R"([{"tag_name":117}])",
        R"([{"tag_name":null},{"tag_name":""}])"
    };
    for (const QByteArray &payload : unusable) {
        const CheckedAnswer answer = answerOf(payload);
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
    struct Row { QByteArray payload; bool available; };
    const QList<Row> rows = {
        {"[]", false},
        {R"([{"tag_name":null},{"tag_name":"QTv1.15"}])", false},
        {R"([{"tag_name":null},{"tag_name":"QTv1.17"}])", true},
        {R"([{"tag_name":"v0.9"}])", false}
    };
    for (const Row &row : rows) {
        const CheckedAnswer answer = answerOf(row.payload);
        ASSERT_EQ(answer.signal.count, 1);
        ASSERT_TRUE(answer.signal.lastSuccess);
        ASSERT_EQ(answer.signal.lastAvailable, row.available);
        ASSERT_TRUE(answer.succeeded);
        ASSERT_TRUE(answer.answeredOn.isValid());
    }
}

// A list that an older version left in the working folder says the opposite of each reply. It is neither read nor
// replaced, and without one none is written, there or beside the app.
TEST(UpdaterAsync, ACheckDecidesFromItsReplyAndWritesNoFile)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ScopedUpdaterCurrentDir cwd(dir.path());
    const QString besideTheApp = QCoreApplication::applicationDirPath() + QStringLiteral("/releases");
    const bool besideTheAppBefore = QFile::exists(besideTheApp);
    const QByteArray newer = releaseList(QStringLiteral("QTv1.17"));

    for (const bool leftOver : {true, false}) {
        for (const bool replyHasTheUpdate : {true, false}) {
            const QByteArray old = replyHasTheUpdate ? QByteArray("[]") : newer;
            QFile file(dir.filePath(QStringLiteral("releases")));
            if (leftOver) {
                ASSERT_TRUE(file.open(QIODevice::WriteOnly));
                ASSERT_EQ(file.write(old), static_cast<qint64>(old.size()));
                file.close();
            }

            const CheckedAnswer answer = answerOf(replyHasTheUpdate ? newer : QByteArray("[]"));
            const bool present = file.exists();
            QByteArray now;
            if (present && file.open(QIODevice::ReadOnly)) now = file.readAll();
            file.close();
            file.remove();

            ASSERT_TRUE(answer.signal.lastSuccess);
            ASSERT_EQ(answer.signal.lastAvailable, replyHasTheUpdate);
            ASSERT_EQ(present, leftOver);
            ASSERT_TRUE(now == (leftOver ? old : QByteArray()));
            ASSERT_TRUE(QDir(dir.path()).isEmpty());
            ASSERT_EQ(QFile::exists(besideTheApp), besideTheAppBefore);
        }
    }
}

// Qt gives no error for a final 300 or 304. Only a 2xx answer says anything about releases.
TEST(UpdaterAsync, OnlyA2xxAnswerIsASuccessfulCheck)
{
    for (int status = 200; status <= 599; ++status) {
        const CheckedAnswer answer = answerOf("[]", status);
        const bool success = status < 300;
        ASSERT_EQ(answer.signal.count, 1);
        ASSERT_EQ(answer.signal.lastSuccess, success);
        ASSERT_FALSE(answer.signal.lastAvailable);
        ASSERT_EQ(answer.succeeded, success);
        ASSERT_EQ(answer.answeredOn.isValid(), success);
    }
}

namespace {

QStringList *s_updaterTrace = nullptr;
QtMessageHandler s_updaterPreviousHandler = nullptr;

// Notes each time the release list is refused by its parser, which says so with qDebug().
class ParserTrace
{
public:
    ParserTrace()
    {
        s_updaterTrace = &events;
        s_updaterPreviousHandler = qInstallMessageHandler([](QtMsgType type, const QMessageLogContext &context, const QString &text) {
            if (text.contains(QStringLiteral("release list"))) s_updaterTrace->append(QStringLiteral("parsed"));
            else if (s_updaterPreviousHandler) s_updaterPreviousHandler(type, context, text);
        });
    }
    ~ParserTrace()
    {
        qInstallMessageHandler(s_updaterPreviousHandler);
        s_updaterTrace = nullptr;
    }
    QStringList events;
};

} // namespace

// The body is a list with blanks after it, or no list at all. It comes in one piece with the end of the answer, in one
// piece before it, or in many.
TEST(UpdaterAsync, AnAnswerOver8MiBIsRefusedBeforeItIsParsedWhetherOrNotItNamesItsLength)
{
    const qint64 limit = 8 * 1024 * 1024;
    for (const qint64 size : {limit - 1, limit, limit + 1}) {
        for (const bool isAList : {true, false}) {
            const QByteArray body = QByteArray(isAList ? "[]" : "xx") + QByteArray(size - 2, ' ');
            for (const bool named : {false, true}) {
                for (const qint64 part : {qint64(0), size, qint64(1024 * 1024)}) {
                    ParserTrace trace;
                    bool stopped = false;
                    const CheckedAnswer answer = answerFrom([&](UpdaterFakeReply &reply) {
                        for (qint64 at = 0; part > 0 && at < size; at += part) reply.receive(body.mid(at, part), named ? size : -1);
                        stopped = reply.isAborted();
                        reply.finishNow(true, part > 0 ? QByteArray() : body);
                    });
                    const bool fits = size <= limit;
                    ASSERT_EQ(answer.signal.count, 1);
                    ASSERT_EQ(answer.signal.lastSuccess, fits && isAList);
                    ASSERT_EQ(answer.answeredOn.isValid(), fits && isAList);
                    ASSERT_EQ(stopped, !fits && part > 0);
                    ASSERT_EQ(trace.events.size(), fits && !isAList ? 1 : 0);
                }
            }
        }
    }
}

namespace {

// A clock that only the test moves, and the timers set on it. Each timer comes this much too early or too late.
struct VirtualTime {
    explicit VirtualTime(int offPercent = 0, int lateMs = 0) : off(offPercent), late(lateMs) {}
    void later(int ms, std::function<void()> wake)
    {
        timers.push_back({now + ms + ms * off / 100 + late, std::move(wake)});
        most = qMax(most, static_cast<int>(timers.size()));
    }
    // Runs the timers that are due up to then, and stands at that time. A timer due just then can be left for later.
    // A result is out before the time moves on.
    void moveTo(qint64 then, bool alsoDueThen = true)
    {
        nextTurn();
        while (!timers.empty()) {
            const auto next = std::min_element(timers.begin(), timers.end(), [](const Timer &a, const Timer &b) { return a.due < b.due; });
            if (next->due > then || (next->due == then && !alsoDueThen)) break;
            const Timer timer = *next;
            timers.erase(next);
            now = timer.due;
            ++fired;
            timer.wake();
            nextTurn();
        }
        now = then;
    }
    struct Timer { qint64 due; std::function<void()> wake; };
    const int off;
    const int late;
    qint64 now = 0;
    std::vector<Timer> timers;
    int most = 0;
    int fired = 0;
};

enum class Sign { Byte, Header, Redirect };
struct Step { int gap; Sign sign; };
struct IdleRun {
    UpdaterSignalResult signal;
    qint64 lastSign = 0;    // the last one that came in time
    qint64 tooLateAt = -1;  // the first sign or end of the answer that came after 30 s of silence
    qint64 endedAt = -1;
    int signs = 0;
    int mostTimers = 0;
    int fired = 0;

    // Worked out from the times alone: one result, a good one exactly when nothing came too late, and otherwise a failed
    // check that comes neither before the 30 s are over nor after the first thing that came too late. Only when nothing
    // comes any more does the end wait for the timer, however late that one is.
    bool isRight(bool answered, int timerLateMs) const
    {
        if (signal.count != 1 || signal.lastAvailable || mostTimers > 1) return false;
        if (signal.lastSuccess != (answered && tooLateAt < 0)) return false;
        return signal.lastSuccess || (endedAt >= lastSign + 30000 && endedAt <= lastSign + 30000 + timerLateMs && (tooLateAt < 0 || endedAt <= tooLateAt));
    }
};

// One check whose answer sends these signs of life, each so long after the one before, and then ends well so long after
// the last of them, or stays silent for good.
constexpr int kSilent = -1;
IdleRun runIdle(const std::vector<Step> &steps, int answerAfter, int offPercent = 0, int lateMs = 0, bool timerFirst = true)
{
    VirtualTime time(offPercent, lateMs);
    UpdaterFakeNetworkManager nam;
    Updater updater(nullptr, QUrl(QStringLiteral("https://example.invalid/releases")), QStringLiteral("QTv1.16"), &nam);
    updater.setIdleClock([&time]() { return time.now; }, [&time](int ms, std::function<void()> wake) { time.later(ms, std::move(wake)); });
    IdleRun run;
    QObject::connect(&updater, &Updater::checkFinished, &updater, [&](bool available, bool success) {
        ++run.signal.count;
        run.signal.lastAvailable = available;
        run.signal.lastSuccess = success;
        run.endedAt = time.now;
    });
    updater.checkForUpdatesAsync();
    UpdaterFakeReply &reply = *nam.replies.last();

    // Qt's own transfer timeout, for a request that asks for it, as Qt 6.10.2 runs it: a followed redirect stops it, and
    // only bytes start it again.
    const int qtLimit = reply.request().transferTimeout();
    qint64 qtDue = qtLimit > 0 ? qtLimit : -1;
    const auto moveTo = [&](qint64 then, bool alsoDueThen = true) {
        if (qtDue >= 0 && qtDue <= then && run.signal.count == 0) {
            time.moveTo(qtDue);
            reply.failWith(QNetworkReply::TimeoutError);
        }
        time.moveTo(then, alsoDueThen);
    };
    // Something comes after this time. Whether that is in time is judged here from the times, whatever the code thinks.
    const auto comesAfter = [&](int gap) {
        moveTo(time.now + gap, timerFirst);
        if (run.tooLateAt >= 0) return;
        if (time.now - run.lastSign >= 30000) run.tooLateAt = time.now;
        else run.lastSign = time.now;
    };

    for (const Step &step : steps) {
        comesAfter(step.gap);
        if (run.signal.count > 0) break;
        ++run.signs;
        if (step.sign == Sign::Byte) {
            reply.receive(" ");
            if (qtLimit > 0) qtDue = time.now + qtLimit;
        } else if (step.sign == Sign::Header) {
            reply.headerArrives();
        } else {
            reply.followRedirect(QUrl(QStringLiteral("https://example.invalid/moved")));
            qtDue = -1;
        }
    }
    if (answerAfter != kSilent) {
        comesAfter(answerAfter);
        reply.finishNow(true, "[]");
    }
    moveTo(time.now + 3600000);
    run.mostTimers = time.most;
    run.fired = time.fired;

    // What comes after the end changes nothing, and starts no timer.
    if (run.signal.count > 0) {
        const UpdaterSignalResult before = run.signal;
        const bool succeeded = updater.checkSucceeded();
        reply.answerLate(releaseList(QStringLiteral("QTv1.17")));
        moveTo(time.now + 3600000);
        if (run.signal.count != before.count || updater.checkSucceeded() != succeeded || updater.getDownloadUrl() != QString()
            || updater.isChecking() || !time.timers.empty()) run.signal.count = -1;
    }
    return run;
}

} // namespace

// The limit runs from the request, and from each byte, header and redirect since. Qt's own limit does not come back after
// a redirect to a server that takes the request and stays silent.
TEST(UpdaterAsync, TheReleaseRequestEndsAsAFailedCheckAfter30SecondsWithoutAByteOrARedirect)
{
    struct Row { std::vector<Step> steps; qint64 end; };
    const std::vector<Row> rows = {
        {{}, 30000},
        {std::vector<Step>(10, {29000, Sign::Byte}), 320000},
        {{{1000, Sign::Redirect}}, 31000},
        {{{29000, Sign::Redirect}, {29000, Sign::Byte}}, 88000},
        {{{1000, Sign::Redirect}, {1000, Sign::Redirect}}, 32000},
        {{{29000, Sign::Redirect}, {29000, Sign::Redirect}}, 88000},
        {{{29000, Sign::Header}, {29000, Sign::Byte}}, 88000}
    };
    int faults = 0;
    for (size_t i = 0; i < rows.size(); ++i) {
        const IdleRun silent = runIdle(rows[i].steps, kSilent);
        const IdleRun answered = runIdle(rows[i].steps, 28000);
        const bool good = silent.signal.count == 1 && !silent.signal.lastSuccess && silent.endedAt == rows[i].end
                       && answered.signal.count == 1 && answered.signal.lastSuccess && !answered.signal.lastAvailable;
        if (good) continue;
        ++faults;
        std::cout << "[idle-limit] row " << i << " silent: count=" << silent.signal.count << " ended=" << silent.endedAt
                  << " expected=" << rows[i].end << " answered: count=" << answered.signal.count << " success=" << answered.signal.lastSuccess << "\n";
    }
    ASSERT_EQ(faults, 0);
}

// The first answer comes after 31 s and the timer only after 31.5 s: at once, or as its header, its bytes and its end.
TEST(UpdaterAsync, AnAnswerAfter31SecondsOfSilenceIsAFailedCheckAlsoWhenTheTimerIsLater)
{
    const std::vector<std::vector<Step>> deliveries = {{}, {{31000, Sign::Header}}, {{31000, Sign::Byte}}, {{31000, Sign::Redirect}},
                                                       {{31000, Sign::Header}, {0, Sign::Byte}}};
    int faults = 0;
    for (const std::vector<Step> &delivery : deliveries) {
        const IdleRun run = runIdle(delivery, delivery.empty() ? 31000 : 0, 0, 1500);
        if (run.signal.count != 1 || run.signal.lastSuccess || run.signal.lastAvailable || run.endedAt != 31000) ++faults;
    }
    std::cout << "[idle-limit] answers after 31 s=" << deliveries.size() << " faults=" << faults << "\n";
    ASSERT_EQ(faults, 0);
}

// Just before, at and just after the limit comes a sign, or the end of the answer. The timer is served before it, at the
// same time on either side of it, or up to 1.5 s after it. Only the time decides.
TEST(UpdaterAsync, TheTimeAndNotTheOrderOfTheCallbacksDecidesAboutTheIdleLimit)
{
    struct Timing { int offPercent; int lateMs; };
    const std::vector<std::vector<Step>> before = {{}, {{1000, Sign::Byte}}, {{29000, Sign::Header}}, {{29000, Sign::Redirect}}};
    int points = 0, faults = 0;
    for (const std::vector<Step> &earlier : before) {
        for (const int gap : {29999, 30000, 30001}) {
            for (const int kind : {0, 1, 2, 3}) {
                std::vector<Step> steps = earlier;
                if (kind < 3) steps.push_back({gap, static_cast<Sign>(kind)});
                for (const Timing &timer : std::vector<Timing>{{-5, 0}, {0, 0}, {0, 1}, {0, 500}, {0, 1000}, {0, 1499}, {0, 1500}}) {
                    for (const bool timerFirst : {true, false}) {
                        const IdleRun run = runIdle(steps, kind < 3 ? 28000 : gap, timer.offPercent, timer.lateMs, timerFirst);
                        ++points;
                        if (!run.isRight(true, timer.lateMs) || run.signal.lastSuccess != (gap < 30000)) ++faults;
                    }
                }
            }
        }
    }
    std::cout << "[idle-limit] order points=" << points << " faults=" << faults << "\n";
    ASSERT_EQ(points, 4 * 3 * 4 * 7 * 2);
    ASSERT_EQ(faults, 0);
}

// Up to two signs of each kind, at every distance around the limit, and then silence or the end of the answer, with timers
// that come on time, 5 % early and 5 % late (Qt's coarse timers may be off by that much).
TEST(UpdaterAsync, TheIdleLimitHoldsOnBothSidesOf30SecondsAndIsNeverEarly)
{
    std::vector<Step> single;
    for (const int gap : {0, 1, 15000, 28500, 29999, 30000, 30001, 31500})
        for (const Sign sign : {Sign::Byte, Sign::Header, Sign::Redirect}) single.push_back({gap, sign});
    std::vector<std::vector<Step>> sequences = {{}};
    for (const Step &first : single) {
        sequences.push_back({first});
        for (const Step &second : single) sequences.push_back({first, second});
    }
    int points = 0, faults = 0;
    for (const int off : {-5, 0, 5}) {
        for (const auto &steps : sequences) {
            for (const int answerAfter : {kSilent, 0, 29999, 30000, 30001, 31500}) {
                const IdleRun run = runIdle(steps, answerAfter, off);
                ++points;
                if (!run.isRight(answerAfter != kSilent, off > 0 ? 1500 : 0)) ++faults;
            }
        }
    }
    std::cout << "[idle-limit] points=" << points << " faults=" << faults << "\n";
    ASSERT_EQ(points, 3 * (1 + 24 + 24 * 24) * 6);
    ASSERT_EQ(faults, 0);
}

// The timer looks once for each 30 s and not once for each piece: n pieces, 2n and 4n, close together and far apart.
TEST(UpdaterAsync, TheIdleLimitKeepsOneTimerHoweverManyPiecesArrive)
{
    for (const Sign sign : {Sign::Byte, Sign::Header, Sign::Redirect}) {
        for (const int pieces : {500, 1000, 2000}) {
            const IdleRun close = runIdle(std::vector<Step>(static_cast<size_t>(pieces), {1, sign}), kSilent);
            ASSERT_EQ(close.signs, pieces);
            ASSERT_EQ(close.endedAt, static_cast<qint64>(pieces + 30000));
            ASSERT_TRUE(close.mostTimers <= 1);
            ASSERT_TRUE(close.fired <= 2);
            const IdleRun apart = runIdle(std::vector<Step>(static_cast<size_t>(pieces), {29000, sign}), kSilent);
            ASSERT_EQ(apart.endedAt, static_cast<qint64>(pieces) * 29000 + 30000);
            ASSERT_TRUE(apart.mostTimers <= 1);
            ASSERT_TRUE(apart.fired <= pieces + 1);
        }
    }
}

// A check that is cancelled or replaced leaves its timer behind. It ends nothing that came after it.
TEST(UpdaterAsync, TheTimerOfAnEndedCheckDoesNotTouchTheNextOne)
{
    for (const int restartAt : {0, 1, 15000, 29999}) {
        VirtualTime time;
        UpdaterFakeNetworkManager nam;
        Updater updater(nullptr, QUrl(QStringLiteral("https://example.invalid/releases")), QStringLiteral("QTv1.16"), &nam);
        updater.setIdleClock([&time]() { return time.now; }, [&time](int ms, std::function<void()> wake) { time.later(ms, std::move(wake)); });
        std::vector<qint64> ended;
        QObject::connect(&updater, &Updater::checkFinished, &updater, [&](bool, bool) { ended.push_back(time.now); });
        updater.checkForUpdatesAsync();
        time.moveTo(restartAt);
        updater.checkForUpdatesAsync();
        time.moveTo(3600000);
        ASSERT_TRUE(ended == std::vector<qint64>({restartAt + 30000}));
        ASSERT_TRUE(time.timers.empty());
    }
}

// The reply is finished before the request is even registered, well or badly. One result, and nothing more from its timer.
TEST(UpdaterAsync, ARequestThatIsFinishedAtOnceHasOneResult)
{
    for (const bool ok : {true, false}) {
        VirtualTime time;
        UpdaterFakeNetworkManager nam;
        nam.beforeItIsReturned = [ok](UpdaterFakeReply &reply) { reply.finishNow(ok, "[]"); };
        Updater updater(nullptr, QUrl(QStringLiteral("https://example.invalid/releases")), QStringLiteral("QTv1.16"), &nam);
        updater.setIdleClock([&time]() { return time.now; }, [&time](int ms, std::function<void()> wake) { time.later(ms, std::move(wake)); });
        std::vector<bool> results;
        QObject::connect(&updater, &Updater::checkFinished, &updater, [&](bool, bool success) { results.push_back(success); });
        updater.checkForUpdatesAsync();
        time.moveTo(3600000);
        nam.replies.last()->answerLate("[]");
        ASSERT_TRUE(results == std::vector<bool>({ok}));
        ASSERT_TRUE(time.timers.empty());
    }
}

// A user cancel before, at and after the limit, while the timer is late. The cancelled check has no result, its request
// ends once, and the next check has its own.
TEST(UpdaterAsync, ACancelAroundTheIdleLimitEndsTheRequestOnceAndTheNextCheckStandsAlone)
{
    for (const int cancelAt : {0, 15000, 29999, 30000, 30001, 31499}) {
        VirtualTime time(0, 1500);
        UpdaterFakeNetworkManager nam;
        const auto now = [&time]() { return time.now; };
        const auto later = [&time](int ms, std::function<void()> wake) { time.later(ms, std::move(wake)); };

        DownloadManager manager(&nam, nullptr, true);
        manager.setIdleClock(now, later);
        std::vector<bool> ends;
        QObject::connect(&manager, &DownloadManager::downloadsFinished, &manager, [&](bool success) { ends.push_back(success); });
        Updater updater(nullptr, QUrl(QStringLiteral("https://example.invalid/releases")), QStringLiteral("QTv1.16"), &nam);
        updater.setIdleClock(now, later);
        std::vector<bool> results;
        QObject::connect(&updater, &Updater::checkFinished, &updater, [&](bool, bool success) { results.push_back(success); });

        manager.doDownload(QUrl(QStringLiteral("https://example.invalid/releases")));
        updater.checkForUpdatesAsync();
        time.moveTo(cancelAt);
        manager.abortDownloads();
        updater.cancel();
        nam.replies[0]->answerLate("[]");
        nam.replies[1]->answerLate("[]");
        ASSERT_TRUE(ends == std::vector<bool>({false}));
        ASSERT_TRUE(results.empty());

        updater.checkForUpdatesAsync();
        time.moveTo(cancelAt + 28000);
        nam.replies.last()->finishNow(true, "[]");
        time.moveTo(3600000);
        ASSERT_TRUE(ends == std::vector<bool>({false}));
        ASSERT_TRUE(results == std::vector<bool>({true}));
    }
}

// A check that failed, in each way, leaves nothing to the next one. What the old reply still says does not keep the next
// request alive.
TEST(UpdaterAsync, ACheckAfterAFailedOneHasItsOwnResultAndItsOwnLimit)
{
    enum class Failure { Network, Timer, LateByte, LateHeader, LateRedirect, LateAnswer };
    for (const Failure failure : {Failure::Network, Failure::Timer, Failure::LateByte, Failure::LateHeader, Failure::LateRedirect, Failure::LateAnswer}) {
        for (const bool answered : {true, false}) {
            VirtualTime time(0, 1500);
            UpdaterFakeNetworkManager nam;
            Updater updater(nullptr, QUrl(QStringLiteral("https://example.invalid/releases")), QStringLiteral("QTv1.16"), &nam);
            updater.setIdleClock([&time]() { return time.now; }, [&time](int ms, std::function<void()> wake) { time.later(ms, std::move(wake)); });
            std::vector<bool> results;
            qint64 endedAt = -1;
            QObject::connect(&updater, &Updater::checkFinished, &updater, [&](bool, bool success) { results.push_back(success); endedAt = time.now; });
            updater.checkForUpdatesAsync();
            UpdaterFakeReply &old = *nam.replies.last();
            time.moveTo(failure == Failure::Timer ? 31500 : 31000);
            if (failure == Failure::Network) old.finishNow(false, QByteArray());
            else if (failure == Failure::LateByte) old.receive("[]");
            else if (failure == Failure::LateHeader) old.headerArrives();
            else if (failure == Failure::LateRedirect) old.followRedirect(QUrl(QStringLiteral("https://example.invalid/moved")));
            else if (failure == Failure::LateAnswer) old.finishNow(true, "[]");
            nextTurn();
            ASSERT_TRUE(results == std::vector<bool>({false}));

            const qint64 again = time.now;
            updater.checkForUpdatesAsync();
            time.moveTo(again + 28000);
            old.answerLate("[]");
            ASSERT_EQ(static_cast<int>(results.size()), 1);
            if (answered) nam.replies.last()->finishNow(true, "[]");
            time.moveTo(again + 3600000);
            ASSERT_TRUE(results == std::vector<bool>({false, answered}));
            ASSERT_EQ(endedAt, again + (answered ? 28000 : 31500));
        }
    }
}

// Without a clock or a timer to replace them, the present ones stay.
TEST(UpdaterAsync, AnEmptyIdleClockOrTimerIsRefused)
{
    VirtualTime time;
    UpdaterFakeNetworkManager nam;
    DownloadManager manager(&nam, nullptr, true);
    const auto now = [&time]() { return time.now; };
    const auto later = [&time](int ms, std::function<void()> wake) { time.later(ms, std::move(wake)); };
    manager.setIdleClock(now, later);
    manager.setIdleClock(std::function<qint64()>(), later);
    manager.setIdleClock(now, DownloadManager::Later());
    manager.doDownload(QUrl(QStringLiteral("https://example.invalid/releases")));
    time.moveTo(30000);
    ASSERT_TRUE(nam.replies.last()->isAborted());
    ASSERT_FALSE(manager.downloadSuccess());
}

// A request that Qt itself ends with one of these errors is a failed check, whatever has arrived.
TEST(UpdaterAsync, ARequestThatQtEndsIsAFailedCheck)
{
    for (const QNetworkReply::NetworkError error : {QNetworkReply::OperationCanceledError, QNetworkReply::TimeoutError, QNetworkReply::TooManyRedirectsError}) {
        const CheckedAnswer answer = answerFrom([&](UpdaterFakeReply &reply) {
            reply.receive("[]");
            reply.failWith(error);
        });
        ASSERT_EQ(answer.signal.count, 1);
        ASSERT_FALSE(answer.signal.lastSuccess);
        ASSERT_FALSE(answer.succeeded);
        ASSERT_FALSE(answer.answeredOn.isValid());
    }
}

// The pixel maps and their list have none of the three limits, as before.
TEST(UpdaterAsync, AFileDownloadHasNoneOfTheLimitsOfTheReleaseRequest)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ScopedUpdaterCurrentDir cwd(dir.path());
    UpdaterFakeNetworkManager nam;
    DownloadManager manager(&nam);
    VirtualTime time;
    manager.setIdleClock([&time]() { return time.now; }, [&time](int ms, std::function<void()> wake) { time.later(ms, std::move(wake)); });
    manager.doDownload(QUrl(QStringLiteral("https://example.invalid/pixel_maps")));
    ASSERT_EQ(nam.replies.last()->request().transferTimeout(), 0);
    ASSERT_TRUE(time.timers.empty());
    const QByteArray big(8 * 1024 * 1024 + 1, 'x');
    nam.replies.last()->receive(big);
    ASSERT_FALSE(nam.replies.last()->isAborted());
    nam.replies.last()->finishNow(true, QByteArray(), 300);
    ASSERT_TRUE(manager.downloadSuccess());
    ASSERT_EQ(QFileInfo(dir.filePath(QStringLiteral("pixel_maps"))).size(), static_cast<qint64>(big.size()));
}

// The day is the one on which the answer came, not the one on which its parsing ended.
TEST(StartupUpdateCheck, TheDayIsReadOnceBeforeTheAnswerIsParsed)
{
    for (const QByteArray &body : {QByteArray("[null]"), QByteArray("{}"), QByteArray("[]"), releaseList(QStringLiteral("QTv1.17"))}) {
        UpdaterFakeNetworkManager nam;
        Updater updater(nullptr, QUrl(QStringLiteral("https://example.invalid/releases")), QStringLiteral("QTv1.16"), &nam);
        const QDate arrival(2026, 12, 26);
        ParserTrace trace;
        // Every further look at the clock is a day later.
        updater.setToday([&]() {
            trace.events.append(QStringLiteral("day read"));
            return arrival.addDays(trace.events.size() - 1);
        });
        updater.checkForUpdatesAsync();
        nam.replies.last()->finishNow(true, body);
        const bool refused = body == "[null]" || body == "{}";
        ASSERT_TRUE(trace.events == (refused ? QStringList({"day read", "parsed"}) : QStringList({"day read"})));
        ASSERT_TRUE(updater.answeredOn() == (refused ? QDate() : arrival));
    }
}

namespace {

struct NoAnalysis {
    bool sessionOpen() const { return false; }
    void hold(std::function<void()>) {}
};

} // namespace

// The request is under way, the user starts an export, and the answer comes in the event pump of its frame loop. The
// window would open there and no further frame would be written until it is closed.
TEST(UpdaterAsync, AnAnswerThatComesInTheFrameLoopOfAnExportIsShownAfterTheExport)
{
    for (const bool aborted : {false, true}) {
        UpdaterFakeNetworkManager nam;
        Updater updater(nullptr, QUrl(QStringLiteral("https://example.invalid/releases")), QStringLiteral("QTv1.16"), &nam);
        bool exporting = false;
        int looksInTheExport = 0;
        int frames = 0;
        QList<int> shownAtFrame;
        ModalPromptHold dialogs;
        NoAnalysis analysis;
        // The real timer, without the wait.
        PromptGates<NoAnalysis> prompts(dialogs, analysis,
                                        [&]() { if (exporting) ++looksInTheExport; return exporting; },
                                        [&](int, std::function<void()> wake) { QTimer::singleShot(0, &updater, std::move(wake)); });
        QObject::connect(&updater, &Updater::checkFinished, &updater, [&](bool available, bool) {
            prompts.run([&, available]() { if (available) shownAtFrame.append(frames); });
        });
        updater.checkForUpdatesAsync();

        exporting = true;
        const int last = aborted ? 12 : 20;
        while (frames < last) {
            if (frames == 5) QTimer::singleShot(0, &updater, [&]() { nam.replies.last()->finishNow(true, releaseList(QStringLiteral("QTv1.17"))); });
            QCoreApplication::processEvents();
            ++frames;
        }
        exporting = false;
        ASSERT_TRUE(looksInTheExport > 1);
        ASSERT_TRUE(shownAtFrame.isEmpty());
        pumpUntil(500, [&]() { return !shownAtFrame.isEmpty(); });
        pumpUntil(20, []() { return false; });
        ASSERT_TRUE(shownAtFrame == QList<int>({last}));
    }
}

namespace {

// STARTUP-UPDATE-CHECK-CRASH-1: a web server on this computer that gives every request the same answer.
void answerEveryRequest(QTcpServer &server, const QByteArray &body)
{
    QObject::connect(&server, &QTcpServer::newConnection, &server, [&server, body]() {
        while (QTcpSocket *socket = server.nextPendingConnection()) {
            QObject::connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
            QObject::connect(socket, &QTcpSocket::readyRead, socket, [socket, body]() {
                if (!socket->peek(65536).endsWith("\r\n\r\n")) return;
                socket->readAll();
                socket->write("HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Length: " + QByteArray::number(body.size()) + "\r\n\r\n" + body);
                socket->disconnectFromHost();
            });
        }
    });
}

// Qt reads the reply once more after the last receiver of QNetworkAccessManager::finished has returned. A deletion that the
// event loop does before that is counted here and not done, so that a fault is a failed row and not a crash.
class DeletionWatch : public QObject
{
public:
    bool qtHasLeftItsSignal = false;
    int tooEarly = 0;
    bool eventFilter(QObject *, QEvent *event) override
    {
        if (event->type() != QEvent::DeferredDelete || qtHasLeftItsSignal) return false;
        ++tooEarly;
        return true;
    }
};

// As FocusPixelMapManager gets the list of the maps: in an event loop of its own.
bool getMapList(const QUrl &url)
{
    DownloadManager maps;
    maps.findChild<QNetworkAccessManager *>()->setProxy(QNetworkProxy::NoProxy);
    SyncDownloadWaiter waiter;
    const SyncDownloadWaiter::Result result = waiter.wait(
        &maps,
        [&maps](std::function<void()> notify) { return QObject::connect(&maps, &DownloadManager::downloadsFinished, [notify](bool) { notify(); }); },
        [&maps, url]() { maps.doDownload(url); },
        [&maps]() { return maps.isDownloadReady(); },
        [&maps]() { maps.abortDownloads(); },
        5000);
    return result.finished && maps.downloadSuccess();
}

} // namespace

// The startup check with Qt's own network code and MainWindow's receiver: it gives the checker away for deletion and then
// opens the update window or asks for the pixel maps, each in an event loop of its own. The answer comes while the app
// still pumps events in its start, before its event loop runs, or in that loop. Before it runs, a loop in the receiver does
// the deletions that were asked for outside of it.
TEST(UpdaterAsync, QtHasLeftItsFinishedSignalBeforeTheResultOfACheckArrives)
{
    int faults = 0;
    for (const bool inTheStart : {true, false}) {
        for (const bool available : {false, true}) {
            QTemporaryDir dir;
            ASSERT_TRUE(dir.isValid());
            ScopedUpdaterCurrentDir cwd(dir.path());
            QTcpServer server;
            ASSERT_TRUE(server.listen(QHostAddress::LocalHost));
            answerEveryRequest(server, available ? releaseList(QStringLiteral("QTv1.17")) : QByteArray("[]"));
            const QString address = QStringLiteral("http://127.0.0.1:%1/").arg(server.serverPort());

            DeletionWatch watch;
            QPointer<Updater> checker = new Updater(nullptr, QUrl(address + QStringLiteral("releases")), QStringLiteral("QTv1.16"));
            checker->findChild<QNetworkAccessManager *>()->setProxy(QNetworkProxy::NoProxy);
            UpdaterSignalResult res;
            bool insideQtsSignal = false, mapList = false, done = false;
            QObject::connect(checker.data(), &Updater::checkFinished, &watch, [&](bool isAvailable, bool success) {
                ++res.count;
                res.lastAvailable = isAvailable;
                res.lastSuccess = success;
                insideQtsSignal = !watch.qtHasLeftItsSignal;
                checker->deleteLater();
                if (isAvailable) {
                    QEventLoop dialog;
                    QTimer::singleShot(20, &dialog, &QEventLoop::quit);
                    dialog.exec();
                } else {
                    mapList = getMapList(QUrl(address + QStringLiteral("pixel_maps")));
                }
                done = true;
            });
            checker->checkForUpdatesAsync();
            const QPointer<QNetworkReply> reply = checker->findChild<QNetworkReply *>();
            ASSERT_FALSE(reply.isNull());
            // Qt's manager listens to the reply since before this, so this comes after everything the manager does.
            QObject::connect(reply.data(), &QNetworkReply::finished, &watch, [&]() { watch.qtHasLeftItsSignal = true; });
            reply->installEventFilter(&watch);
            checker->installEventFilter(&watch);

            const auto over = [&]() { return done && watch.qtHasLeftItsSignal && (watch.tooEarly > 0 || (reply.isNull() && checker.isNull())); };
            QElapsedTimer clock;
            clock.start();
            if (inTheStart) {
                while (!over() && clock.elapsed() < 10000) {
                    QCoreApplication::processEvents();
                    QThread::msleep(1);
                }
            } else {
                pumpUntil(10000, over);
            }
            const bool gone = reply.isNull() && checker.isNull();
            delete checker.data();

            const bool good = res.count == 1 && res.lastSuccess && res.lastAvailable == available && mapList == !available
                           && !insideQtsSignal && watch.tooEarly == 0 && gone;
            std::cout << "[finished-signal] in the start=" << inTheStart << " available=" << available << " results=" << res.count
                      << " inside Qt's signal=" << insideQtsSignal << " deletions inside it=" << watch.tooEarly << " gone after=" << gone << "\n";
            if (!good) ++faults;
        }
    }
    ASSERT_EQ(faults, 0);
}

// The answer has come and its result waits for the next turn. Whoever goes away meanwhile gets nothing, and what is left
// goes on.
TEST(UpdaterAsync, ACheckerOrAReceiverThatGoesAwayBeforeTheResultArrivesGetsNone)
{
    enum class Gone { Nobody, Checker, Receiver, Network };
    for (const Gone gone : {Gone::Nobody, Gone::Checker, Gone::Receiver, Gone::Network}) {
        for (const bool ok : {true, false}) {
            auto *nam = new UpdaterFakeNetworkManager;
            auto *updater = new Updater(nullptr, QUrl(QStringLiteral("https://example.invalid/releases")), QStringLiteral("QTv1.16"), nam);
            auto *receiver = new QObject;
            std::vector<bool> results;
            QObject::connect(updater, &Updater::checkFinished, receiver, [&](bool, bool success) { results.push_back(success); });
            updater->checkForUpdatesAsync();
            nam->replies.last()->end(ok, "[]");
            ASSERT_TRUE(results.empty());
            ASSERT_TRUE(updater->isChecking());

            if (gone == Gone::Checker) { delete updater; updater = nullptr; }
            if (gone == Gone::Receiver) { delete receiver; receiver = nullptr; }
            if (gone == Gone::Network) { delete nam; nam = nullptr; }
            nextTurn();
            pumpUntil(5, []() { return false; });
            const bool heard = gone == Gone::Nobody || gone == Gone::Network;
            ASSERT_TRUE(results == (heard ? std::vector<bool>({ok}) : std::vector<bool>()));
            delete updater;
            delete receiver;
            delete nam;
        }
    }
}

// The user opens the update window, or starts a new check, while the result of an answered check waits. That result is
// dropped, and the next check has its own.
TEST(UpdaterAsync, ACancelDropsAResultThatWaitsForItsTurn)
{
    for (const bool ok : {true, false}) {
        for (const bool byANewCheck : {false, true}) {
            UpdaterFakeNetworkManager nam;
            Updater updater(nullptr, QUrl(QStringLiteral("https://example.invalid/releases")), QStringLiteral("QTv1.16"), &nam);
            std::vector<bool> results;
            QObject::connect(&updater, &Updater::checkFinished, &updater, [&](bool, bool success) { results.push_back(success); });
            updater.checkForUpdatesAsync();
            nam.replies.last()->end(ok, "[]");
            if (!byANewCheck) {
                updater.cancel();
                nextTurn();
                ASSERT_TRUE(results.empty());
            }
            updater.checkForUpdatesAsync();
            nextTurn();
            ASSERT_TRUE(results.empty());
            ASSERT_TRUE(updater.isChecking());
            nam.replies.last()->finishNow(!ok, "[]");
            ASSERT_TRUE(results == std::vector<bool>({!ok}));
        }
    }
}

// The first check is answered and replaced, and the second one is answered, all in one pass of posted events, in which the
// call that the first had asked for comes last. The second check still has its result from its own call, one turn later.
TEST(UpdaterAsync, TheCallOfAReplacedCheckDoesNotSendTheResultOfTheNextOne)
{
    for (const bool ok : {true, false}) {
        UpdaterFakeNetworkManager nam;
        Updater updater(nullptr, QUrl(QStringLiteral("https://example.invalid/releases")), QStringLiteral("QTv1.16"), &nam);
        std::vector<bool> results;
        QObject::connect(&updater, &Updater::checkFinished, &updater, [&](bool, bool success) { results.push_back(success); });
        updater.checkForUpdatesAsync();
        QMetaObject::invokeMethod(&nam, [&]() { nam.replies.last()->end(ok, "[]"); }, Qt::QueuedConnection);
        nam.replies.last()->end(!ok, "[]");
        updater.checkForUpdatesAsync();
        nextTurn();
        std::cout << "[own-result] a replaced check, ok=" << ok << ": results after the pass=" << results.size() << "\n";
        ASSERT_TRUE(results.empty());
        ASSERT_TRUE(updater.isChecking());
        nextTurn();
        ASSERT_TRUE(results == std::vector<bool>({ok}));
    }
}

// Every scheme with and without a host. Anything but a web address of its own leads to the releases page.
TEST(UpdaterAsync, OnlyAWebAddressWithAHostIsUsedAsTheReleaseLink)
{
    struct Link { QString text; bool used; };
    QList<Link> links = {{"", false}, {"no link", false}, {"/r/1.17", false}, {"github.com/r/1.17", false}, {"https:github.com/r/1.17", false}};
    for (const QString &scheme : {QString(), QStringLiteral("http:"), QStringLiteral("https:"), QStringLiteral("HTTPS:"),
                                  QStringLiteral("ftp:"), QStringLiteral("file:"), QStringLiteral("httpsx:"), QStringLiteral("javascript:")}) {
        const bool web = scheme.toLower() == QStringLiteral("http:") || scheme.toLower() == QStringLiteral("https:");
        links.append({scheme + QStringLiteral("//"), false});
        links.append({scheme + QStringLiteral("///r/1.17"), false});
        links.append({scheme + QStringLiteral("//github.com/r/1.17"), web});
        links.append({scheme + QStringLiteral("//localhost:8080/r/1.17"), web});
    }
    for (const Link &link : links) {
        const CheckedAnswer answer = answerOf(releaseList(QStringLiteral("QTv1.17"), link.text));
        ASSERT_TRUE(answer.signal.lastAvailable);
        ASSERT_TRUE(answer.downloadUrl == (link.used ? link.text : QStringLiteral("https://github.com/ilia3101/MLV-App/releases")));
    }
}

// Every host with every port and path. Qt keeps the scheme and the host of an address whose port it refuses, and opens
// nothing for it. The port rule here is worked out from the text, not asked of Qt.
TEST(UpdaterAsync, AnAddressThatQtRefusesLeadsToTheReleasesPage)
{
    struct Host { QString text; bool good; };
    const QList<Host> hosts = {{"github.com", true}, {"127.0.0.1", true}, {"[::1]", true}, {"", false}, {"exa mple.com", false}, {"[::g]", false}};
    int refused = 0;
    for (const QString &scheme : {QStringLiteral("http://"), QStringLiteral("https://")}) {
        for (const Host &host : hosts) {
            for (const QString &port : {"", ":", ":0", ":443", ":8080", ":65535", ":65536", ":65537", ":99999", ":131152", ":-1", ":x", ":80a", ": 80"}) {
                bool number = true;
                int value = 0;
                for (const QChar digit : port.mid(1)) {
                    number = number && digit >= QLatin1Char('0') && digit <= QLatin1Char('9');
                    if (number) value = value * 10 + digit.digitValue();
                }
                const bool used = host.good && number && value <= 65535;
                for (const QString &path : {"", "/", "/r/1.17", "/r/1.17?a=b#c"}) {
                    const QString link = scheme + host.text + port + path;
                    const CheckedAnswer answer = answerOf(releaseList(QStringLiteral("QTv1.17"), link));
                    ASSERT_TRUE(answer.signal.lastAvailable);
                    ASSERT_TRUE(answer.downloadUrl == (used ? link : QStringLiteral("https://github.com/ilia3101/MLV-App/releases")));
                    ASSERT_TRUE(QUrl(answer.downloadUrl).isValid());
                    if (!used) ++refused;
                }
            }
        }
    }
    ASSERT_TRUE(refused > 100);
}

// Two copies of the app share one recorded day, and either can hand its own back late. Whatever the order, the newest day
// that is not in the future stays. The days run over a year's end, so their text does not sort like the days.
TEST(StartupUpdateCheck, ARecordedDayIsNeverReplacedByAnOlderOne)
{
    const QDate today(2027, 1, 2);
    for (int recorded = -4; recorded <= 4; ++recorded) {
        for (int day = -4; day <= 0; ++day) {
            const int kept = StartupUpdateCheck::recordsDay(today.addDays(day), today.addDays(recorded).toString(), today) ? day : recorded;
            ASSERT_EQ(kept, recorded > 0 ? day : qMax(day, recorded));
        }
        ASSERT_FALSE(StartupUpdateCheck::recordsDay(QDate(), today.addDays(recorded).toString(), today));
    }
    for (const QString &unreadable : {QString(), QStringLiteral("yesterday"), QStringLiteral("Fri Feb 31 2026")}) {
        ASSERT_TRUE(StartupUpdateCheck::recordsDay(today.addDays(-4), unreadable, today));
        ASSERT_FALSE(StartupUpdateCheck::recordsDay(QDate(), unreadable, today));
    }
}

// The answer comes just before midnight and waits behind the Transcode dialog, which is closed after midnight. The
// request itself went out the day before the answer.
TEST(StartupUpdateCheck, TheRecordedDayIsTheDayOfTheAnswerHoweverLongItsResultWaits)
{
    const QDate answerDay(2026, 12, 25);
    for (const bool behindADialog : {false, true}) {
        for (const int daysWaited : {0, 1, 2}) {
            UpdaterFakeNetworkManager nam;
            Updater updater(nullptr,
                            QUrl(QStringLiteral("https://example.invalid/releases")),
                            QStringLiteral("QTv1.16"),
                            &nam);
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

// The reply ends and the clock moves to another day before the event loop turns and the result arrives. The answer counts
// for the day on which its reply ended. A failed or an unusable answer has no day. The second check has a day of its own.
TEST(StartupUpdateCheck, TheDayIsTheOneOnWhichTheReplyEndsAlsoWhenItsResultArrivesOnAnother)
{
    struct Answer { bool ok; QByteArray body; bool usable; };
    const std::vector<Answer> answers = {{true, "[]", true}, {true, releaseList(QStringLiteral("QTv1.17")), true}, {true, "{}", false}, {false, QByteArray(), false}};
    const QDate day(2026, 12, 25);
    int faults = 0;
    for (const int daysBetween : {0, 1, 2, -1}) {
        for (size_t first = 0; first < answers.size(); ++first) {
            for (size_t second = 0; second < answers.size(); ++second) {
                UpdaterFakeNetworkManager nam;
                Updater updater(nullptr, QUrl(QStringLiteral("https://example.invalid/releases")), QStringLiteral("QTv1.16"), &nam);
                QDate today;
                updater.setToday([&today]() { return today; });
                QDate heard;
                QObject::connect(&updater, &Updater::checkFinished, &updater, [&](bool, bool) { heard = updater.answeredOn(); });
                for (const auto &[answer, ends] : {std::pair(answers[first], day), std::pair(answers[second], day.addDays(5))}) {
                    today = ends.addDays(-1);
                    updater.checkForUpdatesAsync();
                    today = ends;
                    nam.replies.last()->end(answer.ok, answer.body);
                    today = ends.addDays(daysBetween);
                    nextTurn();
                    const QDate expected = answer.usable ? ends : QDate();
                    if (heard == expected && updater.answeredOn() == expected && updater.checkSucceeded() == answer.usable) continue;
                    ++faults;
                    std::cout << "[answer-day] days between=" << daysBetween << " answers=" << first << "," << second << " ended on " << ends.toString(Qt::ISODate).toStdString()
                              << " counted for " << heard.toString(Qt::ISODate).toStdString() << "\n";
                }
            }
        }
    }
    ASSERT_EQ(faults, 0);
}

// Midnight passes while the body of the ended reply is read, which takes a while for a long one. The reply ended before it.
TEST(StartupUpdateCheck, TheDayIsReadBeforeTheBodyOfTheAnswer)
{
    const QDate day(2026, 12, 29);
    UpdaterFakeNetworkManager nam;
    Updater updater(nullptr, QUrl(QStringLiteral("https://example.invalid/releases")), QStringLiteral("QTv1.16"), &nam);
    QDate today = day;
    updater.setToday([&today]() { return today; });
    updater.checkForUpdatesAsync();
    nam.replies.last()->whenItIsRead = [&today, day]() { today = day.addDays(1); };
    nam.replies.last()->finishNow(true, "[]");
    std::cout << "[answer-day] midnight during the reading: counted for " << updater.answeredOn().toString(Qt::ISODate).toStdString() << "\n";
    ASSERT_TRUE(today == day.addDays(1));
    ASSERT_TRUE(updater.answeredOn() == day);
}

// The user closes the update window when the answer has come and only its result still waits for its turn. The closed
// window reports nothing. Without an update in the answer there was nothing to show: the check has succeeded on the day of
// the answer and stands in for the startup check. An update that was found and never shown does not count, and nothing of
// it is left: the startup check stays owed and finds it again. An answer that is no good, or has not come, leaves the
// startup check owed too. An update that was shown before the window closes counts. The next check starts from nothing.
TEST(StartupUpdateCheck, ACancelAfterTheAnswerCountsOnlyWhenNoFoundUpdateStaysUnseen)
{
    enum class Answer { None, UpToDate, OnlyOlder, Update, Unusable, Failed, ShownUpdate };
    const QDate day(2026, 12, 29);
    int faults = 0;
    for (const Answer answer : {Answer::None, Answer::UpToDate, Answer::OnlyOlder, Answer::Update, Answer::Unusable, Answer::Failed, Answer::ShownUpdate}) {
        for (const int daysBetween : {0, 1}) {
            UpdaterFakeNetworkManager nam;
            Updater updater(nullptr, QUrl(QStringLiteral("https://example.invalid/releases")), QStringLiteral("QTv1.16"), &nam);
            QDate today = day;
            updater.setToday([&today]() { return today; });
            int reports = 0;
            QObject::connect(&updater, &Updater::checkFinished, &updater, [&](bool, bool) { ++reports; });
            StartupUpdateCheck startup;
            startup.schedule();
            startup.dialogOpened();
            updater.checkForUpdatesAsync();
            if (answer == Answer::UpToDate) nam.replies.last()->end(true, "[]");
            if (answer == Answer::OnlyOlder) nam.replies.last()->end(true, releaseList(QStringLiteral("QTv1.15")));
            if (answer == Answer::Update || answer == Answer::ShownUpdate) nam.replies.last()->end(true, releaseList(QStringLiteral("QTv1.17")));
            if (answer == Answer::Unusable) nam.replies.last()->end(true, "{}");
            if (answer == Answer::Failed) nam.replies.last()->end(false, QByteArray());
            today = day.addDays(daysBetween);
            const bool shown = answer == Answer::ShownUpdate;
            if (shown) nextTurn();
            updater.cancel();
            updater.cancel();
            const bool standsIn = startup.dialogClosed(updater.checkSucceeded());
            nextTurn();
            const bool counts = answer == Answer::UpToDate || answer == Answer::OnlyOlder || shown;
            const QDate countedFor = updater.answeredOn();
            const size_t offered = updater.getUpdateChangelog().size();
            const bool address = !updater.getDownloadUrl().isEmpty();
            const bool kept = standsIn == counts && startup.owed() == !counts && updater.checkSucceeded() == counts
                           && countedFor == (counts ? day : QDate()) && offered == (shown ? 1u : 0u) && address == shown
                           && !updater.isChecking() && reports == (shown ? 1 : 0);

            updater.checkForUpdatesAsync();
            const bool fresh = !updater.checkSucceeded() && !updater.answeredOn().isValid() && updater.getUpdateChangelog().empty();
            nam.replies.last()->finishNow(false, QByteArray());
            if (kept && fresh && !updater.checkSucceeded() && reports == (shown ? 2 : 1)) continue;
            ++faults;
            std::cout << "[cancel-after-answer] answer=" << static_cast<int>(answer) << " days between=" << daysBetween << " stands in=" << standsIn
                      << " day=" << countedFor.toString(Qt::ISODate).toStdString() << " updates left=" << offered << " address left=" << address
                      << " reports=" << reports << " next is fresh=" << fresh << "\n";
        }
    }
    ASSERT_EQ(faults, 0);
}

// The time that has passed is taken when the reply ends, before the calendar is asked. An answer 1 ms before the limit
// does not become late because that takes its time, and one at the limit is late however fast it goes.
TEST(UpdaterAsync, AskingForTheDayDoesNotMakeAnAnswerLate)
{
    for (const int answeredAt : {29998, 29999, 30000, 30001}) {
        for (const int calendarTakes : {0, 1, 2, 30000}) {
            UpdaterFakeNetworkManager nam;
            Updater updater(nullptr, QUrl(QStringLiteral("https://example.invalid/releases")), QStringLiteral("QTv1.16"), &nam);
            qint64 now = 0;
            updater.setIdleClock([&now]() { return now; }, [](int, std::function<void()>) {});
            updater.setToday([&now, calendarTakes]() { now += calendarTakes; return QDate(2026, 12, 29); });
            updater.checkForUpdatesAsync();
            now = answeredAt;
            nam.replies.last()->finishNow(true, "[]");
            if (updater.checkSucceeded() != (answeredAt < 30000)) std::cout << "[idle-limit] answered at " << answeredAt << " ms, the calendar takes " << calendarTakes << " ms: success=" << updater.checkSucceeded() << "\n";
            ASSERT_EQ(updater.checkSucceeded(), answeredAt < 30000);
        }
    }
}

// The check that found a handed-over update has recorded its day; the dialog that shows it has no day of its own.
TEST(StartupUpdateCheck, OnlyAnOwnUsableAnswerHasADay)
{
    UpdaterFakeNetworkManager nam;
    Updater updater(nullptr,
                    QUrl(QStringLiteral("https://example.invalid/releases")),
                    QStringLiteral("QTv1.16"),
                    &nam);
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

// Without a clock to replace it, the present one stays.
TEST(StartupUpdateCheck, AnEmptyClockIsRefused)
{
    const QDate day(2026, 12, 25);
    UpdaterFakeNetworkManager nam;
    Updater updater(nullptr, QUrl(QStringLiteral("https://example.invalid/releases")), QStringLiteral("QTv1.16"), &nam);
    updater.setToday([day]() { return day; });
    updater.setToday(std::function<QDate()>());
    updater.checkForUpdatesAsync();
    try { nam.replies.last()->finishNow(true, "[]"); }
    catch (const std::bad_function_call &) {}
    ASSERT_TRUE(updater.answeredOn() == day);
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
// checker it owns; closing the dialog cancels that checker, whatever it has reported. In an automated run the launch
// arms nothing.
ManualOutcome runManualCheck(ManualEnd end, bool automationRun = false)
{
    UpdaterFakeNetworkManager nam;
    Updater dialogUpdater(nullptr,
                          QUrl(QStringLiteral("https://example.invalid/releases")),
                          QStringLiteral("1.0.0"),
                          &nam);
    StartupUpdateCheck startup;
    startup.atLaunch(automationRun, true, QString(), QDate(2026, 12, 29));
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

// GUI-SMOKE-SKIPS-UPDATE-CHECK-1: an automated run has nobody to answer, and a measured leg must not depend on the
// network or on the day.
TEST(StartupUpdateCheck, AnAutomatedRunArmsNoCheckWhateverThePreferenceAndTheStoredDaySay)
{
    const QDate today(2026, 12, 29);
    for (const bool preferenceOn : {true, false}) {
        for (const QString &recorded : {QString(), today.addDays(-1).toString(), today.toString(),
                                        today.addDays(1).toString(), QStringLiteral("not a day")}) {
            StartupUpdateCheck startup;
            ASSERT_TRUE(startup.atLaunch(true, preferenceOn, recorded, today) == StartupUpdateCheck::Launch::AutomatedRun);
            ASSERT_FALSE(startup.owed());
            ASSERT_FALSE(startup.mayRun(startup.ticket()));
        }
    }
}

TEST(StartupUpdateCheck, ANormalStartArmsTheCheckOnce)
{
    const QDate today(2026, 12, 29);
    for (const QString &recorded : {QString(), today.addDays(-1).toString(), today.addDays(1).toString(),
                                    QStringLiteral("not a day")}) {
        StartupUpdateCheck startup;
        ASSERT_TRUE(startup.atLaunch(false, true, recorded, today) == StartupUpdateCheck::Launch::Due);
        ASSERT_TRUE(startup.mayRun(startup.ticket()));
        // Once answered it is not owed again, so nothing arms it a second time.
        startup.answered(true);
        ASSERT_FALSE(startup.owed());
    }
    StartupUpdateCheck checkedToday;
    ASSERT_TRUE(checkedToday.atLaunch(false, true, today.toString(), today) == StartupUpdateCheck::Launch::NotDue);
    ASSERT_FALSE(checkedToday.owed());
}

TEST(StartupUpdateCheck, ThePreferenceSwitchedOffStillWins)
{
    const QDate today(2026, 12, 29);
    StartupUpdateCheck startup;
    ASSERT_TRUE(startup.atLaunch(false, false, QString(), today) == StartupUpdateCheck::Launch::NotDue);
    ASSERT_FALSE(startup.owed());
}

// The menu's check is the user's own: it runs and records its day in every kind of run, and in an automated one it
// leaves no startup check behind it.
TEST(StartupUpdateCheck, AManualCheckInAnAutomatedRunWorksAndStartsNoStartupCheck)
{
    for (const ManualEnd end : {ManualEnd::Failed, ManualEnd::ClosedEarly, ManualEnd::Succeeded, ManualEnd::UpToDate}) {
        const bool succeeded = end == ManualEnd::Succeeded || end == ManualEnd::UpToDate;
        const ManualOutcome outcome = runManualCheck(end, true);
        ASSERT_EQ(outcome.dayRecorded, succeeded);
        ASSERT_FALSE(outcome.startupCanStillRun);
        ASSERT_FALSE(outcome.runsOverTheDialog);
    }
}

// GUI-SMOKE-SKIPS-UPDATE-CHECK-1 r2 (adversary f70e2c4f A1, A2, A3): which words Qt takes as option values is Qt's to say,
// so no list of its options decides. main() reads the parity word before the application is built. Which window the run then
// reaches is Qt's doing, and only a real Qt start shows that. These rows give each command line to that first read.
TEST(StartupUpdateCheck, TheFirstReadSeesTheParityWordWhateverStandsBeforeIt)
{
    const char *clip = "tests/fixtures/clips/tiny_dual_iso.mlv";
    const char *receipt = "tests/fixtures/receipts/tiny_dual_iso_preview.marxml";
    std::vector<std::vector<const char *>> starts = {
        // A1, both directions: Qt takes -reverse out before it reads option values.
        {"MLVApp.exe", "-stylesheet", "-reverse", "--receipt-parity"},
        {"MLVApp.exe", "-stylesheet", "-reverse", "-stylesheet", "--receipt-parity", "--input", clip, "--receipt", receipt,
         "--output", "C:/Temp/parity-r1-new.json"},
        // A2: Qt options outside any list r1 had.
        {"MLVApp.exe", "-qmljsdebugger", "--receipt-parity"},
        {"MLVApp", "-name", "--receipt-parity"},
        {"MLVApp", "-visual", "--receipt-parity"},
    };
    // A3: words that only the XCB plugin takes, on a start that uses another one.
    for (const char *word : {"-title", "-display", "-geometry", "-icon"})
        starts.push_back({"MLVApp", "--output", word, "--receipt-parity", "--input", clip, "--receipt", receipt});

    std::string missed;
    for (const auto &start : starts) {
        if (!hub_host_playback_guard::receiptParityRequested(static_cast<int>(start.size()), start.data()))
            missed += std::string(start[1]) + " " + start[2] + " " + start[3 < start.size() ? 3 : 2] + "; ";
    }
    ASSERT_EQ(std::string(), missed);
}

// The two ends such a start can have. The parity window: main() marked nothing, so the run-scoped store alone says
// automated. The ordinary window: Qt had taken the word, so the check treats it as a user's start, unless a hook
// (MLVAPP_AUTOPLAY_SECONDS, MLVAPP_AUTO_SESSION_SMOKE_DIR) asked for automation.
TEST(StartupUpdateCheck, AParityWordThatQtTookLeavesANormalStart)
{
    const QDate today(2026, 12, 29);
    const struct { bool word; bool hook; bool runScopedStore; bool automated; } rows[] = {
        {true, false, true, false},   // Qt took the word
        {true, true, true, true},     // and a hook asked too
        {false, true, true, true},    // a hook alone
        {false, false, true, true},   // a mode window: main() marked nothing
        {false, false, false, false}, // a user's ordinary start
    };
    ASSERT_TRUE(StartupUpdateCheck::automatedRun(true)); // nothing is marked until main() marks it
    std::string wrong;
    for (const auto &row : rows) {
        StartupUpdateCheck::beforeOrdinaryWindow(row.word, row.hook);
        StartupUpdateCheck startup;
        const StartupUpdateCheck::Launch launch =
            startup.atLaunch(StartupUpdateCheck::automatedRun(row.runScopedStore), true, QString(), today);
        const StartupUpdateCheck::Launch expected =
            row.automated ? StartupUpdateCheck::Launch::AutomatedRun : StartupUpdateCheck::Launch::Due;
        if (launch != expected || startup.owed() == row.automated)
            wrong += std::to_string(row.word) + std::to_string(row.hook) + std::to_string(row.runScopedStore) + "; ";
    }
    StartupUpdateCheck::beforeOrdinaryWindow(false, false);
    ASSERT_EQ(std::string(), wrong);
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
    UpdaterFakeNetworkManager nam;
    Updater updater(nullptr,
                    QUrl(QStringLiteral("https://example.invalid/releases")),
                    QStringLiteral("1.0.0"),
                    &nam);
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
