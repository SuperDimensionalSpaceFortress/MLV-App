// FOCUS-MAP-CATALOG-FOLDER-MISMATCH-1: the program folder, where the pixel maps are kept, is the folder that the app enters
// at the start, also when its path has letters outside Latin-1. The list of maps lives in memory only.
// In every row here W is the folder the app was started from and P stands for its program folder.
#include "../common/minitest.h"
#include "../common/repo_paths.h"
#include "../../platform/qt/FocusPixelMapManager.h"
#include "../../platform/qt/ProgramFolder.h"

#include <QByteArray>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMap>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QRegularExpression>
#include <QSettings>
#include <QTemporaryDir>
#include <QTimer>
#include <QUrl>

#include <cstdio>
#include <cstring>
#include <memory>

#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace {

const char kMapName[] = "80000285_1808x1190.fpm";

// Declare it after the temporary folders: a folder that is still the working folder cannot be removed.
class ScopedFolder
{
public:
    explicit ScopedFolder(const QString &path) : m_previous(QDir::currentPath()) { QDir::setCurrent(path); }
    ~ScopedFolder() { QDir::setCurrent(m_previous); }

private:
    QString m_previous;
};

// Answers on a later turn of the event loop, as a network does.
class MapReply : public QNetworkReply
{
public:
    MapReply(const QNetworkRequest &request, bool known, const QByteArray &payload, QObject *parent)
        : QNetworkReply(parent), m_payload(payload)
    {
        setRequest(request);
        setUrl(request.url());
        setOperation(QNetworkAccessManager::GetOperation);
        open(QIODevice::ReadOnly);
        QTimer::singleShot(0, this, [this, known]() {
            if (isFinished()) return;
            if (known) setAttribute(QNetworkRequest::HttpStatusCodeAttribute, 200);
            else setError(QNetworkReply::ContentNotFoundError, QStringLiteral("no such address"));
            setFinished(true);
            emit finished();
        });
    }
    void comesFrom(const QUrl &address) { setUrl(address); }   // as after a redirect
    void abort() override
    {
        if (isFinished()) return;
        setError(QNetworkReply::OperationCanceledError, QStringLiteral("aborted"));
        setFinished(true);
        emit finished();
    }
    qint64 bytesAvailable() const override { return m_payload.size() - m_pos + QIODevice::bytesAvailable(); }
    bool isSequential() const override { return true; }

protected:
    qint64 readData(char *data, qint64 maxSize) override
    {
        const qint64 n = qMin(static_cast<qint64>(m_payload.size()) - m_pos, maxSize);
        if (n <= 0) return -1;
        std::memcpy(data, m_payload.constData() + m_pos, static_cast<size_t>(n));
        m_pos += n;
        return n;
    }

private:
    QByteArray m_payload;
    qint64 m_pos = 0;
};

class MapNetwork : public QNetworkAccessManager
{
public:
    QMap<QString, QByteArray> answers;   // by the last part of the address
    QMap<QString, QUrl> movedTo;         // the answer to that name comes from another address
    QStringList asked;

protected:
    QNetworkReply *createRequest(Operation, const QNetworkRequest &request, QIODevice *) override
    {
        const QString name = QFileInfo(request.url().path()).fileName();
        asked.append(name);
        auto *reply = new MapReply(request, answers.contains(name), answers.value(name), this);
        if (movedTo.contains(name)) reply->comesFrom(movedTo.value(name));
        return reply;
    }
};

// The sha that the list gives for a file, as git counts it.
QByteArray blobSha(const QByteArray &bytes)
{
    QCryptographicHash hash(QCryptographicHash::Sha1);
    hash.addData(QByteArray("blob ") + QByteArray::number(bytes.size()) + '\0');
    hash.addData(bytes);
    return hash.result().toHex();
}

QByteArray listWith(const QString &name, const QByteArray &map = QByteArray())
{
    QJsonObject entry;
    entry.insert(QStringLiteral("name"), name);
    entry.insert(QStringLiteral("sha"), QString::fromLatin1(blobSha(map)));
    entry.insert(QStringLiteral("download_url"), QStringLiteral("https://example.invalid/maps/") + name);
    return QJsonDocument(QJsonArray{ entry }).toJson();
}

std::unique_ptr<mlvObject_t> clip()
{
    std::unique_ptr<mlvObject_t> video(new mlvObject_t());
    video->IDNT.cameraModel = 0x80000285;
    video->RAWI.raw_info.width = 1808;
    video->RAWI.raw_info.height = 1190;
    return video;
}

void put(const QString &path, const QByteArray &bytes)
{
    QFile file(path);
    ASSERT_TRUE(file.open(QIODevice::WriteOnly));
    ASSERT_TRUE(file.write(bytes) == bytes.size());
}

QByteArray bytesOf(const QString &path)
{
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray("(no file)");
}

QStringList filesIn(const QString &folder)
{
    return QDir(folder).entryList(QDir::Files | QDir::Hidden, QDir::Name);
}

bool workingFolderIs(const QString &folder)
{
    const QString there = QFileInfo(folder).canonicalFilePath();
    return !there.isEmpty() && QDir::current().canonicalPath() == there;
}

QString subFolder(const QTemporaryDir &parent, const QString &name)
{
    ASSERT_TRUE(parent.isValid());
    ASSERT_TRUE(QDir(parent.path()).mkdir(name));
    return parent.filePath(name);
}

QString outsideLatin1() { return QString(QChar(0x4E2D)) + QChar(0x6587); }

} // namespace

TEST(ProgramFolder, EntersAFolderWithChineseLetters)
{
    QTemporaryDir w, parent;
    ASSERT_TRUE(w.isValid());
    const QString p = subFolder(parent, outsideLatin1());
    ScopedFolder start(w.path());

    ASSERT_TRUE(enterProgramFolder(p).entered);
    ASSERT_TRUE(workingFolderIs(p));
}

TEST(ProgramFolder, EntersAFolderWithPolishLetters)
{
    QTemporaryDir w, parent;
    ASSERT_TRUE(w.isValid());
    const QString p = subFolder(parent, QString(QChar(0x017B)) + QChar(0x00F3) + QChar(0x0142) + QChar(0x0077));
    ScopedFolder start(w.path());

    ASSERT_TRUE(enterProgramFolder(p).entered);
    ASSERT_TRUE(workingFolderIs(p));
}

