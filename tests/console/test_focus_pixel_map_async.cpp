#include "../common/minitest.h"
#include "../../platform/qt/FocusPixelMapManager.h"

#include <QByteArray>
#include <QCryptographicHash>
#include <QDir>
#include <QEventLoop>
#include <QFile>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QTemporaryDir>
#include <QTimer>
#include <QUrl>
#include <QVector>
#include <cstring>

namespace {

class ScopedFpmCurrentDir
{
public:
    explicit ScopedFpmCurrentDir(const QString &path) : m_previous(QDir::currentPath())
    {
        QDir::setCurrent(path);
    }
    ~ScopedFpmCurrentDir() { QDir::setCurrent(m_previous); }

private:
    QString m_previous;
};

class FpmFakeReply : public QNetworkReply
{
    Q_OBJECT
public:
    explicit FpmFakeReply(const QNetworkRequest &request, QObject *parent = nullptr)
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

class FpmFakeNetworkManager : public QNetworkAccessManager
{
    Q_OBJECT
public:
    explicit FpmFakeNetworkManager(QObject *parent = nullptr)
        : QNetworkAccessManager(parent)
    {
    }

    QVector<FpmFakeReply *> replies;

protected:
    QNetworkReply *createRequest(Operation op,
                                 const QNetworkRequest &request,
                                 QIODevice *outgoingData = nullptr) override
    {
        Q_UNUSED(op);
        Q_UNUSED(outgoingData);
        auto *reply = new FpmFakeReply(request, this);
        replies.append(reply);
        return reply;
    }
};

static mlvObject_t makeFakeMlv(uint32_t cameraModel, uint16_t width, uint16_t height)
{
    mlvObject_t obj;
    std::memset(&obj, 0, sizeof(obj));
    obj.IDNT.cameraModel = cameraModel;
    obj.RAWI.raw_info.width = width;
    obj.RAWI.raw_info.height = height;
    return obj;
}

static QByteArray gitBlobSha1(const QByteArray &content)
{
    QCryptographicHash hash(QCryptographicHash::Sha1);
    const QByteArray header = QString("blob %1").arg(content.size()).toUtf8();
    hash.addData(header.data(), header.size() + 1);
    hash.addData(content);
    return hash.result().toHex();
}

static bool pumpFpmUntil(int timeoutMs, const std::function<bool()> &pred)
{
    if (pred()) {
        return true;
    }
    QEventLoop loop;
    QTimer timeout;
    timeout.setSingleShot(true);
    QObject::connect(&timeout, &QTimer::timeout, &loop, &QEventLoop::quit);
    timeout.start(timeoutMs);

    QTimer poll;
    QObject::connect(&poll, &QTimer::timeout, &loop, [&]() {
        if (pred()) {
            loop.quit();
        }
    });
    poll.start(2);
    loop.exec();
    return pred();
}

} // namespace

TEST(FpmAsync, AvailabilityAndDownloadWithResponsiveLoop)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ScopedFpmCurrentDir cwd(dir.path());

    mlvObject_t mlv = makeFakeMlv(0x80000331u, 1920, 1080);
    FpmFakeNetworkManager nam;
    FocusPixelMapManager fpm(nullptr, &nam, dir.path(), 5000);

    bool availDone = false;
    bool availOut = false;
    bool okOut = false;
    QObject::connect(&fpm, &FocusPixelMapManager::mapAvailabilityChecked, &fpm, [&](bool available, bool success) {
        availDone = true;
        availOut = available;
        okOut = success;
    });

    ASSERT_FALSE(fpm.isDownloaded(&mlv));
    fpm.checkMapAvailabilityAsync(&mlv);
    ASSERT_TRUE(fpm.isOperationInProgress());
    ASSERT_EQ(nam.replies.size(), 1);

    bool tick = false;
    QTimer::singleShot(5, &fpm, [&]() { tick = true; });
    ASSERT_TRUE(pumpFpmUntil(500, [&]() { return tick; }));
    ASSERT_FALSE(availDone);

