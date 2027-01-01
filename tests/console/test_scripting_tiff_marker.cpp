// EXPORT-SCRIPT-TIFF-MARKER-LIFETIME-1: a post-export script finds /tmp/mlvapp_path/tif_creation if and only if the export
// that started it was an image sequence. The rows use the real Scripting class and look only at the files it leaves. They do
// not wait for the started script: on Windows /bin/bash does not exist and the start fails, which is expected.
#include "../common/minitest.h"
#include "../../platform/qt/Scripting.h"

#include <QByteArray>
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QLockFile>
#include <QProcessEnvironment>
#include <QString>
#include <QStringList>
#include <QTemporaryDir>
#include <QThread>
#include <QUuid>

#include <iostream>

namespace {

// Scripting writes to these fixed paths. On Windows /tmp is a folder on the current drive.
const QString kTmp = QStringLiteral("/tmp");
const QString kAppPath = QStringLiteral("/tmp/mlvapp_path");
const QString kMarker = QStringLiteral("/tmp/mlvapp_path/tif_creation");

// Scripting only writes these lines out, so any two strings do.
const QStringList kNames = QStringList() << QStringLiteral("line one") << QStringLiteral("line two");

// The lock lies beside the folder that it protects. Under QDir::tempPath() two test runs with different TMPDIR or TEMP values
// would each hold their own lock and work on the same folder.
QString lockPath()
{
    return QStringLiteral("/tmp/mlvapp_test_scripting_tiff_marker.lock");
}

std::string readText(const QString & path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        return "<cannot open " + path.toStdString() + ">";
    }
    return file.readAll().toStdString();
}

// On Windows a folder cannot be renamed while a scanner has a file in it open. After each of the first 20 refused tries this
// waits 100 ms and tries again, so a try follows the last wait too. The time that the tries take comes on top of the waits.
template <typename Try, typename Wait>
bool tryWithWaits(Try tryOnce, Wait wait)
{
    for (int waits = 0; waits < 20; ++waits) {
        if (tryOnce()) {
            return true;
        }
        wait(100);
    }
    return tryOnce();
}

bool moveFolder(const QString & from, const QString & to)
{
    return tryWithWaits([&]() { return QDir().rename(from, to); }, [](int ms) { QThread::msleep(ms); });
}

// Sets the user's own /tmp/mlvapp_path aside and installs one script beside this executable. setUp() holds the assertions,
// because a throwing constructor would not run the destructor that puts everything back.
class ScriptingFixture
{
public:
    // A second fixture inside a row works under the lock of the first one.
    explicit ScriptingFixture(bool lockIsHeld = false) : m_lock(lockPath()), m_lockIsHeld(lockIsHeld) {}

    ~ScriptingFixture()
    {
        const std::string problem = tearDown();
        if (!problem.empty()) {
            std::cerr << "[WARN] ScriptingFixture: " << problem << "\n";
        }
        m_lock.unlock();
        if (m_madeTmp) {
            QDir().rmdir(kTmp); // removes an empty folder only
        }
    }

    void setUp()
    {
        const bool this_run_alone_uses_mlvapp_path = m_lockIsHeld || lock();
        ASSERT_TRUE(this_run_alone_uses_mlvapp_path);

        if (QFileInfo::exists(kAppPath)) {
            const QString aside = kAppPath + QStringLiteral(".set-aside-") + m_id;
            const bool existing_mlvapp_path_was_renamed_aside = moveFolder(kAppPath, aside);
            ASSERT_TRUE(existing_mlvapp_path_was_renamed_aside);
            m_setAside = aside;
        }
        ASSERT_FALSE(QFileInfo::exists(kAppPath));
        m_ownsAppPath = true;

        ASSERT_TRUE(m_folder.isValid());
        const QString name = QStringLiteral("mlvapp-test-") + m_id + QStringLiteral(".command");
        QFile script(m_folder.filePath(name));
        ASSERT_TRUE(script.open(QIODevice::WriteOnly));
        ASSERT_EQ(qint64(6), script.write("exit 0"));
        script.close();

        const QString installed = QDir(QCoreApplication::applicationDirPath()).filePath(name);
        ASSERT_FALSE(QFileInfo::exists(installed));
        m_installedScript = installed;
        ASSERT_TRUE(scripting.installScript(script.fileName()));
        scripting.setPostExportScript(name);
        ASSERT_NE(0, int(scripting.postExportScriptIndex()));
    }

