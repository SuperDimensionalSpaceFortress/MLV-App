#include "../common/minitest.h"
#include "../common/repo_paths.h"
#include "../../platform/qt/FocusPixelMapManager.h"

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
        QStringLiteral("void MainWindow::retireFpmRequest()"), QStringLiteral("{"), QStringLiteral("++m_fpmRequestSerial;"),
        QStringLiteral("closeFpmStatusDialog();"), QStringLiteral("if( !m_pFpmManager ) return;"),
        QStringLiteral("m_pFpmManager->cancel();"), QStringLiteral("m_pFpmManager->disconnect( this );") };
    ASSERT_EQ(expected.join(QLatin1Char('\n')).toStdString(), retire.join(QLatin1Char('\n')).toStdString());

    // Adversary 3d9d3918 A1 / A3: a new clip request (also for a clip that needs no map) and a session clear retire
    // the request before anything else, and so does teardown.
    const char *firstStatementSites[] = { "void MainWindow::focusPixelCheckAndInstallation()", "void MainWindow::deleteSession()" };
    for (const char *site : firstStatementSites) {
        const QStringList code = fpmCodeLines(fpmFunctionBody(source, QString::fromLatin1(site)));
        ASSERT_TRUE(code.size() > 2);
        ASSERT_EQ(std::string("retireFpmRequest();"), code[2].toStdString());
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
            ASSERT_EQ(std::string("closeFpmStatusDialog();"), lines[i - 3].toStdString());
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
    ASSERT_TRUE(body.contains(QStringLiteral("if( !success || !available || !fpmRequestCurrent( requestSerial, clipGeneration, targetMlv ) )")));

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
    const int reopenAt = lambda.indexOf(QStringLiteral("else showFileInEditor( SESSION_ACTIVE_CLIP_ROW );"));
    ASSERT_TRUE(reopenAt > 4);
    ASSERT_EQ(std::string("if( clipHeld ) scheduleClipReopenRetry( SESSION_ACTIVE_CLIP_ROW, m_clipOpenGeneration, 0 );"),
              lambda[reopenAt - 1].toStdString());
    ASSERT_EQ(std::string("|| m_lookAssistPump.sessionOpen();"), lambda[reopenAt - 2].toStdString());
    ASSERT_EQ(std::string("const bool clipHeld = m_exportInProgress || QApplication::activeModalWidget() != nullptr"),
              lambda[reopenAt - 3].toStdString());
    ASSERT_EQ(std::string("if( fpmRequestCurrent( requestSerial, clipGeneration, targetMlv ) )"), lambda[reopenAt - 5].toStdString());
    ASSERT_EQ(1, static_cast<int>(body.count(QStringLiteral("showFileInEditor("))));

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

#include "test_focus_pixel_map_async.moc"
