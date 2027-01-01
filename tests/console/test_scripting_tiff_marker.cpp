// EXPORT-SCRIPT-TIFF-MARKER-LIFETIME-1: a post-export script finds the file tif_creation if and only if the export that started
// it was an image sequence. The rows use the real Scripting class in a temporary folder of their own, so they never touch the
// /tmp/mlvapp_path of an app on this machine. No script runs: the rows record what would be started.
#include "../common/minitest.h"
#include "../../platform/qt/Scripting.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QProcess>
#include <QProcessEnvironment>
#include <QString>
#include <QStringList>
#include <QTemporaryDir>
#include <QUuid>

#include <iostream>

namespace {

// Scripting only writes these lines out, so any two strings do.
const QStringList kNames = QStringList() << QStringLiteral("line one") << QStringLiteral("line two");

std::string readText(const QString & path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        return "<cannot open " + path.toStdString() + ">";
    }
    return file.readAll().toStdString();
}

// "kind|output folder|TIFF folders" as a script would get them.
std::string variablesOf(const QProcessEnvironment & environment)
{
    QStringList values;
    for (const char * name : {"MLVAPP_EXPORT_KIND", "MLVAPP_OUTPUT_FOLDER", "MLVAPP_TIFF_FOLDERS"}) {
        values << environment.value(QString::fromLatin1(name), QStringLiteral("not set"));
    }
    return values.join(QLatin1Char('|')).toStdString();
}

class RecordingScripting : public Scripting
{
public:
    explicit RecordingScripting(const QString & handoffFolder) : Scripting(nullptr, handoffFolder) {}

    // "program arguments kind|output folder|TIFF folders" of every start
    QStringList starts;

protected:
    void startScript(QProcess & process) override
    {
        starts << process.program() + QLatin1Char(' ') + process.arguments().join(QLatin1Char(' ')) + QLatin1Char(' ')
                      + QString::fromStdString(variablesOf(process.processEnvironment()));
    }
};

// Installs one script beside this executable, because Scripting looks for scripts only there. setUp() holds the assertions,
// because a throwing constructor would not run the destructor.
class ScriptingFixture
{
public:
    ~ScriptingFixture()
    {
        if (!m_installedScript.isEmpty() && !QFile::remove(m_installedScript)) {
            std::cerr << "[WARN] ScriptingFixture: cannot remove " << m_installedScript.toStdString() << "\n";
        }
    }

    void setUp()
    {
        ASSERT_TRUE(m_folder.isValid());
        QFile script(m_folder.filePath(scriptName));
        ASSERT_TRUE(script.open(QIODevice::WriteOnly));
        ASSERT_EQ(qint64(6), script.write("exit 0"));
        script.close();

        const QString installed = QDir(QCoreApplication::applicationDirPath()).filePath(scriptName);
        ASSERT_FALSE(QFileInfo::exists(installed));
        ASSERT_TRUE(scripting.installScript(script.fileName()));
        m_installedScript = installed;
        scripting.setPostExportScript(scriptName);
        ASSERT_NE(0, int(scripting.postExportScriptIndex()));
    }

    QString outputFolder() const { return m_folder.path(); }
    QString handoff(const char * name) const { return m_folder.filePath(QStringLiteral("handoff/") + QString::fromLatin1(name)); }
    bool markerExists() const { return QFileInfo::exists(handoff("tif_creation")); }

private:
    QTemporaryDir m_folder;
    QString m_installedScript;

public:
    const QString scriptName =
        QStringLiteral("mlvapp-test-") + QUuid::createUuid().toString(QUuid::WithoutBraces) + QStringLiteral(".command");
    RecordingScripting scripting{m_folder.filePath(QStringLiteral("handoff"))};
};

} // namespace

// An image sequence export, then a plain one. No script ran in between that deletes the marker, as with a user's own script.
TEST(ScriptingTiffMarker, APlainExportDoesNotSeeTheMarkerOfAnEarlierImageSequence)
{
    ScriptingFixture fixture;
    fixture.setUp();
    fixture.scripting.setNextScriptInputTiff(24.0f, fixture.outputFolder());
    fixture.scripting.executePostExportScript();
    ASSERT_TRUE(fixture.markerExists());

    fixture.scripting.executePostExportScript();
    ASSERT_FALSE(fixture.markerExists());
}

// The other order. This is a guard: an image sequence export must keep its marker, and the other files their content.
TEST(ScriptingTiffMarker, AnImageSequenceAfterAPlainExportHasItsMarkerAndFiles)
{
    ScriptingFixture fixture;
    fixture.setUp();
    fixture.scripting.setExportDir(fixture.outputFolder());
    fixture.scripting.setMlvFileNames(kNames);

    fixture.scripting.executePostExportScript();
    ASSERT_FALSE(fixture.markerExists());

    fixture.scripting.setNextScriptInputTiff(24.0f, fixture.outputFolder());
    fixture.scripting.executePostExportScript();
    ASSERT_TRUE(fixture.markerExists());
    ASSERT_EQ(fixture.outputFolder().toStdString(), readText(fixture.handoff("output_folder.txt")));
    ASSERT_EQ(std::string("line one\nline two\n"), readText(fixture.handoff("file_names.txt")));
    ASSERT_EQ(QCoreApplication::applicationDirPath().toStdString(), readText(fixture.handoff("app_path.txt")));
}