    const QByteArray catalog =
        R"([{"name":"80000331_1920x1080.fpm","sha":"0000","download_url":"https://example.invalid/80000331_1920x1080.fpm"}])";
    nam.replies[0]->finishNow(true, catalog);

    ASSERT_TRUE(availDone);
    ASSERT_TRUE(okOut);
    ASSERT_TRUE(availOut);
    ASSERT_FALSE(fpm.isOperationInProgress());

    bool dlDone = false;
    bool dlOk = false;
    QObject::connect(&fpm, &FocusPixelMapManager::downloadFinished, &fpm, [&](bool success) {
        dlDone = true;
        dlOk = success;
    });
    fpm.downloadMapAsync(&mlv);
    ASSERT_EQ(nam.replies.size(), 2);
    nam.replies[1]->finishNow(true, catalog);
    ASSERT_EQ(nam.replies.size(), 3);
    nam.replies[2]->finishNow(true, QByteArray("1 2\n"));

    ASSERT_TRUE(dlDone);
    ASSERT_TRUE(dlOk);
    ASSERT_TRUE(fpm.isDownloaded(&mlv));
}

TEST(FpmAsync, CheckAndInstallUpdates)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ScopedFpmCurrentDir cwd(dir.path());

    const QString fpmPath = dir.filePath(QStringLiteral("80000331_1920x1080.fpm"));
    {
        QFile f(fpmPath);
        ASSERT_TRUE(f.open(QIODevice::WriteOnly));
        f.write("old-map\n");
    }
    const QByteArray newBytes("new-map\n");
    const QByteArray newSha = gitBlobSha1(newBytes);
    const QByteArray catalog = QString(
        R"([{"name":"80000331_1920x1080.fpm","sha":"%1","download_url":"https://example.invalid/80000331_1920x1080.fpm"}])")
        .arg(QString::fromLatin1(newSha)).toUtf8();

    FpmFakeNetworkManager nam;
    FocusPixelMapManager fpm(nullptr, &nam, dir.path(), 5000);

    int updateCount = -1;
    bool checkOk = false;
    QObject::connect(&fpm, &FocusPixelMapManager::updateCheckFinished, &fpm, [&](int count, bool success) {
        updateCount = count;
        checkOk = success;
    });
    fpm.checkUpdatesAsync();
    nam.replies[0]->finishNow(true, catalog);
    ASSERT_TRUE(checkOk);
    ASSERT_EQ(updateCount, 1);

    int installed = -1;
    int expected = -1;
    bool installOk = false;
    QObject::connect(&fpm, &FocusPixelMapManager::updatesInstalled, &fpm, [&](int inst, int exp, bool success) {
        installed = inst;
        expected = exp;
        installOk = success;
    });
    fpm.installUpdatesAsync();
    nam.replies[1]->finishNow(true, catalog);
    nam.replies[2]->finishNow(true, newBytes);
    ASSERT_TRUE(installOk);
    ASSERT_EQ(installed, 1);
    ASSERT_EQ(expected, 1);
}

TEST(FpmAsync, TimeoutAndCancelSuppressLateCallbacks)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ScopedFpmCurrentDir cwd(dir.path());

    mlvObject_t mlv = makeFakeMlv(0x80000331u, 1920, 1080);
    FpmFakeNetworkManager nam;
    FocusPixelMapManager fpm(nullptr, &nam, dir.path(), 25);

    int calls = 0;
    bool okOut = true;
    QObject::connect(&fpm, &FocusPixelMapManager::mapAvailabilityChecked, &fpm, [&](bool, bool success) {
        ++calls;
        okOut = success;
    });

    fpm.checkMapAvailabilityAsync(&mlv);
    ASSERT_TRUE(pumpFpmUntil(500, [&]() { return calls == 1; }));
    ASSERT_FALSE(okOut);
    ASSERT_FALSE(fpm.isOperationInProgress());

    calls = 0;
    fpm.checkMapAvailabilityAsync(&mlv);
    fpm.cancel();
    ASSERT_FALSE(fpm.isOperationInProgress());
    ASSERT_EQ(calls, 0);
}

#include "test_focus_pixel_map_async.moc"
