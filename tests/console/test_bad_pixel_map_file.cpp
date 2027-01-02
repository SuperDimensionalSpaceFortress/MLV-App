// The bad pixel map file (BADPIXEL-MAP-LINE-MATCH-1, BAD-PIXEL-FILE-WRITE-UNCHECKED-1): a pixel is found and removed by its
// two numbers as a whole line, no damaged map is read past the end of a line, and a failed save leaves the old bytes and is
// reported. All files stand in a QTemporaryDir. BadPixelFileHandler.cpp and MainWindow.cpp are not linked into console_tests,
// so the last rows read them as text.
#include "../common/minitest.h"
#include "../common/repo_paths.h"
#include "../../platform/qt/BadPixelMapFile.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QLockFile>
#include <QRegularExpression>
#include <QTemporaryDir>

#include <cstdio>
#include <filesystem>
#include <functional>
#include <string>
#include <system_error>

#ifdef Q_OS_WIN
#include <windows.h>
#else
#include <unistd.h>
#endif

using bad_pixel_map_file::Pixel;

namespace {

const Pixel kPick = { 12, 34 };

// Line ends and tabs as visible text, so that a failed comparison can be read
std::string show(const QByteArray &bytes)
{
    QByteArray text = bytes;
    text.replace("\\", "\\\\").replace("\r", "\\r").replace("\n", "\\n").replace("\t", "\\t");
    return text.toStdString();
}

std::string show(const QVector<Pixel> &list)
{
    std::string text;
    for (const Pixel &pixel : list)
        text += std::to_string(pixel.x) + " " + std::to_string(pixel.y) + ";";
    return text;
}

QByteArray readFile(const QString &path)
{
    QFile file(path);
    ASSERT_TRUE(file.open(QIODevice::ReadOnly));
    return file.readAll();
}

void writeFile(const QString &path, const QByteArray &bytes)
{
    QFile file(path);
    ASSERT_TRUE(file.open(QIODevice::WriteOnly));
    ASSERT_TRUE(file.write(bytes) == bytes.size());
}

QStringList entries(const QTemporaryDir &dir)
{
    return QDir(dir.path()).entryList(QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot);
}

bool append(const QString &path, const QByteArray &line)
{
    QFile file(path);
    return bad_pixel_map_file::appendLine(file, line);
}

// 3 bytes reach the file, then the disk is full
class ShortWriteFile : public QFile
{
public:
    explicit ShortWriteFile(const QString &path) : QFile(path) {}
protected:
    qint64 writeData(const char *data, qint64 length) override
    {
        QFile::writeData(data, qMin(qint64(3), length));
        return -1;
    }
};

// The disk also refuses to cut the file back to its old size
class NoWayBackFile : public ShortWriteFile
{
public:
    explicit NoWayBackFile(const QString &path) : ShortWriteFile(path) {}
    bool resize(qint64) override { return false; }
};

#ifndef Q_OS_WIN
// Another program adds its pixel between the look at the size and the write
class SecondWriterFile : public QFile
{
public:
    explicit SecondWriterFile(const QString &path) : QFile(path) {}
protected:
    qint64 writeData(const char *data, qint64 length) override
    {
        QFile other(fileName());
        if (!other.open(QIODevice::WriteOnly | QIODevice::Append) || other.write("70 80\n") != 6) return -1;
        other.close();
        return QFile::writeData(data, length);
    }
};
#endif

// A second copy of the app changes the same map right before this copy opens it or writes to it
class SecondCopyFile : public QFile
{
public:
    enum When { BeforeOpen, BeforeWrite };
    SecondCopyFile(const QString &path, When when, bool diskFull, const std::function<bool()> &secondCopy)
        : QFile(path), m_when(when), m_diskFull(diskFull), m_secondCopy(secondCopy) {}
    bool secondCopySaved = false;
    bool open(OpenMode mode) override
    {
        if (m_when == BeforeOpen) secondCopySaved = m_secondCopy();
        return QFile::open(mode);
    }
protected:
    qint64 writeData(const char *data, qint64 length) override
    {
        if (m_when == BeforeWrite) secondCopySaved = m_secondCopy();
        if (!m_diskFull) return QFile::writeData(data, length);
        QFile::writeData(data, qMin(qint64(3), length));
        return -1;
    }
private:
    When m_when;
    bool m_diskFull;
    std::function<bool()> m_secondCopy;
};

// Gives the permissions back also when an assertion throws
class ReadOnlyGuard
{
public:
    explicit ReadOnlyGuard(const QString &path) : m_path(path), m_old(QFile::permissions(path))
    {
        m_set = QFile::setPermissions(path, QFileDevice::ReadOwner | QFileDevice::ReadUser);
    }
    ~ReadOnlyGuard() { QFile::setPermissions(m_path, m_old); }
    bool isSet() const { return m_set; }
private:
    QString m_path;
    QFileDevice::Permissions m_old;
    bool m_set;
};

// A line of another tool, behind one line of the app
void checkForeignLine(const QByteArray &line)
{
    const QByteArray before("50 60\n");
    const QByteArray map = before + line;
    ASSERT_TRUE(bad_pixel_map_file::containsPixel(map, kPick));
    ASSERT_EQ(show(before), show(bad_pixel_map_file::withoutPixel(map, kPick)));
}

// The loop of load_pixel_map in src/mlv/llrawproc/pixelproc.c, with a limit of turns
QVector<Pixel> decoderPixels(const QByteArray &bytes)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString path = dir.filePath("map.bpm");
    writeFile(path, bytes);
    FILE *f = std::fopen(QFile::encodeName(path).constData(), "r");
    ASSERT_TRUE(f != nullptr);
    QVector<Pixel> result;
    int x = 0, y = 0;
    for (int turn = 0; turn < 100 && fscanf(f, "%d%*[ \t]%d%*[^\n]", &x, &y) != EOF; ++turn)
        result.append(Pixel{ static_cast<quint32>(x), static_cast<quint32>(y) });
    std::fclose(f);
    return result;
}