// On Windows with a Western code page the old call works here too, so there this row is a control and proves no repair.
TEST(ProgramFolder, EntersAFolderWithAGermanUmlaut)
{
    QTemporaryDir w, parent;
    ASSERT_TRUE(w.isValid());
    const QString p = subFolder(parent, QString(QChar(0x00FC)));
    ScopedFolder start(w.path());

    const bool oldCall = ::chdir(p.toLatin1().constData()) == 0 && workingFolderIs(p);
    std::printf("control: the old call alone %s a folder named U+00FC on this system\n", oldCall ? "enters" : "does not enter");
    ASSERT_TRUE(QDir::setCurrent(w.path()));

    ASSERT_TRUE(enterProgramFolder(p).entered);
    ASSERT_TRUE(workingFolderIs(p));
}

// The rows of the maps that older versions used from the start folder. They guard the repair against a fault that it would
// bring by itself, and are no proof of the defect.
TEST(ProgramFolder, MapsOfTheStartFolderComeAlong)
{
    QTemporaryDir w, parent;
    ASSERT_TRUE(w.isValid());
    const QString p = subFolder(parent, outsideLatin1());
    put(w.filePath(QStringLiteral("80000285_1808x1190.bpm")), "1 2\n");
    put(w.filePath(QLatin1String(kMapName)), "3 4\n");
    put(w.filePath(QStringLiteral("80000285_1808x1190.fpm.txt")), "5 6\n");
    put(w.filePath(QStringLiteral("pixel_maps")), "[]");
    const QStringList before = filesIn(w.path());
    ScopedFolder start(w.path());

    const ProgramFolderEntry entry = enterProgramFolder(p);
    ASSERT_TRUE(entry.entered);
    ASSERT_TRUE(workingFolderIs(p));
    ASSERT_TRUE(entry.differing.isEmpty() && entry.notCopied.isEmpty());
    ASSERT_TRUE(filesIn(p) == QStringList({ QStringLiteral("80000285_1808x1190.bpm"), QLatin1String(kMapName) }));
    ASSERT_TRUE(bytesOf(p + QStringLiteral("/80000285_1808x1190.bpm")) == "1 2\n");
    ASSERT_TRUE(bytesOf(p + '/' + QLatin1String(kMapName)) == "3 4\n");
    ASSERT_TRUE(filesIn(w.path()) == before);
    ASSERT_TRUE(bytesOf(w.filePath(QLatin1String(kMapName))) == "3 4\n");
}

TEST(ProgramFolder, AMapThatDiffersIsReportedAndKept)
{
    QTemporaryDir w, parent;
    ASSERT_TRUE(w.isValid());
    const QString p = subFolder(parent, outsideLatin1());
    put(w.filePath(QLatin1String(kMapName)), "3 4\n");
    put(p + '/' + QLatin1String(kMapName), "7 8\n");
    put(w.filePath(QStringLiteral("80000285_1808x1190.bpm")), "1 2\n");
    put(p + QStringLiteral("/80000285_1808x1190.bpm"), "1 2\n");
    ScopedFolder start(w.path());

    const ProgramFolderEntry entry = enterProgramFolder(p);
    ASSERT_TRUE(entry.entered);
    ASSERT_TRUE(workingFolderIs(p));
    ASSERT_TRUE(entry.differing == QStringList(QLatin1String(kMapName)));
    ASSERT_TRUE(entry.notCopied.isEmpty());
    ASSERT_TRUE(QFileInfo(entry.from).canonicalFilePath() == QFileInfo(w.path()).canonicalFilePath());
    ASSERT_TRUE(bytesOf(p + '/' + QLatin1String(kMapName)) == "7 8\n");
    ASSERT_TRUE(bytesOf(w.filePath(QLatin1String(kMapName))) == "3 4\n");
}

TEST(ProgramFolder, AFolderTheOldCallEntersGetsNoCopy)
{
    QTemporaryDir w, parent;
    ASSERT_TRUE(w.isValid());
    const QString p = subFolder(parent, QStringLiteral("plain"));
    if (p != QString::fromLatin1(p.toLatin1()) || p.toUtf8() != p.toLatin1())
        SKIP_TEST("the folder for temporary files has letters outside ASCII, so the old call has no folder to enter");
    put(w.filePath(QLatin1String(kMapName)), "3 4\n");
    int copies = 0;
    ScopedFolder start(w.path());

    const ProgramFolderEntry entry = enterProgramFolder(p, [&copies](const QString &, const QString &) { ++copies; return true; });
    ASSERT_TRUE(entry.entered);
    ASSERT_TRUE(workingFolderIs(p));
    ASSERT_EQ(0, copies);
    ASSERT_TRUE(filesIn(p).isEmpty());
}

// Started from the program folder itself: the maps are where they belong.
TEST(ProgramFolder, AStartInTheProgramFolderReportsNothing)
{
    QTemporaryDir parent;
    const QString p = subFolder(parent, outsideLatin1());
    put(p + '/' + QLatin1String(kMapName), "3 4\n");
    int copies = 0;
    ScopedFolder start(p);

    const ProgramFolderEntry entry = enterProgramFolder(p, [&copies](const QString &, const QString &) { ++copies; return true; });
    ASSERT_TRUE(entry.entered);
    ASSERT_TRUE(workingFolderIs(p));
    ASSERT_EQ(0, copies);
    ASSERT_TRUE(entry.differing.isEmpty() && entry.notCopied.isEmpty());
}

TEST(ProgramFolder, AFailedCopyKeepsTheFolderWithTheMaps)
{
    QTemporaryDir w, parent;
    ASSERT_TRUE(w.isValid());
    const QString p = subFolder(parent, outsideLatin1());
    put(w.filePath(QStringLiteral("80000285_1808x1190.bpm")), "1 2\n");
    put(w.filePath(QLatin1String(kMapName)), "3 4\n");
    ScopedFolder start(w.path());

    // The first copy works and the second does not.
    const ProgramFolderEntry entry = enterProgramFolder(p, [](const QString &from, const QString &to) {
        return from.endsWith(QStringLiteral(".bpm")) && QFile::copy(from, to);
    });
    ASSERT_FALSE(entry.entered);
    ASSERT_TRUE(workingFolderIs(w.path()));
    ASSERT_TRUE(entry.notCopied == QStringList(QLatin1String(kMapName)));
    ASSERT_TRUE(filesIn(w.path()).size() == 2);
}

