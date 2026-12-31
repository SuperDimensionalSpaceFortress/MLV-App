// EXPORT-SCRIPT-TIFF-MARKER-LIFETIME-1: a post-export script finds /tmp/mlvapp_path/tif_creation if and only if the export
// that started it was an image sequence. The rows use the real Scripting class and look only at the files it leaves. They do
// not wait for the started script: on Windows /bin/bash does not exist and the start fails, which is expected.
#include "../common/minitest.h"
#include "../../platform/qt/Scripting.h"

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
    ScriptingFixture() :
        m_lock(QDir(QDir::tempPath()).filePath(QStringLiteral("mlvapp_test_scripting_tiff_marker.lock")))
    {
    }

    ~ScriptingFixture()
    {
        if (!m_installedScript.isEmpty()) {
            QFile::remove(m_installedScript);
        }
        if (m_ownsAppPath && QFileInfo::exists(kAppPath)) {
            QDir(kAppPath).removeRecursively();
        }
        if (!m_setAside.isEmpty() && !QDir().rename(m_setAside, kAppPath)) {
            std::cerr << "[WARN] could not rename " << m_setAside.toStdString() << " back to "
                      << kAppPath.toStdString() << "\n";
        }
        if (m_madeTmp) {
            QDir().rmdir(kTmp); // removes an empty folder only
        }
    }

    void setUp()
    {
        // The folder has one fixed path per machine, so two test runs must not use it at the same time.
        ASSERT_TRUE(m_lock.tryLock(60000));

        if (!QFileInfo::exists(kTmp)) {
            m_madeTmp = QDir().mkdir(kTmp);
            ASSERT_TRUE(m_madeTmp);
        }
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

    QString outputFolder() const { return m_folder.path(); }

    Scripting scripting;

private:
    QLockFile m_lock;
    QTemporaryDir m_folder;
    QString m_installedScript;
    QString m_setAside;
    bool m_ownsAppPath = false;
    bool m_madeTmp = false;
};

} // namespace

// An image sequence export, then a plain one. No script ran in between that deletes the marker, as with a user's own script.
TEST(ScriptingTiffMarker, APlainExportDoesNotSeeTheMarkerOfAnEarlierImageSequence)
{
    ScriptingFixture fixture;
    fixture.setUp();

    fixture.scripting.setNextScriptInputTiff(24.0f, fixture.outputFolder());
    fixture.scripting.executePostExportScript();
    ASSERT_TRUE(QFileInfo::exists(kMarker));

    fixture.scripting.executePostExportScript();
    ASSERT_FALSE(QFileInfo::exists(kMarker));
}

// The other order. This is a guard: an image sequence export must keep its marker, and the other files their content.
TEST(ScriptingTiffMarker, AnImageSequenceAfterAPlainExportHasItsMarkerAndFiles)
{
    ScriptingFixture fixture;
    fixture.setUp();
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
}