void checkLikeDecoder(const QByteArray &bytes, const std::string &expected)
{
    ASSERT_EQ(expected, show(decoderPixels(bytes)));
    ASSERT_EQ(expected, show(bad_pixel_map_file::pixels(bytes)));
}

QString readRepoFile(const QString &relativePath)
{
    const QString path = repo_file_path(relativePath);
    ASSERT_FALSE(path.isEmpty());
    QFile file(path);
    ASSERT_TRUE(file.open(QIODevice::ReadOnly | QIODevice::Text));
    return QString::fromUtf8(file.readAll());
}

QString functionBody(const QString &source, const QString &signature)
{
    const auto at = source.indexOf(signature);
    ASSERT_TRUE(at >= 0);
    const auto end = source.indexOf(QStringLiteral("\n}\n"), at);
    ASSERT_TRUE(end > at);
    return source.mid(at, end - at + 3);
}

} // namespace

// ---- 1: whole lines only

TEST(BadPixelMapFile, R01_PartOfAnotherLineIsNotThePixel)
{
    const QByteArray map("112 34\n");
    ASSERT_EQ(show(map), show(bad_pixel_map_file::withoutPixel(map, kPick)));
    ASSERT_FALSE(bad_pixel_map_file::containsPixel(map, kPick));
}

TEST(BadPixelMapFile, R01_RemovalDoesNotGlueTwoOtherLines)
{
    const QByteArray map("112 34\n50 60\n");
    ASSERT_EQ(show(map), show(bad_pixel_map_file::withoutPixel(map, kPick)));
    ASSERT_FALSE(bad_pixel_map_file::containsPixel(map, kPick));
}

// ---- 2: damaged lines

TEST(BadPixelMapFile, R02_LoneNumberIsNoPixel)
{
    ASSERT_EQ(std::string(), show(bad_pixel_map_file::pixels("1")));
}

TEST(BadPixelMapFile, R02_LoneNumberBehindAPixelIsNoPixel)
{
    ASSERT_EQ(std::string("112 34;"), show(bad_pixel_map_file::pixels("112 34\n1")));
}

TEST(BadPixelMapFile, R02_LineOfSpacesIsNoPixel)
{
    ASSERT_EQ(std::string(), show(bad_pixel_map_file::pixels("  \n")));
}

TEST(BadPixelMapFile, R02_TabSeparatesTheTwoNumbers)
{
    ASSERT_EQ(std::string("12 34;"), show(bad_pixel_map_file::pixels("12\t34\n")));
}

// ---- 3: lines of another tool

