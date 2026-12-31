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
#include <QTemporaryDir>
#include <QTimer>
#include <QUrl>

#include <cstdio>
#include <cstring>
#include <memory>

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
    QStringList asked;

protected:
    QNetworkReply *createRequest(Operation, const QNetworkRequest &request, QIODevice *) override
    {
        const QString name = QFileInfo(request.url().path()).fileName();
        asked.append(name);
        return new MapReply(request, answers.contains(name), answers.value(name), this);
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
    const auto enters = source.indexOf(QStringLiteral("enterProgramFolder( QCoreApplication::applicationDirPath() )"), constructor);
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