    // Puts everything back and returns what it could not put back, or nothing. It can be called again after a problem.
    // The earlier folder comes first: the folder of the test is moved out of the way as a whole and emptied afterwards. Only a
    // file with the content that this fixture made Scripting write is removed. Everything else stays and is reported.
    std::string tearDown()
    {
        std::string problem;
        if (m_ownsAppPath && QFileInfo::exists(kAppPath)) {
            const QString used = kAppPath + QStringLiteral(".used-") + m_id;
            if (moveFolder(kAppPath, used)) {
                m_used = used;
            } else {
                problem += "cannot move " + kAppPath.toStdString() + " away; ";
            }
        }
        m_ownsAppPath = m_ownsAppPath && QFileInfo::exists(kAppPath);
        if (!m_setAside.isEmpty() && !m_ownsAppPath && moveFolder(m_setAside, kAppPath)) {
            m_setAside.clear();
        }
        if (!m_setAside.isEmpty()) {
            problem += "the earlier folder is still " + m_setAside.toStdString() + "; ";
        }
        if (!m_used.isEmpty()) {
            removeIfWritten("app_path.txt", QCoreApplication::applicationDirPath());
            removeIfWritten("output_folder.txt", outputFolder());
            removeIfWritten("file_names.txt", kNames.join(QLatin1Char('\n')) + QLatin1Char('\n'));
            removeIfWritten("tif_creation", QString());
            if (QDir().rmdir(m_used)) {
                m_used.clear();
            } else {
                problem += "files that are not from this test are in " + m_used.toStdString() + "; ";
            }
        }
        if (!m_installedScript.isEmpty()) {
            if (!QFileInfo::exists(m_installedScript) || QFile::remove(m_installedScript)) {
                m_installedScript.clear();
            } else {
                problem += "cannot remove " + m_installedScript.toStdString() + "; ";
            }
        }
        return problem;
    }

    // Where the folder of the test is after a tearDown() that could not empty it.
    QString usedFolder() const { return m_used; }

    QString outputFolder() const { return m_folder.path(); }

    Scripting scripting;

private:
    bool lock()
    {
        // Another run can remove an empty /tmp between the two calls; then make it again.
        for (int attempt = 0; attempt < 20; ++attempt) {
            if (QDir().mkdir(kTmp)) {
                m_madeTmp = true;
            }
            if (m_lock.tryLock(60000)) {
                return true;
            }
            if (QFileInfo::exists(kTmp)) {
                return false;
            }
        }
        return false;
    }

    // A row either sets the value or leaves it empty.
    void removeIfWritten(const char * name, const QString & value)
    {
        const QString path = QDir(m_used).filePath(QString::fromLatin1(name));
        const std::string content = readText(path);
        if (content.empty() || content == value.toStdString()) {
            QFile::remove(path);
        }
    }

    QLockFile m_lock;
    const bool m_lockIsHeld;
    const QString m_id = QUuid::createUuid().toString(QUuid::WithoutBraces);
    QTemporaryDir m_folder;
    QString m_used;
    QString m_installedScript;
    QString m_setAside;
    bool m_ownsAppPath = false;
    bool m_madeTmp = false;
};

// Runs one row and fails it also when the fixture could not put everything back.
void withFixture(void (*row)(ScriptingFixture &))
{
    ScriptingFixture fixture;
    fixture.setUp();
    row(fixture);
    ASSERT_EQ(std::string(), fixture.tearDown());
}

} // namespace

// An image sequence export, then a plain one. No script ran in between that deletes the marker, as with a user's own script.
TEST(ScriptingTiffMarker, APlainExportDoesNotSeeTheMarkerOfAnEarlierImageSequence)
{
    withFixture([](ScriptingFixture & fixture) {
        fixture.scripting.setNextScriptInputTiff(24.0f, fixture.outputFolder());
        fixture.scripting.executePostExportScript();
        ASSERT_TRUE(QFileInfo::exists(kMarker));

        fixture.scripting.executePostExportScript();
        ASSERT_FALSE(QFileInfo::exists(kMarker));
    });
}