TEST(BadPixelMapFile, R03_ForeignLineCrLf) { checkForeignLine("12 34\r\n"); }
TEST(BadPixelMapFile, R03_ForeignLineTwoSpaces) { checkForeignLine("12  34\n"); }
TEST(BadPixelMapFile, R03_ForeignLineTab) { checkForeignLine("12\t34\n"); }
TEST(BadPixelMapFile, R03_ForeignLineNoLineEnd) { checkForeignLine("12 34"); }
TEST(BadPixelMapFile, R03_ForeignLineLeadingZero) { checkForeignLine("012 34\n"); }
TEST(BadPixelMapFile, R03_ForeignLineTextBehind) { checkForeignLine("12 34 # hot\n"); }

// ---- 4: adding behind a last line without a line end

TEST(BadPixelMapFile, R04_AddingStartsANewLine)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString path = dir.filePath("map.bpm");
    writeFile(path, "50 60");
    append(path, "12 34\n");
    ASSERT_EQ(show(QByteArray("50 60\n12 34\n")), show(readFile(path)));
}

// ---- 5: control, lines that are no pixel stay

TEST(BadPixelMapFile, R05_RemovalKeepsLinesThatAreNoPixel)
{
    const QByteArray rest("#FPM 80000331\r\n1\n\nhot pixels of this camera\n");
    ASSERT_EQ(show(rest), show(bad_pixel_map_file::withoutPixel(rest + "12 34\n", kPick)));
}

// ---- 6: control, the same pixels as the decoder

TEST(BadPixelMapFile, R06_LikeDecoderPlain) { checkLikeDecoder("12 34\n50 60\n", "12 34;50 60;"); }
TEST(BadPixelMapFile, R06_LikeDecoderCrLf) { checkLikeDecoder("12 34\r\n50 60\r\n", "12 34;50 60;"); }
TEST(BadPixelMapFile, R06_LikeDecoderTab) { checkLikeDecoder("12\t34\n50 60\n", "12 34;50 60;"); }
TEST(BadPixelMapFile, R06_LikeDecoderSpaces) { checkLikeDecoder("  12   34  \n50 60\n", "12 34;50 60;"); }
TEST(BadPixelMapFile, R06_LikeDecoderTextBehind) { checkLikeDecoder("12 34 # hot\n50 60 7\n", "12 34;50 60;"); }

TEST(BadPixelMapFile, R06_DecoderStillReadsWithThisLoop)
{
    const QString loader = functionBody(readRepoFile(QStringLiteral("src/mlv/llrawproc/pixelproc.c")),
                                        QStringLiteral("static int load_pixel_map("));
    ASSERT_TRUE(loader.contains(QStringLiteral("while (fscanf(f, \"%d%*[ \\t]%d%*[^\\n]\", &x, &y) != EOF)")));
}

// ---- 7: a short write while adding

TEST(BadPixelMapFile, R07_ShortWriteLeavesTheOldBytes)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString path = dir.filePath("map.bpm");
    const QByteArray map("50 60\n70 80\n");
    writeFile(path, map);
    bool saved = true;
    {
        ShortWriteFile file(path);
        saved = bad_pixel_map_file::appendLine(file, "12 34\n");
    }
    ASSERT_EQ(show(map), show(readFile(path)));
    ASSERT_FALSE(saved);
}

TEST(BadPixelMapFile, R07_ShortWriteLeavesNoNewFile)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    bool saved = true;
    {
        ShortWriteFile file(dir.filePath("map.bpm"));
        saved = bad_pixel_map_file::appendLine(file, "12 34\n");
    }
    ASSERT_TRUE(entries(dir).isEmpty());
    ASSERT_FALSE(saved);
}

TEST(BadPixelMapFile, R07_ShortWriteAndNoCutLeaveTheOldBytes)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString path = dir.filePath("map.bpm");
    const QByteArray map("50 60\n70 80\n");
    writeFile(path, map);
    bool saved = true;
    {
        NoWayBackFile file(path);
        saved = bad_pixel_map_file::appendLine(file, "12 34\n");
    }
    ASSERT_EQ(show(map), show(readFile(path)));
    ASSERT_TRUE(entries(dir) == QStringList{ "map.bpm" });
    ASSERT_FALSE(saved);
}

#ifndef Q_OS_WIN
// Not on Windows: Qt writes there at the place of its own handle, also in append mode
TEST(BadPixelMapFile, R07_AddingKeepsThePixelOfASecondCopyOfTheApp)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString path = dir.filePath("map.bpm");
    writeFile(path, "50 60\n");
    {
        SecondWriterFile file(path);
        ASSERT_TRUE(bad_pixel_map_file::appendLine(file, "12 34\n"));
    }
    ASSERT_EQ(show(QByteArray("50 60\n70 80\n12 34\n")), show(readFile(path)));
}
#endif

