#include "../common/minitest.h"
#include "../common/repo_paths.h"
#include "../../platform/qt/FocusPixelMapManager.h"
#include "../../platform/qt/ClipOpenAbortPolicy.h"
#include "../../platform/qt/FpmClipKey.h"
#include "../../platform/qt/FpmInstaller.h"   // r11: fpmMapStateGeneration

#include <QByteArray>
#include <QCryptographicHash>
#include <QDir>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QStringList>
#include <QTemporaryDir>
#include <QTextStream>
#include <QTimer>
#include <QUrl>
#include <QVector>
#include <cstdio>      // r7: the narrow opener oracle of R7ClipKeyIsTheFileTheNarrowOpenerOpens
#include <cstring>
#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>   // r5: GetShortPathNameW for ClipKeyResolvesTheFileOnDisk
#include <io.h>        // r7: _get_osfhandle
#else
#include <sys/stat.h>  // r7: fstat
#include <unistd.h>    // r5: link and symlink for ClipKeyIsTheFileIdentity
#endif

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

// PR1140-FPM-DIALOG-CANCEL-CLEANUP-1 r11 (adversary d79713ec A5): an outdated map's download link names the catalog
// endpoint (/pixel_maps), whose reply is saved as a catalog: no map changed, so the map state does not move and nothing
// is counted as installed. Control: a correctly named map reply moves the map state exactly once and is counted once.
TEST(FpmAsync, R11AnUpdateThatSavesNoMapCountsNothing)
{
    for (const bool mapReply : { false, true }) {
        QTemporaryDir dir;
        ASSERT_TRUE(dir.isValid());
        ScopedFpmCurrentDir cwd(dir.path());
        const QString fpmPath = dir.filePath(QStringLiteral("80000301_1808x1007.fpm"));
        {
            QFile f(fpmPath);
            ASSERT_TRUE(f.open(QIODevice::WriteOnly));
            f.write("old-map\n");
        }
        const QByteArray newBytes("104 100\n");
        const QString link = mapReply ? QStringLiteral("https://example.invalid/80000301_1808x1007.fpm")
                                      : QStringLiteral("https://example.invalid/pixel_maps");
        const QByteArray catalog = QString(
            R"([{"name":"80000301_1808x1007.fpm","sha":"%1","download_url":"%2"}])")
            .arg(QString::fromLatin1(gitBlobSha1(newBytes)), link).toUtf8();

        FpmFakeNetworkManager nam;
        FocusPixelMapManager fpm(nullptr, &nam, dir.path(), 5000);
        int installed = -1;
        int expected = -1;
        bool installOk = !mapReply;
        QObject::connect(&fpm, &FocusPixelMapManager::updatesInstalled, &fpm, [&](int inst, int exp, bool success) {
            installed = inst;
            expected = exp;
            installOk = success;
        });
        fpm.installUpdatesAsync();
        ASSERT_EQ(nam.replies.size(), 1);
        const unsigned long long generation = fpmMapStateGeneration();
        nam.replies[0]->finishNow(true, catalog);
        // r13 (adversary 1e3caeb0 A3): a link naming the catalog endpoint is not the entry's map, so it is not requested at
        // all now (it was requested and saved as a catalog before); either way no map moves and nothing is counted
        ASSERT_EQ(nam.replies.size(), mapReply ? 2 : 1);
        if (mapReply) nam.replies[1]->finishNow(true, newBytes);
        const unsigned long long moved = fpmMapStateGeneration() - generation;
        ASSERT_EQ(expected, 1);
        if (mapReply) {
            ASSERT_EQ(1ull, moved);
            ASSERT_EQ(installed, 1);
            ASSERT_TRUE(installOk);
        } else {
            ASSERT_EQ(0ull, moved);
            ASSERT_EQ(installed, 0);
            ASSERT_FALSE(installOk);
        }
    }
}

// PR1140-FPM-DIALOG-CANCEL-CLEANUP-1 r13 (adversary 1e3caeb0 A3): a catalog entry whose download link names another valid
// map (80000301_1920x1080.fpm for the entry 80000301_1808x1007.fpm) is not that entry's map: it is never requested, the
// other map is not written, and an update counts nothing for it (expected 1, installed 0, a failure). The same for a single
// map download (it fails) and a camera's whole set (that entry is skipped). Control: a link that names the entry's own map
// is requested, written and counted.
TEST(FpmAsync, R13ALinkThatNamesAnotherMapIsNotRequested)
{
    for (const bool sameName : { false, true }) {
        QTemporaryDir dir;
        ASSERT_TRUE(dir.isValid());
        ScopedFpmCurrentDir cwd(dir.path());
        const QString fpmPath = dir.filePath(QStringLiteral("80000301_1808x1007.fpm"));
        const QString otherPath = dir.filePath(QStringLiteral("80000301_1920x1080.fpm"));
        {
            QFile f(fpmPath);
            ASSERT_TRUE(f.open(QIODevice::WriteOnly));
            f.write("100 100\n");
        }
        const QByteArray newBytes("104 100\n");
        const QString link = sameName ? QStringLiteral("https://example.invalid/80000301_1808x1007.fpm")
                                      : QStringLiteral("https://example.invalid/80000301_1920x1080.fpm");
        const QByteArray catalog = QString(
            R"([{"name":"80000301_1808x1007.fpm","sha":"%1","download_url":"%2"}])")
            .arg(QString::fromLatin1(gitBlobSha1(newBytes)), link).toUtf8();

        FpmFakeNetworkManager nam;
        FocusPixelMapManager fpm(nullptr, &nam, dir.path(), 5000);
        bool done = false;
        int installed = -1;
        int expected = -1;
        bool installOk = !sameName;
        QObject::connect(&fpm, &FocusPixelMapManager::updatesInstalled, &fpm, [&](int inst, int exp, bool success) {
            done = true;
            installed = inst;
            expected = exp;
            installOk = success;
        });
        fpm.installUpdatesAsync();
        ASSERT_EQ(nam.replies.size(), 1);
        nam.replies[0]->finishNow(true, catalog);
        const int requested = nam.replies.size();
        if (requested == 2) nam.replies[1]->finishNow(true, newBytes);   /* the defect: the other map is requested */
        ASSERT_TRUE(done);
        ASSERT_EQ(expected, 1);
        QFile current(fpmPath);
        ASSERT_TRUE(current.open(QIODevice::ReadOnly));
        const QByteArray now = current.readAll();
        if (sameName) {
            ASSERT_EQ(2, requested);
            ASSERT_EQ(installed, 1);
            ASSERT_TRUE(installOk);
            ASSERT_TRUE(now == newBytes);
        } else {
            ASSERT_EQ(1, requested);
            ASSERT_EQ(installed, 0);
            ASSERT_FALSE(installOk);
            ASSERT_FALSE(QFile::exists(otherPath));
            ASSERT_TRUE(now == QByteArray("100 100\n"));
        }
    }

    /* a single map download and a camera's whole set */
    for (const bool all : { false, true }) {
        QTemporaryDir dir;
        ASSERT_TRUE(dir.isValid());
        ScopedFpmCurrentDir cwd(dir.path());
        mlvObject_t mlv = makeFakeMlv(0x80000331u, 1920, 1080);
        const QByteArray catalog =
            R"([{"name":"80000331_1920x1080.fpm","sha":"0000","download_url":"https://example.invalid/80000331_1808x1007.fpm"}])";
        FpmFakeNetworkManager nam;
        FocusPixelMapManager fpm(nullptr, &nam, dir.path(), 5000);
        bool dlDone = false;
        bool dlOk = true;
        QObject::connect(&fpm, &FocusPixelMapManager::downloadFinished, &fpm, [&](bool success) {
            dlDone = true;
            dlOk = success;
        });
        if (all) fpm.downloadAllMapsAsync(&mlv);
        else fpm.downloadMapAsync(&mlv);
        ASSERT_EQ(nam.replies.size(), 1);
        nam.replies[0]->finishNow(true, catalog);
        const int requested = nam.replies.size();
        if (requested == 2) nam.replies[1]->finishNow(true, QByteArray("1 2\n"));   /* the defect */
        ASSERT_EQ(1, requested);
        ASSERT_TRUE(dlDone);
        ASSERT_FALSE(dlOk);
        ASSERT_FALSE(QFile::exists(dir.filePath(QStringLiteral("80000331_1808x1007.fpm"))));
    }
}

/* PR1140-FPM-DIALOG-CANCEL-CLEANUP-1 r14 (adversary 475c6a5b A1): a camera's whole set whose catalog holds an entry that
 * cannot be installed from its link (80000331_1920x1080.fpm linking to 80000331_1280x720.fpm, the current clip's own map)
 * is not a success, even when another entry of the set (80000331_1808x1007.fpm) is installed: success tells the caller
 * the set is in place, and the skipped entry is not. The installable entry is still installed and the other map is never
 * written. Control: the same set with both links naming their own maps installs both and succeeds. */