TEST(ProgramFolder, AFolderThatIsNotThereIsReported)
{
    QTemporaryDir w;
    ASSERT_TRUE(w.isValid());
    ScopedFolder start(w.path());

    ASSERT_FALSE(enterProgramFolder(w.filePath(outsideLatin1())).entered);
    ASSERT_TRUE(workingFolderIs(w.path()));
}

// A check of the text and no proof of behaviour: the window enters its folder through enterProgramFolder, before setupUi.
TEST(ProgramFolder, TheWindowEntersItBeforeItsGuiIsSetUp)
{
    QFile file(repo_file_path(QStringLiteral("platform/qt/MainWindow.cpp")));
    ASSERT_TRUE(file.open(QIODevice::ReadOnly | QIODevice::Text));
    const QString source = QString::fromUtf8(file.readAll());

    const auto constructor = source.indexOf(QStringLiteral("MainWindow::MainWindow(int &argc, char **argv, QWidget *parent)"));
    ASSERT_TRUE(constructor >= 0);
    const auto enters = source.indexOf(QStringLiteral("enterProgramFolder( QCoreApplication::applicationDirPath()"), constructor);
    const auto setup = source.indexOf(QStringLiteral("ui->setupUi(this);"), constructor);
    ASSERT_TRUE(enters > constructor && setup > enters);
    ASSERT_FALSE(source.contains(QRegularExpression(QStringLiteral("\\bchdir\\s*\\("))));
}

TEST(FocusPixelMapFolder, AMapThatOnlyTheNewListNamesIsAvailable)
{
    QTemporaryDir w, p;
    ASSERT_TRUE(w.isValid() && p.isValid());
    const QByteArray oldList = listWith(QStringLiteral("80000285_1x1.fpm"));
    put(p.filePath(QStringLiteral("pixel_maps")), oldList);
    MapNetwork net;
    net.answers.insert(QStringLiteral("pixel_maps"), listWith(QLatin1String(kMapName)));
    ScopedFolder start(w.path());

    FocusPixelMapManager manager(nullptr, &net, p.path());
    const auto video = clip();
    ASSERT_TRUE(manager.isMapAvailable(video.get()));
    ASSERT_TRUE(filesIn(w.path()).isEmpty());
    ASSERT_TRUE(filesIn(p.path()) == QStringList(QStringLiteral("pixel_maps")));
    ASSERT_TRUE(bytesOf(p.filePath(QStringLiteral("pixel_maps"))) == oldList);
}

TEST(FocusPixelMapFolder, AMapThatOnlyAnOldListNamesIsNotAvailable)
{
    QTemporaryDir w, p;
    ASSERT_TRUE(w.isValid() && p.isValid());
    const QByteArray oldList = listWith(QLatin1String(kMapName));
    put(p.filePath(QStringLiteral("pixel_maps")), oldList);
    MapNetwork net;
    net.answers.insert(QStringLiteral("pixel_maps"), listWith(QStringLiteral("80000285_1x1.fpm")));
    ScopedFolder start(w.path());

    FocusPixelMapManager manager(nullptr, &net, p.path());
    const auto video = clip();
    ASSERT_FALSE(manager.isMapAvailable(video.get()));
    ASSERT_TRUE(filesIn(w.path()).isEmpty());
    ASSERT_TRUE(filesIn(p.path()) == QStringList(QStringLiteral("pixel_maps")));
    ASSERT_TRUE(bytesOf(p.filePath(QStringLiteral("pixel_maps"))) == oldList);
}

// The program folder holds the right list, so that before the repair the row fails for the folder of the map alone.
TEST(FocusPixelMapFolder, ADownloadedMapGoesToTheProgramFolder)
{
    QTemporaryDir w, p;
    ASSERT_TRUE(w.isValid() && p.isValid());
    const QByteArray map("10 20\n");
    const QByteArray list = listWith(QLatin1String(kMapName), map);
    put(p.filePath(QStringLiteral("pixel_maps")), list);
    MapNetwork net;
    net.answers.insert(QStringLiteral("pixel_maps"), list);
    net.answers.insert(QLatin1String(kMapName), map);
    ScopedFolder start(w.path());

    FocusPixelMapManager manager(nullptr, &net, p.path());
    const auto video = clip();
    ASSERT_FALSE(manager.isDownloaded(video.get()));
    ASSERT_TRUE(manager.downloadMap(video.get()));
    ASSERT_TRUE(net.asked == QStringList({ QStringLiteral("pixel_maps"), QLatin1String(kMapName) }));
    ASSERT_TRUE(manager.isDownloaded(video.get()));
    ASSERT_TRUE(bytesOf(p.filePath(QLatin1String(kMapName))) == map);
    ASSERT_FALSE(QFile::exists(w.filePath(QLatin1String(kMapName))));
}

TEST(FocusPixelMapFolder, AnUpdatedMapIsNotOfferedAgain)
{
    QTemporaryDir w, p;
    ASSERT_TRUE(w.isValid() && p.isValid());
    const QByteArray map("10 20\n30 40\n");
    const QByteArray list = listWith(QLatin1String(kMapName), map);
    put(p.filePath(QStringLiteral("pixel_maps")), list);
    put(p.filePath(QLatin1String(kMapName)), "10 20\n");
    MapNetwork net;
    net.answers.insert(QStringLiteral("pixel_maps"), list);
    net.answers.insert(QLatin1String(kMapName), map);
    ScopedFolder start(w.path());

    FocusPixelMapManager manager(nullptr, &net, p.path());
    ASSERT_EQ(1, manager.updateAllMaps(true));
    ASSERT_EQ(1, manager.updateAllMaps(false));
    ASSERT_EQ(0, manager.updateAllMaps(true));
    ASSERT_TRUE(bytesOf(p.filePath(QLatin1String(kMapName))) == map);
    ASSERT_FALSE(QFile::exists(w.filePath(QLatin1String(kMapName))));
}