// ---- 8: a removal never writes over the old bytes

TEST(BadPixelMapFile, R08_RemovalReplacesTheFileAsAWhole)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString path = dir.filePath("map.bpm");
    const QString link = dir.filePath("link.bpm");
    const QByteArray map("50 60\n12 34\n70 80\n");
    writeFile(path, map);
    std::error_code error;
    std::filesystem::create_hard_link(std::filesystem::path(path.toStdWString()),
                                      std::filesystem::path(link.toStdWString()), error);
    if (error) SKIP_TEST("no hard link on this file system: " + error.message());
    ASSERT_TRUE(bad_pixel_map_file::removePixel(path, kPick));
    ASSERT_EQ(show(QByteArray("50 60\n70 80\n")), show(readFile(path)));
    ASSERT_EQ(show(map), show(readFile(link)));
}

// ---- 9: the file cannot be opened

TEST(BadPixelMapFile, R09_PathIsAFolder)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const bool added = append(dir.path(), "12 34\n");
    const bool removed = bad_pixel_map_file::removePixel(dir.path(), kPick);
    ASSERT_TRUE(QFileInfo(dir.path()).isDir());
    ASSERT_TRUE(entries(dir).isEmpty());
    ASSERT_FALSE(added);
    ASSERT_FALSE(removed);
}

TEST(BadPixelMapFile, R09_ParentFolderIsMissing)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString path = dir.filePath("absent/map.bpm");
    const bool added = append(path, "12 34\n");
    const bool removed = bad_pixel_map_file::removePixel(path, kPick);
    ASSERT_TRUE(entries(dir).isEmpty());
    ASSERT_FALSE(added);
    ASSERT_FALSE(removed);
}

// ---- 10: the file cannot be written

TEST(BadPixelMapFile, R10_ReadOnlyMap)
{
#ifndef Q_OS_WIN
    if (geteuid() == 0) SKIP_TEST("root writes read-only files");
#endif
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString path = dir.filePath("map.bpm");
    const QByteArray map("50 60\n12 34\n");
    writeFile(path, map);
    ReadOnlyGuard guard(path);
    ASSERT_TRUE(guard.isSet());
    const bool added = append(path, "70 80\n");
    const bool removed = bad_pixel_map_file::removePixel(path, kPick);
    ASSERT_EQ(show(map), show(readFile(path)));
    ASSERT_TRUE(entries(dir) == QStringList{ "map.bpm" });
    ASSERT_FALSE(added);
    ASSERT_FALSE(removed);
}

#ifdef Q_OS_WIN
TEST(BadPixelMapFile, R10_MapHeldByAnotherProgram)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString path = dir.filePath("map.bpm");
    const QByteArray map("50 60\n12 34\n");
    writeFile(path, map);
    const HANDLE handle = CreateFileW(QDir::toNativeSeparators(path).toStdWString().c_str(), GENERIC_READ, 0, nullptr,
                                      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    ASSERT_TRUE(handle != INVALID_HANDLE_VALUE);
    const bool added = append(path, "70 80\n");
    const bool removed = bad_pixel_map_file::removePixel(path, kPick);
    CloseHandle(handle);
    ASSERT_EQ(show(map), show(readFile(path)));
    ASSERT_FALSE(added);
    ASSERT_FALSE(removed);
}
#endif

// ---- 11: controls, a map that only the app wrote keeps today's bytes

TEST(BadPixelMapFile, R11_AppWrittenMapKeepsItsBytes)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString path = dir.filePath("map.bpm");
    ASSERT_TRUE(append(path, "12 34\n"));
    ASSERT_EQ(show(QByteArray("12 34\n")), show(readFile(path)));
    ASSERT_TRUE(append(path, "50 60\n"));
    ASSERT_EQ(show(QByteArray("12 34\n50 60\n")), show(readFile(path)));
    ASSERT_TRUE(bad_pixel_map_file::removePixel(path, kPick));
    ASSERT_EQ(show(QByteArray("50 60\n")), show(readFile(path)));
    ASSERT_TRUE(bad_pixel_map_file::removePixel(path, kPick));
    ASSERT_EQ(show(QByteArray("50 60\n")), show(readFile(path)));
    ASSERT_TRUE(bad_pixel_map_file::removePixel(path, Pixel{ 50, 60 }));
    ASSERT_EQ(std::string(), show(readFile(path)));
    ASSERT_TRUE(entries(dir) == QStringList{ "map.bpm" });
}