// The other order. This is a guard: an image sequence export must keep its marker, and the other files their content.
TEST(ScriptingTiffMarker, AnImageSequenceAfterAPlainExportHasItsMarkerAndFiles)
{
    withFixture([](ScriptingFixture & fixture) {
        fixture.scripting.setExportDir(fixture.outputFolder());
        fixture.scripting.setMlvFileNames(kNames);

        fixture.scripting.executePostExportScript();
        ASSERT_FALSE(QFileInfo::exists(kMarker));

        fixture.scripting.setNextScriptInputTiff(24.0f, fixture.outputFolder());
        fixture.scripting.executePostExportScript();
        ASSERT_TRUE(QFileInfo::exists(kMarker));
        ASSERT_EQ(fixture.outputFolder().toStdString(), readText(QStringLiteral("/tmp/mlvapp_path/output_folder.txt")));
        ASSERT_EQ(std::string("line one\nline two\n"), readText(QStringLiteral("/tmp/mlvapp_path/file_names.txt")));
    });
}

// The next two rows start no script and touch no shared folder.
namespace {

// "kind|folders" as the next script would get them.
std::string nextVariables(const Scripting & scripting)
{
    const QProcessEnvironment environment = scripting.nextScriptEnvironment();
    return (environment.value(QStringLiteral("MLVAPP_EXPORT_KIND"), QStringLiteral("not set")) + QLatin1Char('|')
            + environment.value(QStringLiteral("MLVAPP_TIFF_FOLDERS"), QStringLiteral("not set"))).toStdString();
}

} // namespace

TEST(ScriptingHandOff, TheVariablesSayWhatThisExportWrote)
{
    qputenv("MLVAPP_EXPORT_KIND", "inherited");
    qputenv("MLVAPP_TIFF_FOLDERS", "/inherited");
    qputenv("MLVAPP_TEST_OTHER", "kept");
    QTemporaryDir folder;
    Scripting scripting;
    scripting.setPostExportScript(uint16_t(1));
    const std::string plain = nextVariables(scripting);
    // Also the variables of a batch that skipped every clip: no clip has said that it was a sequence.
    scripting.setNextScriptExportKind(true);
    const std::string sequenceWithoutTiff = nextVariables(scripting);
    scripting.setNextScriptInputTiff(24.0f, folder.path());
    scripting.addNextScriptTiffFolder(QStringLiteral("/out/B"));
    const std::string tiffSequence = nextVariables(scripting);
    scripting.setExportDir(QStringLiteral("/out"));
    scripting.setNextScriptExportKind(false);
    const std::string laterPlain = nextVariables(scripting);
    const bool otherVariableKept =
        scripting.nextScriptEnvironment().value(QStringLiteral("MLVAPP_TEST_OTHER")) == QLatin1String("kept");
    qunsetenv("MLVAPP_EXPORT_KIND");
    qunsetenv("MLVAPP_TIFF_FOLDERS");
    qunsetenv("MLVAPP_TEST_OTHER");

    ASSERT_TRUE(folder.isValid());
    ASSERT_EQ(std::string("plain|"), plain);
    ASSERT_EQ(std::string("sequence|"), sequenceWithoutTiff);
    ASSERT_EQ(std::string("sequence|/out/B"), tiffSequence);
    ASSERT_EQ(std::string("plain|"), laterPlain);
    ASSERT_TRUE(otherVariableKept);
}

TEST(ScriptingHandOff, TheFoldersAreThoseOfThisBatchOnePerLine)
{
    Scripting scripting;
    scripting.setExportDir(QStringLiteral("/out"));
    for (const char * name : {"/out/B", "/out/it's A", "/out/B", "/out/line\nfeed", "/out/carriage\rreturn"}) {
        scripting.addNextScriptTiffFolder(QString::fromLatin1(name));
    }
    ASSERT_EQ(std::string("/out/B\n/out/it's A"), scripting.nextScriptTiffFolders().toStdString());

    scripting.setExportDir(QStringLiteral("/out"));
    ASSERT_EQ(std::string(), scripting.nextScriptTiffFolders().toStdString());
}