// Not red before the repair either: there is no canStoreMaps() there.
TEST(FocusPixelMapFolder, WithoutAFolderToSaveInNothingIsAskedOrOffered)
{
    QTemporaryDir w, parent;
    ASSERT_TRUE(w.isValid() && parent.isValid());
    MapNetwork net;
    net.answers.insert(QStringLiteral("pixel_maps"), listWith(QLatin1String(kMapName)));
    ScopedFolder start(w.path());

    FocusPixelMapManager missing(nullptr, &net, parent.filePath(QStringLiteral("not there")));
    ASSERT_FALSE(missing.canStoreMaps());
    ASSERT_EQ(0, missing.updateAllMaps(true));
    ASSERT_EQ(0, missing.updateAllMaps(false));
    ASSERT_TRUE(net.asked.isEmpty());

    FocusPixelMapManager there(nullptr, &net, parent.path());
    ASSERT_TRUE(there.canStoreMaps());
    ASSERT_TRUE(filesIn(parent.path()).isEmpty());
}

// The rows from here on come from the adversary pass on ff7637f5.

// The old decoder asked for the name in small letters. Where the system does not tell the letters apart, that opened this file.
TEST(ProgramFolder, AMapNamedInCapitalsComesAlongWhereItWasUsed)
{
    QTemporaryDir w, parent;
    ASSERT_TRUE(w.isValid());
    const QString p = subFolder(parent, outsideLatin1());
    put(w.filePath(QStringLiteral("80000285_1808X1190.FPM")), "3 4\n");
    put(w.filePath(QStringLiteral("80000285_1808X1190.BPM")), "1 2\n");
    const bool wasUsed = QFile::exists(w.filePath(QLatin1String(kMapName)));
    ScopedFolder start(w.path());

    const ProgramFolderEntry entry = enterProgramFolder(p);
    ASSERT_TRUE(entry.entered);
    ASSERT_TRUE(filesIn(p).size() == (wasUsed ? 2 : 0));
    ASSERT_TRUE(!wasUsed || bytesOf(p + '/' + QLatin1String(kMapName)) == "3 4\n");
}

// Deleting a bad pixel map in the app removes the copy in the program folder. It must not come back at the next start.
TEST(ProgramFolder, AMapDeletedAfterItCameAlongStaysDeleted)
{
    QTemporaryDir w, parent;
    ASSERT_TRUE(w.isValid());
    const QString p = subFolder(parent, outsideLatin1());
    const QString bpm = QStringLiteral("80000285_1808x1190.bpm");
    put(w.filePath(bpm), "1 2\n");
    ScopedFolder start(w.path());

    const ProgramFolderEntry first = enterProgramFolder(p);
    ASSERT_TRUE(first.entered && QFile::exists(p + '/' + bpm));
    ASSERT_EQ(1, static_cast<int>(first.carried.size()));
    ASSERT_TRUE(QFile::remove(p + '/' + bpm));

    ASSERT_TRUE(QDir::setCurrent(w.path()));
    const ProgramFolderEntry next = enterProgramFolder(p, copyPixelMap, first.carried);
    ASSERT_TRUE(next.entered);
    ASSERT_TRUE(filesIn(p).isEmpty());
    ASSERT_TRUE(bytesOf(w.filePath(bpm)) == "1 2\n");

    // Another map under the old name is news again.
    put(w.filePath(bpm), "5 6\n");
    ASSERT_TRUE(QDir::setCurrent(w.path()));
    ASSERT_TRUE(enterProgramFolder(p, copyPixelMap, first.carried).entered);
    ASSERT_TRUE(bytesOf(p + '/' + bpm) == "5 6\n");
}

// Pixels added in the app go to the copy. The file it came from is no conflict then.
TEST(ProgramFolder, AMapEditedAfterItCameAlongIsNotReported)
{
    QTemporaryDir w, parent;
    ASSERT_TRUE(w.isValid());
    const QString p = subFolder(parent, outsideLatin1());
    const QString bpm = QStringLiteral("80000285_1808x1190.bpm");
    put(w.filePath(bpm), "1 2\n");
    ScopedFolder start(w.path());

    const ProgramFolderEntry first = enterProgramFolder(p);
    put(p + '/' + bpm, "1 2\n3 4\n");
    ASSERT_TRUE(QDir::setCurrent(w.path()));
    const ProgramFolderEntry next = enterProgramFolder(p, copyPixelMap, first.carried);
    ASSERT_TRUE(next.entered);
    ASSERT_TRUE(next.differing.isEmpty() && next.notCopied.isEmpty());
    ASSERT_TRUE(bytesOf(p + '/' + bpm) == "1 2\n3 4\n");
}

// A folder under the name of a map is no map: the file that is in use stays in use.
TEST(ProgramFolder, AFolderUnderTheNameOfAMapTakesNothingAway)
{
    QTemporaryDir w, parent;
    ASSERT_TRUE(w.isValid());
    const QString p = subFolder(parent, outsideLatin1());
    put(w.filePath(QLatin1String(kMapName)), "3 4\n");
    ASSERT_TRUE(QDir(p).mkdir(QLatin1String(kMapName)));
    ScopedFolder start(w.path());

    const ProgramFolderEntry entry = enterProgramFolder(p);
    ASSERT_FALSE(entry.entered);
    ASSERT_TRUE(workingFolderIs(w.path()));
    ASSERT_TRUE(entry.notCopied == QStringList(QLatin1String(kMapName)));
    ASSERT_TRUE(entry.differing.isEmpty());

    MapNetwork net;
    FocusPixelMapManager manager(nullptr, &net, p);
    ASSERT_FALSE(manager.isDownloaded(clip().get()));
}