// ---- 12: wiring, a check of the text and no proof of behaviour

TEST(BadPixelMapFile, R12_HandlerUsesTheHelper)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/BadPixelFileHandler.cpp"));
    const QString crosses = functionBody(source, QStringLiteral("void BadPixelFileHandler::crossesPrepareAll("));
    ASSERT_TRUE(crosses.contains(QStringLiteral("bad_pixel_map_file::pixels( bytes )")));
    ASSERT_FALSE(crosses.contains(QStringLiteral("at( 0 )")));
    ASSERT_FALSE(crosses.contains(QStringLiteral("at( 1 )")));
    ASSERT_FALSE(crosses.contains(QStringLiteral("split(")));
    ASSERT_TRUE(crosses.contains(QStringLiteral("bad_pixel_map_file::readMap( fileName, &bytes );")));
    const QString included = functionBody(source, QStringLiteral("bool BadPixelFileHandler::isPixelIncluded("));
    ASSERT_TRUE(included.contains(QStringLiteral("*readable = bad_pixel_map_file::readMap( fileName, &bytes );")));
    ASSERT_FALSE(included.contains(QStringLiteral("exists()")));
    ASSERT_TRUE(included.contains(QStringLiteral("return bad_pixel_map_file::containsPixel( bytes, { xCor, yCor } );")));
    const QString add = functionBody(source, QStringLiteral("bool BadPixelFileHandler::addPixel("));
    ASSERT_TRUE(add.contains(QStringLiteral("return bad_pixel_map_file::appendLine( file, getPixelLine( xCor, yCor ).toLatin1() );")));
    const QString remove = functionBody(source, QStringLiteral("bool BadPixelFileHandler::removePixel("));
    ASSERT_TRUE(remove.contains(QStringLiteral("return bad_pixel_map_file::removePixel( fileName, { xCor, yCor } );")));
}

TEST(BadPixelMapFile, R12_PickerTellsAFailedSaveLast)
{
    const QString picked = functionBody(readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp")),
                                        QStringLiteral("void MainWindow::badPixelPicked( int x, int y )"));
    const auto included = picked.indexOf(QStringLiteral("const bool included = BadPixelFileHandler::isPixelIncluded( m_pMlvObject, x, y, &readable );"));
    // A map that cannot be read is not changed: nobody knows whether the pixel is in it
    const auto saved = picked.indexOf(QStringLiteral("const bool saved = readable && ( included"));
    ASSERT_TRUE(included >= 0);
    ASSERT_TRUE(saved > included);
    ASSERT_TRUE(picked.indexOf(QStringLiteral("? BadPixelFileHandler::removePixel( m_pMlvObject, x, y )"), saved) > saved);
    ASSERT_TRUE(picked.indexOf(QStringLiteral(": BadPixelFileHandler::addPixel( m_pMlvObject, x, y ) );"), saved) > saved);
    const auto refreshed = picked.lastIndexOf(QStringLiteral("m_frameChanged = true;"));
    const auto failed = picked.indexOf(QStringLiteral("if( !saved )"));
    const auto message = picked.indexOf(QStringLiteral("QMessageBox::critical("));
    ASSERT_TRUE(refreshed > saved);
    ASSERT_TRUE(failed > refreshed);
    ASSERT_TRUE(message > failed);
    ASSERT_TRUE(picked.indexOf(QStringLiteral("!readable ? tr( \"The bad pixel map was not changed, because\\n%1\\ncould not be read.\" )"), message) > message);
    ASSERT_TRUE(picked.count(QStringLiteral("QMessageBox::")) == 1);
    // Nothing follows the message: its statement ends the block, and the block ends the function
    const auto end = picked.indexOf(QStringLiteral(");\n    }\n}\n"), message);
    ASSERT_TRUE(end > message);
    ASSERT_FALSE(picked.mid(message, end - message).contains(QStringLiteral(";\n")));
}