// Without this row the other ones pass also when no script is started at all.
TEST(ScriptingHandOff, EveryExportStartsTheChosenScriptOnceWithItsOwnVariables)
{
    ScriptingFixture fixture;
    fixture.setUp();
    fixture.scripting.setExportDir(QStringLiteral("/out"));
    fixture.scripting.setNextScriptExportKind(true);
    fixture.scripting.setNextScriptInputTiff(24.0f, fixture.outputFolder());
    fixture.scripting.addNextScriptTiffFolder(QStringLiteral("/out/A"));
    fixture.scripting.executePostExportScript();

    fixture.scripting.setExportDir(QStringLiteral("/other"));
    fixture.scripting.setNextScriptExportKind(false);
    fixture.scripting.executePostExportScript();

    const QString start = QStringLiteral("/bin/bash ") + fixture.scriptName + QLatin1Char(' ');
    ASSERT_EQ((start + QStringLiteral("sequence|/out|/out/A;") + start + QStringLiteral("plain|/other|")).toStdString(),
              fixture.scripting.starts.join(QLatin1Char(';')).toStdString());

    fixture.scripting.setPostExportScript(QStringLiteral("None"));
    fixture.scripting.executePostExportScript();
    ASSERT_EQ(2, int(fixture.scripting.starts.size()));
}

TEST(ScriptingHandOff, TheVariablesSayWhatThisExportWrote)
{
    qputenv("MLVAPP_EXPORT_KIND", "inherited");
    qputenv("MLVAPP_OUTPUT_FOLDER", "/inherited");
    qputenv("MLVAPP_TIFF_FOLDERS", "/inherited");
    qputenv("MLVAPP_TEST_OTHER", "kept");
    QTemporaryDir folder;
    Scripting scripting;
    scripting.setPostExportScript(uint16_t(1));
    const std::string plain = variablesOf(scripting.nextScriptEnvironment());
    // Also the variables of a batch that skipped every clip, and of a TIFF sequence that wrote no frame.
    scripting.setNextScriptExportKind(true);
    scripting.setNextScriptInputTiff(24.0f, folder.path());
    const std::string sequenceWithoutTiff = variablesOf(scripting.nextScriptEnvironment());
    scripting.addNextScriptTiffFolder(QStringLiteral("/out/B"));
    const std::string tiffSequence = variablesOf(scripting.nextScriptEnvironment());
    scripting.setExportDir(QStringLiteral("/out"));
    scripting.setNextScriptExportKind(false);
    const std::string laterPlain = variablesOf(scripting.nextScriptEnvironment());
    const bool otherVariableKept =
        scripting.nextScriptEnvironment().value(QStringLiteral("MLVAPP_TEST_OTHER")) == QLatin1String("kept");
    qunsetenv("MLVAPP_EXPORT_KIND");
    qunsetenv("MLVAPP_OUTPUT_FOLDER");
    qunsetenv("MLVAPP_TIFF_FOLDERS");
    qunsetenv("MLVAPP_TEST_OTHER");

    ASSERT_TRUE(folder.isValid());
    ASSERT_EQ(std::string("plain||"), plain);
    ASSERT_EQ(std::string("sequence||"), sequenceWithoutTiff);
    ASSERT_EQ(std::string("sequence||/out/B"), tiffSequence);
    ASSERT_EQ(std::string("plain|/out|"), laterPlain);
    ASSERT_TRUE(otherVariableKept);
}

// A name with a line break cannot be a line of the list. The script gets a message in its place, which no script takes for a
// folder, because it does not start with a slash.
TEST(ScriptingHandOff, TheFoldersAreThoseOfThisBatchOnePerLine)
{
    const std::string broken = "not processed because of a line break in its name, its files are kept: ";
    Scripting scripting;
    scripting.setExportDir(QStringLiteral("/out"));
    for (const char * name : {"/out/B", "/out/it's A", "/out/B", "/out/line\nfeed", "/out/carriage\rreturn"}) {
        scripting.addNextScriptTiffFolder(QString::fromLatin1(name));
    }
    ASSERT_EQ("/out/B\n/out/it's A\n" + broken + "/out/line feed\n" + broken + "/out/carriage return",
              scripting.nextScriptTiffFolders().toStdString());

    scripting.setExportDir(QStringLiteral("/out"));
    ASSERT_EQ(std::string(), scripting.nextScriptTiffFolders().toStdString());
}