// While a map that could not be copied keeps the old folder in use, a new map in the program folder would not be used.
TEST(FocusPixelMapFolder, NewMapsAreUsedOnlyInTheProgramFolder)
{
    QTemporaryDir w, parent;
    ASSERT_TRUE(w.isValid());
    const QString p = subFolder(parent, outsideLatin1());
    put(w.filePath(QStringLiteral("80000285_1808x1190.bpm")), "1 2\n");
    MapNetwork net;
    FocusPixelMapManager manager(nullptr, &net, p);
    ScopedFolder start(w.path());

    ASSERT_FALSE(enterProgramFolder(p, [](const QString &, const QString &) { return false; }).entered);
    ASSERT_FALSE(manager.mapsAreUsed());
    ASSERT_TRUE(enterProgramFolder(p).entered);
    ASSERT_TRUE(manager.mapsAreUsed());
}

// A check of the text: the question for a download comes after both reasons not to ask it.
TEST(FocusPixelMapFolder, TheWindowAsksForNoMapThatWouldNotBeUsed)
{
    QFile file(repo_file_path(QStringLiteral("platform/qt/MainWindow.cpp")));
    ASSERT_TRUE(file.open(QIODevice::ReadOnly | QIODevice::Text));
    const QString source = QString::fromUtf8(file.readAll());
    const auto body = source.indexOf(QStringLiteral("void MainWindow::focusPixelCheckAndInstallation()"));
    ASSERT_TRUE(body >= 0);
    const auto used = source.indexOf(QStringLiteral("if( !installed && !fpmManager->mapsAreUsed() )"), body);
    const auto stored = source.indexOf(QStringLiteral("if( !installed && !fpmManager->canStoreMaps() )"), body);
    const auto asks = source.indexOf(QStringLiteral("QMessageBox msg;"), body);
    ASSERT_TRUE(used > body && stored > body && asks > used && asks > stored);
}

// An address that would be saved under another name than the map is no address of this map.
TEST(FocusPixelMapFolder, AnAddressOfAnotherFileIsNotTheMap)
{
    QTemporaryDir w, p;
    ASSERT_TRUE(w.isValid() && p.isValid());
    const auto video = clip();
    for (const char *other : { "pixel_maps", "releases", "80000331_1808x1190.fpm" }) {
        QJsonObject entry;
        entry.insert(QStringLiteral("name"), QLatin1String(kMapName));
        entry.insert(QStringLiteral("sha"), QStringLiteral("0"));
        entry.insert(QStringLiteral("download_url"), QStringLiteral("https://example.invalid/maps/") + QLatin1String(other));
        put(p.filePath(QStringLiteral("pixel_maps")), "[]");
        MapNetwork net;
        net.answers.insert(QStringLiteral("pixel_maps"), QJsonDocument(QJsonArray{ entry }).toJson());
        net.answers.insert(QLatin1String(other), net.answers.value(QStringLiteral("pixel_maps")));
        ScopedFolder start(w.path());

        FocusPixelMapManager manager(nullptr, &net, p.path());
        ASSERT_FALSE(manager.isMapAvailable(video.get()));
        ASSERT_FALSE(manager.downloadMap(video.get()));
        ASSERT_FALSE(manager.downloadAllMaps(video.get()));
        put(p.filePath(QLatin1String(kMapName)), "10 20\n");
        ASSERT_EQ(0, manager.updateAllMaps(true));
        ASSERT_EQ(0, manager.updateAllMaps(false));
        ASSERT_TRUE(filesIn(p.path()) == QStringList({ QLatin1String(kMapName), QStringLiteral("pixel_maps") }));
        ASSERT_TRUE(bytesOf(p.filePath(QStringLiteral("pixel_maps"))) == "[]");
        ASSERT_TRUE(QFile::remove(p.filePath(QLatin1String(kMapName))));
    }
}

TEST(FocusPixelMapFolder, ARelativeFolderIsTheSameForSavingAndLooking)
{
    QTemporaryDir a, b;
    subFolder(a, QStringLiteral("slot"));
    subFolder(b, QStringLiteral("slot"));
    const QByteArray map("10 20\n");
    MapNetwork net;
    net.answers.insert(QStringLiteral("pixel_maps"), listWith(QLatin1String(kMapName), map));
    net.answers.insert(QLatin1String(kMapName), map);
    ScopedFolder start(a.path());

    FocusPixelMapManager manager(nullptr, &net, QStringLiteral("slot"));
    ASSERT_TRUE(QDir::setCurrent(b.path()));
    const auto video = clip();
    ASSERT_TRUE(manager.downloadMap(video.get()));
    ASSERT_TRUE(manager.isDownloaded(video.get()));
    ASSERT_TRUE(bytesOf(a.filePath(QStringLiteral("slot/")) + QLatin1String(kMapName)) == map);
}

// The rows from here on come from the adversary pass on fe3d1757.

// The app stays in the start folder here, so a map that the user deletes there later must have no copy to come back from.
TEST(ProgramFolder, AMapThatCannotComeAlongKeepsTheOthersBackToo)
{
    QTemporaryDir w, parent;
    ASSERT_TRUE(w.isValid());
    const QString p = subFolder(parent, outsideLatin1());
    put(w.filePath(QStringLiteral("80000285_1808x1190.bpm")), "1 2\n");
    put(w.filePath(QLatin1String(kMapName)), "3 4\n");
    ASSERT_TRUE(QDir(p).mkdir(QLatin1String(kMapName)));
    ScopedFolder start(w.path());

    const ProgramFolderEntry entry = enterProgramFolder(p);
    ASSERT_FALSE(entry.entered);
    ASSERT_TRUE(entry.notCopied == QStringList(QLatin1String(kMapName)));
    ASSERT_TRUE(entry.carried.isEmpty());
    ASSERT_TRUE(filesIn(p).isEmpty());
}

// The mark must belong to the bytes that were copied, also when the file changed just before that.
TEST(ProgramFolder, AMapChangedDuringTheCopyStaysDeletedToo)
{
    QTemporaryDir w, parent;
    ASSERT_TRUE(w.isValid());
    const QString p = subFolder(parent, outsideLatin1());
    put(w.filePath(QLatin1String(kMapName)), "1 2\n");
    ScopedFolder start(w.path());

    const ProgramFolderEntry first = enterProgramFolder(p, [](const QString &from, const QString &to) {
        put(from, "3 4\n");
        return QFile::copy(from, to);
    });
    ASSERT_TRUE(first.entered);
    ASSERT_TRUE(bytesOf(p + '/' + QLatin1String(kMapName)) == "3 4\n");
    ASSERT_TRUE(QFile::remove(p + '/' + QLatin1String(kMapName)));

    ASSERT_TRUE(QDir::setCurrent(w.path()));
    ASSERT_TRUE(enterProgramFolder(p, copyPixelMap, first.carried).entered);
    ASSERT_TRUE(filesIn(p).isEmpty());
}