TEST(BadPixelMapFile, R12_PlacesInTheMapAreNotCutTo32Bits)
{
    // A map of 2 GiB is too large for a test. An int place would turn negative there, and the walk would never end.
    ASSERT_EQ(sizeof(qint64), sizeof(bad_pixel_map_file::lineEnd(QByteArray(), 0)));
    // Both walks over the lines, as text
    const QString header = readRepoFile(QStringLiteral("platform/qt/BadPixelMapFile.h"));
    ASSERT_TRUE(header.count(QStringLiteral("for( qint64 from = 0, to = 0; from < bytes.size(); from = to )")) == 2);
    ASSERT_TRUE(header.count(QStringLiteral("lineEnd( bytes, from )")) == 2);
}

// ---- 13: every short line against an independent reading of the rule

TEST(BadPixelMapFile, R13_EveryShortLineFollowsTheRule)
{
    // All lines of up to 5 characters out of these 7, and the numbers around the largest int
    const QByteArray alphabet("10 \t-\rx");
    QList<QByteArray> lines{ QByteArray() };
    for (int from = 0, length = 1; length <= 5; ++length) {
        const int to = static_cast<int>(lines.size());
        for (; from < to; ++from)
            for (const char c : alphabet) lines.append(lines.at(from) + c);
    }
    for (const char *number : { "2147483646", "2147483647", "2147483648", "4294967295", "4294967296", "4294967308",
                                "18446744073709551616", "18446744073709551628", "00000000000000000000012" }) {
        lines.append(QByteArray(number) + " 34");
        lines.append(QByteArray("12 ") + number);
    }
    const QRegularExpression rule(QStringLiteral("\\A[ \\t]*0*([0-9]+)[ \\t]+0*([0-9]+)"));
    const auto fits = [](const QString &digits) {
        const QString largest = QStringLiteral("2147483647");
        return digits.size() < largest.size() || (digits.size() == largest.size() && digits <= largest);
    };
    const QByteArray other("50 60\n");
    int pixelLines = 0;
    for (const QByteArray &line : lines) {
        const QRegularExpressionMatch match = rule.match(QString::fromLatin1(line));
        const bool isPixel = match.hasMatch() && fits(match.captured(1)) && fits(match.captured(2));
        const std::string expected = isPixel
            ? show(QVector<Pixel>{ Pixel{ match.captured(1).toUInt(), match.captured(2).toUInt() } }) : std::string();
        const QVector<Pixel> read = bad_pixel_map_file::pixels(line);
        if (show(read) != expected) ASSERT_EQ(show(line) + " -> " + expected, show(line) + " -> " + show(read));
        if (!isPixel) continue;
        ++pixelLines;
        const QByteArray map = other + line + "\n" + other;
        const QByteArray rest = bad_pixel_map_file::withoutPixel(map, read.at(0));
        if (rest != other + other) ASSERT_EQ(show(line) + " -> " + show(other + other), show(line) + " -> " + show(rest));
    }
    ASSERT_TRUE(pixelLines > 100);
}

// ---- 14: two copies of the app change the same map. What a copy was told is saved must be in the map.

TEST(BadPixelMapFile, R14_FailedAddKeepsThePixelOfASecondCopy)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString path = dir.filePath("map.bpm");
    writeFile(path, "50 60\n");
    bool otherSaved = false;
    {
        SecondCopyFile file(path, SecondCopyFile::BeforeWrite, true, [&] { return append(path, "70 80\n"); });
        ASSERT_FALSE(bad_pixel_map_file::appendLine(file, "12 34\n"));
        otherSaved = file.secondCopySaved;
    }
    ASSERT_EQ(show(QByteArray(otherSaved ? "50 60\n70 80\n" : "50 60\n")), show(readFile(path)));
    ASSERT_TRUE(append(path, "70 80\n")); // the map is free again
}

TEST(BadPixelMapFile, R14_FailedFirstAddKeepsTheMapOfASecondCopy)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString path = dir.filePath("map.bpm");
    bool otherSaved = false;
    {
        SecondCopyFile file(path, SecondCopyFile::BeforeOpen, true, [&] { return append(path, "70 80\n"); });
        ASSERT_FALSE(bad_pixel_map_file::appendLine(file, "12 34\n"));
        otherSaved = file.secondCopySaved;
    }
    ASSERT_TRUE(entries(dir) == (otherSaved ? QStringList{ "map.bpm" } : QStringList()));
    if (otherSaved) ASSERT_EQ(show(QByteArray("70 80\n")), show(readFile(path)));
}