TEST(FpmAsync, R14AWholeSetWithAnEntryItCannotInstallIsNotASuccess)
{
    for (const bool skipped : { true, false }) {
        QTemporaryDir dir;
        ASSERT_TRUE(dir.isValid());
        ScopedFpmCurrentDir cwd(dir.path());
        mlvObject_t mlv = makeFakeMlv(0x80000331u, 1920, 1080);
        const QString firstLink = skipped ? QStringLiteral("https://example.invalid/80000331_1280x720.fpm")
                                          : QStringLiteral("https://example.invalid/80000331_1920x1080.fpm");
        const QByteArray catalog = QString(
            R"([{"name":"80000331_1920x1080.fpm","sha":"0000","download_url":"%1"},)"
            R"({"name":"80000331_1808x1007.fpm","sha":"0000","download_url":"https://example.invalid/80000331_1808x1007.fpm"}])")
            .arg(firstLink).toUtf8();
        FpmFakeNetworkManager nam;
        FocusPixelMapManager fpm(nullptr, &nam, dir.path(), 5000);
        bool dlDone = false;
        bool dlOk = !skipped;
        QObject::connect(&fpm, &FocusPixelMapManager::downloadFinished, &fpm, [&](bool success) {
            dlDone = true;
            dlOk = success;
        });
        fpm.downloadAllMapsAsync(&mlv);
        ASSERT_EQ(nam.replies.size(), 1);
        nam.replies[0]->finishNow(true, catalog);
        for (int i = 1; i < nam.replies.size() && i < 8; ++i) nam.replies[i]->finishNow(true, QByteArray("104 100\n"));
        const int requested = nam.replies.size();
        ASSERT_TRUE(dlDone);
        ASSERT_EQ(skipped ? 2 : 3, requested);
        ASSERT_TRUE(QFile::exists(dir.filePath(QStringLiteral("80000331_1808x1007.fpm"))));
        ASSERT_FALSE(QFile::exists(dir.filePath(QStringLiteral("80000331_1280x720.fpm"))));
        if (skipped) {
            ASSERT_FALSE(dlOk);
            ASSERT_FALSE(QFile::exists(dir.filePath(QStringLiteral("80000331_1920x1080.fpm"))));
        } else {
            ASSERT_TRUE(dlOk);
            ASSERT_TRUE(QFile::exists(dir.filePath(QStringLiteral("80000331_1920x1080.fpm"))));
        }
    }
}

/* PR1140-FPM-DIALOG-CANCEL-CLEANUP-1 r14 (adversary 475c6a5b A2, sibling FocusPixelMapManager.cpp installedMapOutdated): an
 * installed map that opens but whose read fails (the seam empties it and marks the read failed) is not compared as an empty
 * map, which would differ from every catalog blob id and count as outdated: it is not outdated, as a map that cannot be
 * opened is not. Control: the same map read normally, with a different catalog blob id, is outdated (count 1). */
static void r14FailMapReads(const QString &path, QByteArray *bytes, bool *ok)
{
    if( QFileInfo(path).fileName() != QStringLiteral("80000331_1920x1080.fpm") ) return;
    bytes->clear();
    *ok = false;
}

TEST(FpmAsync, R14AMapWhoseReadFailsIsNotOutdated)
{
    for (const bool failRead : { true, false }) {
        QTemporaryDir dir;
        ASSERT_TRUE(dir.isValid());
        ScopedFpmCurrentDir cwd(dir.path());
        {
            QFile f(dir.filePath(QStringLiteral("80000331_1920x1080.fpm")));
            ASSERT_TRUE(f.open(QIODevice::WriteOnly));
            f.write("old-map\n");
        }
        const QByteArray catalog = QString(
            R"([{"name":"80000331_1920x1080.fpm","sha":"%1","download_url":"https://example.invalid/80000331_1920x1080.fpm"}])")
            .arg(QString::fromLatin1(gitBlobSha1(QByteArray("new-map\n")))).toUtf8();
        FpmFakeNetworkManager nam;
        FocusPixelMapManager fpm(nullptr, &nam, dir.path(), 5000);
        int updateCount = -1;
        bool checkOk = false;
        QObject::connect(&fpm, &FocusPixelMapManager::updateCheckFinished, &fpm, [&](int count, bool success) {
            updateCount = count;
            checkOk = success;
        });
        fpm.checkUpdatesAsync();
        if (failRead) fpmFileReadForTest() = &r14FailMapReads;
        nam.replies[0]->finishNow(true, catalog);
        fpmFileReadForTest() = nullptr;
        ASSERT_TRUE(checkOk);
        ASSERT_EQ(updateCount, failRead ? 0 : 1);
    }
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

// PR1140-FPM-DIALOG-CANCEL-CLEANUP-1 (Dot H1): the premise of the MainWindow fix. A clip switch cancels the manager
// in the middle of a map download; cancel() must stay silent (no late downloadFinished from the aborted replies or the
// timeout), so the downloadFinished lambda can never be the one that closes the progress dialog after a cancel.
TEST(FpmAsync, CancelMidDownloadEmitsNoDownloadFinished)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ScopedFpmCurrentDir cwd(dir.path());

    mlvObject_t mlv = makeFakeMlv(0x80000331u, 1920, 1080);
    FpmFakeNetworkManager nam;
    FocusPixelMapManager fpm(nullptr, &nam, dir.path(), 25);

    int finished = 0;
    QObject::connect(&fpm, &FocusPixelMapManager::downloadFinished, &fpm, [&](bool) { ++finished; });

    const QByteArray catalog =
        R"([{"name":"80000331_1920x1080.fpm","sha":"0000","download_url":"https://example.invalid/80000331_1920x1080.fpm"}])";
    fpm.downloadMapAsync(&mlv);
    ASSERT_EQ(nam.replies.size(), 1);
    nam.replies[0]->finishNow(true, catalog);
    ASSERT_EQ(nam.replies.size(), 2);   // the map file request is in flight
    ASSERT_TRUE(fpm.isOperationInProgress());

    fpm.cancel();
    ASSERT_FALSE(fpm.isOperationInProgress());
    ASSERT_TRUE(nam.replies[1]->isAborted());
    // Past the 25 ms request timeout: neither the aborted reply nor the timer may report the cancelled download.
    bool tick = false;
    QTimer::singleShot(100, &fpm, [&]() { tick = true; });
    ASSERT_TRUE(pumpFpmUntil(1000, [&]() { return tick; }));
    ASSERT_EQ(finished, 0);
    ASSERT_FALSE(fpm.isDownloaded(&mlv));
}

// PR1140-FPM-DIALOG-CANCEL-CLEANUP-1 (Dot H1): MainWindow needs the full GUI build and no harness constructs it
// headlessly, so its FPM call sites are pinned as source text (the test_fullscreen_control_bar_wiring.cpp pattern).
// This block uses no new header, so it compiles on 475eb830, where every pin on the new call sites fails (RED proof).
namespace {

QString fpmReadRepoFile(const QString &relativePath)
{
    const QString path = repo_file_path(relativePath);
    ASSERT_FALSE(path.isEmpty());
    QFile file(path);
    ASSERT_TRUE(file.open(QIODevice::ReadOnly | QIODevice::Text));
    QTextStream stream(&file);
    const QString text = stream.readAll();
    ASSERT_FALSE(text.isEmpty());
    return text;
}

// One function body, from its signature to the closing brace in column 0 (lambda braces inside are indented).
QString fpmFunctionBody(const QString &source, const QString &signature)
{
    const int start = source.indexOf(signature);
    if (start < 0) return QString();
    const int end = source.indexOf(QStringLiteral("\n}\n"), start);
    if (end <= start) return QString();
    return source.mid(start, end - start);
}

// The trimmed code lines (blank and // comment lines dropped), so "the statement before X" is one index back.
QStringList fpmCodeLines(const QString &text)
{
    QStringList out;
    const QStringList lines = text.split(QLatin1Char('\n'));
    for (const QString &line : lines) {
        const QString t = line.trimmed();
        if (t.isEmpty() || t.startsWith(QStringLiteral("//"))) continue;
        out.append(t);
    }
    return out;
}

} // namespace

TEST(FpmDialogWiring, ClipManagerIsCancelledOnlyByRetireWhichClosesTheDialogFirst)
{
    const QString source = fpmReadRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    // cancel() is silent, so the one place that cancels the clip manager closes the progress dialog first.
    ASSERT_EQ(1, static_cast<int>(source.count(QStringLiteral("m_pFpmManager->cancel()"))));
    const QStringList retire = fpmCodeLines(fpmFunctionBody(source, QStringLiteral("void MainWindow::retireFpmRequest()")));
    const QStringList expected = {
        QStringLiteral("void MainWindow::retireFpmRequest()"), QStringLiteral("{"),
        QStringLiteral("const bool wasPending = fpmRequestPending() && !m_fpmRequestClipPath.isEmpty();"),
        // r5 (adversary 941c03a0 A1): a deferred reopen's hold is released by retirement as well
        QStringLiteral("const bool reopenHeld = m_fpmReopenScheduled && m_fpmReopenSerial == m_fpmRequestSerial;"),
        QStringLiteral("if( wasPending ) m_fpmUndecidedClips.insert( m_fpmRequestClipPath );"),
        QStringLiteral("m_fpmRequestClipPath.clear();"), QStringLiteral("++m_fpmRequestSerial;"),
        QStringLiteral("closeFpmStatusDialog();"), QStringLiteral("if( m_pFpmPrompt ) m_pFpmPrompt->reject();"),
        QStringLiteral("if( !m_pFpmManager ) return;"),
        QStringLiteral("m_pFpmManager->cancel();"), QStringLiteral("m_pFpmManager->disconnect( this );"),
        QStringLiteral("if( wasPending || reopenHeld ) fpmDecisionReleased();") };
    ASSERT_EQ(expected.join(QLatin1Char('\n')).toStdString(), retire.join(QLatin1Char('\n')).toStdString());

    // Adversary 0d187240 A1: every clip free (rename, delete, export reopen, any open) retires the request first.
    const QString freeBody = fpmFunctionBody(source, QStringLiteral("bool MainWindow::freeActiveMlvObjectAfterLifecycleBarrier("));
    const int retireAt = freeBody.indexOf(QStringLiteral("retireFpmRequest();"));
    ASSERT_TRUE(retireAt > 0);
    ASSERT_TRUE(retireAt < freeBody.indexOf(QStringLiteral("freeMlvObject( m_pMlvObject );")));
    ASSERT_TRUE(retireAt > freeBody.indexOf(QStringLiteral("if( !m_pMlvObject )")));

    // Adversary 3d9d3918 A1 / A3: a new clip request (also for a clip that needs no map) and a session clear retire
    // the request before anything else, and so does teardown. r7 (adversary c918ce8b A1): a session clear opens the
    // clip-free gap (R7AClipFreeHoldsDispatchUntilTheNewClipsCheckOrTopLevelIdle) just before it.
    const char *firstStatementSites[] = { "void MainWindow::focusPixelCheckAndInstallation()", "void MainWindow::deleteSession()" };
    for (const char *site : firstStatementSites) {
        const QStringList code = fpmCodeLines(fpmFunctionBody(source, QString::fromLatin1(site)));
        ASSERT_TRUE(code.size() > 3);
        const bool opensGap = QString::fromLatin1(site) == QStringLiteral("void MainWindow::deleteSession()");
        if (opensGap) ASSERT_EQ(std::string("beginFpmClipFreeGap();"), code[2].toStdString());
        ASSERT_EQ(std::string("retireFpmRequest();"), code[opensGap ? 3 : 2].toStdString());
    }
    ASSERT_TRUE(fpmFunctionBody(source, QStringLiteral("MainWindow::~MainWindow()")).contains(QStringLiteral("retireFpmRequest();")));
}

// Adversary 3d9d3918 A2: Escape deletes a WA_DeleteOnClose progress dialog before its operation ends, so no completion
// may hold a raw pointer to one.
TEST(FpmDialogWiring, EveryFpmProgressDialogIsHeldByAGuardedPointer)
{
    const QStringList lines = fpmCodeLines(fpmReadRepoFile(QStringLiteral("platform/qt/MainWindow.cpp")));
    int created = 0;
    for (const QString &line : lines) {
        if (line.contains(QStringLiteral("new StatusFpmDialog"))) {
            ++created;
            ASSERT_EQ(std::string("QPointer<StatusFpmDialog> status = new StatusFpmDialog( this );"), line.toStdString());
        }
        ASSERT_FALSE(line == QStringLiteral("status->close();"));
    }
    ASSERT_EQ(2, created);
    ASSERT_TRUE(lines.contains(QStringLiteral("if( status ) status->close();")));
}

TEST(FpmDialogWiring, EveryClipManagerDisconnectFollowsACloseOrANewTrackedDialog)
{
    const QStringList lines = fpmCodeLines(fpmReadRepoFile(QStringLiteral("platform/qt/MainWindow.cpp")));
    int disconnects = 0;
    for (int i = 0; i < lines.size(); ++i) {
        if (!lines[i].contains(QStringLiteral("m_pFpmManager->disconnect("))) continue;
        ++disconnects;
        ASSERT_TRUE(i > 2);
        const QString prev = lines[i - 1];
        if (prev == QStringLiteral("m_pFpmManager->cancel();")) {
            ASSERT_EQ(std::string("if( !m_pFpmManager ) return;"), lines[i - 2].toStdString());
            ASSERT_EQ(std::string("if( m_pFpmPrompt ) m_pFpmPrompt->reject();"), lines[i - 3].toStdString());
            ASSERT_EQ(std::string("closeFpmStatusDialog();"), lines[i - 4].toStdString());
        } else {
            // The lambda that swaps the availability connection for the download one: the dialog it just opened
            // is the tracked one, and the replaced request's dialog was closed before it was created.
            ASSERT_EQ(std::string("status->open();"), prev.toStdString());
            ASSERT_EQ(std::string("m_pFpmStatusDialog = status.data();"), lines[i - 2].toStdString());
        }
    }
    ASSERT_EQ(2, disconnects);
}

TEST(FpmDialogWiring, ClipFpmDialogIsTrackedAndClosedOnlyThroughTheHelper)
{
    const QString header = fpmReadRepoFile(QStringLiteral("platform/qt/MainWindow.h"));
    ASSERT_TRUE(header.contains(QStringLiteral("QPointer<QDialog> m_pFpmStatusDialog;")));
    ASSERT_TRUE(header.contains(QStringLiteral("void closeFpmStatusDialog( void );")));
    ASSERT_TRUE(header.contains(QStringLiteral("void retireFpmRequest( void );")));
    ASSERT_TRUE(header.contains(QStringLiteral("quint64 m_fpmRequestSerial = 0;")));

    const QString source = fpmReadRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString body = fpmFunctionBody(source, QStringLiteral("void MainWindow::focusPixelCheckAndInstallation()"));
    ASSERT_FALSE(body.isEmpty());
    const QStringList code = fpmCodeLines(body);

    // The request is retired before the "no focus pixels" and "map already downloaded" early returns.
    ASSERT_TRUE(code.size() > 3);
    ASSERT_EQ(std::string("retireFpmRequest();"), code[2].toStdString());
    ASSERT_EQ(std::string("const quint64 requestSerial = m_fpmRequestSerial;"), code[3].toStdString());

    // Adversary 3d9d3918 A3: a continuation is current only for the same request, the same clip open and a loaded
    // session clip (New Session clears m_fileLoaded and retires the request).
    const QString current = fpmFunctionBody(source, QStringLiteral("bool MainWindow::fpmRequestCurrent("));
    ASSERT_TRUE(current.contains(QStringLiteral("requestSerial == m_fpmRequestSerial")));
    ASSERT_TRUE(current.contains(QStringLiteral("clipGeneration == m_clipOpenGeneration")));
    ASSERT_TRUE(current.contains(QStringLiteral("m_fileLoaded")));
    ASSERT_TRUE(current.contains(QStringLiteral("m_pMlvObject == targetMlv")));
    ASSERT_TRUE(body.contains(QStringLiteral("const unsigned long long clipGeneration = m_clipOpenGeneration;")));
    // r6 (adversary ce7a9123 A4): a stale result is checked first and abandons; only a current one settles as decided
    ASSERT_TRUE(body.contains(QStringLiteral("if( !success || !available )")));
    ASSERT_TRUE(body.indexOf(QStringLiteral("if( !fpmRequestCurrent( requestSerial, clipGeneration, targetMlv ) )"))
                < body.indexOf(QStringLiteral("if( !success || !available )")));

    // No raw close of a captured dialog pointer is left: the downloadFinished lambda closes through the helper.
    ASSERT_FALSE(body.contains(QStringLiteral("status->close()")));
    const int finishedAt = body.indexOf(QStringLiteral("&FocusPixelMapManager::downloadFinished"));
    ASSERT_TRUE(finishedAt > 0);
    const int captureEnd = body.indexOf(QStringLiteral("](bool ok)"), finishedAt);
    ASSERT_TRUE(captureEnd > finishedAt);
    const QString capture = body.mid(finishedAt, captureEnd - finishedAt);
    ASSERT_FALSE(capture.contains(QStringLiteral("status")));
    const QStringList lambda = fpmCodeLines(body.mid(captureEnd));
    ASSERT_TRUE(lambda.size() > 1);
    ASSERT_EQ(std::string("closeFpmStatusDialog();"), lambda[1].toStdString());

    // Adversary 3d9d3918 A4: the success reopen frees the clip, so it is deferred while anything holds it.
    const int reopenAt = lambda.indexOf(QStringLiteral("else runFpmReopen( SESSION_ACTIVE_CLIP_ROW, requestSerial );"));
    ASSERT_TRUE(reopenAt > 4);
    ASSERT_EQ(std::string("if( clipHeld ) scheduleFpmReopen( SESSION_ACTIVE_CLIP_ROW, m_clipOpenGeneration, requestSerial );"),
              lambda[reopenAt - 1].toStdString());
    ASSERT_EQ(std::string("const bool clipHeld = fpmClipHeld();"), lambda[reopenAt - 2].toStdString());
    // r6 (adversary c918ce8b A5): an install for a replaced clip is abandoned before the reopen
    ASSERT_EQ(std::string("if( !fpmRequestCurrent( requestSerial, clipGeneration, targetMlv ) )"), lambda[reopenAt - 7].toStdString());
    ASSERT_EQ(std::string("if( requestSerial == m_fpmRequestSerial ) abandonFpmRequest();"), lambda[reopenAt - 5].toStdString());
    ASSERT_EQ(0, static_cast<int>(body.count(QStringLiteral("showFileInEditor("))));
    ASSERT_EQ(1, static_cast<int>(body.count(QStringLiteral("runFpmReopen("))));
    const QString held = fpmFunctionBody(source, QStringLiteral("bool MainWindow::fpmClipHeld("));
    ASSERT_TRUE(held.contains(QStringLiteral(
        "return m_exportInProgress || QApplication::activeModalWidget() != nullptr || m_lookAssistPump.sessionOpen();")));
    // Adversary 0d187240 A3: the FPM reopen is never dropped for holding too long (deferrals stay 0, no cap); only a
    // newer request, clip open or active row drops it.
    const QString reopen = fpmFunctionBody(source, QStringLiteral("void MainWindow::scheduleFpmReopen("));
    ASSERT_TRUE(reopen.contains(QStringLiteral("if( requestSerial != m_fpmRequestSerial ) return;")));
    ASSERT_TRUE(reopen.contains(QStringLiteral(
        "deferredClipReopenDecision( generation, m_clipOpenGeneration, fpmClipHeld(), row, SESSION_ACTIVE_CLIP_ROW, SESSION_CLIP_COUNT, 0 )")));
    ASSERT_TRUE(reopen.contains(QStringLiteral("scheduleFpmReopen( row, generation, requestSerial );")));
    ASSERT_FALSE(body.contains(QStringLiteral("scheduleClipReopenRetry")));

    // Adversary 0d187240 A1/A2: the question and the failure message are tracked so retiring rejects them, and a
    // stale request reports no failure.
    ASSERT_TRUE(body.contains(QStringLiteral("m_pFpmPrompt = &msg;   // adversary 0d187240 A2")));
    ASSERT_TRUE(body.indexOf(QStringLiteral("m_pFpmPrompt = &msg;")) < body.indexOf(QStringLiteral("msg.exec();")));
    // r3 (adversary b376621e A3): the failure branch reports only for the current request and settles after the message
    // r5 (adversary 941c03a0 A1): an install settles after its reopen ran or was recorded as deferred
    const int failedBranch = body.indexOf(QStringLiteral("if( requestSerial == m_fpmRequestSerial ) settleFpmRequest();   // installed"));
    ASSERT_TRUE(failedBranch > 0);
    ASSERT_TRUE(failedBranch > body.indexOf(QStringLiteral("else runFpmReopen( SESSION_ACTIVE_CLIP_ROW, requestSerial );")));
    ASSERT_TRUE(body.contains(QStringLiteral("else fpmDecisionReleased();   // r5: retired by its own reopen's request")));
    ASSERT_FALSE(body.contains(QStringLiteral("if( ok && requestSerial == m_fpmRequestSerial ) settleFpmRequest();")));
    ASSERT_TRUE(body.indexOf(QStringLiteral("if( !fpmRequestCurrent( requestSerial, clipGeneration, targetMlv ) )"), failedBranch) > failedBranch);
    ASSERT_TRUE(body.indexOf(QStringLiteral("m_pFpmPrompt = &failed;")) < body.indexOf(QStringLiteral("failed.exec();")));
    ASSERT_TRUE(body.indexOf(QStringLiteral("if( requestSerial == m_fpmRequestSerial ) settleFpmRequest();   // failed and reported"))
                > body.indexOf(QStringLiteral("failed.exec();")));
    ASSERT_FALSE(body.contains(QStringLiteral("QMessageBox::critical(")));

    // A clip switch inside msg.exec() outdates the prompt: re-checked after exec, before any dialog is created.
    const int execAt = body.indexOf(QStringLiteral("msg.exec();"));
    const int newDialogAt = body.indexOf(QStringLiteral("new StatusFpmDialog"));
    ASSERT_TRUE(execAt > 0);
    ASSERT_TRUE(newDialogAt > execAt);
    const QString afterExec = body.mid(execAt, newDialogAt - execAt);
    ASSERT_TRUE(afterExec.contains(QStringLiteral("if( !fpmRequestCurrent( requestSerial, clipGeneration, targetMlv ) )")));
    ASSERT_TRUE(afterExec.contains(QStringLiteral("closeFpmStatusDialog();")));

    // Adversary 3d9d3918 A11: the helper's whole body, so a disabled close cannot pass on names and order alone.
    const QStringList helper = fpmCodeLines(fpmFunctionBody(source, QStringLiteral("void MainWindow::closeFpmStatusDialog()")));
    const QStringList helperExpected = {
        QStringLiteral("void MainWindow::closeFpmStatusDialog()"), QStringLiteral("{"),
        QStringLiteral("if( !m_pFpmStatusDialog ) return;"), QStringLiteral("QDialog *dialog = m_pFpmStatusDialog;"),
        QStringLiteral("m_pFpmStatusDialog.clear();"), QStringLiteral("dialog->close();") };
    ASSERT_EQ(helperExpected.join(QLatin1Char('\n')).toStdString(), helper.join(QLatin1Char('\n')).toStdString());
}

// Adversary 3d9d3918 A5: Install Updates replaces installed maps; one removed before its turn is skipped (never
// requested, recreated or counted), as the synchronous updateAllMaps did, so the install reports a shortfall.
TEST(FpmAsync, InstallUpdatesSkipsAMapRemovedBeforeItsTurn)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ScopedFpmCurrentDir cwd(dir.path());

    const QString firstPath = dir.filePath(QStringLiteral("80000331_1808x1189.fpm"));
    const QString secondPath = dir.filePath(QStringLiteral("80000331_1808x1190.fpm"));
    for (const QString &path : { firstPath, secondPath }) {
        QFile f(path);
        ASSERT_TRUE(f.open(QIODevice::WriteOnly));
        f.write("old-map\n");
    }
    const QByteArray newBytes("new-map\n");
    const QString newSha = QString::fromLatin1(gitBlobSha1(newBytes));
    const QByteArray catalog = QString(
        R"([{"name":"80000331_1808x1189.fpm","sha":"%1","download_url":"https://example.invalid/80000331_1808x1189.fpm"},)"
        R"({"name":"80000331_1808x1190.fpm","sha":"%1","download_url":"https://example.invalid/80000331_1808x1190.fpm"}])")
        .arg(newSha).toUtf8();

    FpmFakeNetworkManager nam;
    FocusPixelMapManager fpm(nullptr, &nam, dir.path(), 5000);
    int calls = 0;
    int installed = -1;
    int expected = -1;
    bool ok = true;
    QObject::connect(&fpm, &FocusPixelMapManager::updatesInstalled, &fpm, [&](int inst, int exp, bool success) {
        ++calls;
        installed = inst;
        expected = exp;
        ok = success;
    });

    fpm.installUpdatesAsync();
    ASSERT_EQ(nam.replies.size(), 1);
    nam.replies[0]->finishNow(true, catalog);
    ASSERT_EQ(nam.replies.size(), 2);   // the first map is in flight
    ASSERT_TRUE(QFile::remove(secondPath));
    nam.replies[1]->finishNow(true, newBytes);

    ASSERT_EQ(nam.replies.size(), 2);   // the removed map was never requested
    ASSERT_EQ(calls, 1);
    ASSERT_EQ(installed, 1);
    ASSERT_EQ(expected, 2);
    ASSERT_FALSE(ok);
    ASSERT_FALSE(QFileInfo::exists(secondPath));
    ASSERT_FALSE(fpm.isOperationInProgress());
}

// Adversary 0d187240 A4: an update still outdated when it was listed but already current (or gone) at its turn is
// skipped, so a later outdated map is still installed, as updateAllMaps's per-file check at each turn did.
TEST(FpmAsync, InstallUpdatesRechecksEachMapAtItsTurn)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ScopedFpmCurrentDir cwd(dir.path());

    const QStringList names = { QStringLiteral("80000331_1808x1189.fpm"), QStringLiteral("80000331_1808x1190.fpm"),
                                QStringLiteral("80000331_1808x2241.fpm") };
    for (const QString &name : names) {
        QFile f(dir.filePath(name));
        ASSERT_TRUE(f.open(QIODevice::WriteOnly));
        f.write("old-map\n");
    }
    const QByteArray newBytes("new-map\n");
    const QString newSha = QString::fromLatin1(gitBlobSha1(newBytes));
    QStringList entries;
    for (const QString &name : names) {
        entries << QString(R"({"name":"%1","sha":"%2","download_url":"https://example.invalid/%1"})").arg(name, newSha);
    }
    const QByteArray catalog = (QStringLiteral("[") + entries.join(QLatin1Char(',')) + QStringLiteral("]")).toUtf8();

    FpmFakeNetworkManager nam;
    FocusPixelMapManager fpm(nullptr, &nam, dir.path(), 5000);
    int calls = 0;
    int installed = -1;
    int expected = -1;
    QObject::connect(&fpm, &FocusPixelMapManager::updatesInstalled, &fpm, [&](int inst, int exp, bool) {
        ++calls;
        installed = inst;
        expected = exp;
    });

    fpm.installUpdatesAsync();
    nam.replies[0]->finishNow(true, catalog);
    ASSERT_EQ(nam.replies.size(), 2);
    ASSERT_TRUE(nam.replies[1]->url().toString().endsWith(names[0]));
    {
        // Another writer makes the second map current while the first download is in flight.
        QFile f(dir.filePath(names[1]));
        ASSERT_TRUE(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        f.write(newBytes);
    }
    nam.replies[1]->finishNow(true, newBytes);
    ASSERT_EQ(nam.replies.size(), 3);   // the second map is skipped, the third is requested
    ASSERT_TRUE(nam.replies[2]->url().toString().endsWith(names[2]));
    nam.replies[2]->finishNow(true, newBytes);
    ASSERT_EQ(calls, 1);
    ASSERT_EQ(installed, 2);
    ASSERT_EQ(expected, 3);
}

// Adversary 0d187240 A5: the update flow (check, confirmation, install) is guarded as a whole, so a second check
// (startup timer, menu) cannot cancel a confirmed install through the shared manager.
TEST(FpmDialogWiring, UpdateFlowIsGuardedFromCheckToInstallEnd)
{
    const QString source = fpmReadRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString body = fpmFunctionBody(source, QStringLiteral("void MainWindow::checkFocusPixelUpdate()"));
    ASSERT_FALSE(body.isEmpty());
    const int guardAt = body.indexOf(QStringLiteral("if( m_fpmUpdateFlowActive || m_pFpmUpdateManager->isOperationInProgress() )"));
    const int setAt = body.indexOf(QStringLiteral("m_fpmUpdateFlowActive = true;"));
    ASSERT_TRUE(guardAt > 0);
    ASSERT_TRUE(setAt > guardAt);
    ASSERT_TRUE(setAt < body.indexOf(QStringLiteral("m_pFpmUpdateManager->checkUpdatesAsync();")));
    // Cleared on every end of the flow: no update, declined, and the install's completion.
    ASSERT_EQ(3, static_cast<int>(body.count(QStringLiteral("m_fpmUpdateFlowActive = false;"))));
    const int installedAt = body.indexOf(QStringLiteral("&FocusPixelMapManager::updatesInstalled"));
    ASSERT_TRUE(body.indexOf(QStringLiteral("m_fpmUpdateFlowActive = false;"), installedAt) > installedAt);
}

// TIMING-BOUND SWEEP (adversary 0d187240 A3): scheduleFpmReopen polls every kClipReopenAbortRetryDelayMs with
// deferrals pinned to 0. Swept over how many polls a holder keeps the clip (0..400 one by one, then 1000 and 10000,
// i.e. 0 s to 5000 s): the reopen runs exactly at the first poll after the hold ends, never earlier and never dropped.
// The capped schedule (deferrals counted, the iteration-1 route) drops every hold past kClipReopenAbortMaxDeferrals.
// A newer clip open during the hold drops it at that poll. Fake clock: the poll index; no real sleep.
TEST(FpmAsync, FpmReopenWaitsOutAnyHoldAndDropsOnlyWhenStale)
{
    QVector<int> holds;
    for (int h = 0; h <= 400; ++h) holds.append(h);
    holds << 1000 << 10000;
    const int row = 2;
    const int clipCount = 5;
    for (int hold : holds) {
        int ranAt = -1;
        for (int poll = 0; poll <= hold + 1; ++poll) {
            const DeferredClipReopen d = deferredClipReopenDecision(7, 7, poll < hold, row, row, clipCount, 0);
            ASSERT_TRUE(d != DeferredClipReopen::Drop);
            if (d == DeferredClipReopen::Run) { ranAt = poll; break; }
        }
        ASSERT_EQ(hold, ranAt);

        // The capped route this replaces: deferrals grow with each poll and a long hold is dropped.
        bool cappedDropped = false;
        for (int poll = 0; poll <= hold; ++poll) {
            const DeferredClipReopen d = deferredClipReopenDecision(7, 7, poll < hold, row, row, clipCount, poll);
            if (d == DeferredClipReopen::Drop) { cappedDropped = true; break; }
            if (d == DeferredClipReopen::Run) break;
        }
        ASSERT_EQ(hold > kClipReopenAbortMaxDeferrals, cappedDropped);
    }
    // Stale while held, or the active row moved: dropped at once.
    ASSERT_TRUE(deferredClipReopenDecision(7, 8, true, row, row, clipCount, 0) == DeferredClipReopen::Drop);
    ASSERT_TRUE(deferredClipReopenDecision(7, 7, true, row, row + 1, clipCount, 0) == DeferredClipReopen::Drop);
}

// PR1140-FPM-DIALOG-CANCEL-CLEANUP-1 r2 (adversary d081645f A3): Install Updates walks the whole catalog and checks each
// installed map at its turn, as updateAllMaps did: a map current at listing but outdated by its turn is still replaced
// and counted, so the install neither stops early nor reports success with an outdated map left.
TEST(FpmAsync, InstallUpdatesChecksAMapCurrentAtListingAtItsTurn)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ScopedFpmCurrentDir cwd(dir.path());

    const QByteArray oldBytes("1 2\n");
    const QByteArray newBytes("2 3\n");
    const QString firstPath = dir.filePath(QStringLiteral("80000331_1808x1189.fpm"));
    const QString secondPath = dir.filePath(QStringLiteral("80000331_1808x1190.fpm"));
    {
        QFile f(firstPath);
        ASSERT_TRUE(f.open(QIODevice::WriteOnly));
        f.write(oldBytes);
    }
    {
        QFile f(secondPath);
        ASSERT_TRUE(f.open(QIODevice::WriteOnly));
        f.write(newBytes);
    }
    const QString newSha = QString::fromLatin1(gitBlobSha1(newBytes));
    const QByteArray catalog = QString(
        R"([{"name":"80000331_1808x1189.fpm","sha":"%1","download_url":"https://example.invalid/80000331_1808x1189.fpm"},)"
        R"({"name":"80000331_1808x1190.fpm","sha":"%1","download_url":"https://example.invalid/80000331_1808x1190.fpm"}])")
        .arg(newSha).toUtf8();

    FpmFakeNetworkManager nam;
    FocusPixelMapManager fpm(nullptr, &nam, dir.path(), 5000);
    int calls = 0;
    int installed = -1;
    int expected = -1;
    bool ok = false;
    QObject::connect(&fpm, &FocusPixelMapManager::updatesInstalled, &fpm, [&](int inst, int exp, bool success) {
        ++calls;
        installed = inst;
        expected = exp;
        ok = success;
    });

    fpm.installUpdatesAsync();
    ASSERT_EQ(nam.replies.size(), 1);
    nam.replies[0]->finishNow(true, catalog);
    ASSERT_EQ(nam.replies.size(), 2);   // only the first map is outdated at listing
    ASSERT_TRUE(nam.replies[1]->url().toString().endsWith(QStringLiteral("80000331_1808x1189.fpm")));
    {
        // Another process restores the second map's old bytes while the first download is in flight.
        QFile f(secondPath);
        ASSERT_TRUE(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        f.write(oldBytes);
    }
    nam.replies[1]->finishNow(true, newBytes);
    ASSERT_EQ(calls, 0);
    ASSERT_EQ(nam.replies.size(), 3);   // the second map is outdated at its turn, so it is requested
    ASSERT_TRUE(nam.replies[2]->url().toString().endsWith(QStringLiteral("80000331_1808x1190.fpm")));
    nam.replies[2]->finishNow(true, newBytes);
    ASSERT_EQ(calls, 1);
    ASSERT_EQ(installed, 2);
    ASSERT_EQ(expected, 2);
    ASSERT_TRUE(ok);
    ASSERT_FALSE(fpm.isOperationInProgress());
}

// PR1140-FPM-DIALOG-CANCEL-CLEANUP-1 r2 (adversary d081645f A2): a busy prep task can refuse the reopen that applies
// the installed map before any side effect (kClipOpenAbortedPrepBusy: the clip with the old map stays loaded), and the
// generic retry does not run for a retained same-row clip. Both FPM reopen sites go through runFpmReopen, which
// schedules the request-bound reopen again on exactly that refusal.
TEST(FpmDialogWiring, FpmReopenRetriesAnOpenABusyPrepTaskRefused)
{
    const QString source = fpmReadRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QStringList run = fpmCodeLines(fpmFunctionBody(source, QStringLiteral("void MainWindow::runFpmReopen(")));
    const QStringList expected = {
        QStringLiteral("void MainWindow::runFpmReopen( int row, quint64 requestSerial )"), QStringLiteral("{"),
        QStringLiteral("const FpmClipOpenHold fpmOpenHold( this );"),   // r6 (adversary c918ce8b A2)
        QStringLiteral("const QItemSelection selectionBeforeReopen = m_pSelectionModel->selection();"),
        QStringLiteral("const int openResult = showFileInEditor( row );"),
        QStringLiteral("if( clipOpenAbortKeptRetainedClip( openResult ) ) scheduleFpmReopen( row, m_clipOpenGeneration, requestSerial );"),
        QStringLiteral("else if( openResult == 0 ) m_pSelectionModel->select( selectionBeforeReopen, QItemSelectionModel::ClearAndSelect );   // r5 (adversary 941c03a0 A4): an empty one too") };
    ASSERT_EQ(expected.join(QLatin1Char('\n')).toStdString(), run.join(QLatin1Char('\n')).toStdString());

    const QString reopen = fpmFunctionBody(source, QStringLiteral("void MainWindow::scheduleFpmReopen("));
    ASSERT_TRUE(reopen.contains(QStringLiteral("runFpmReopen( row, requestSerial );")));
    ASSERT_FALSE(reopen.contains(QStringLiteral("showFileInEditor(")));
    const QString header = fpmReadRepoFile(QStringLiteral("platform/qt/MainWindow.h"));
    ASSERT_TRUE(header.contains(QStringLiteral("void runFpmReopen( int row, quint64 requestSerial );")));
}

// TIMING-BOUND SWEEP (adversary d081645f A2): runFpmReopen retries the reopen every kClipReopenAbortRetryDelayMs, bound to
// its request and clip open, while a busy prep task refuses it before any side effect. Swept over how many attempts the
// task stays in flight (0..400 one by one, then 1000 and 10000, i.e. 0 s to 5000 s): the clip opens at the first attempt
// after the task releases, never earlier and never given up. A refusal after the clip was freed (the generic retry owns
// it) or a failed open (an MLV error) ends the FPM retry. Fake clock: the attempt index; no real sleep.
TEST(FpmAsync, FpmReopenRetriesARefusedOpenUntilThePrepTaskReleases)
{
    QVector<int> busy;
    for (int b = 0; b <= 400; ++b) busy.append(b);
    busy << 1000 << 10000;
    const int row = 2;
    const int clipCount = 5;
    for (int attemptsBusy : busy) {
        int openedAt = -1;
        for (int attempt = 0; attempt <= attemptsBusy + 1; ++attempt) {
            const int openResult = attempt < attemptsBusy ? kClipOpenAbortedPrepBusy : 0;
            if (!clipOpenAbortKeptRetainedClip(openResult)) {
                if (openResult == 0) openedAt = attempt;
                break;
            }
            // The refusal changed nothing (same request, clip open and row), so the rescheduled reopen runs next poll.
            ASSERT_TRUE(deferredClipReopenDecision(7, 7, false, row, row, clipCount, 0) == DeferredClipReopen::Run);
        }
        ASSERT_EQ(attemptsBusy, openedAt);
    }
    ASSERT_FALSE(clipOpenAbortKeptRetainedClip(kClipOpenAbortedPrepBusyAfterFree));
    ASSERT_FALSE(clipOpenAbortKeptRetainedClip(0));
    ASSERT_FALSE(clipOpenAbortKeptRetainedClip(1));
}

// PR1140-FPM-DIALOG-CANCEL-CLEANUP-1 r2 (adversary d081645f A1): an export opens (and so retires) clips, so a clip whose
// focus pixel map decision is still open (availability or download in flight, its question, failure message or
// progress dialog shown) would be rendered without the map the user is about to install. Export and Export Current
// Frame refuse while a decision is open; the queue preparation opens no further clip once one it opened has an open
// decision, and then queues and starts nothing.
TEST(FpmDialogWiring, ExportWaitsForAnOpenFpmDecision)
{
    const QString source = fpmReadRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QStringList pending = fpmCodeLines(fpmFunctionBody(source, QStringLiteral("bool MainWindow::fpmRequestPending(")));
    ASSERT_EQ(4, static_cast<int>(pending.size()));
    ASSERT_EQ(std::string("return ( m_pFpmManager && m_pFpmManager->isOperationInProgress() ) || m_pFpmPrompt || m_pFpmStatusDialog"),
              pending[2].toStdString());
    // adversary cfa1c673 A3: the request's deferred reopen (the installed map not applied yet) is still pending
    ASSERT_EQ(std::string("|| ( m_fpmReopenScheduled && m_fpmReopenSerial == m_fpmRequestSerial );"), pending[3].toStdString());
    const QStringList blocks = fpmCodeLines(fpmFunctionBody(source, QStringLiteral("bool MainWindow::fpmRequestBlocksExport(")));
    ASSERT_TRUE(blocks.size() > 4);
    // r3 (adversary b376621e A4): a queued clip whose decision was retired during the preparation blocks too
    ASSERT_EQ(std::string("if( !fpmRequestPending() && !fpmExportQueueUndecided() ) return false;"), blocks[2].toStdString());
    ASSERT_EQ(std::string("return true;"), blocks.last().toStdString());

    const QString exportBody = fpmFunctionBody(source, QStringLiteral("void MainWindow::on_actionExport_triggered()"));
    ASSERT_FALSE(exportBody.isEmpty());
    const int startGate = exportBody.indexOf(QStringLiteral("if( fpmRequestBlocksExport() ) return;"));
    ASSERT_TRUE(startGate > 0);
    ASSERT_TRUE(startGate < exportBody.indexOf(QStringLiteral("addClipToExportQueue(")));
    ASSERT_TRUE(startGate < exportBody.indexOf(QStringLiteral("setReceipt( ACTIVE_RECEIPT );")));
    const int selectedLoop = exportBody.indexOf(QStringLiteral("//for all selected"));
    const int loopGate = exportBody.indexOf(QStringLiteral("if( fpmRequestPending() || fpmExportQueueUndecided() ) break;"));
    const int selectedAdd = exportBody.indexOf(QStringLiteral("!addClipToExportQueue( row, fileName )"));
    ASSERT_TRUE(selectedLoop > 0);
    ASSERT_TRUE(loopGate > selectedLoop);
    ASSERT_TRUE(loopGate < selectedAdd);
    const int endGate = exportBody.indexOf(QStringLiteral("if( fpmRequestBlocksExport() )"), selectedAdd);
    const int blockGui = exportBody.indexOf(QStringLiteral("m_exportInProgress = true;"));
    ASSERT_TRUE(endGate > selectedAdd);
    // r6 (adversary c918ce8b A6): after the refused-clips warning, the last event loop before the export starts
    ASSERT_TRUE(endGate > exportBody.indexOf(QStringLiteral("if( !refusedClips.isEmpty() )")));
    ASSERT_TRUE(endGate < blockGui);
    const QStringList endBlock = fpmCodeLines(exportBody.mid(endGate, blockGui - endGate));
    const QStringList endExpected = {
        QStringLiteral("if( fpmRequestBlocksExport() )"), QStringLiteral("{"),
        QStringLiteral("qDeleteAll( m_exportQueue );"), QStringLiteral("m_exportQueue.clear();"),
        QStringLiteral("m_exportPendingDynamicTrims.clear();"), QStringLiteral("m_pStatusDialog->close();"),
        QStringLiteral("m_pSelectionModel->select( selectionBeforeExport, QItemSelectionModel::ClearAndSelect );"),
        QStringLiteral("return;"), QStringLiteral("}") };
    ASSERT_TRUE(endBlock.size() > endExpected.size());
    ASSERT_EQ(endExpected.join(QLatin1Char('\n')).toStdString(), endBlock.mid(0, endExpected.size()).join(QLatin1Char('\n')).toStdString());

    const QString frameBody = fpmFunctionBody(source, QStringLiteral("void MainWindow::on_actionExportCurrentFrame_triggered()"));
    const int frameGate = frameBody.indexOf(QStringLiteral("if( fpmRequestBlocksExport() ) return;"));
    ASSERT_TRUE(frameGate > 0);
    ASSERT_TRUE(frameGate < frameBody.indexOf(QStringLiteral("new SingleFrameExportDialog")));
    const QString header = fpmReadRepoFile(QStringLiteral("platform/qt/MainWindow.h"));
    ASSERT_TRUE(header.contains(QStringLiteral("bool fpmRequestPending( void ) const;")));
    ASSERT_TRUE(header.contains(QStringLiteral("bool fpmRequestBlocksExport( void );")));
}

// PR1140-FPM-DIALOG-CANCEL-CLEANUP-1 r2 (adversary cfa1c673 A1, A3, A5): showFileInEditor reports the open's own code, so
// runFpmReopen sees a busy prep task's refusal; a scheduled reopen is pending for its request until its callback runs;
// the update flow fails exactly when the manager says so (installed != expected, expected grown at a turn, or an error).
TEST(FpmDialogWiring, ReopenSeesTheOpenCodeAndUpdateSuccessIsTheManagersVerdict)
{
    const QString source = fpmReadRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString show = fpmFunctionBody(source, QStringLiteral("int MainWindow::showFileInEditor(int row)"));
    const int reopenOld = show.indexOf(QStringLiteral("if( plan.reopenOld ) showFileInEditor( oldActive );"));
    ASSERT_TRUE(reopenOld > 0);
    const QStringList afterFailure = fpmCodeLines(show.mid(reopenOld));
    ASSERT_TRUE(afterFailure.size() > 2);
    ASSERT_EQ(std::string("return openResult;"), afterFailure[1].toStdString());
    ASSERT_FALSE(show.mid(reopenOld).contains(QStringLiteral("return 1;")));

    const QStringList reopen = fpmCodeLines(fpmFunctionBody(source, QStringLiteral("void MainWindow::scheduleFpmReopen(")));
    ASSERT_TRUE(reopen.size() > 6);
    // r6 (adversary ce7a9123 A1): the deferred reopen records no clip key (the hold covers every job), so no later
    // deferral can resolve the row's live spelling to another file
    ASSERT_EQ(std::string("m_fpmReopenScheduled = true;"), reopen[2].toStdString());
    ASSERT_EQ(std::string("m_fpmReopenSerial = requestSerial;"), reopen[3].toStdString());
    ASSERT_EQ(std::string("if( m_fpmReopenSerial == requestSerial ) m_fpmReopenScheduled = false;"), reopen[6].toStdString());
    ASSERT_EQ(0, static_cast<int>(source.count(QStringLiteral("m_fpmReopenClipKey"))));

    const QString update = fpmFunctionBody(source, QStringLiteral("void MainWindow::checkFocusPixelUpdate()"));
    // r3 (adversary d0f0204d A4): the manager's verdict, and a shortfall against the confirmed offer (growth passes)
    ASSERT_TRUE(update.contains(QStringLiteral("[this, status, updateFpm](int installed, int, bool ok) {")));
    ASSERT_FALSE(update.contains(QStringLiteral("installed != updateFpm")));
    const int installedAt = update.indexOf(QStringLiteral("&FocusPixelMapManager::updatesInstalled"));
    ASSERT_TRUE(installedAt > 0);
    ASSERT_TRUE(update.indexOf(QStringLiteral("if( !ok || installed < updateFpm )"), installedAt) > installedAt);
}

// PR1140-FPM-DIALOG-CANCEL-CLEANUP-1 r2 (adversary cfa1c673 A2, A4, A6): a request decides for the loaded clip; retired
// while pending it leaves the clip undecided, and an export opens that clip again (so its check holds the export) until
// a decision or a present map settles it. A refused export restores the user's selection, and the batch dock's Start
// queue goes through the same gate.
TEST(FpmDialogWiring, UndecidedClipsAreReopenedBeforeTheyAreExported)
{
    const QString source = fpmReadRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString body = fpmFunctionBody(source, QStringLiteral("void MainWindow::focusPixelCheckAndInstallation()"));
    // r3 (adversary b376621e A1): the bookkeeping holds fpmClipKey keys, so every spelling of a path finds its clip
    // (r8, adversary a4af68d1 A5: the loaded clip's key taken at its open, R8TheLoadedClipKeyIsTakenAtOpenFromTheOpenFile)
    const int startAt = body.indexOf(QStringLiteral("m_fpmRequestClipPath = m_loadedClipKey;"));
    ASSERT_TRUE(startAt > body.indexOf(QStringLiteral("m_pFpmManager->isDownloaded( targetMlv )")));
    ASSERT_TRUE(startAt < body.indexOf(QStringLiteral("m_pFpmManager->checkMapAvailabilityAsync( targetMlv );")));
    ASSERT_EQ(2, static_cast<int>(body.count(QStringLiteral("m_fpmUndecidedClips.remove( m_loadedClipKey );"))));
    // r3 (adversary b376621e A3): the download failure settles in its own branch, after its message
    ASSERT_EQ(5, static_cast<int>(body.count(QStringLiteral("settleFpmRequest();"))));
    const QStringList settle = fpmCodeLines(fpmFunctionBody(source, QStringLiteral("void MainWindow::settleFpmRequest(")));
    const QStringList settleExpected = {
        QStringLiteral("void MainWindow::settleFpmRequest( void )"), QStringLiteral("{"),
        QStringLiteral("if( !m_fpmRequestClipPath.isEmpty() ) m_fpmUndecidedClips.remove( m_fpmRequestClipPath );"),
        QStringLiteral("m_fpmRequestClipPath.clear();"),
        QStringLiteral("fpmDecisionReleased();") };
    ASSERT_EQ(settleExpected.join(QLatin1Char('\n')).toStdString(), settle.join(QLatin1Char('\n')).toStdString());

    const QString add = fpmFunctionBody(source, QStringLiteral("bool MainWindow::addClipToExportQueue("));
    ASSERT_TRUE(add.contains(QStringLiteral("const bool rowFpmUndecided = m_fpmUndecidedClips.contains( fpmClipKey( GET_CLIP( row )->getPath() ) );")));
    const int reopenGate = add.indexOf(QStringLiteral("if( rowWasNeverLoaded || rowFpmUndecided )"));
    ASSERT_TRUE(reopenGate > 0);
    ASSERT_TRUE(reopenGate < add.indexOf(QStringLiteral("if( showFileInEditor( row ) ) return false;")));

    const QString exportBody = fpmFunctionBody(source, QStringLiteral("void MainWindow::on_actionExport_triggered()"));
    const int saved = exportBody.indexOf(QStringLiteral("const QItemSelection selectionBeforeExport = m_pSelectionModel->selection();"));
    ASSERT_TRUE(saved > exportBody.indexOf(QStringLiteral("if( fpmRequestBlocksExport() ) return;")));
    ASSERT_TRUE(saved < exportBody.indexOf(QStringLiteral("addClipToExportQueue(")));

    const QString panel = fpmReadRepoFile(QStringLiteral("platform/qt/BatchPanel.cpp"));
    ASSERT_TRUE(panel.contains(QStringLiteral("connect( m_startQueue, &QPushButton::clicked, this, &BatchPanel::startQueueRequested );")));
    ASSERT_FALSE(panel.contains(QStringLiteral("&BatchManager::startQueue")));
    // r6 (adversary c918ce8b A10): Start is not refused (a refused Start never started again); the dispatch hold keeps its
    // jobs queued until the decision ends (R6StartQueueExportTailAndPreparationOpen)
    const QString batch = fpmFunctionBody(source, QStringLiteral("void MainWindow::showBatchQueue("));
    ASSERT_FALSE(batch.contains(QStringLiteral("if( fpmRequestBlocksExport() ) return;")));
    ASSERT_TRUE(batch.indexOf(QStringLiteral("m_pBatchManager->startQueue();")) > batch.indexOf(QStringLiteral("&BatchPanel::startQueueRequested")));
}

// PR1140-FPM-DIALOG-CANCEL-CLEANUP-1 r3 (adversary d0f0204d A5): Install Updates gives every catalog entry its turn even
// when none was outdated at listing (a second writer can make one outdated between the listing and its turn, which no
// test can interleave inside one synchronous call, so the route is pinned as source). Behaviour of the route: an all
// current catalog and an empty one each end with one updatesInstalled( 0, 0, true ) and request no map.
TEST(FpmAsync, InstallUpdatesWalksEveryEntryEvenWhenNoneIsOutdatedAtListing)
{
    const QString source = fpmReadRepoFile(QStringLiteral("platform/qt/FocusPixelMapManager.cpp"));
    ASSERT_EQ(0, static_cast<int>(source.count(QStringLiteral("emit updatesInstalled( 0, 0, true );"))));
    const QStringList lines = fpmCodeLines(source);
    const int listed = lines.indexOf(QStringLiteral("m_expectedCount = queueInstalledMapUpdates( files );"));
    ASSERT_TRUE(listed > 0);
    ASSERT_EQ(std::string("m_step = Step::DownloadingFile;"), lines[listed + 1].toStdString());
    ASSERT_EQ(std::string("advanceDownloadQueue();"), lines[listed + 2].toStdString());

    for (int entries = 0; entries <= 2; ++entries) {
        QTemporaryDir dir;
        ASSERT_TRUE(dir.isValid());
        ScopedFpmCurrentDir cwd(dir.path());
        const QByteArray bytes("2 3\n");
        const QString sha = QString::fromLatin1(gitBlobSha1(bytes));
        QStringList rows;
        for (int i = 0; i < entries; ++i) {
            const QString name = QStringLiteral("80000331_1808x%1.fpm").arg(1189 + i);
            QFile f(dir.filePath(name));
            ASSERT_TRUE(f.open(QIODevice::WriteOnly));
            f.write(bytes);
            rows << QString(R"({"name":"%1","sha":"%2","download_url":"https://example.invalid/%1"})").arg(name, sha);
        }
        const QByteArray catalog = (QStringLiteral("[") + rows.join(QLatin1Char(',')) + QStringLiteral("]")).toUtf8();
        FpmFakeNetworkManager nam;
        FocusPixelMapManager fpm(nullptr, &nam, dir.path(), 5000);
        int calls = 0;
        int installed = -1;
        int expected = -1;
        bool ok = false;
        QObject::connect(&fpm, &FocusPixelMapManager::updatesInstalled, &fpm, [&](int inst, int exp, bool success) {
            ++calls;
            installed = inst;
            expected = exp;
            ok = success;
        });
        fpm.installUpdatesAsync();
        ASSERT_EQ(nam.replies.size(), 1);
        nam.replies[0]->finishNow(true, catalog);
        ASSERT_EQ(nam.replies.size(), 1);   // every map current at its turn: none requested
        ASSERT_EQ(calls, 1);
        ASSERT_EQ(installed, 0);
        ASSERT_EQ(expected, 0);
        ASSERT_TRUE(ok);
        ASSERT_FALSE(fpm.isOperationInProgress());
    }
}

// PR1140-FPM-DIALOG-CANCEL-CLEANUP-1 r3 (adversary d0f0204d A1): rename unloads the clip (retiring a pending request, so
// the clip is undecided under its old path) and reopens it through openMlv, which starts no check. The undecided entry
// follows the new name, and a successful reopen resumes the check, so Export and Export Current Frame wait for it. The
// reopen after an export is the same openMlv route (sibling).
TEST(FpmDialogWiring, ARenamedOrReopenedUndecidedClipGetsItsCheckAgain)
{
    const QString source = fpmReadRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QStringList resume = fpmCodeLines(fpmFunctionBody(source, QStringLiteral("void MainWindow::resumeFpmDecisionIfUndecided(")));
    const QStringList resumeExpected = {
        QStringLiteral("void MainWindow::resumeFpmDecisionIfUndecided( void )"), QStringLiteral("{"),
        QStringLiteral("if( m_fileLoaded && m_pMlvObject && m_fpmUndecidedClips.contains( m_loadedClipKey ) ) focusPixelCheckAndInstallation();   // r8 (a4af68d1 A5)") };
    ASSERT_EQ(resumeExpected.join(QLatin1Char('\n')).toStdString(), resume.join(QLatin1Char('\n')).toStdString());

    const QString rename = fpmFunctionBody(source, QStringLiteral("void MainWindow::renameActiveClip("));
    ASSERT_FALSE(rename.isEmpty());
    const int oldPath = rename.indexOf(QStringLiteral("const QString oldClipPath = m_pModel->clip( row )->getPath();"));
    const int unload = rename.indexOf(QStringLiteral("freeActiveMlvObjectAfterLifecycleBarrier( \"rename-clip\" );"));
    ASSERT_TRUE(oldPath > 0);
    ASSERT_TRUE(oldPath < unload);
    const int renamed = rename.indexOf(QStringLiteral("m_pModel->clip( row )->setPathName( newFileName, newFilePath );"));
    // r5 (adversary 941c03a0 A2/A3): the key resolves the file on disk, so the old one is taken before the unload and rename
    const int oldKey = rename.indexOf(QStringLiteral("const QString oldClipKey = fpmClipKey( oldClipPath );"));
    ASSERT_TRUE(oldKey > oldPath);
    ASSERT_TRUE(oldKey < unload);
    const int rekey = rename.indexOf(QStringLiteral("if( m_fpmUndecidedClips.remove( oldClipKey ) ) m_fpmUndecidedClips.insert( fpmClipKey( newFilePath ) );"));
    ASSERT_TRUE(rekey > renamed);
    ASSERT_TRUE(renamed > unload);
    const QStringList renameLines = fpmCodeLines(rename);
    ASSERT_EQ(std::string("else if( reopenResult == 0 ) resumeFpmDecisionIfUndecided();   // r3 (adversary d0f0204d A1)"),
              renameLines.last().toStdString());
    ASSERT_TRUE(rename.indexOf(QStringLiteral("resumeFpmDecisionIfUndecided();")) > rename.indexOf(QStringLiteral("openMlv( ACTIVE_CLIP->getPath() );")));

    const int exportReopen = source.indexOf(QStringLiteral("const int reopenResult = openMlv( GET_RECEIPT( m_lastClipBeforeExport )->fileName() );"));
    ASSERT_TRUE(exportReopen > 0);
    const int cleared = source.indexOf(QStringLiteral("m_exportInProgress = false;"), exportReopen);
    ASSERT_TRUE(cleared > exportReopen);
    const QStringList afterCleared = fpmCodeLines(source.mid(cleared, 400));
    ASSERT_TRUE(afterCleared.size() > 1);
    ASSERT_EQ(std::string("if( !reopenResult ) resumeFpmDecisionIfUndecided();"), afterCleared[1].toStdString());
    const QString header = fpmReadRepoFile(QStringLiteral("platform/qt/MainWindow.h"));
    ASSERT_TRUE(header.contains(QStringLiteral("void resumeFpmDecisionIfUndecided( void );")));
}

// PR1140-FPM-DIALOG-CANCEL-CLEANUP-1 r3 (adversary d0f0204d A2): the Start button gate saw only the loaded clip, and
// every other dispatch (a finished job, add, resume, retry, a GPU gate refresh) saw nothing. The window now gives the
// batch manager a dispatch hold: while a request is pending (or its installed map waits for its reopen) no job starts;
// every settle point releases it. BatchManager.DispatchHoldKeepsEveryJobQueuedUntilReleased drives the hold itself.
// r6: the hold names no clip; R6DispatchHoldNamesNoClipAndSpansEveryEditorClipOpen pins its shape.
TEST(FpmDialogWiring, BatchDispatchHoldsAClipThatOwesItsDecision)
{
    const QString source = fpmReadRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QStringList released = fpmCodeLines(fpmFunctionBody(source, QStringLiteral("void MainWindow::fpmDecisionReleased(")));
    ASSERT_EQ(3, static_cast<int>(released.size()));
    ASSERT_EQ(std::string("if( m_pBatchManager && !m_fpmWindowClosing ) m_pBatchManager->resumeHeldDispatch();"), released[2].toStdString());

    // A pending request ends by settling, by being abandoned (r6) or by retirement, a deferred reopen by running, being
    // dropped or being retired, and an editor clip open by its end (r6); each releases the hold (r5: the install settles,
    // or releases a request its reopen retired, after the reopen ran or was recorded), r7 the clip-free gap by its end
    // (endFpmClipFreeGap), and nothing else does.
    ASSERT_EQ(8, static_cast<int>(source.count(QStringLiteral("fpmDecisionReleased();"))));
    ASSERT_EQ(1, static_cast<int>(source.count(QStringLiteral("m_fpmUndecidedClips.remove( m_fpmRequestClipPath );"))));
    ASSERT_EQ(1, static_cast<int>(source.count(QStringLiteral("if( wasPending || reopenHeld ) fpmDecisionReleased();"))));
    const QStringList deferred = fpmCodeLines(fpmFunctionBody(source, QStringLiteral("void MainWindow::scheduleFpmReopen(")));
    const int dropAt = deferred.indexOf(QStringLiteral("case DeferredClipReopen::Drop:"));
    ASSERT_TRUE(dropAt > 0);
    ASSERT_EQ(std::string("fpmDecisionReleased();   // r5: the deferred reopen ended, so its held jobs are looked at again"), deferred[dropAt + 1].toStdString());
    const int runAt = deferred.indexOf(QStringLiteral("runFpmReopen( row, requestSerial );"));
    ASSERT_TRUE(runAt > dropAt);
    ASSERT_EQ(std::string("fpmDecisionReleased();   // r5: ran (a reopen scheduled again keeps its jobs held)"), deferred[runAt + 1].toStdString());
    const QString header = fpmReadRepoFile(QStringLiteral("platform/qt/MainWindow.h"));
    ASSERT_FALSE(header.contains(QStringLiteral("m_fpmReopenClipKey")));
    const QString destructor = fpmFunctionBody(source, QStringLiteral("MainWindow::~MainWindow()"));
    const int closing = destructor.indexOf(QStringLiteral("m_fpmWindowClosing = true;"));
    ASSERT_TRUE(closing > 0);
    ASSERT_TRUE(closing < destructor.indexOf(QStringLiteral("retireFpmRequest();")));

}

// PR1140-FPM-DIALOG-CANCEL-CLEANUP-1 r4 (adversary b376621e A1): the decision bookkeeping (the request's clip, the
// undecided clips, the batch hold, the export gates) compared raw path strings, so two spellings of one clip read as two
// clips. Property sweep of fpmClipKey against the oracle "same file iff the file system folds case or the case is the
// same": a synthetic fixture name (six case-varied letters, 64 masks) in 4 shapes (forward separators, native
// separators, "." and doubled separators, a ".." segment), so 256 spellings of one file, compared pairwise (65536
// pairs), and against every spelling of three other files whose names differ only in the extension (196608 pairs).
// The fixture names exist nowhere, so this sweeps the lexical fallback (r5, adversary 941c03a0 A3: case is folded on
// Windows only; a file that exists is keyed by what the file system resolves, ClipKeyResolvesTheFileOnDisk).
TEST(FpmAsync, ClipKeyMatchesEverySpellingOfOneFileAndNoOther)
{
#if defined(Q_OS_WIN)
    const QString root = QStringLiteral("C:");
#else
    const QString root;
#endif
#if defined(Q_OS_WIN)
    const bool foldsCase = true;
#else
    const bool foldsCase = false;
#endif
    auto spell = [&root](int mask, int shape, const QString &extension) {
        QString letters = QStringLiteral("fxabcd");
        for (int i = 0; i < letters.size(); ++i)
            if (mask & (1 << i)) letters[i] = letters[i].toUpper();
        const QString d1 = letters.mid(0, 2);
        const QString d2 = letters.mid(2, 2);
        const QString leaf = letters.mid(4, 2) + extension;
        switch (shape) {
        case 0: return root + QStringLiteral("/") + d1 + QStringLiteral("/") + d2 + QStringLiteral("/") + leaf;
        case 1: return QDir::toNativeSeparators(root + QStringLiteral("/") + d1 + QStringLiteral("/") + d2 + QStringLiteral("/") + leaf);
        case 2: return root + QStringLiteral("/") + d1 + QStringLiteral("/./") + d2 + QStringLiteral("//") + leaf;
        default: return root + QStringLiteral("/") + d1 + QStringLiteral("/zz/../") + d2 + QStringLiteral("/") + leaf;
        }
    };
    const int masks = 64;
    const int shapes = 4;
    QVector<QString> keys;
    QVector<int> maskOf;
    for (int mask = 0; mask < masks; ++mask)
        for (int shape = 0; shape < shapes; ++shape) {
            keys.append(fpmClipKey(spell(mask, shape, QStringLiteral(".bin"))));
            maskOf.append(mask);
        }
    ASSERT_EQ(masks * shapes, static_cast<int>(keys.size()));

    int pairs = 0;
    int wrong = 0;
    for (int i = 0; i < keys.size(); ++i) {
        ASSERT_FALSE(keys[i].isEmpty());
        for (int j = 0; j < keys.size(); ++j) {
            const bool sameFile = foldsCase || maskOf[i] == maskOf[j];
            if ((keys[i] == keys[j]) != sameFile) ++wrong;
            ++pairs;
        }
    }
    ASSERT_EQ(65536, pairs);
    ASSERT_EQ(0, wrong);

    int otherPairs = 0;
    int collisions = 0;
    const QStringList otherExtensions = { QStringLiteral(".bim"), QStringLiteral(".bin2"), QStringLiteral(".bi") };
    for (const QString &extension : otherExtensions)
        for (int mask = 0; mask < masks; ++mask)
            for (int shape = 0; shape < shapes; ++shape) {
                const QString other = fpmClipKey(spell(mask, shape, extension));
                for (const QString &key : keys) {
                    if (key == other) ++collisions;
                    ++otherPairs;
                }
            }
    ASSERT_EQ(196608, otherPairs);
    ASSERT_EQ(0, collisions);
    ASSERT_TRUE(fpmClipKey(QString()).isEmpty());
}

// PR1140-FPM-DIALOG-CANCEL-CLEANUP-1 r5 (adversary 941c03a0 A2/A3): the lexical key gave a Windows short (8.3) alias of a
// clip another key than its long name (so its batch job escaped the hold), and folded case on macOS volumes that keep
// two files apart by case. A file that exists is now keyed by what the file system resolves. Windows: the short alias
// and an upper-case spelling share the long name's key. Elsewhere: a symlink shares its target's key, and two names
// that differ only in case share a key exactly when the volume finds one file under both. A second file always has its
// own key. Synthetic .bin fixtures inside a QTemporaryDir.
TEST(FpmAsync, ClipKeyResolvesTheFileOnDisk)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    auto touch = [&dir](const QString &name) {
        QFile file(dir.filePath(name));
        if (!file.open(QIODevice::WriteOnly)) return QString();
        file.write("x", 1);
        file.close();
        return dir.filePath(name);
    };
    const QString longName = touch(QStringLiteral("LongFixtureNameForClipKey.bin"));
    const QString second = touch(QStringLiteral("LongFixtureNameForClipKey2.bin"));
    ASSERT_FALSE(longName.isEmpty());
    ASSERT_FALSE(second.isEmpty());
    const QString key = fpmClipKey(longName);
    ASSERT_FALSE(key.isEmpty());
    ASSERT_TRUE(key != fpmClipKey(second));
#if defined(Q_OS_WIN)
    ASSERT_EQ(key.toStdString(), fpmClipKey(longName.toUpper()).toStdString());
    const std::wstring native = QDir::toNativeSeparators(longName).toStdWString();
    std::wstring shortBuffer(MAX_PATH + 1, L'\0');
    const DWORD length = GetShortPathNameW(native.c_str(), &shortBuffer[0], static_cast<DWORD>(shortBuffer.size()));
    ASSERT_TRUE(length > 0);
    ASSERT_TRUE(length < shortBuffer.size());
    const QString shortPath = QString::fromWCharArray(shortBuffer.data(), static_cast<int>(length));
    if (shortPath.compare(QDir::toNativeSeparators(longName), Qt::CaseInsensitive) == 0) {
        SKIP_TEST("this volume made no 8.3 alias for the fixture or its folders");
        return;
    }
    ASSERT_EQ(key.toStdString(), fpmClipKey(shortPath).toStdString());
    ASSERT_EQ(key.toStdString(), fpmClipKey(QDir::fromNativeSeparators(shortPath)).toStdString());
#else
    const QString link = dir.filePath(QStringLiteral("link-to-fixture.bin"));
    ASSERT_TRUE(QFile::link(longName, link));
    ASSERT_EQ(key.toStdString(), fpmClipKey(link).toStdString());
    const QString lower = touch(QStringLiteral("casefixture.bin"));
    ASSERT_FALSE(lower.isEmpty());
    const QString upper = dir.filePath(QStringLiteral("CASEFIXTURE.bin"));
    if (QFileInfo::exists(upper)) {
#if defined(Q_OS_MACOS)
        ASSERT_EQ(fpmClipKey(lower).toStdString(), fpmClipKey(upper).toStdString());   // one file, two spellings
#endif
    } else {
        ASSERT_FALSE(touch(QStringLiteral("CASEFIXTURE.bin")).isEmpty());
        ASSERT_TRUE(fpmClipKey(lower) != fpmClipKey(upper));   // two files on a case-sensitive volume
    }
#endif
}

// PR1140-FPM-DIALOG-CANCEL-CLEANUP-1 r5 (adversary 9c383c74 A4/A5): a resolved path is still a name, so a hard link had
// another key than its target, Windows folded the case of two files a case-sensitive folder keeps apart, and a POSIX
// path through a symlinked folder and ".." was cleaned before it was resolved (the opener resolves it on disk). The key
// is now the file identity: a hard link shares it, a rename keeps it, and on POSIX "local/hop/../A" (hop a symlink into
// archive/deep) is archive/A, not local/A. Synthetic .bin fixtures inside a QTemporaryDir.
TEST(FpmAsync, ClipKeyIsTheFileIdentity)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    auto touch = [&dir](const QString &name) {
        QFile file(dir.filePath(name));
        if (!file.open(QIODevice::WriteOnly)) return QString();
        file.write("x", 1);
        file.close();
        return dir.filePath(name);
    };
    const QString target = touch(QStringLiteral("identity-fixture.bin"));
    ASSERT_FALSE(target.isEmpty());
    const QString hard = dir.filePath(QStringLiteral("identity-hardlink.bin"));
#if defined(Q_OS_WIN)
    ASSERT_TRUE(CreateHardLinkW(QDir::toNativeSeparators(hard).toStdWString().c_str(),
                                QDir::toNativeSeparators(target).toStdWString().c_str(), nullptr) != 0);
#else
    ASSERT_EQ(0, ::link(QFile::encodeName(target).constData(), QFile::encodeName(hard).constData()));
#endif
    const QString key = fpmClipKey(target);
    ASSERT_TRUE(key.startsWith(QStringLiteral("file-id:")));
    ASSERT_EQ(key.toStdString(), fpmClipKey(hard).toStdString());
    const QString renamed = dir.filePath(QStringLiteral("identity-renamed.bin"));
    ASSERT_TRUE(QFile::rename(target, renamed));
    ASSERT_EQ(key.toStdString(), fpmClipKey(renamed).toStdString());
    ASSERT_TRUE(fpmClipKey(target) != key);   // the old name is gone: its lexical fallback is another key
#if !defined(Q_OS_WIN)
    ASSERT_TRUE(QDir(dir.path()).mkpath(QStringLiteral("archive/deep")));
    ASSERT_TRUE(QDir(dir.path()).mkpath(QStringLiteral("local")));
    const QString archived = touch(QStringLiteral("archive/A.bin"));
    const QString local = touch(QStringLiteral("local/A.bin"));
    ASSERT_FALSE(archived.isEmpty());
    ASSERT_FALSE(local.isEmpty());
    ASSERT_EQ(0, ::symlink(QFile::encodeName(dir.filePath(QStringLiteral("archive/deep"))).constData(),
                           QFile::encodeName(dir.filePath(QStringLiteral("local/hop"))).constData()));
    const QString viaHop = dir.path() + QStringLiteral("/local/hop/../A.bin");
    ASSERT_EQ(fpmClipKey(archived).toStdString(), fpmClipKey(viaHop).toStdString());
    ASSERT_TRUE(fpmClipKey(local) != fpmClipKey(viaHop));
#endif
}

// PR1140-FPM-DIALOG-CANCEL-CLEANUP-1 r4 (adversary b376621e A5): the generic reopen retry (also the one that follows an
// FPM reopen a busy prep task refused) moved the selection to the reopened row; it saves the user's selection before the
// reopen and restores it after a successful one, as runFpmReopen does.
TEST(FpmDialogWiring, TheGenericReopenRetryKeepsTheUsersSelection)
{
    const QString source = fpmReadRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString body = fpmFunctionBody(source, QStringLiteral("void MainWindow::scheduleClipReopenRetry("));
    ASSERT_FALSE(body.isEmpty());
    ASSERT_EQ(1, static_cast<int>(body.count(QStringLiteral("showFileInEditor("))));
    const QStringList lines = fpmCodeLines(body);
    const int open = lines.indexOf(QStringLiteral("const int retryResult = showFileInEditor( row );"));
    ASSERT_TRUE(open >= 2);
    ASSERT_TRUE(open + 2 < lines.size());
    ASSERT_EQ(std::string("const QItemSelection selectionBeforeRetry = m_pSelectionModel->selection();"), lines[open - 2].toStdString());
    ASSERT_EQ(std::string("m_inClipReopenRetry = true;"), lines[open - 1].toStdString());
    ASSERT_EQ(std::string("m_inClipReopenRetry = false;"), lines[open + 1].toStdString());
    ASSERT_EQ(std::string("if( retryResult == 0 ) m_pSelectionModel->select( selectionBeforeRetry, QItemSelectionModel::ClearAndSelect );   // r5 (adversary 941c03a0 A4): an empty one too"),
              lines[open + 2].toStdString());
}

// PR1140-FPM-DIALOG-CANCEL-CLEANUP-1 r6 (adversary ce7a9123 A1/A3/A5, 9c383c74 A2/A3): matching a batch job's clip to the
// request's clip kept missing (a symlink retargeted before a deferral, a hard link the narrow opener reads under another
// code page) and resolved every visited path on the GUI thread. The hold now names no clip: while a request is pending,
// its installed map waits for its reopen, or an editor clip open is under way (from its retirement of the old request to
// the new clip's check), no batch job starts. Every editor open route holds: showFileInEditor, openMlv, rename and the
// reopen after an export (released before its "Export is ready" message). The batch manager asks once per schedule pass
// and no path is passed.
TEST(FpmDialogWiring, R6DispatchHoldNamesNoClipAndSpansEveryEditorClipOpen)
{
    const QString source = fpmReadRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QStringList held = fpmCodeLines(fpmFunctionBody(source, QStringLiteral("bool MainWindow::fpmDispatchHeld(")));
    const QStringList heldExpected = {
        QStringLiteral("bool MainWindow::fpmDispatchHeld( void ) const"), QStringLiteral("{"),
        QStringLiteral("if( m_fpmClipOpenHold > 0 ) return true;"),
        QStringLiteral("if( m_fpmClipFreeGap ) return true;"),   // r7 (adversary c918ce8b A1)
        QStringLiteral("if( !m_fpmRequestClipPath.isEmpty() && fpmRequestPending() ) return true;"),
        QStringLiteral("return m_fpmReopenScheduled && m_fpmReopenSerial == m_fpmRequestSerial;") };
    ASSERT_EQ(heldExpected.join(QLatin1Char('\n')).toStdString(), held.join(QLatin1Char('\n')).toStdString());
    ASSERT_FALSE(source.contains(QStringLiteral("fpmDecisionOpenFor")));
    const QString batch = fpmFunctionBody(source, QStringLiteral("void MainWindow::showBatchQueue("));
    ASSERT_TRUE(batch.contains(QStringLiteral("m_pBatchManager->setDispatchHold( [this]() { return fpmDispatchHeld(); } );")));

    const QStringList ctor = fpmCodeLines(fpmFunctionBody(source, QStringLiteral("MainWindow::FpmClipOpenHold::FpmClipOpenHold(")));
    ASSERT_TRUE(ctor.size() == 3);
    ASSERT_EQ(std::string("++m_window->m_fpmClipOpenHold;"), ctor[2].toStdString());
    const QStringList dtor = fpmCodeLines(fpmFunctionBody(source, QStringLiteral("MainWindow::FpmClipOpenHold::~FpmClipOpenHold(")));
    ASSERT_TRUE(dtor.size() == 3);
    ASSERT_EQ(std::string("if( --m_window->m_fpmClipOpenHold == 0 ) m_window->fpmDecisionReleased();"), dtor[2].toStdString());

    // Each open route holds for its whole function (showFileInEditor: through the new clip's check; r6 c918ce8b A2:
    // runFpmReopen through a refused open's reschedule).
    ASSERT_EQ(4, static_cast<int>(source.count(QStringLiteral("const FpmClipOpenHold fpmOpenHold( this );"))));
    const QStringList fpmReopen = fpmCodeLines(fpmFunctionBody(source, QStringLiteral("void MainWindow::runFpmReopen(")));
    ASSERT_TRUE(fpmReopen.size() > 4);
    ASSERT_EQ(std::string("const FpmClipOpenHold fpmOpenHold( this );"), fpmReopen[2].toStdString());
    ASSERT_TRUE(fpmReopen.indexOf(QStringLiteral("if( clipOpenAbortKeptRetainedClip( openResult ) ) scheduleFpmReopen( row, m_clipOpenGeneration, requestSerial );")) > 2);
    const QString show = fpmFunctionBody(source, QStringLiteral("int MainWindow::showFileInEditor(int row)"));
    const int showHold = show.indexOf(QStringLiteral("const FpmClipOpenHold fpmOpenHold( this );"));
    ASSERT_TRUE(showHold > 0);
    ASSERT_TRUE(showHold < show.indexOf(QStringLiteral("const int openResult = openMlv( GET_CLIP( row )->getPath() );")));
    ASSERT_TRUE(show.indexOf(QStringLiteral("focusPixelCheckAndInstallation();")) > showHold);
    const QStringList open = fpmCodeLines(fpmFunctionBody(source, QStringLiteral("int MainWindow::openMlv( QString fileName )")));
    ASSERT_TRUE(open.size() > 3);
    ASSERT_EQ(std::string("const FpmClipOpenHold fpmOpenHold( this );"), open[2].toStdString());
    const QString rename = fpmFunctionBody(source, QStringLiteral("void MainWindow::renameActiveClip("));
    const int renameHold = rename.indexOf(QStringLiteral("const FpmClipOpenHold fpmOpenHold( this );"));
    ASSERT_TRUE(renameHold > 0);
    ASSERT_TRUE(renameHold < rename.indexOf(QStringLiteral("freeActiveMlvObjectAfterLifecycleBarrier( \"rename-clip\" );")));
    const int exportHold = source.indexOf(QStringLiteral("auto fpmOpenHold = std::make_unique<FpmClipOpenHold>( this );"));
    const int exportReopen = source.indexOf(QStringLiteral("const int reopenResult = openMlv( GET_RECEIPT( m_lastClipBeforeExport )->fileName() );"));
    const int exportResume = source.indexOf(QStringLiteral("if( !reopenResult ) resumeFpmDecisionIfUndecided();"));
    const int exportRelease = source.indexOf(QStringLiteral("fpmOpenHold.reset();"));
    const int exportReady = source.indexOf(QStringLiteral("m_pScripting->executePostExportScript();"), exportReopen);
    ASSERT_TRUE(exportHold > 0);
    ASSERT_TRUE(exportHold < exportReopen);
    ASSERT_TRUE(exportResume > exportReopen);
    ASSERT_TRUE(exportRelease > exportResume);
    ASSERT_TRUE(exportRelease < exportReady);

    const QString managerHeader = fpmReadRepoFile(QStringLiteral("platform/qt/BatchManager.h"));
    ASSERT_TRUE(managerHeader.contains(QStringLiteral("void setDispatchHold( std::function<bool()> hold ) { m_dispatchHold = std::move( hold ); }")));
    const QString manager = fpmReadRepoFile(QStringLiteral("platform/qt/BatchManager.cpp"));
    const QStringList heldJob = fpmCodeLines(fpmFunctionBody(manager, QStringLiteral("bool BatchManager::dispatchHeld(")));
    ASSERT_TRUE(heldJob.size() == 3);
    ASSERT_EQ(std::string("return m_dispatchHold && m_dispatchHold();"), heldJob[2].toStdString());
    const QStringList schedule = fpmCodeLines(fpmFunctionBody(manager, QStringLiteral("void BatchManager::schedule()")));
    ASSERT_TRUE(schedule.size() > 4);
    ASSERT_EQ(std::string("if( !m_queueRunning || m_proofRun.active ) return;"), schedule[2].toStdString());
    ASSERT_EQ(std::string("if( dispatchHeld() ) return;"), schedule[3].toStdString());
    ASSERT_EQ(std::string("while( m_pool.hasFreeSlot() )"), schedule[4].toStdString());
    ASSERT_FALSE(manager.contains(QStringLiteral("dispatchHeld( q.job )")));

    // r6 (adversary ce7a9123 A2, 9c383c74 A6): Verify GPU export is held at its entry and at both of its launches.
    const QString verify = fpmFunctionBody(manager, QStringLiteral("bool BatchManager::verifyGpuExport("));
    const int verifyHeld = verify.indexOf(QStringLiteral("if( dispatchHeld() )"));
    ASSERT_TRUE(verifyHeld > 0);
    ASSERT_TRUE(verifyHeld < verify.indexOf(QStringLiteral("const QueuedJob *q = m_store.find( jobId );")));
    const int cpuHeld = verify.indexOf(QStringLiteral("if( verifyProofHeld() ) return;"));
    ASSERT_TRUE(cpuHeld > 0);
    ASSERT_TRUE(cpuHeld < verify.indexOf(QStringLiteral("m_pool.start( QLatin1String( kProofCpuId )")));
    ASSERT_EQ(2, static_cast<int>(manager.count(QStringLiteral("if( verifyProofHeld() ) return;"))));
    const int gpuStart = manager.indexOf(QStringLiteral("m_pool.start( QLatin1String( kProofGpuId )"));
    const int gpuHeld = manager.lastIndexOf(QStringLiteral("if( verifyProofHeld() ) return;"), gpuStart);
    ASSERT_TRUE(gpuHeld > 0);
    ASSERT_TRUE(gpuHeld != manager.indexOf(QStringLiteral("if( verifyProofHeld() ) return;")));
    const QStringList proofHeld = fpmCodeLines(fpmFunctionBody(manager, QStringLiteral("bool BatchManager::verifyProofHeld(")));
    // r7 (adversary c918ce8b A3): the map state recorded at the start is compared too, and before the comparison
    // (verifyProofHeld( false )) only the map state is (R7AMapStateChangeInsideAVerificationCancelsItAndKeepsThePreviousProof).
    // r11 (adversary d79713ec A4): the look holds the map state lock, so an install's provisional sequence is never seen,
    // and a lock not held is changed maps; so does the start's look, which starts nothing without the lock
    ASSERT_TRUE(proofHeld.size() == 9);
    ASSERT_EQ(std::string("const FpmMapStateLock look;   // r11 (adversary d79713ec A4)"), proofHeld[2].toStdString());
    ASSERT_EQ(std::string("const bool mapsChanged = !look.held() || proofMapsChanged();"), proofHeld[3].toStdString());
    const QStringList startVerify = fpmCodeLines(fpmFunctionBody(manager, QStringLiteral("bool BatchManager::verifyGpuExport(")));
    const int startLook = startVerify.indexOf(QStringLiteral("const FpmMapStateLock look;   // r11 (adversary d79713ec A4)"));
    ASSERT_TRUE(startLook > 0);
    ASSERT_EQ(std::string("if( !look.held() )"), startVerify[startLook + 1].toStdString());
    ASSERT_TRUE(startVerify.indexOf(QStringLiteral("lookedMapState = m_mapStateGeneration ? m_mapStateGeneration() : 0;")) > startLook);
    ASSERT_TRUE(startVerify.contains(QStringLiteral("m_proofMapStateGeneration = lookedMapState;")));
    ASSERT_EQ(0, static_cast<int>(manager.count(QStringLiteral("m_proofMapStateGeneration = m_mapStateGeneration ? m_mapStateGeneration() : 0;"))));
    // r7 fix iteration 1 (adversary a4af68d1 A2, A4): no outcome under changed maps is recorded or revoked
    const QStringList finish = fpmCodeLines(fpmFunctionBody(manager, QStringLiteral("void BatchManager::finishProof(")));
    // r10 (adversary 17fcbe38 A3 sibling): under the map state lock from the look to the save or revocation
    ASSERT_TRUE(finish.size() > 6);
    ASSERT_EQ(std::string("std::unique_ptr<FpmMapStateLock> mapsHeld;"), finish[3].toStdString());
    ASSERT_EQ(std::string("if( record ) mapsHeld.reset( new FpmMapStateLock );"), finish[4].toStdString());
    ASSERT_EQ(std::string("if( record && mapsHeld->held() && proofMapsChanged() )   /* r7 fix iteration 1 (adversary a4af68d1 A2, A4): a cancellation; r13 (adversary 1e3caeb0 A7): only a held look */"), finish[5].toStdString());
    // r9: a receipt failure under changed maps revokes nothing and ends the run at once, as a cancellation
    const QString jobEvent = fpmFunctionBody(manager, QStringLiteral("void BatchManager::onJobEvent("));
    const int mapsAtReceipt = jobEvent.indexOf(QStringLiteral("if( proofMapsChanged() )   /* r9 (adversary a4af68d1 A4): a run under changed maps revokes nothing; it ends now, as a cancellation */"));
    ASSERT_TRUE(mapsAtReceipt > 0);
    // r10 fix iteration 1 (adversary 3f01d227 A2): a lock not held cancels before the map look, so the look's own
    // cancellation is the next one after it
    ASSERT_TRUE(jobEvent.indexOf(QStringLiteral("if( !mapsHeld->held() )")) < mapsAtReceipt);
    ASSERT_TRUE(mapsAtReceipt < jobEvent.indexOf(QStringLiteral("cancelGpuVerification();"), mapsAtReceipt));
    ASSERT_TRUE(jobEvent.indexOf(QStringLiteral("cancelGpuVerification();")) < jobEvent.indexOf(QStringLiteral("m_proofRun.confirmedReceiptFailure = true;")));
    // r13 (adversary 1e3caeb0 A7): the comparison worker's look, now only a held one
    ASSERT_TRUE(manager.indexOf(QStringLiteral("if( mapsHeld.held() && mapState && mapState() != startMapState )")) > 0);
    ASSERT_TRUE(manager.indexOf(QStringLiteral("if( mapsHeld.held() && mapState && mapState() != startMapState )"))
                < manager.indexOf(QStringLiteral("ignoring any later cancelFlag so a confirmed mismatch can never be discarded.")));
    // r11 (adversary d79713ec A4): one line later, after the look under the lock
    ASSERT_EQ(std::string("if( !mapsChanged && !( decisionHolds && dispatchHeld() ) ) return false;"), proofHeld[4].toStdString());
    ASSERT_EQ(std::string("finishProof( false );"), proofHeld[7].toStdString());
    ASSERT_EQ(std::string("return true;"), proofHeld[8].toStdString());
    const int compareHeld = manager.indexOf(QStringLiteral("if( verifyProofHeld( false ) ) return;"));
    ASSERT_TRUE(compareHeld > gpuStart);
    ASSERT_TRUE(compareHeld < manager.indexOf(QStringLiteral("compareProof();"), compareHeld));
    ASSERT_EQ(1, static_cast<int>(manager.count(QStringLiteral("if( verifyProofHeld( false ) ) return;"))));
    const QString verifyStart = fpmFunctionBody(manager, QStringLiteral("bool BatchManager::verifyGpuExport("));
    // r11 (adversary d79713ec A4): the start's map state is the one its look took under the lock
    ASSERT_TRUE(verifyStart.indexOf(QStringLiteral("m_proofMapStateGeneration = lookedMapState;"))
                > verifyStart.indexOf(QStringLiteral("m_proofRun.settingUp = true;")));
}

// PR1140-FPM-DIALOG-CANCEL-CLEANUP-1 r6 (adversary ce7a9123 A4): a full open clears m_fileLoaded and pumps events before
// it retires the request. A result delivered there (availability, the question answered, a download failure) is for a
// clip that is being replaced: it decides nothing, so the clip goes to the undecided set (an export opens it again) and
// the request stops holding. Before r6 the availability result settled it as "none available".
TEST(FpmDialogWiring, R6AResultForAReplacedClipLeavesItUndecided)
{
    const QString source = fpmReadRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QStringList abandon = fpmCodeLines(fpmFunctionBody(source, QStringLiteral("void MainWindow::abandonFpmRequest(")));
    const QStringList abandonExpected = {
        QStringLiteral("void MainWindow::abandonFpmRequest( void )"), QStringLiteral("{"),
        QStringLiteral("if( !m_fpmRequestClipPath.isEmpty() ) m_fpmUndecidedClips.insert( m_fpmRequestClipPath );"),
        QStringLiteral("m_fpmRequestClipPath.clear();"),
        QStringLiteral("fpmDecisionReleased();") };
    ASSERT_EQ(abandonExpected.join(QLatin1Char('\n')).toStdString(), abandon.join(QLatin1Char('\n')).toStdString());

    const QString body = fpmFunctionBody(source, QStringLiteral("void MainWindow::focusPixelCheckAndInstallation()"));
    ASSERT_FALSE(body.contains(QStringLiteral("if( !success || !available || !fpmRequestCurrent")));
    ASSERT_EQ(4, static_cast<int>(body.count(QStringLiteral("if( requestSerial == m_fpmRequestSerial ) abandonFpmRequest();"))));
    const int availability = body.indexOf(QStringLiteral("&FocusPixelMapManager::mapAvailabilityChecked"));
    ASSERT_TRUE(availability > 0);
    const QStringList lambda = fpmCodeLines(body.mid(body.indexOf(QStringLiteral("(bool available, bool success) {"), availability)));
    ASSERT_TRUE(lambda.size() > 7);
    ASSERT_EQ(std::string("if( !fpmRequestCurrent( requestSerial, clipGeneration, targetMlv ) )"), lambda[1].toStdString());
    ASSERT_EQ(std::string("if( requestSerial == m_fpmRequestSerial ) abandonFpmRequest();"), lambda[3].toStdString());
    ASSERT_EQ(std::string("return;"), lambda[4].toStdString());
    ASSERT_EQ(std::string("if( !success || !available )"), lambda[6].toStdString());
    ASSERT_EQ(std::string("settleFpmRequest();   // none available or the check failed"), lambda[8].toStdString());

    // The download failure reports only for a current request; a replaced one is abandoned before any message.
    const int failed = body.indexOf(QStringLiteral("QMessageBox failed("));
    const int staleFailure = body.lastIndexOf(QStringLiteral("if( requestSerial == m_fpmRequestSerial ) abandonFpmRequest();"), failed);
    ASSERT_TRUE(staleFailure > body.indexOf(QStringLiteral("&FocusPixelMapManager::downloadFinished")));
}

// PR1140-FPM-DIALOG-CANCEL-CLEANUP-1 r6 (adversary 9c383c74 A1): the export preparation opens an undecided, already loaded
// clip A again and pumps events; a FileOpen there loads B and applies B's sliders. A's receipt is saved from the sliders
// only while A is still the loaded row, so B's values never overwrite it.
TEST(FpmDialogWiring, R6ExportPreparationKeepsAReplacedClipsReceipt)
{
    const QString source = fpmReadRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QStringList add = fpmCodeLines(fpmFunctionBody(source, QStringLiteral("bool MainWindow::addClipToExportQueue(")));
    const int pumped = add.indexOf(QStringLiteral("qApp->processEvents();"));
    ASSERT_TRUE(pumped > 0);
    ASSERT_TRUE(pumped + 1 < add.size());
    ASSERT_EQ(std::string("if( loadedClipIsRow( row ) ) setReceipt( GET_RECEIPT( row ) );"), add[pumped + 1].toStdString());
    ASSERT_FALSE(add.contains(QStringLiteral("setReceipt( GET_RECEIPT( row ) );")));
}

// PR1140-FPM-DIALOG-CANCEL-CLEANUP-1 r6 fix iteration 2 (adversary c918ce8b A4, A5, A6, A10): a FileOpen is skipped while
// the export preparation opens a clip and pumps events (it replaced the clip, or the whole session, whose receipt and
// source were copied next); the final FPM gate runs after the refused-clips warning, the last event loop before the export
// starts; an install for a replaced clip leaves it undecided; Start always starts the batch queue (the hold keeps it held).
TEST(FpmDialogWiring, R6StartQueueExportTailAndPreparationOpen)
{
    const QString source = fpmReadRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString event = fpmFunctionBody(source, QStringLiteral("bool MainWindow::event(QEvent *event)"));
    const int inProgress = event.indexOf(QStringLiteral("if( m_exportInProgress )"));
    const int preparing = event.indexOf(QStringLiteral("if( m_exportPreparationOpen )"));
    ASSERT_TRUE(inProgress > 0);
    ASSERT_TRUE(preparing > inProgress);
    ASSERT_TRUE(preparing < event.indexOf(QStringLiteral("importNewMlv( fileName )")));
    ASSERT_TRUE(event.indexOf(QStringLiteral("reason=export-preparation"), preparing) > preparing);
    const QStringList add = fpmCodeLines(fpmFunctionBody(source, QStringLiteral("bool MainWindow::addClipToExportQueue(")));
    const int gate = add.indexOf(QStringLiteral("if( rowWasNeverLoaded || rowFpmUndecided )"));
    ASSERT_TRUE(gate > 0);
    ASSERT_EQ(std::string("const QScopedValueRollback<bool> preparationOpen( m_exportPreparationOpen, true );"), add[gate + 2].toStdString());
    ASSERT_TRUE(add.indexOf(QStringLiteral("if( showFileInEditor( row ) ) return false;")) > gate + 2);
    const QString header = fpmReadRepoFile(QStringLiteral("platform/qt/MainWindow.h"));
    ASSERT_TRUE(header.contains(QStringLiteral("bool m_exportPreparationOpen = false;")));

    const QString exportBody = fpmFunctionBody(source, QStringLiteral("void MainWindow::on_actionExport_triggered()"));
    const int warned = exportBody.indexOf(QStringLiteral("if( !refusedClips.isEmpty() )"));
    const int endGate = exportBody.indexOf(QStringLiteral("if( fpmRequestBlocksExport() )"), warned);
    ASSERT_TRUE(warned > 0);
    ASSERT_TRUE(endGate > warned);
    ASSERT_TRUE(endGate < exportBody.indexOf(QStringLiteral("m_exportInProgress = true;")));
    const int exportStarts = exportBody.indexOf(QStringLiteral("m_exportInProgress = true;"));
    ASSERT_FALSE(exportBody.mid(endGate, exportStarts - endGate).contains(QStringLiteral("QMessageBox::warning")));

    const QString body = fpmFunctionBody(source, QStringLiteral("void MainWindow::focusPixelCheckAndInstallation()"));
    const int okBranch = body.indexOf(QStringLiteral("if( ok )"));
    const QStringList okLines = fpmCodeLines(body.mid(okBranch));
    ASSERT_TRUE(okLines.size() > 5);
    ASSERT_EQ(std::string("if( !fpmRequestCurrent( requestSerial, clipGeneration, targetMlv ) )"), okLines[2].toStdString());
    ASSERT_EQ(std::string("if( requestSerial == m_fpmRequestSerial ) abandonFpmRequest();"), okLines[4].toStdString());
    ASSERT_EQ(std::string("return;"), okLines[5].toStdString());

    const QStringList batch = fpmCodeLines(fpmFunctionBody(source, QStringLiteral("void MainWindow::showBatchQueue(")));
    const int start = batch.indexOf(QStringLiteral("connect( m_pBatchPanel, &BatchPanel::startQueueRequested, this, [this]() {"));
    ASSERT_TRUE(start > 0);
    ASSERT_EQ(std::string("m_pBatchManager->startQueue();"), batch[start + 1].toStdString());
}

// PR1140-FPM-DIALOG-CANCEL-CLEANUP-1 r7 (adversary c918ce8b A7): the clip opener passes the path's Latin-1 bytes to the
// narrow C runtime (initMlvObjectWithClip( fileName.toLatin1().data() )), which opens the file those bytes name (decoded
// with the ANSI code page on Windows, raw bytes elsewhere); the key resolved the wide name, another file for a name
// outside ASCII. Differential sweep against the exact oracle, the narrow open itself: every generated name (each Latin-1
// code point 0x20-0xFF a file name may hold, what the narrow decoder makes of each byte 0x80-0xFF, and names outside
// Latin-1) has a fixture under its wide name and under its narrow bytes; its key is the identity of the file
// fopen( path.toLatin1() ) opens, and a name the narrow open cannot open has no file identity. Synthetic .bin fixtures.
TEST(FpmAsync, R7ClipKeyIsTheFileTheNarrowOpenerOpens)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString base = dir.path();
    ASSERT_EQ(base.toStdString(), QString::fromLatin1(base.toLatin1()).toStdString());   // the sweep varies the leaf only
    QVector<QString> names;
    auto addName = [&names](const QString &middle) {
        const QString name = QStringLiteral("k") + middle + QStringLiteral(".bin");
        if (!names.contains(name)) names.append(name);
    };
    for (int c = 0x20; c <= 0xFF; ++c) {
        if (QStringLiteral("/\\:*?\"<>|").contains(QChar(c))) continue;
        addName(QString(QChar(c)));
    }
    for (int b = 0x80; b <= 0xFF; ++b) {
        const QString decoded = QString::fromLocal8Bit(QByteArray(1, static_cast<char>(b)));
        if (!decoded.isEmpty() && !QStringLiteral("/\\:*?\"<>|").contains(decoded)) addName(decoded);
    }
    for (const ushort c : { ushort(0x0152), ushort(0x0439), ushort(0x20AC), ushort(0x4E2D) })
        addName(QString(QChar(c)));
    // r7 fix iteration 1 (adversary a4af68d1 A1): the oracle encodes as openMlv does (pinned below), not as the key does
    auto openerBytes = [](const QString &path) {
#ifdef Q_OS_UNIX
        return path.toUtf8();
#else
        return path.toLatin1();
#endif
    };
    const QString openSource = fpmFunctionBody(fpmReadRepoFile(QStringLiteral("platform/qt/MainWindow.cpp")), QStringLiteral("int MainWindow::openMlv( QString fileName )"));
    ASSERT_EQ(1, static_cast<int>(openSource.count(QStringLiteral("initMlvObjectWithClip( fileName.toUtf8().data(), mlvOpenMode, &mlvErr, mlvErrMsg );"))));
    ASSERT_EQ(1, static_cast<int>(openSource.count(QStringLiteral("initMlvObjectWithClip( fileName.toLatin1().data(), mlvOpenMode, &mlvErr, mlvErrMsg );"))));
    ASSERT_TRUE(openSource.indexOf(QStringLiteral("#ifdef Q_OS_UNIX")) < openSource.indexOf(QStringLiteral("fileName.toUtf8()")));

    for (const QString &name : names) {
        const QString path = base + QStringLiteral("/") + name;
        QFile wide(path);
        if (wide.open(QIODevice::WriteOnly)) {
            wide.write("w", 1);
            wide.close();
        }
        if (FILE *narrow = std::fopen(openerBytes(path).constData(), "ab")) std::fclose(narrow);
    }

    auto narrowIdentity = [&openerBytes](const QString &path) -> QString {
        FILE *opened = std::fopen(openerBytes(path).constData(), "rb");
        if (!opened) return QString();
#ifdef Q_OS_WIN
        const HANDLE handle = reinterpret_cast<HANDLE>(_get_osfhandle(_fileno(opened)));
        BY_HANDLE_FILE_INFORMATION info;
        const BOOL ok = handle != INVALID_HANDLE_VALUE && GetFileInformationByHandle(handle, &info);
        std::fclose(opened);
        if (!ok) return QString();
        return QStringLiteral("file-id:%1:%2%3").arg(info.dwVolumeSerialNumber, 8, 16, QLatin1Char('0'))
            .arg(info.nFileIndexHigh, 8, 16, QLatin1Char('0')).arg(info.nFileIndexLow, 8, 16, QLatin1Char('0'));
#else
        struct stat st;
        const int statResult = ::fstat(fileno(opened), &st);
        std::fclose(opened);
        if (statResult != 0) return QString();
        return QStringLiteral("file-id:%1:%2").arg(static_cast<qulonglong>(st.st_dev)).arg(static_cast<qulonglong>(st.st_ino));
#endif
    };

    int checked = 0;
    int opened = 0;
    int divergent = 0;
    int wrong = 0;
    for (const QString &name : names) {
        const QString path = base + QStringLiteral("/") + name;
        const QString expected = narrowIdentity(path);
        const QString key = fpmClipKey(path);
        if (expected.isEmpty()) {
            if (key.startsWith(QStringLiteral("file-id:"))) ++wrong;
        } else {
            ++opened;
            if (key != expected) ++wrong;
        }
#ifdef Q_OS_WIN
        if (QString::fromLocal8Bit(name.toLatin1()) != name) ++divergent;
#endif
        ++checked;
    }
    ASSERT_EQ(static_cast<int>(names.size()), checked);
    ASSERT_TRUE(opened > 0);
#ifdef Q_OS_WIN
    ASSERT_TRUE(divergent > 0);   // the sweep holds names whose narrow bytes name another file (or none)
#endif
    ASSERT_EQ(0, wrong);
}

// PR1140-FPM-DIALOG-CANCEL-CLEANUP-1 r7 (adversary c918ce8b A1): a retirement outside an editor clip open (a clip free in
// the preview open, the import route, Windows delete, the reopen after a deletion; a session clear) released the batch
// hold at once, before the new clip's check started, and dispatched a job through the gap. Every clip free and session
// clear now opens a gap that holds dispatch; it ends when the new clip's check has started (or found no decision is
// owed), or when the event loop is about to block at the top level (no nested event loop and no editor open under way),
// never on a timer inside a nested pump. A3: the verification is given the map state and the map writers change it.
TEST(FpmDialogWiring, R7AClipFreeHoldsDispatchUntilTheNewClipsCheckOrTopLevelIdle)
{
    const QString source = fpmReadRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QStringList freeLines = fpmCodeLines(fpmFunctionBody(source, QStringLiteral("bool MainWindow::freeActiveMlvObjectAfterLifecycleBarrier(")));
    const int freeRetire = freeLines.indexOf(QStringLiteral("retireFpmRequest();"));
    ASSERT_TRUE(freeRetire > 0);
    ASSERT_EQ(std::string("beginFpmClipFreeGap();"), freeLines[freeRetire - 1].toStdString());
    const QStringList session = fpmCodeLines(fpmFunctionBody(source, QStringLiteral("void MainWindow::deleteSession()")));
    const int sessionRetire = session.indexOf(QStringLiteral("retireFpmRequest();"));
    ASSERT_TRUE(sessionRetire > 0);
    ASSERT_EQ(std::string("beginFpmClipFreeGap();"), session[sessionRetire - 1].toStdString());
    ASSERT_EQ(2, static_cast<int>(source.count(QStringLiteral("beginFpmClipFreeGap();"))));

    const QStringList held = fpmCodeLines(fpmFunctionBody(source, QStringLiteral("bool MainWindow::fpmDispatchHeld(")));
    ASSERT_TRUE(held.size() > 3);
    ASSERT_EQ(std::string("if( m_fpmClipFreeGap ) return true;"), held[3].toStdString());

    const QStringList begin = fpmCodeLines(fpmFunctionBody(source, QStringLiteral("void MainWindow::beginFpmClipFreeGap(")));
    const QStringList beginExpected = {
        QStringLiteral("void MainWindow::beginFpmClipFreeGap( void )"), QStringLiteral("{"),
        QStringLiteral("if( m_fpmWindowClosing ) return;"),
        QStringLiteral("m_fpmClipFreeGap = true;"),
        QStringLiteral("connect( QAbstractEventDispatcher::instance(), &QAbstractEventDispatcher::aboutToBlock, this, &MainWindow::fpmClipFreeGapIdle, Qt::UniqueConnection );") };
    ASSERT_EQ(beginExpected.join(QLatin1Char('\n')).toStdString(), begin.join(QLatin1Char('\n')).toStdString());
    const QStringList end = fpmCodeLines(fpmFunctionBody(source, QStringLiteral("void MainWindow::endFpmClipFreeGap(")));
    const QStringList endExpected = {
        QStringLiteral("void MainWindow::endFpmClipFreeGap( void )"), QStringLiteral("{"),
        QStringLiteral("if( !m_fpmClipFreeGap ) return;"),
        QStringLiteral("m_fpmClipFreeGap = false;"),
        QStringLiteral("fpmDecisionReleased();") };
    ASSERT_EQ(endExpected.join(QLatin1Char('\n')).toStdString(), end.join(QLatin1Char('\n')).toStdString());
    const QStringList idle = fpmCodeLines(fpmFunctionBody(source, QStringLiteral("void MainWindow::fpmClipFreeGapIdle(")));
    const QStringList idleExpected = {
        QStringLiteral("void MainWindow::fpmClipFreeGapIdle( void )"), QStringLiteral("{"),
        QStringLiteral("if( !m_fpmClipFreeGap || m_fpmClipOpenHold > 0 || m_smokeEventWaitInFlight ) return;"),
        QStringLiteral("if( QThread::currentThread()->loopLevel() > 1 ) return;"),
        QStringLiteral("endFpmClipFreeGap();") };
    ASSERT_EQ(idleExpected.join(QLatin1Char('\n')).toStdString(), idle.join(QLatin1Char('\n')).toStdString());

    // The new clip's check ends the gap after its own retirement, on each way out of the function: no map needed, the
    // map is installed, or its availability check started (the request is pending, so dispatch stays held).
    const QString check = fpmFunctionBody(source, QStringLiteral("void MainWindow::focusPixelCheckAndInstallation()"));
    ASSERT_EQ(3, static_cast<int>(check.count(QStringLiteral("endFpmClipFreeGap();"))));
    ASSERT_TRUE(check.indexOf(QStringLiteral("endFpmClipFreeGap();")) > check.indexOf(QStringLiteral("retireFpmRequest();")));
    ASSERT_TRUE(check.lastIndexOf(QStringLiteral("endFpmClipFreeGap();")) > check.indexOf(QStringLiteral("m_pFpmManager->checkMapAvailabilityAsync( targetMlv );")));
    const QString header = fpmReadRepoFile(QStringLiteral("platform/qt/MainWindow.h"));
    ASSERT_TRUE(header.contains(QStringLiteral("bool m_fpmClipFreeGap = false;")));
    // The one nested pump that blocks at loop level 1 (so the dispatcher signals aboutToBlock inside it) is the gui-smoke
    // event wait, which is in flight (m_smokeEventWaitInFlight) for its whole dispatch; the idle end skips it.
    ASSERT_EQ(1, static_cast<int>(source.count(QStringLiteral("QEventLoop::WaitForMoreEvents )"))));
    const QString smokeWait = fpmFunctionBody(source, QStringLiteral("void MainWindow::waitGuiThreadForSmokeEvents("));
    const int smokeBlocks = smokeWait.indexOf(QStringLiteral("qApp->processEvents( QEventLoop::AllEvents | QEventLoop::WaitForMoreEvents );"));
    ASSERT_TRUE(smokeBlocks > smokeWait.indexOf(QStringLiteral("m_smokeEventWaitInFlight = &wait;")));
    ASSERT_TRUE(smokeWait.indexOf(QStringLiteral("m_smokeEventWaitInFlight = &wait;")) > 0);

    // A3: the window gives the batch manager the map state; every map writer changes it.
    const QString batch = fpmFunctionBody(source, QStringLiteral("void MainWindow::showBatchQueue("));
    ASSERT_TRUE(batch.contains(QStringLiteral("m_pBatchManager->setMapStateGeneration( []() { return fpmMapStateFingerprint(); } );")));
    const QString installer = fpmReadRepoFile(QStringLiteral("platform/qt/FpmInstaller.h"));
    // r10 fix iteration 1 (adversary 3f01d227 A3): both installs count through fpmInstallSequenceSettle
    ASSERT_EQ(1, static_cast<int>(installer.count(QStringLiteral("fpmMapStateChanged();"))));
    ASSERT_EQ(3, static_cast<int>(installer.count(QStringLiteral("fpmInstallSequenceSettle( "))));
    const QString fpmManager = fpmReadRepoFile(QStringLiteral("platform/qt/FocusPixelMapManager.cpp"));
    // r10 (adversary 17fcbe38 A6): only a download that wrote a map counts; a failed or abandoned one changes the state
    // only through the bytes it left on disk, which the fingerprint reads. r11 (adversary d79713ec A5): it is counted
    // once, in the download's save under the lock (fpmInstallSequenceSettle), so the manager itself counts nothing
    ASSERT_EQ(0, static_cast<int>(fpmManager.count(QStringLiteral("fpmMapStateChanged();"))));
    const QStringList finished = fpmCodeLines(fpmFunctionBody(fpmManager, QStringLiteral("void FocusPixelMapManager::onDownloadsFinished(")));
    ASSERT_TRUE(finished.indexOf(QStringLiteral("m_timeoutTimer.stop();")) > 0);
    ASSERT_TRUE(finished.contains(QStringLiteral("if( manager->mapsSaved() > m_mapsSavedBefore ) ++m_installedCount;")));
}

// PR1140-FPM-DIALOG-CANCEL-CLEANUP-1 r8 (adversary a4af68d1 A5): the loaded clip's key was recomputed from its path at
// check time, so a path that names another file after the open (a symlink retargeted, a file replaced) keyed that other
// file while the check used the open clip's metadata. The key is taken at open time from the file the opener holds
// open: a path that names another file later does not change it. With no file held open (a DNG folder) it is the
// path's key.
TEST(FpmAsync, R8OpenClipKeyFollowsTheOpenFileNotThePath)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString pathA = dir.filePath(QStringLiteral("a.mlv"));
    const QString pathB = dir.filePath(QStringLiteral("b.mlv"));
    for (const QString &p : { pathA, pathB }) {
        QFile f(p);
        ASSERT_TRUE(f.open(QIODevice::WriteOnly));
        f.write(p.toUtf8());
    }
    const QString keyA = fpmClipKey(pathA);
    const QString keyB = fpmClipKey(pathB);
    ASSERT_TRUE(keyA.startsWith(QStringLiteral("file-id:")));
    ASSERT_TRUE(keyB.startsWith(QStringLiteral("file-id:")));
    ASSERT_TRUE(keyA != keyB);

    FILE *openA = std::fopen(QFile::encodeName(pathA).constData(), "rb");
    ASSERT_TRUE(openA != nullptr);
    const QString atOpen = fpmOpenedClipKey(openA, pathA);
    const QString pathNowNamesB = fpmOpenedClipKey(openA, pathB);   // the path names another file after the open
    std::fclose(openA);
    ASSERT_EQ(keyA.toStdString(), atOpen.toStdString());
    ASSERT_EQ(keyA.toStdString(), pathNowNamesB.toStdString());

#ifndef Q_OS_WIN
    // The cited shape: a symlink opened, then retargeted to another clip before the check.
    const QString link = dir.filePath(QStringLiteral("open.mlv"));
    ASSERT_EQ(0, ::symlink(QFile::encodeName(pathA).constData(), QFile::encodeName(link).constData()));
    FILE *openLink = std::fopen(QFile::encodeName(link).constData(), "rb");
    ASSERT_TRUE(openLink != nullptr);
    ASSERT_TRUE(QFile::remove(link));
    ASSERT_EQ(0, ::symlink(QFile::encodeName(pathB).constData(), QFile::encodeName(link).constData()));
    const QString retargeted = fpmOpenedClipKey(openLink, link);
    std::fclose(openLink);
    ASSERT_EQ(keyB.toStdString(), fpmClipKey(link).toStdString());
    ASSERT_EQ(keyA.toStdString(), retargeted.toStdString());
#endif

    // No file held open (a DNG folder clip): the path's key.
    ASSERT_EQ(keyB.toStdString(), fpmOpenedClipKey(nullptr, pathB).toStdString());
    ASSERT_TRUE(fpmOpenedClipKey(nullptr, QString()).isEmpty());
}

// r8 (adversary a4af68d1 A5): both clip opens record the key of the file they hold open, right after the clip's name,
// and the check, its retirement and the resume read that key; no site keys the loaded clip from its path again.
TEST(FpmDialogWiring, R8TheLoadedClipKeyIsTakenAtOpenFromTheOpenFile)
{
    const QString source = fpmReadRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString opened = QStringLiteral("m_loadedClipFileName = fileName;\n    markClipOpenSucceeded();\n"
        "    m_loadedClipKey = fpmOpenedClipKey( m_pMlvObject->file ? m_pMlvObject->file[0] : nullptr, fileName );");
    ASSERT_EQ(2, static_cast<int>(source.count(opened)));
    ASSERT_EQ(2, static_cast<int>(source.count(QStringLiteral("m_loadedClipFileName = fileName;"))));
    ASSERT_EQ(0, static_cast<int>(source.count(QStringLiteral("fpmClipKey( m_loadedClipFileName )"))));

    const QString check = fpmFunctionBody(source, QStringLiteral("void MainWindow::focusPixelCheckAndInstallation()"));
    ASSERT_EQ(0, static_cast<int>(check.count(QStringLiteral("fpmClipKey("))));
    ASSERT_EQ(2, static_cast<int>(check.count(QStringLiteral("m_fpmUndecidedClips.remove( m_loadedClipKey );"))));
    ASSERT_EQ(1, static_cast<int>(check.count(QStringLiteral("m_fpmRequestClipPath = m_loadedClipKey;"))));
    const QString resume = fpmFunctionBody(source, QStringLiteral("void MainWindow::resumeFpmDecisionIfUndecided("));
    ASSERT_TRUE(resume.contains(QStringLiteral("m_fpmUndecidedClips.contains( m_loadedClipKey )")));

    const QString header = fpmReadRepoFile(QStringLiteral("platform/qt/MainWindow.h"));
    ASSERT_TRUE(header.contains(QStringLiteral("QString m_loadedClipKey;")));
}

// PR1140-FPM-DIALOG-CANCEL-CLEANUP-1 r10 (adversary 17fcbe38 A5): the export preparation and the final gate look at the
// file a queued job's path names before the batch starts; the job's own open, later, can hold another file (the path
// retargeted while an earlier job exported). The export looks at the file the open holds (m_loadedClipKey, taken at the
// open) right after the open and before anything is applied or rendered, and a file whose decision is open is skipped
// as a job that was not exported.
TEST(FpmDialogWiring, R10AnExportJobLooksAtTheFileItsOpenHolds)
{
    const QString source = fpmReadRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString handler = fpmFunctionBody(source, QStringLiteral("void MainWindow::exportHandler( void )"));
    ASSERT_FALSE(handler.isEmpty());
    const int open = handler.indexOf(QStringLiteral("const int openResult = openMlv( m_exportQueue.first()->fileName() );"));
    const int look = handler.indexOf(QStringLiteral("if( m_fpmUndecidedClips.contains( m_loadedClipKey ) )"));
    const int applied = handler.indexOf(QStringLiteral("setSliders( m_exportQueue.first(), false );"));
    ASSERT_TRUE(open > 0);
    ASSERT_TRUE(look > open);
    ASSERT_TRUE(applied > look);
    const QString skipped = handler.mid(look, applied - look);
    ASSERT_TRUE(skipped.contains(QStringLiteral("emit exportReady();\n            return;")));
    ASSERT_EQ(1, static_cast<int>(handler.count(QStringLiteral("m_fpmUndecidedClips.contains( m_loadedClipKey )"))));
}

// r10 fix iteration 1 (adversary 3f01d227 A1, A4, A8): a downloaded map is written as a manual install is, under the map
// state lock after the install sequence moved; a worker's persisted failure is removed and revoked again on the GUI thread
// only under the lock with the start's maps; the map look reads a bounded number of bytes of each map.
TEST(FpmDialogWiring, R10BDownloadsCompletionsAndTheLookFollowTheLock)
{
    const QString download = fpmReadRepoFile(QStringLiteral("platform/qt/DownloadManager.cpp"));
    const QStringList save = fpmCodeLines(fpmFunctionBody(download, QStringLiteral("bool DownloadManager::saveToDisk(")));
    // r10 fix iteration 2 (adversary 8dd66fc2 A3): the download's completion runs on the event loop and has its own
    // deadline, so it does not wait for another holder (0 ms)
    // r13 (adversary 0616f786 A6): and only a map save takes it
    const int lock = save.indexOf(QStringLiteral("if (isMap) hold.reset(new FpmMapStateLock(0));"));
    const int advance = save.indexOf(QStringLiteral("if (isMap && (!hold->held() || !fpmInstallSequenceAdvance(&sequenceBefore))) {"));
    ASSERT_EQ(1, static_cast<int>(download.count(QStringLiteral("FpmMapStateLock("))));
    const int write = save.indexOf(QStringLiteral("const bool written = writeAtomically(filename, bytes);"));
    const int settle = save.indexOf(QStringLiteral("if (isMap) fpmInstallSequenceSettle(written, sequenceBefore);"));
    ASSERT_TRUE(lock > 0);
    ASSERT_TRUE(advance > lock);
    ASSERT_TRUE(write > advance);
    ASSERT_TRUE(settle == write + 1);
    ASSERT_EQ(1, static_cast<int>(download.count(QStringLiteral("writeAtomically("))));

    const QString manager = fpmReadRepoFile(QStringLiteral("platform/qt/BatchManager.cpp"));
    ASSERT_EQ(2, static_cast<int>(manager.count(QStringLiteral("invalidateProofOnPersistedFailure( res->error );"))));
    const QStringList persisted = fpmCodeLines(fpmFunctionBody(manager, QStringLiteral("void BatchManager::invalidateProofOnPersistedFailure(")));
    ASSERT_TRUE(persisted.size() > 5);
    ASSERT_EQ(std::string("const FpmMapStateLock mapsHeld;"), persisted[2].toStdString());
    ASSERT_EQ(std::string("if( !mapsHeld.held() || proofMapsChanged() )"), persisted[3].toStdString());
    ASSERT_TRUE(persisted.indexOf(QStringLiteral("reflectPersistedRevocation( reason );")) < persisted.indexOf(QStringLiteral("invalidateGpuProofOnFailure( reason );")));

    const QString installer = fpmReadRepoFile(QStringLiteral("platform/qt/FpmInstaller.h"));
    // r11 (adversary d79713ec A6): one byte past the cap is read, so a longer map is told apart from one at the cap
    ASSERT_TRUE(installer.contains(QStringLiteral("const QByteArray head = bytes.read( kFpmFingerprintByteCap + 1 );")));
    ASSERT_TRUE(installer.contains(QStringLiteral("constexpr qint64 kFpmFingerprintByteCap = 4 * 1024 * 1024;")));
    ASSERT_EQ(0, static_cast<int>(installer.count(QStringLiteral("hash.addData( &bytes );"))));
}

// r11 (adversary d79713ec A2): the lock's constructor decides held only through fpmMapStateLockTaken, and no lock error
// (PermissionError included) stands in for a lock taken.
TEST(FpmDialogWiring, R11ALockIsHeldOnlyWhenTaken)
{
    const QString installer = fpmReadRepoFile(QStringLiteral("platform/qt/FpmInstaller.h"));
    ASSERT_TRUE(installer.contains(QStringLiteral("s.held = fpmMapStateLockTaken( false, s.file->error() );")));
    ASSERT_EQ(0, static_cast<int>(installer.count(QStringLiteral("== QLockFile::PermissionError"))));
    // r11 (adversary d79713ec A1): this process's hold is bounded by the same wait
    // r11 fix iteration 1 (adversary c551d834 A2, A3): a standard timed mutex (no Qt 5.14 QRecursiveMutex), and the
    // other processes' hold waits only for what is left of the one deadline
    ASSERT_TRUE(installer.contains(QStringLiteral("m_owns = s.mutex.try_lock_for( std::chrono::milliseconds( waitMs ) );")));
    // r12 (adversary 0616f786 A3): ... and a positive deadline already spent makes no attempt. r14 (adversary 475c6a5b A4):
    // spent as read again at the attempt itself, which is given only what is left then (behavior swept by
    // GpuExportProof.R14AOneDeadlineIsReadAgainAtTheAttempt)
    ASSERT_TRUE(installer.contains(QStringLiteral("s.held = !spentAtAttempt && s.file->tryLock( static_cast<int>( attemptWaitMs ) );")));
    ASSERT_TRUE(installer.contains(QStringLiteral("const bool spentAtAttempt = deadlineSpent || ( waitMs > 0 && attemptLeftNs <= 0 );")));
    ASSERT_EQ(0, static_cast<int>(installer.count(QStringLiteral("s.file->tryLock( static_cast<int>( fileWaitMs ) )"))));
    ASSERT_EQ(0, static_cast<int>(installer.count(QStringLiteral("QRecursiveMutex"))));
    ASSERT_EQ(0, static_cast<int>(installer.count(QStringLiteral("s.mutex.lock();"))));
}

// PR1140-FPM-DIALOG-CANCEL-CLEANUP-1 r13 (adversary 1e3caeb0 A7): no verification look runs before its map lock is known
// held. Another app can hold the lock with a provisional install sequence it later rolls back, so a look without the lock
// reports maps changed for an install that changed nothing. The comparison worker's final look and finishProof's look come
// after held() (they short-circuit on it), as every other look site in BatchManager does (each reads held() first).
TEST(FpmDialogWiring, R13ANoLookBeforeTheLockIsHeld)
{
    const QString manager = fpmReadRepoFile(QStringLiteral("platform/qt/BatchManager.cpp"));
    const QStringList finish = fpmCodeLines(fpmFunctionBody(manager, QStringLiteral("void BatchManager::finishProof(")));
    ASSERT_TRUE(finish.size() > 6);
    const int finishLook = finish.indexOf(QStringLiteral("if( record && mapsHeld->held() && proofMapsChanged() )   /* r7 fix iteration 1 (adversary a4af68d1 A2, A4): a cancellation; r13 (adversary 1e3caeb0 A7): only a held look */"));
    ASSERT_EQ(5, finishLook);
    ASSERT_EQ(0, static_cast<int>(manager.count(QStringLiteral("if( record && proofMapsChanged() )"))));
    const QString worker = QStringLiteral("if( mapsHeld.held() && mapState && mapState() != startMapState )   /* r13 (adversary 1e3caeb0 A7): only a held look */");
    ASSERT_EQ(1, static_cast<int>(manager.count(worker)));
    const int workerLock = manager.indexOf(QStringLiteral("/* r7 fix iteration 1 (adversary a4af68d1 A2): the two renders ran under other maps"));
    ASSERT_TRUE(workerLock > 0);
    ASSERT_TRUE(manager.indexOf(worker) > workerLock);
    // the one other bare worker look (the setup revocation's) runs after its own held() check returned
    ASSERT_EQ(1, static_cast<int>(manager.count(QStringLiteral("if( mapState && mapState() != startMapState )"))));
}

// PR1140-FPM-DIALOG-CANCEL-CLEANUP-1 r13 (adversary 0616f786 A4): both proof renders launch against the state the last
// look saw. One map state lock is held from that look (verifyProofHeld, whose own lock nests in it) through the launch
// (m_pool.start), so an install by another process lands either before the look (which cancels the launch) or after the
// launch (which a later checkpoint cancels); none lands between the two. Both launches, the CPU's and the GPU's.
TEST(FpmDialogWiring, R13BEachProofLaunchIsUnderTheLookLock)
{
    const QString manager = fpmReadRepoFile(QStringLiteral("platform/qt/BatchManager.cpp"));
    const QString hold = QStringLiteral("const FpmMapStateLock launchHeld;   /* r13 (adversary 0616f786 A4): from the look through the launch */");
    ASSERT_EQ(2, static_cast<int>(manager.count(hold)));
    const QStringList launches = { QStringLiteral("if( !m_pool.start( QLatin1String( kProofCpuId ), m_proofRun.cpuJobFile"),
                                   QStringLiteral("if( !m_pool.start( QLatin1String( kProofGpuId ), m_proofRun.gpuJobFile") };
    int from = 0;
    for (const QString &launch : launches) {
        const int held = manager.indexOf(hold, from);
        const int look = manager.indexOf(QStringLiteral("if( verifyProofHeld() ) return;"), held);
        const int start = manager.indexOf(launch, look);
        ASSERT_TRUE(held > 0);
        ASSERT_TRUE(look > held);
        ASSERT_TRUE(start > look);
        // the look is the next statement after the hold, and nothing between the look and the launch leaves its scope
        ASSERT_TRUE(manager.mid(held + hold.size(), look - held - hold.size()).trimmed().isEmpty());
        ASSERT_FALSE(manager.mid(look, start - look).contains(QLatin1Char('}')));
        from = start;
    }
}

#include "test_focus_pixel_map_async.moc"