// The decoder can open a map in a folder whose files nobody can list.
TEST(ProgramFolder, AStartFolderThatCannotBeListedStaysInUse)
{
    QTemporaryDir w, parent;
    ASSERT_TRUE(w.isValid());
    const QString p = subFolder(parent, outsideLatin1());
    put(w.filePath(QLatin1String(kMapName)), "1 2\n");
    ScopedFolder start(w.path());
    const QFileDevice::Permissions before = QFile::permissions(w.path());
    QFile::setPermissions(w.path(), QFileDevice::ExeOwner | QFileDevice::ExeUser);
    const bool hidden = filesIn(w.path()).isEmpty();
    const ProgramFolderEntry entry = hidden ? enterProgramFolder(p) : ProgramFolderEntry();
    QFile::setPermissions(w.path(), before);
    if (!hidden) SKIP_TEST("this system or this user can list every folder");
    ASSERT_FALSE(entry.entered);
    ASSERT_TRUE(workingFolderIs(w.path()));
    ASSERT_FALSE(entry.notCopied.isEmpty());
}

// A redirect decides where the bytes come from and not which file they are saved as.
TEST(FocusPixelMapFolder, ARedirectToAnotherFileIsNotTheMap)
{
    QTemporaryDir w, p;
    ASSERT_TRUE(w.isValid() && p.isValid());
    put(p.filePath(QStringLiteral("pixel_maps")), "[]");
    const auto video = clip();
    for (const char *other : { "pixel_maps", "80000331_1808x1190.fpm" }) {
        const QByteArray map("30 40\n");
        MapNetwork net;
        net.answers.insert(QStringLiteral("pixel_maps"), listWith(QLatin1String(kMapName), map));
        net.answers.insert(QLatin1String(kMapName), map);
        net.movedTo.insert(QLatin1String(kMapName), QUrl(QStringLiteral("https://example.invalid/maps/") + QLatin1String(other)));
        ScopedFolder start(w.path());

        FocusPixelMapManager manager(nullptr, &net, p.path());
        ASSERT_FALSE(manager.downloadMap(video.get()));
        ASSERT_TRUE(filesIn(p.path()) == QStringList(QStringLiteral("pixel_maps")));
        ASSERT_TRUE(bytesOf(p.filePath(QStringLiteral("pixel_maps"))) == "[]");

        // The same file name at another address is the map.
        net.movedTo.insert(QLatin1String(kMapName), QUrl(QStringLiteral("https://other.invalid/raw/") + QLatin1String(kMapName)));
        ASSERT_TRUE(manager.downloadMap(video.get()));
        ASSERT_TRUE(QFile::remove(p.filePath(QLatin1String(kMapName))));
    }
}

TEST(FocusPixelMapFolder, AnAddressWithoutAServerIsNotOffered)
{
    QTemporaryDir w, p;
    ASSERT_TRUE(w.isValid() && p.isValid());
    QJsonObject entry;
    entry.insert(QStringLiteral("name"), QLatin1String(kMapName));
    entry.insert(QStringLiteral("sha"), QStringLiteral("0"));
    entry.insert(QStringLiteral("download_url"), QStringLiteral("/maps/") + QLatin1String(kMapName));
    MapNetwork net;
    net.answers.insert(QStringLiteral("pixel_maps"), QJsonDocument(QJsonArray{ entry }).toJson());
    ScopedFolder start(w.path());

    FocusPixelMapManager manager(nullptr, &net, p.path());
    const auto video = clip();
    ASSERT_FALSE(manager.isMapAvailable(video.get()));
    put(p.filePath(QLatin1String(kMapName)), "10 20\n");
    ASSERT_EQ(0, manager.updateAllMaps(true));
}

// A check of the text: while the maps of the start folder are in use, no update of the others is offered.
TEST(FocusPixelMapFolder, TheWindowOffersNoUpdateOfMapsThatAreNotUsed)
{
    QFile file(repo_file_path(QStringLiteral("platform/qt/MainWindow.cpp")));
    ASSERT_TRUE(file.open(QIODevice::ReadOnly | QIODevice::Text));
    const QString source = QString::fromUtf8(file.readAll());
    const auto body = source.indexOf(QStringLiteral("void MainWindow::checkFocusPixelUpdate()\n"));
    ASSERT_TRUE(body >= 0);
    ASSERT_TRUE(source.mid(body, 400).contains(
        QStringLiteral("int updateFpm = manager->mapsAreUsed() ? manager->updateAllMaps( true ) : 0;")));
}

// Two apps read the settings before either of them writes. Not measured before the fix, where this lay in the window itself.
TEST(ProgramFolder, TwoStartsTogetherKeepBothMarks)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString file = dir.filePath(QStringLiteral("settings.ini"));
    {
        QSettings one(file, QSettings::IniFormat), other(file, QSettings::IniFormat);
        ASSERT_TRUE(carriedPixelMaps(one).isEmpty() && carriedPixelMaps(other).isEmpty());
        rememberCarriedPixelMaps(one, { QStringLiteral("aa") });
        one.sync();
        rememberCarriedPixelMaps(other, { QStringLiteral("bb") });
    }
    QSettings next(file, QSettings::IniFormat);
    QStringList marks = carriedPixelMaps(next);
    marks.sort();
    ASSERT_TRUE(marks == QStringList({ QStringLiteral("aa"), QStringLiteral("bb") }));
}

// The rows from here on come from the adversary pass on 16ca0fc7. The ones that are called a guard were green before the fix.