// On Windows also green without the lock: a file that is open there cannot be replaced
TEST(BadPixelMapFile, R14_AddIsInTheMapWhenASecondCopyRemoves)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString path = dir.filePath("map.bpm");
    writeFile(path, "50 60\n12 34\n");
    bool otherSaved = false;
    {
        SecondCopyFile file(path, SecondCopyFile::BeforeWrite, false,
                            [&] { return bad_pixel_map_file::removePixel(path, kPick); });
        ASSERT_TRUE(bad_pixel_map_file::appendLine(file, "70 80\n"));
        otherSaved = file.secondCopySaved;
    }
    ASSERT_EQ(show(QByteArray(otherSaved ? "50 60\n70 80\n" : "50 60\n12 34\n70 80\n")), show(readFile(path)));
}

TEST(BadPixelMapFile, R14_NothingChangesWhileASecondCopyHoldsTheMap)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString path = dir.filePath("map.bpm");
    const QByteArray map("50 60\n12 34\n");
    writeFile(path, map);
    QLockFile other(path + ".lock");
    other.setStaleLockTime(0);
    ASSERT_TRUE(other.tryLock(0));
    const bool added = append(path, "70 80\n");
    const QByteArray afterAdd = readFile(path);
    const bool removed = bad_pixel_map_file::removePixel(path, kPick);
    const QByteArray afterRemoval = readFile(path);
    other.unlock();
    ASSERT_EQ(show(map), show(afterAdd));
    ASSERT_EQ(show(map), show(afterRemoval));
    ASSERT_FALSE(added);
    ASSERT_FALSE(removed);
    ASSERT_TRUE(append(path, "70 80\n"));
    ASSERT_TRUE(bad_pixel_map_file::removePixel(path, kPick));
    ASSERT_EQ(show(QByteArray("50 60\n70 80\n")), show(readFile(path)));
    ASSERT_TRUE(entries(dir) == QStringList{ "map.bpm" });
}

// ---- 15: a map that cannot be read is not an empty map

TEST(BadPixelMapFile, R15_NoMapIsAnEmptyMap)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    QByteArray bytes("old");
    ASSERT_TRUE(bad_pixel_map_file::readMap(dir.filePath("map.bpm"), &bytes));
    ASSERT_EQ(std::string(), show(bytes));
    ASSERT_TRUE(entries(dir).isEmpty());
}

#ifdef Q_OS_WIN
TEST(BadPixelMapFile, R15_HeldMapIsReportedAsNotRead)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString path = dir.filePath("map.bpm");
    const QByteArray map("12 34\n");
    writeFile(path, map);
    const HANDLE handle = CreateFileW(QDir::toNativeSeparators(path).toStdWString().c_str(), GENERIC_READ, 0, nullptr,
                                      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    ASSERT_TRUE(handle != INVALID_HANDLE_VALUE);
    QByteArray bytes;
    const bool readWhileHeld = bad_pixel_map_file::readMap(path, &bytes);
    CloseHandle(handle);
    ASSERT_FALSE(readWhileHeld);
    ASSERT_TRUE(bad_pixel_map_file::readMap(path, &bytes));
    ASSERT_EQ(show(map), show(bytes));
}
#endif

// ---- 16: a lock file that was left behind stops an edit for 30 s at most. An edit takes some milliseconds.

TEST(BadPixelMapFile, R16_LeftOverLockFreesTheMapAfterThirtySeconds)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString path = dir.filePath("map.bpm");
    const QString lockFile = path + ".lock";
    QByteArray liveOwner;
    {
        QLockFile lock(lockFile);
        ASSERT_TRUE(lock.tryLock(0));
        liveOwner = readFile(lockFile);
    }
    ASSERT_FALSE(liveOwner.isEmpty());
    // Empty: its process died before it wrote its name. With a live owner: the delete at its end failed.
    // The ages keep 5 s to the bound on the side that the running clock moves to it. Negative: the clock was set back.
    for (const QByteArray &owner : { QByteArray(), liveOwner })
        for (const int seconds : { 0, 1, 5, 10, 15, 20, 25, 31, 32, 35, 45, 60, 3600, -20, -40, -3600 })
            for (const bool add : { true, false }) {
                writeFile(path, "50 60\n12 34\n");
                writeFile(lockFile, owner);
                {
                    QFile file(lockFile);
                    ASSERT_TRUE(file.open(QIODevice::ReadWrite));
                    ASSERT_TRUE(file.setFileTime(QDateTime::currentDateTimeUtc().addSecs(-seconds), QFileDevice::FileModificationTime));
                }
                const bool saved = add ? append(path, "70 80\n") : bad_pixel_map_file::removePixel(path, kPick);
                const bool free = seconds > 30 || seconds < -30;
                const std::string input = std::to_string(seconds) + (owner.isEmpty() ? " s, empty, " : " s, live owner, ") + (add ? "add: " : "remove: ");
                const QByteArray expected(!free ? "50 60\n12 34\n" : add ? "50 60\n12 34\n70 80\n" : "50 60\n");
                ASSERT_EQ(input + show(expected), input + show(readFile(path)));
                ASSERT_TRUE(saved == free);
                ASSERT_TRUE(entries(dir) == (free ? QStringList{ "map.bpm" } : QStringList({ "map.bpm", "map.bpm.lock" })));
            }
}

