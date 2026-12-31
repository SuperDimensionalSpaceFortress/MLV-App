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
#include <QString>
#include <QStringList>
#include <QTemporaryDir>
#include <QUuid>

#include <iostream>

namespace {

// Scripting writes to these fixed paths. On Windows /tmp is a folder on the current drive.
const QString kTmp = QStringLiteral("/tmp");
const QString kAppPath = QStringLiteral("/tmp/mlvapp_path");
const QString kMarker = QStringLiteral("/tmp/mlvapp_path/tif_creation");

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

// Sets the user's own /tmp/mlvapp_path aside and installs one script beside this executable. setUp() holds the assertions,
// because a throwing constructor would not run the destructor that puts everything back.
class ScriptingFixture
{
public:
    ScriptingFixture() : m_lock(lockPath()) {}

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
        const bool this_run_alone_uses_mlvapp_path = lock();
        ASSERT_TRUE(this_run_alone_uses_mlvapp_path);

        const QString id = QUuid::createUuid().toString(QUuid::WithoutBraces);
        if (QFileInfo::exists(kAppPath)) {
            const QString aside = kAppPath + QStringLiteral(".set-aside-") + id;
            const bool existing_mlvapp_path_was_renamed_aside = QDir().rename(kAppPath, aside);
            ASSERT_TRUE(existing_mlvapp_path_was_renamed_aside);
            m_setAside = aside;
        }
        ASSERT_FALSE(QFileInfo::exists(kAppPath));
        m_ownsAppPath = true;

        ASSERT_TRUE(m_folder.isValid());
        const QString name = QStringLiteral("mlvapp-test-") + id + QStringLiteral(".command");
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
    // It removes only the files that Scripting writes, never a file that someone else put there.
    std::string tearDown()
    {
        if (!m_installedScript.isEmpty()) {
            if (QFileInfo::exists(m_installedScript) && !QFile::remove(m_installedScript)) {
                return "cannot remove " + m_installedScript.toStdString();
            }
            m_installedScript.clear();
        }
        if (m_ownsAppPath) {
            const QStringList written = QStringList()
                << QStringLiteral("app_path.txt") << QStringLiteral("output_folder.txt")
                << QStringLiteral("file_names.txt") << QStringLiteral("tif_creation");
            for (const QString & name : written) {
                QFile::remove(QDir(kAppPath).filePath(name));
            }
            if (QFileInfo::exists(kAppPath) && !QDir().rmdir(kAppPath)) {
                return "cannot remove " + kAppPath.toStdString() + setAsideNote();
            }
            m_ownsAppPath = false;
        }
        if (!m_setAside.isEmpty()) {
            if (!QDir().rename(m_setAside, kAppPath)) {
                return "cannot put the earlier folder back" + setAsideNote();
            }
            m_setAside.clear();
        }
        return std::string();
    }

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

    std::string setAsideNote() const
    {
        return m_setAside.isEmpty() ? std::string() : "; the earlier folder is " + m_setAside.toStdString();
    }

    QLockFile m_lock;
    QTemporaryDir m_folder;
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
        // Scripting only writes these lines out, so any two strings do.
        const QStringList names = QStringList() << QStringLiteral("line one") << QStringLiteral("line two");
        fixture.scripting.setExportDir(fixture.outputFolder());
        fixture.scripting.setMlvFileNames(names);

        fixture.scripting.executePostExportScript();
        ASSERT_FALSE(QFileInfo::exists(kMarker));

        fixture.scripting.setNextScriptInputTiff(24.0f, fixture.outputFolder());
        fixture.scripting.executePostExportScript();
        ASSERT_TRUE(QFileInfo::exists(kMarker));
        ASSERT_EQ(fixture.outputFolder().toStdString(), readText(QStringLiteral("/tmp/mlvapp_path/output_folder.txt")));
        ASSERT_EQ(std::string("line one\nline two\n"), readText(QStringLiteral("/tmp/mlvapp_path/file_names.txt")));
    });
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

// A file that the test did not make stays, and the row does not pass in silence while the earlier folder is still set aside.
TEST(ScriptingTiffMarker, AFolderThatCannotBePutBackIsReportedAndNothingForeignIsDeleted)
{
    withFixture([](ScriptingFixture & fixture) {
        fixture.scripting.executePostExportScript();
        const QString foreign = QStringLiteral("/tmp/mlvapp_path/not-from-the-test.txt");
        {
            QFile file(foreign);
            ASSERT_TRUE(file.open(QIODevice::WriteOnly));
        }
        const std::string problem = fixture.tearDown();
        const bool foreignIsStillThere = QFileInfo::exists(foreign);
        QFile::remove(foreign); // made by this row
        ASSERT_NE(std::string(), problem);
        ASSERT_TRUE(foreignIsStillThere);
    });
}