// The rows move the user's own /tmp/mlvapp_path, so a second test run must wait even when its temporary folder is another one.
TEST(ScriptingTiffMarker, ASecondTestRunWithAnotherTemporaryFolderIsLockedOut)
{
    withFixture([](ScriptingFixture & fixture) {
        const char * const names[] = {"TMPDIR", "TEMP", "TMP"};
        QByteArray before[3];
        bool wasSet[3];
        for (int i = 0; i < 3; ++i) {
            wasSet[i] = qEnvironmentVariableIsSet(names[i]);
            before[i] = qgetenv(names[i]);
            qputenv(names[i], QDir::toNativeSeparators(fixture.outputFolder()).toLocal8Bit());
        }
        const bool temporaryFolderMoved = QDir(QDir::tempPath()).canonicalPath() == QDir(fixture.outputFolder()).canonicalPath();
        const bool secondRunGotTheLock = QLockFile(lockPath()).tryLock(0);
        for (int i = 0; i < 3; ++i) {
            if (wasSet[i]) {
                qputenv(names[i], before[i]);
            } else {
                qunsetenv(names[i]);
            }
        }
        ASSERT_TRUE(temporaryFolderMoved);
        ASSERT_FALSE(secondRunGotTheLock);
    });
}

// The clock of this row is a number that each refused try and each wait moves on. A folder that is free by the time of the try
// after the last wait is moved, at the first try after it became free.
TEST(ScriptingTiffMarker, ARefusedMoveIsTriedAgainAfterEveryWait)
{
    const int refusalTimes[] = {0, 10, 100, 500};
    for (const int refusalMs : refusalTimes) {
        const int lastTryAt = 20 * (100 + refusalMs);
        for (int freeAt = 0; freeAt <= lastTryAt + 200; freeAt += 25) {
            int now = 0;
            const bool moved = tryWithWaits(
                [&]() {
                    if (now >= freeAt) {
                        return true;
                    }
                    now += refusalMs;
                    return false;
                },
                [&](int ms) { now += ms; });
            ASSERT_EQ(freeAt <= lastTryAt, moved);
            ASSERT_TRUE(moved ? now < freeAt + 100 + refusalMs : now == lastTryAt + refusalMs);
        }
    }
}

bool writeText(const QString & path, const char * text)
{
    QFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write(text) == qint64(qstrlen(text));
}

// The earlier folder comes back also when the folder of the test cannot be emptied. A new file, and a file of Scripting that
// another export has written again, stay where the report says.
TEST(ScriptingTiffMarker, TheEarlierFolderComesBackAndNothingForeignIsDeleted)
{
    withFixture([](ScriptingFixture & fixture) {
        // The earlier folder is the one of the outer fixture, which also cleans it up. So this row deletes nothing in the folder
        // that every export uses.
        fixture.scripting.setMlvFileNames(kNames);
        fixture.scripting.executePostExportScript();

        ScriptingFixture inner(true);
        inner.setUp();
        inner.scripting.executePostExportScript();
        ASSERT_TRUE(writeText(QStringLiteral("/tmp/mlvapp_path/new.txt"), ""));
        ASSERT_TRUE(writeText(QStringLiteral("/tmp/mlvapp_path/output_folder.txt"), "another export"));

        const std::string problem = inner.tearDown();
        // A folder that could not be moved is still the one that every export uses. Then this row fails with the report and
        // deletes nothing. It also never goes on with an empty path, which would be the current folder.
        ASSERT_EQ(std::string(), inner.usedFolder().isEmpty() ? "no used folder; " + problem : std::string());
        const QDir used(inner.usedFolder());
        // Removes a file of this row, and only while it holds what this row wrote.
        const auto stayed = [&](const char * name, const std::string & text) {
            const QString path = used.filePath(QString::fromLatin1(name));
            return readText(path) == text && QFile::remove(path);
        };
        const bool newFileStayed = stayed("new.txt", "");
        const bool otherExportStayed = stayed("output_folder.txt", "another export");

        ASSERT_EQ(std::string("line one\nline two\n"), readText(QStringLiteral("/tmp/mlvapp_path/file_names.txt")));
        ASSERT_TRUE(newFileStayed);
        ASSERT_TRUE(otherExportStayed);
        ASSERT_NE(std::string(), problem);
        ASSERT_EQ(std::string(), inner.tearDown());
    });
}