namespace {

const char kBadPixels[] = "80000285_1808x1190.bpm";   // comes before kMapName

// While it lives, nobody can read this file. Its name and its size are still there.
class NoReading
{
public:
    explicit NoReading(const QString &path) : m_path(path), m_before(QFile::permissions(path))
    {
#ifdef Q_OS_WIN
        m_file = CreateFileW(reinterpret_cast<const wchar_t *>(QDir::toNativeSeparators(path).utf16()), GENERIC_READ, 0, nullptr,
                             OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
#else
        QFile::setPermissions(path, QFileDevice::WriteOwner | QFileDevice::WriteUser);
#endif
    }
    ~NoReading()
    {
#ifdef Q_OS_WIN
        if (m_file != INVALID_HANDLE_VALUE) CloseHandle(m_file);
#else
        QFile::setPermissions(m_path, m_before);
#endif
    }

private:
    QString m_path;
    QFileDevice::Permissions m_before;
#ifdef Q_OS_WIN
    HANDLE m_file = INVALID_HANDLE_VALUE;
#endif
};

} // namespace

// The first copy works and the second does not. The app stays in the start folder, so a map that the user deletes there must
// not come back from a copy later. The copy is read-only here, as the file it came from.
TEST(ProgramFolder, AFailedCopyTakesBackTheCopiesOfThisStart)
{
    QTemporaryDir w, parent, store;
    ASSERT_TRUE(w.isValid() && store.isValid());
    const QString p = subFolder(parent, outsideLatin1());
    const QString bpm = w.filePath(QLatin1String(kBadPixels)), there = QStringLiteral("80000285_1x1.fpm");
    put(bpm, "1 2\n");
    put(w.filePath(QLatin1String(kMapName)), "3 4\n");
    put(w.filePath(there), "5 6\n");
    put(p + '/' + there, "5 6\n");
    const QStringList before = filesIn(w.path());
    const QFileDevice::Permissions writable = QFile::permissions(bpm);
    ASSERT_TRUE(QFile::setPermissions(bpm, QFileDevice::ReadOwner | QFileDevice::ReadUser));
    QSettings settings(store.filePath(QStringLiteral("settings.ini")), QSettings::IniFormat);
    ScopedFolder start(w.path());

    const ProgramFolderEntry entry = enterProgramFolder(p, settings, [](const QString &from, const QString &to) {
        return !from.endsWith(QLatin1String(kMapName)) && QFile::copy(from, to);
    });
    ASSERT_FALSE(entry.entered);
    ASSERT_TRUE(workingFolderIs(w.path()));
    ASSERT_TRUE(entry.notCopied == QStringList(QLatin1String(kMapName)));
    ASSERT_TRUE(filesIn(p) == QStringList(there));
    ASSERT_TRUE(bytesOf(p + '/' + there) == "5 6\n");
    ASSERT_TRUE(filesIn(w.path()) == before && bytesOf(bpm) == "1 2\n");
    ASSERT_TRUE(carriedPixelMaps(settings).isEmpty());

    ASSERT_TRUE(QFile::setPermissions(bpm, writable) && QFile::remove(bpm));
    ASSERT_TRUE(enterProgramFolder(p, settings).entered);
    ASSERT_TRUE(filesIn(p) == QStringList({ QLatin1String(kMapName), there }));
}

// A guard: what is under that name now is no copy of this start.
TEST(ProgramFolder, AFailedCopyLeavesAMapThatSomebodyChanged)
{
    QTemporaryDir w, parent;
    ASSERT_TRUE(w.isValid());
    const QString p = subFolder(parent, outsideLatin1());
    put(w.filePath(QLatin1String(kBadPixels)), "1 2\n");
    put(w.filePath(QLatin1String(kMapName)), "3 4\n");
    ScopedFolder start(w.path());

    ASSERT_FALSE(enterProgramFolder(p, [&p](const QString &from, const QString &to) {
        if (from.endsWith(QLatin1String(kBadPixels))) return QFile::copy(from, to);
        put(p + '/' + QLatin1String(kBadPixels), "1 2\n7 8\n");
        return false;
    }).entered);
    ASSERT_TRUE(bytesOf(p + '/' + QLatin1String(kBadPixels)) == "1 2\n7 8\n");
}

// A folder under the name of the settings file: nothing can be written there.
TEST(ProgramFolder, WithoutSavedMarksTheStartFolderStaysInUse)
{
    QTemporaryDir w, parent, store;
    ASSERT_TRUE(w.isValid() && store.isValid());
    const QString p = subFolder(parent, outsideLatin1());
    const QString file = subFolder(store, QStringLiteral("settings.ini"));
    put(w.filePath(QLatin1String(kBadPixels)), "1 2\n");
    ScopedFolder start(w.path());
    {
        QSettings settings(file, QSettings::IniFormat);
        const ProgramFolderEntry entry = enterProgramFolder(p, settings);
        ASSERT_FALSE(entry.entered);
        ASSERT_FALSE(entry.marksSaved);
        ASSERT_TRUE(workingFolderIs(w.path()));
        ASSERT_TRUE(filesIn(p).isEmpty() && entry.carried.isEmpty());
        ASSERT_TRUE(bytesOf(w.filePath(QLatin1String(kBadPixels))) == "1 2\n");
        ASSERT_TRUE(QDir(store.path()).rmdir(QStringLiteral("settings.ini")));
    }
    // The settings can be written from here on. No mark of the failed start may reach them: the map would stay behind.
    QSettings settings(file, QSettings::IniFormat);
    ASSERT_TRUE(carriedPixelMaps(settings).isEmpty());
    const ProgramFolderEntry next = enterProgramFolder(p, settings);
    ASSERT_TRUE(next.entered && next.marksSaved);
    ASSERT_TRUE(carriedPixelMaps(settings) == next.carried);
    ASSERT_TRUE(QFile::remove(p + '/' + QLatin1String(kBadPixels)));

    ASSERT_TRUE(QDir::setCurrent(w.path()));
    ASSERT_TRUE(enterProgramFolder(p, settings).entered);
    ASSERT_TRUE(filesIn(p).isEmpty());
}

// A guard: settings that cannot be written do not matter to an app that has no map to bring along.
TEST(ProgramFolder, WithoutMapsTheSettingsDoNotMatter)
{
    QTemporaryDir w, parent, store;
    ASSERT_TRUE(w.isValid() && store.isValid());
    const QString p = subFolder(parent, outsideLatin1());
    QSettings settings(subFolder(store, QStringLiteral("settings.ini")), QSettings::IniFormat);
    ScopedFolder start(w.path());

    const ProgramFolderEntry entry = enterProgramFolder(p, settings);
    ASSERT_TRUE(entry.entered && entry.marksSaved);
}

// A check of the text: the window says in the log that the settings did not take the marks.
TEST(ProgramFolder, TheWindowLogsMarksThatWereNotSaved)
{
    QFile file(repo_file_path(QStringLiteral("platform/qt/MainWindow.cpp")));
    ASSERT_TRUE(file.open(QIODevice::ReadOnly | QIODevice::Text));
    const QString source = QString::fromUtf8(file.readAll());
    ASSERT_TRUE(source.contains(QRegularExpression(QStringLiteral("if\\( !programFolder\\.marksSaved \\)\\n\\s+qWarning\\(\\)"))));
}

// Another start puts the same map there between the look at the program folder and the copy, which then is refused.
TEST(ProgramFolder, AMapThatAnotherStartBroughtMeanwhileIsNoFailure)
{
    QTemporaryDir w, parent;
    ASSERT_TRUE(w.isValid());
    const QString p = subFolder(parent, outsideLatin1());
    put(w.filePath(QLatin1String(kMapName)), "3 4\n");
    ScopedFolder start(w.path());

    const ProgramFolderEntry entry = enterProgramFolder(p, [](const QString &from, const QString &to) {
        return QFile::copy(from, to) && QFile::copy(from, to);
    });
    ASSERT_TRUE(entry.entered);
    ASSERT_TRUE(entry.notCopied.isEmpty() && entry.differing.isEmpty());
    ASSERT_EQ(1, static_cast<int>(entry.carried.size()));
    ASSERT_TRUE(bytesOf(p + '/' + QLatin1String(kMapName)) == "3 4\n");
}

// A guard: this start did not make that copy, so it does not take it back. A refused copy with other bytes is a failure.
TEST(ProgramFolder, AFailedCopyLeavesTheMapOfAnotherStart)
{
    QTemporaryDir w, parent;
    ASSERT_TRUE(w.isValid());
    const QString p = subFolder(parent, outsideLatin1());
    put(w.filePath(QLatin1String(kBadPixels)), "1 2\n");
    put(w.filePath(QLatin1String(kMapName)), "3 4\n");
    ScopedFolder start(w.path());

    const ProgramFolderEntry entry = enterProgramFolder(p, [](const QString &from, const QString &to) {
        if (from.endsWith(QLatin1String(kBadPixels))) return QFile::copy(from, to) && QFile::copy(from, to);
        put(to, "9 9\n");
        return QFile::copy(from, to);
    });
    ASSERT_FALSE(entry.entered);
    ASSERT_TRUE(workingFolderIs(w.path()));
    ASSERT_TRUE(bytesOf(p + '/' + QLatin1String(kBadPixels)) == "1 2\n");
    ASSERT_TRUE(bytesOf(p + '/' + QLatin1String(kMapName)) == "9 9\n");
}

TEST(ProgramFolder, AMapThatCannotBeReadIsNotCalledDifferent)
{
    QTemporaryDir w, parent;
    ASSERT_TRUE(w.isValid());
    const QString p = subFolder(parent, outsideLatin1());
    const QString from = w.filePath(QLatin1String(kMapName));
    put(from, "3 4\n");
    put(p + '/' + QLatin1String(kMapName), "3 4\n");
    ScopedFolder start(w.path());
    {
        const NoReading locked(from);
        if (bytesOf(from) != "(no file)") SKIP_TEST("this user can read every file");
        ASSERT_TRUE(QFileInfo(from).isFile());
        const ProgramFolderEntry entry = enterProgramFolder(p);
        ASSERT_TRUE(entry.differing.isEmpty());
        ASSERT_TRUE(entry.notCopied == QStringList(QLatin1String(kMapName)));
        ASSERT_FALSE(entry.entered);
        ASSERT_TRUE(workingFolderIs(w.path()));
    }
    ASSERT_TRUE(enterProgramFolder(p).entered);
}

// Another program writes to the copy before it is looked at. Its bytes are not those of the start folder, so there is no mark.
TEST(ProgramFolder, ACopyThatSomebodyChangedGetsNoMark)
{
    QTemporaryDir w, parent;
    ASSERT_TRUE(w.isValid());
    const QString p = subFolder(parent, outsideLatin1());
    put(w.filePath(QLatin1String(kBadPixels)), "1 2\n");
    ScopedFolder start(w.path());

    const ProgramFolderEntry entry = enterProgramFolder(p, [](const QString &from, const QString &to) {
        if (!QFile::copy(from, to)) return false;
        put(to, "5 6\n");
        return true;
    });
    ASSERT_TRUE(entry.carried.isEmpty());
    ASSERT_TRUE(entry.entered);
    ASSERT_TRUE(entry.differing == QStringList(QLatin1String(kBadPixels)));
    ASSERT_TRUE(bytesOf(p + '/' + QLatin1String(kBadPixels)) == "5 6\n");
    ASSERT_TRUE(bytesOf(w.filePath(QLatin1String(kBadPixels))) == "1 2\n");
}

// A guard: the start folder changes after the copy. The mark is the one of the bytes that were copied, so the new ones are news.
TEST(ProgramFolder, ANewMapAfterTheCopyComesAlongLater)
{
    QTemporaryDir w, parent;
    ASSERT_TRUE(w.isValid());
    const QString p = subFolder(parent, outsideLatin1());
    put(w.filePath(QLatin1String(kBadPixels)), "1 2\n");
    ScopedFolder start(w.path());

    const ProgramFolderEntry first = enterProgramFolder(p, [](const QString &from, const QString &to) {
        if (!QFile::copy(from, to)) return false;
        put(from, "5 6\n");
        return true;
    });
    ASSERT_TRUE(first.entered && first.carried.size() == 1);
    ASSERT_TRUE(QFile::remove(p + '/' + QLatin1String(kBadPixels)));
    ASSERT_TRUE(QDir::setCurrent(w.path()));
    ASSERT_TRUE(enterProgramFolder(p, copyPixelMap, first.carried).entered);
    ASSERT_TRUE(bytesOf(p + '/' + QLatin1String(kBadPixels)) == "5 6\n");
}