TEST(BadPixelMapFile, R16_TheBoundIsThirtySecondsOnBothSides)
{
    for (qint64 age = -60000; age <= 60000; age += 25)
        if (bad_pixel_map_file::isLeftBehind(age) != (age < -30000 || age > 30000)) ASSERT_EQ(std::string("bound"), std::to_string(age));
    for (const qint64 age : { -30001, -30000, 30000, 30001 })
        ASSERT_TRUE(bad_pixel_map_file::isLeftBehind(age) == (age == -30001 || age == 30001));
}

#ifdef Q_OS_WIN
// A full disk: Qt makes the lock file, cannot write its name into it, and keeps it open until the app ends
TEST(BadPixelMapFile, R16_LockFileThatNobodyCanDelete)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString path = dir.filePath("map.bpm");
    writeFile(path, "50 60\n12 34\n");
    const HANDLE handle = CreateFileW(QDir::toNativeSeparators(path + ".lock").toStdWString().c_str(), GENERIC_READ | GENERIC_WRITE,
                                      FILE_SHARE_READ, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    ASSERT_TRUE(handle != INVALID_HANDLE_VALUE);
    const bool savedWhileNew = append(path, "70 80\n");
    FILETIME now;
    GetSystemTimeAsFileTime(&now);
    const quint64 minuteAgo = ((quint64(now.dwHighDateTime) << 32) | now.dwLowDateTime) - 600000000ull;
    const FILETIME old = { static_cast<DWORD>(minuteAgo), static_cast<DWORD>(minuteAgo >> 32) };
    const bool aged = SetFileTime(handle, nullptr, nullptr, &old) != 0;
    const bool added = append(path, "70 80\n");
    const bool removed = bad_pixel_map_file::removePixel(path, kPick);
    CloseHandle(handle);
    ASSERT_TRUE(aged);
    ASSERT_FALSE(savedWhileNew);
    ASSERT_EQ(show(QByteArray("50 60\n70 80\n")), show(readFile(path)));
    ASSERT_TRUE(added);
    ASSERT_TRUE(removed);
}
#endif

// ---- 17: two paths to one map have one lock

TEST(BadPixelMapFile, R17_LinkToTheMapHasTheSameLock)
{
    QTemporaryDir dir;
    QTemporaryDir otherDir;
    ASSERT_TRUE(dir.isValid() && otherDir.isValid());
    const QString path = dir.filePath("map.bpm");
    const QString link = otherDir.filePath("map.bpm");
    const QByteArray map("50 60\n12 34\n");
    writeFile(path, map);
#ifdef Q_OS_WIN
    // The std::filesystem of MinGW has no symbolic links. 2: also for a user who is no administrator, when Windows is set so
    if (!CreateSymbolicLinkW(QDir::toNativeSeparators(link).toStdWString().c_str(), QDir::toNativeSeparators(path).toStdWString().c_str(), 2))
        SKIP_TEST("no symbolic link for this user: error " + std::to_string(GetLastError()));
#else
    ASSERT_TRUE(QFile::link(path, link));
#endif
    QLockFile other(path + ".lock");
    ASSERT_TRUE(other.tryLock(0));
    const bool added = append(link, "70 80\n");
    const bool removed = bad_pixel_map_file::removePixel(link, kPick);
    const QByteArray whileHeld = readFile(path);
    other.unlock();
    ASSERT_EQ(show(map), show(whileHeld));
    ASSERT_FALSE(added);
    ASSERT_FALSE(removed);
    ASSERT_TRUE(append(link, "70 80\n"));
    ASSERT_EQ(show(map + "70 80\n"), show(readFile(path)));
}
