#include "../../src/batch/CdngSequenceExport.h"
#include "../../src/batch/BatchContext.h"
#include "../../src/batch/BatchPrompts.h"
#include "../../src/batch/BatchRunner.h"
#include "../../src/dng/dng.h"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <system_error>
#include <thread>
#include <tuple>
#ifdef Q_OS_UNIX
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif
#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif
#include <QAtomicInt>
#include "../common/minitest.h"
#include "../common/repo_paths.h"
#include "mlv_pipeline_fixture.h"
#include "../../platform/qt/ExportCodecIds.h"

#include <QCoreApplication>
#include <QDate>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QList>
#include <QRegularExpression>
#include <QTemporaryDir>
#include <QTime>
#include <QTimeZone>

#ifdef QT_WIDGETS_LIB
#error The pipeline test target must remain buildable without QtWidgets.
#endif

namespace {
struct RestoreBatchPromptFlags
{
    const bool batchMode = BatchContext::isBatchMode();
    const bool skipErrors = BatchContext::skipErrors();
    ~RestoreBatchPromptFlags()
    {
        BatchContext::setBatchMode(batchMode);
        BatchContext::setSkipErrors(skipErrors);
    }
};
}

TEST(CdngSequenceExport, BatchPromptSkipRequiresExplicitPolicy)
{
    RestoreBatchPromptFlags restore;
    BatchContext::setBatchMode(true);
    BatchContext::setSkipErrors(false);
    ASSERT_FALSE(BatchPrompts::shouldSkipFrame("fixture", 3, "write failed"));
    BatchContext::setSkipErrors(true);
    ASSERT_TRUE(BatchPrompts::shouldSkipFrame("fixture", 3, "write failed"));
    ASSERT_FALSE(BatchPrompts::shouldContinue("fixture", "disk full"));
}

TEST(CdngSequenceExport, UnavailableGuiPromptsAbortWithoutCallback)
{
    RestoreBatchPromptFlags restore;
    BatchContext::setBatchMode(false);
    BatchContext::setSkipErrors(true);
    ASSERT_FALSE(BatchPrompts::shouldSkipFrame("fixture", 3, "write failed"));
    ASSERT_FALSE(BatchPrompts::shouldContinue("fixture", "disk full"));
}

TEST(CdngSequenceExport, LookAssistAnchorUsesOriginalCutIn)
{
    ASSERT_EQ(CdngSequenceExport::lookAssistAnalysisFrameIndex(1, 20), 0u);
    ASSERT_EQ(CdngSequenceExport::lookAssistAnalysisFrameIndex(9, 20), 8u);
}

TEST(CdngSequenceExport, StretchHelpersPreserveReceiptAndRawAspect)
{
    double x = 0.0;
    double y = 0.0;
    CdngSequenceExport::effectiveStretchFactors(-1.0, -1.0, 3.0f, &x, &y);
    ASSERT_NEAR(x, STRETCH_H_100, 0.0001);
    ASSERT_NEAR(y, STRETCH_V_300, 0.0001);
    CdngSequenceExport::effectiveStretchFactors(1.0, 1.0, 3.0f, &x, &y);
    ASSERT_NEAR(x, STRETCH_H_100, 0.0001);
    ASSERT_NEAR(y, STRETCH_V_300, 0.0001);
}

TEST(CdngSequenceExport, CutOutClampKeepsInvalidRanges)
{
    ASSERT_EQ(CdngSequenceExport::cutOutClampedForMaxFrames(0, 9, 2), 9u);
    ASSERT_EQ(CdngSequenceExport::cutOutClampedForMaxFrames(4, 9, 2), 5u);
    ASSERT_EQ(CdngSequenceExport::cutOutClampedForMaxFrames(4, 3, 2), 3u);
}

namespace {
struct RestoreBatchRunFlags
{
    const bool batchMode = BatchContext::isBatchMode();
    const bool skipErrors = BatchContext::skipErrors();
    const bool resume = BatchContext::resumeEnabled();
    const uint32_t maxFrames = BatchContext::maxFrames();
    const QString receipt = BatchContext::receiptPath();
    ~RestoreBatchRunFlags()
    {
        BatchContext::setBatchMode(batchMode);
        BatchContext::setSkipErrors(skipErrors);
        BatchContext::setResumeEnabled(resume);
        BatchContext::setMaxFrames(maxFrames);
        BatchContext::setReceiptPath(receipt);
    }
};
}

/* sol r3 A1: a stopped run can leave any frame missing (the async writer's threads finish out of order), and
 * a frame being written lives as <name>.partial, never under its final name. --resume writes the first
 * missing frame again, even when later frames are on disk, and clears the partial files. */
TEST(CdngSequenceExport, ResumeRewritesTheFirstMissingFrameAndClearsPartials)
{
    RestoreBatchRunFlags restore;
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    BatchContext::setBatchMode(true);
    BatchContext::setSkipErrors(false);
    BatchContext::setMaxFrames(4);
    BatchContext::setResumeEnabled(false);
    BatchContext::setReceiptPath(repo_file_path(QStringLiteral("tests/fixtures/receipts/tiny_dual_iso_preview.marxml")));
    const QString clip = repo_file_path(QStringLiteral("tests/fixtures/clips/tiny_dual_iso.mlv"));
    ASSERT_EQ(0, BatchRunner::run(clip, dir.path()));

    QDir out(QDir(dir.path()).filePath(QFileInfo(clip).completeBaseName()));
    const QStringList dngs = out.entryList(QStringList() << QStringLiteral("*.dng"), QDir::Files, QDir::Name);
    ASSERT_TRUE(dngs.size() >= 2);
    ASSERT_EQ(0, out.entryList(QStringList() << QStringLiteral("*.partial"), QDir::Files | QDir::Hidden).size());

    const QString first = out.filePath(dngs.first());
    const qint64 firstSize = QFileInfo(first).size();
    ASSERT_TRUE(firstSize > 0);
    ASSERT_TRUE(QFile::remove(first));
    {
        QFile partial(first + QStringLiteral(".partial"));
        ASSERT_TRUE(partial.open(QIODevice::WriteOnly));
        partial.write("half a frame");
    }

    BatchContext::setResumeEnabled(true);
    ASSERT_EQ(0, BatchRunner::run(clip, dir.path()));
    ASSERT_TRUE(QFileInfo(first).isFile());
    ASSERT_EQ(firstSize, QFileInfo(first).size());
    ASSERT_EQ(0, out.entryList(QStringList() << QStringLiteral("*.partial"), QDir::Files | QDir::Hidden).size());
    ASSERT_EQ(dngs.size(), out.entryList(QStringList() << QStringLiteral("*.dng"), QDir::Files).size());
}

/* sol r4b A5: two writers of one frame each get a partial file of their own, created exclusively, so one can
 * never rename the other's half-written bytes into place. */
TEST(CdngSequenceExport, EveryWriterGetsItsOwnPartialFile)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString finalPath = QDir(dir.path()).filePath(QStringLiteral("F_000001.dng"));
    const QByteArray finalName = finalPath.toLocal8Bit();
    char *pa = nullptr;
    char *pb = nullptr;
    FILE *a = dngOpenPartial(finalName.constData(), &pa);
    FILE *b = dngOpenPartial(finalName.constData(), &pb);
    ASSERT_TRUE(a != nullptr && b != nullptr);
    ASSERT_TRUE(std::string(pa) != std::string(pb));
    fputs("complete frame A", a);
    fputs("B", b); /* B stops after its header */
    ASSERT_EQ(0, dngCommitPartial(a, pa, finalName.constData(), 0));
    {
        QFile f(finalPath);
        ASSERT_TRUE(f.open(QIODevice::ReadOnly));
        ASSERT_EQ(std::string("complete frame A"), f.readAll().toStdString());
    }
    ASSERT_EQ(1, dngCommitPartial(b, pb, finalName.constData(), 1));
    {
        QFile f(finalPath);
        ASSERT_TRUE(f.open(QIODevice::ReadOnly));
        ASSERT_EQ(std::string("complete frame A"), f.readAll().toStdString());
    }
    ASSERT_EQ(0, QDir(dir.path()).entryList(QStringList() << QStringLiteral("*.partial"), QDir::Files | QDir::Hidden).size());
}

/* sol r5 A1: a rendered partial name is new on every call and never the plain marker name, which a clip called
 * "take.mlvapp-partial" would export to. */
TEST(CdngSequenceExport, RenderedPartialNamesNeverMatchAnOutputName)
{
    QTemporaryDir dir; /* sol r6 A1: the partial is created, so it lives in a real folder */
    ASSERT_TRUE(dir.isValid());
    const QString out = QDir(dir.path()).filePath(QStringLiteral("take.mp4"));
    const QString a = BatchRunner::renderedPartialPathFor(out);
    const QString b = BatchRunner::renderedPartialPathFor(out);
    ASSERT_TRUE(a != b);
    ASSERT_TRUE(a != QDir(dir.path()).filePath(QStringLiteral("take.mlvapp-partial.mp4")));
    ASSERT_TRUE(a.startsWith(QDir(dir.path()).filePath(QStringLiteral("take.mlvapp-partial-"))));
    ASSERT_TRUE(a.endsWith(QStringLiteral(".mp4")));
    ASSERT_TRUE(BatchRunner::renderedPartialPathFor(QString()).isEmpty());
}

/* sol r6 A1, the json's input: PID 4242, counter 0, ordered outputs take.mlvapp-partial-4242-2 and take. Clip 1
 * publishes take.mlvapp-partial-4242-2.mp4; clip 2's partial must not be that file (its stale-partial removal
 * and its rename would delete clip 1's output), and the partial is created, so no other writer can take it. */
TEST(CdngSequenceExport, RenderedPartialNeverNamesAnotherClipsPublishedOutput)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    QAtomicInt counter(0);
    const QString final1 = QDir(dir.path()).filePath(QStringLiteral("take.mlvapp-partial-4242-2.mp4"));
    const QString partial1 = BatchRunner::renderedPartialPathFor(final1, 4242, counter);
    ASSERT_TRUE(!partial1.isEmpty());
    {
        QFile f(partial1);
        ASSERT_TRUE(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        f.write("clip 1");
    }
    ASSERT_TRUE(QFile::rename(partial1, final1)); /* clip 1 published */

    const QString partial2 = BatchRunner::renderedPartialPathFor(
        QDir(dir.path()).filePath(QStringLiteral("take.mp4")), 4242, counter);
    ASSERT_TRUE(!partial2.isEmpty());
    ASSERT_TRUE(QFileInfo(partial2).fileName().compare(QFileInfo(final1).fileName(), Qt::CaseInsensitive) != 0);
    ASSERT_TRUE(QFileInfo(partial2).isFile()); /* reserved: created by this writer */
    ASSERT_EQ(0, (int)QFileInfo(partial2).size());
    QFile f(final1);
    ASSERT_TRUE(f.open(QIODevice::ReadOnly));
    ASSERT_EQ(std::string("clip 1"), f.readAll().toStdString());
}

namespace {
int leafLength(const QString &path)
{
    const QString leaf = QFileInfo(path).fileName();
#ifdef Q_OS_WIN
    return leaf.length();        /* NTFS: 255 UTF-16 units */
#else
    return leaf.toUtf8().size(); /* NAME_MAX: 255 bytes */
#endif
}
}

/* sol r6 A3 sibling (rendered): the partial name of a final whose leaf the file system accepts (<= 255) fits
 * too, keeps the extension ffmpeg reads, and is never the final name. Property over generated stems, pids and
 * counters against the exact length arithmetic. */
TEST(CdngSequenceExport, RenderedPartialNamesFitNameMax)
{
    const qint64 pids[] = { 1, 4242, 4294967295LL };
    const int counters[] = { 1, 99999, 2147483647 };
    for( int stem = 1; stem <= 251; stem += 5 )
        for( qint64 pid : pids )
            for( int n : counters )
            {
                const QString finalPath = QStringLiteral("D:/out/") + QString(stem, QLatin1Char('a')) + QStringLiteral(".mp4");
                const QString partial = BatchRunner::renderedPartialCandidate(finalPath, pid, n);
                const QString token = QStringLiteral(".mlvapp-partial-%1-%2.mp4").arg(pid).arg(n);
                const int untruncated = stem + token.length();
                ASSERT_TRUE(leafLength(partial) <= 255);
                ASSERT_EQ(untruncated <= 255 ? untruncated : 255, leafLength(partial));
                ASSERT_TRUE(partial.endsWith(token));
                ASSERT_TRUE(partial.startsWith(QStringLiteral("D:/out/a")));
                ASSERT_TRUE(partial != finalPath);
            }
}

/* sol r6 A3, the json's input: NAME_MAX 255, a 230-character clip basename, frame 1, PID 4242. The final leaf
 * is 241 bytes, which the file system accepts; its partial leaf must fit as well. Property over every leaf
 * length up to 255 against the exact arithmetic: untruncated when it fits, otherwise exactly 255 bytes, always
 * ending in the writer's .<pid>-<n>.partial and starting with the final leaf's leading bytes. */
TEST(CdngSequenceExport, DngPartialNamesFitNameMax)
{
    const std::string json = std::string("/out/") + std::string(230, 'a') + "_000001.dng";
    {
        std::string partial(dngPartialFilenameBytes(json.c_str()), '\0');
        ASSERT_EQ(0, dngPartialFilenameFor(json.c_str(), 4242, 1, &partial[0], partial.size()));
        partial.resize(strlen(partial.c_str()));
        const std::string leaf = partial.substr(partial.find_last_of('/') + 1);
        ASSERT_TRUE(leaf.size() <= 255);
        ASSERT_TRUE(leaf.size() >= std::string(".4242-1.partial").size());
        ASSERT_EQ(std::string(".4242-1.partial"), leaf.substr(leaf.size() - 15));
    }
    const unsigned long pids[] = { 1ul, 4242ul, 4294967295ul };
    const unsigned long counters[] = { 1ul, 99999ul, 4294967295ul };
    for( size_t leafLen = 5; leafLen <= 255; leafLen += 3 )
        for( unsigned long pid : pids )
            for( unsigned long n : counters )
            {
                const std::string leafIn = std::string(leafLen - 4, 'b') + ".dng";
                const std::string finalName = std::string("C:\\out\\") + leafIn;
                std::string partial(dngPartialFilenameBytes(finalName.c_str()), '\0');
                /* r8b A5 sibling: "C:\\out\\" is a Windows path, so the Windows separators are given explicitly and
                 * the property holds on POSIX too, where a backslash is part of the leaf */
                ASSERT_EQ(0, dngPartialFilenameForRules(finalName.c_str(), pid, n, "/\\", &partial[0], partial.size()));
                partial.resize(strlen(partial.c_str()));
                const std::string token = "." + std::to_string(pid) + "-" + std::to_string(n) + ".partial";
                const size_t expected = leafIn.size() + token.size() <= 255 ? leafIn.size() + token.size() : 255;
                const std::string leaf = partial.substr(partial.find_last_of("/\\") + 1);
                ASSERT_EQ(expected, leaf.size());
                ASSERT_EQ(token, leaf.substr(leaf.size() - token.size()));
                ASSERT_EQ(leafIn.substr(0, expected - token.size()), leaf.substr(0, expected - token.size()));
                ASSERT_EQ(std::string("C:\\out\\"), partial.substr(0, 7));
            }
}

/* sol r6 A3 sibling (resume): every partial dngPartialFilenameFor makes for a clip's frame, shortened or not, is
 * recognised by the resume sweep as that clip's, and nothing else is: not the finished frame, not another clip's
 * partial, not a file without the writer's token that does not start with "<clip>_". */
TEST(CdngSequenceExport, ResumeFindsEveryPartialOfTheClipAndNoOther)
{
    const unsigned long pids[] = { 1ul, 4242ul, 4294967295ul };
    for( int baseLen = 1; baseLen <= 244; baseLen += 7 )
        for( unsigned long pid : pids )
        {
            const std::string base(baseLen, 'c');
            const std::string finalName = "/out/" + base + "/" + base + "_000001.dng";
            std::string partial(dngPartialFilenameBytes(finalName.c_str()), '\0');
            ASSERT_EQ(0, dngPartialFilenameFor(finalName.c_str(), pid, 77ul, &partial[0], partial.size()));
            partial.resize(strlen(partial.c_str()));
            const QString leaf = QString::fromStdString(partial.substr(partial.find_last_of('/') + 1));
            const QString clip = QString::fromStdString(base);
            ASSERT_TRUE(leaf.toUtf8().size() <= 255);
            ASSERT_TRUE(BatchRunner::isResumePartialOf(leaf, clip));
            ASSERT_TRUE(!BatchRunner::isResumePartialOf(QString::fromStdString(base + "_000001.dng"), clip));
            ASSERT_TRUE(!BatchRunner::isResumePartialOf(leaf, QStringLiteral("d") + clip));
        }
    ASSERT_TRUE(BatchRunner::isResumePartialOf(QStringLiteral("A_000003.dng.partial"), QStringLiteral("A")));
    ASSERT_TRUE(!BatchRunner::isResumePartialOf(QStringLiteral("B_000003.dng.1-1.partial"), QStringLiteral("A")));
    ASSERT_TRUE(!BatchRunner::isResumePartialOf(QStringLiteral("notes.partial"), QStringLiteral("A")));
    ASSERT_TRUE(!BatchRunner::isResumePartialOf(QStringLiteral("A_1.dng.1-1.partial"), QString()));
}

/* sol r7b A4, the json's input: resume of clip A never takes the unrelated A/A.4242-1.partial for its own. A
 * short frame name is never shortened, so a writer token after a strict prefix of "A_" is not this clip's. */
TEST(CdngSequenceExport, ResumeNeverTakesAShortUnrelatedPartial)
{
    ASSERT_TRUE(!BatchRunner::isResumePartialOf(QStringLiteral("A.4242-1.partial"), QStringLiteral("A")));
    ASSERT_TRUE(!BatchRunner::isResumePartialOf(QStringLiteral("Take.1-1.partial"), QStringLiteral("Take")));
    ASSERT_TRUE(!BatchRunner::isResumePartialOf(QStringLiteral("Ta.1-1.partial"), QStringLiteral("Take")));
}

/* sol r7b A4 differential: for clip names of every length around the limit (plain and with multi-byte
 * characters), pids and counters, a "<prefix>.<pid>-<n>.partial" leaf whose prefix is a strict prefix of
 * "<clip>_" is taken as the clip's partial exactly when dngPartialFilenameFor (the oracle) makes that very leaf
 * for one of the clip's frames. */
TEST(CdngSequenceExport, ResumeTakesAShortenedPartialOnlyWhenTheWriterMakesIt)
{
    auto nameBytes = [](const QString &s) {
#ifdef Q_OS_UNIX
        return s.toUtf8();
#else
        return s.toLatin1();
#endif
    };
    const unsigned long pids[] = { 1ul, 4242ul, 4294967295ul };
    const QString fills[] = { QStringLiteral("c"), QString(QChar(0x00E9)), QString(QChar(0x00BC)) };
    int accepted = 0, refusedChecked = 0;
    for( const QString &fill : fills )
        for( int baseLen = 200; baseLen <= 246; ++baseLen )
            for( unsigned long pid : pids )
            {
                QString base;
                for( int i = 0; i < baseLen; ++i ) base += ( i % 3 == 0 ) ? QStringLiteral("c") : fill;
                const QString head = base + QStringLiteral("_");
                const QByteArray finalName = nameBytes(QStringLiteral("/out/") + base + QStringLiteral("/") + base
                                                       + QStringLiteral("_000001.dng"));
                std::string partial(dngPartialFilenameBytes(finalName.constData()), '\0');
                ASSERT_EQ(0, dngPartialFilenameFor(finalName.constData(), pid, 77ul, &partial[0], partial.size()));
                partial.resize(strlen(partial.c_str()));
                const QByteArray oracleLeafBytes = QByteArray::fromStdString(partial.substr(partial.find_last_of('/') + 1));
#ifdef Q_OS_UNIX
                const QString oracleLeaf = QString::fromUtf8(oracleLeafBytes);
#else
                const QString oracleLeaf = QString::fromLatin1(oracleLeafBytes);
#endif
                ASSERT_TRUE(BatchRunner::isResumePartialOf(oracleLeaf, base));
                const QString token = QStringLiteral(".%1-77.partial").arg(pid);
                for( int k = 1; k < head.size(); ++k )
                {
                    const QString leaf = head.left(k) + token;
                    const bool expected = ( leaf == oracleLeaf );
                    ASSERT_EQ(expected, BatchRunner::isResumePartialOf(leaf, base));
                    if( expected ) ++accepted; else ++refusedChecked;
                }
            }
    ASSERT_TRUE(accepted > 0 && refusedChecked > 0);
}

/* sol r7b A5, the json's input: with the async writer, a frame is counted when it is QUEUED. Its commit then
 * fails (the final name is an existing folder), so the export fails having written nothing, and it must say
 * exported 0, not 1. */
TEST(CdngSequenceExport, AnAsyncFrameThatNeverCommitsIsNotExported)
{
    RestoreBatchRunFlags restore;
    BatchContext::setBatchMode(true);
    BatchContext::setSkipErrors(false);
    MlvPipelineFixture fixture;
    QString error;
    ASSERT_TRUE(fixture.openTinyDualIso(&error));
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString frameName = QStringLiteral("A_%1.dng").arg(getMlvFrameNumber(fixture.video(), 0), 6, 10, QChar('0'));
    ASSERT_TRUE(QDir().mkpath(QDir(dir.path()).filePath(QStringLiteral("A/") + frameName)));
    const QByteArray before = qgetenv("MLVAPP_CDNG_EXPORT_ASYNC_WRITER");
    const bool hadBefore = qEnvironmentVariableIsSet("MLVAPP_CDNG_EXPORT_ASYNC_WRITER");
    qputenv("MLVAPP_CDNG_EXPORT_ASYNC_WRITER", QByteArray("1"));
    const ProcessResult result = CdngSequenceExport::exportCdngSequence(
        fixture.video(), dir.path(), QStringLiteral("A"), CODEC_CDNG, CODEC_CNDG_DEFAULT, 1, 1,
        STRETCH_H_100, STRETCH_V_100, false, false);
    if( hadBefore ) qputenv("MLVAPP_CDNG_EXPORT_ASYNC_WRITER", before);
    else qunsetenv("MLVAPP_CDNG_EXPORT_ASYNC_WRITER");
    ASSERT_TRUE(!result.success);
    ASSERT_EQ(0, result.framesExported);
    ASSERT_TRUE(QFileInfo(QDir(dir.path()).filePath(QStringLiteral("A/") + frameName)).isDir());
}

/* r8b A5 (F2), the json's input: on POSIX a backslash is an ordinary file-name byte. The leaf after the last '/' of
 * "/out/" + 200 x 'a' + "\\" + 39 x 'b' + "_000001.dng" is 251 bytes, so its partial must be shortened to 255 bytes;
 * measuring only the 50 bytes after the backslash made a 266-byte leaf (ENAMETOOLONG) where the base wrote the
 * final name directly. With the Windows separators the backslash ends the folder and the leaf is unshortened. */
TEST(CdngSequenceExport, APosixBackslashIsPartOfTheLeaf)
{
    const std::string json = std::string("/out/") + std::string(200, 'a') + "\\" + std::string(39, 'b') + "_000001.dng";
    const std::string finalLeaf = json.substr(5);
    ASSERT_EQ((size_t)251, finalLeaf.size());
    {
        std::string partial(dngPartialFilenameBytes(json.c_str()), '\0');
        ASSERT_EQ(0, dngPartialFilenameForRules(json.c_str(), 4242, 1, "/", &partial[0], partial.size()));
        partial.resize(strlen(partial.c_str()));
        const std::string leaf = partial.substr(partial.find_last_of('/') + 1);
        ASSERT_EQ((size_t)255, leaf.size());
        ASSERT_EQ(std::string(".4242-1.partial"), leaf.substr(leaf.size() - 15));
        ASSERT_EQ(finalLeaf.substr(0, 240), leaf.substr(0, 240));
    }
    {
        std::string partial(dngPartialFilenameBytes(json.c_str()), '\0');
        ASSERT_EQ(0, dngPartialFilenameForRules(json.c_str(), 4242, 1, "/\\", &partial[0], partial.size()));
        partial.resize(strlen(partial.c_str()));
        const std::string leaf = partial.substr(partial.find_last_of('\\') + 1);
        ASSERT_EQ(std::string(39, 'b') + "_000001.dng.4242-1.partial", leaf);
    }
}

/* F3: the long-path builder dngOpenPartial and dngCommitPartial use on Windows, on every platform: a drive path gets
 * "\\?\", a UNC path (the agent share is one) gets "\\?\UNC\" in place of its leading "\\", a path already in
 * either device form is unchanged, and a buffer one character short is refused. */
TEST(CdngSequenceExport, TheLongPathBuilderPrefixesDriveAndUncPaths)
{
    wchar_t out[160];
    ASSERT_EQ(0, dngLongPathFromFullPathW(L"C:\\out\\A\\A_000001.dng", out, 160));
    ASSERT_TRUE(std::wstring(out) == L"\\\\?\\C:\\out\\A\\A_000001.dng");
    ASSERT_EQ(0, dngLongPathFromFullPathW(L"\\\\server\\share\\out\\A_000001.dng", out, 160));
    ASSERT_TRUE(std::wstring(out) == L"\\\\?\\UNC\\server\\share\\out\\A_000001.dng");
    ASSERT_EQ(0, dngLongPathFromFullPathW(L"\\\\?\\C:\\out\\A_000001.dng", out, 160));
    ASSERT_TRUE(std::wstring(out) == L"\\\\?\\C:\\out\\A_000001.dng");
    ASSERT_EQ(0, dngLongPathFromFullPathW(L"\\\\.\\C:\\out\\A_000001.dng", out, 160));
    ASSERT_TRUE(std::wstring(out) == L"\\\\.\\C:\\out\\A_000001.dng");
    const std::wstring drive = L"C:\\out\\A_000001.dng";
    ASSERT_EQ(1, dngLongPathFromFullPathW(drive.c_str(), out, drive.size() + 4)); /* needs prefix 4 + NUL */
    ASSERT_EQ(0, dngLongPathFromFullPathW(drive.c_str(), out, drive.size() + 5));
    const std::wstring unc = L"\\\\server\\share\\A.dng";
    ASSERT_EQ(1, dngLongPathFromFullPathW(unc.c_str(), out, unc.size() - 2 + 8));
    ASSERT_EQ(0, dngLongPathFromFullPathW(unc.c_str(), out, unc.size() - 2 + 9));
    ASSERT_EQ(1, dngLongPathFromFullPathW(nullptr, out, 160));
}

#ifdef Q_OS_WIN
/* F3 (Windows MAX_PATH): the partial adds about 16 characters to the final path. A final DNG path of 250 characters,
 * which master wrote with fopen, must still be writable through its partial: dngOpenPartial opens it and
 * dngCommitPartial publishes the bytes under the final name, leaving no *.partial. */
TEST(CdngSequenceExport, APartialOfAFinalPathThatFitsMaxPathIsWritable)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString leaf = QStringLiteral("F_000001.dng");
    const int target = 250;
    QString folder = QDir::toNativeSeparators(QDir(dir.path()).absolutePath());
    int segment = 0;
    while( folder.size() + 1 + leaf.size() < target )
    {
        const int room = target - ( folder.size() + 1 + leaf.size() ); /* characters left for "\\<segment>" */
        if( room < 2 ) { folder += QLatin1Char('d'); continue; }
        const int len = room - 1 > 40 ? 40 : room - 1;
        folder += QLatin1Char('\\') + QString(len, QChar(QLatin1Char('a' + ( segment++ % 26 ))));
    }
    const QString finalPath = folder + QLatin1Char('\\') + leaf;
    ASSERT_EQ(target, (int)finalPath.size());
    ASSERT_TRUE(QDir().mkpath(QDir::fromNativeSeparators(folder)));
    const QByteArray finalName = finalPath.toLocal8Bit();
    char *partial = nullptr;
    FILE *f = dngOpenPartial(finalName.constData(), &partial);
    ASSERT_TRUE(f != nullptr);
    fputs("a complete frame", f);
    ASSERT_EQ(0, dngCommitPartial(f, partial, finalName.constData(), 0));
    QFile published(QDir::fromNativeSeparators(finalPath));
    ASSERT_TRUE(published.open(QIODevice::ReadOnly));
    ASSERT_EQ(std::string("a complete frame"), published.readAll().toStdString());
    published.close();
    ASSERT_EQ(0, (int)QDir(QDir::fromNativeSeparators(folder)).entryList(QStringList() << QStringLiteral("*.partial"), QDir::Files | QDir::Hidden).size());

    /* the base's limit on the FINAL name is kept: a 260-character final fails as master's fopen did */
    const QString tooLong = folder + QLatin1Char('\\') + QStringLiteral("F_0000000000000001.dng");
    ASSERT_EQ(260, (int)tooLong.size());
    const QByteArray tooLongName = tooLong.toLocal8Bit();
    char *refused = nullptr;
    ASSERT_TRUE(dngOpenPartial(tooLongName.constData(), &refused) == nullptr);
    ASSERT_TRUE(refused == nullptr);
}
#endif

/* F4 (behaviour that must not change): --resume of a clip whose every frame of the range is on disk writes nothing,
 * as master did (RESUME already_complete): every DNG keeps its bytes and its modification time, no partial is left. */
TEST(CdngSequenceExport, ResumeOfACompleteClipWritesNothing)
{
    RestoreBatchRunFlags restore;
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    BatchContext::setBatchMode(true);
    BatchContext::setSkipErrors(false);
    BatchContext::setMaxFrames(3);
    BatchContext::setResumeEnabled(false);
    BatchContext::setReceiptPath(repo_file_path(QStringLiteral("tests/fixtures/receipts/tiny_dual_iso_preview.marxml")));
    const QString clip = repo_file_path(QStringLiteral("tests/fixtures/clips/tiny_dual_iso.mlv"));
    ASSERT_EQ(0, BatchRunner::run(clip, dir.path()));

    const QDir out(QDir(dir.path()).filePath(QFileInfo(clip).completeBaseName()));
    const QStringList dngs = out.entryList(QStringList() << QStringLiteral("*.dng"), QDir::Files, QDir::Name);
    ASSERT_TRUE(dngs.size() >= 1 && dngs.size() <= 3);
    const QDateTime stamp(QDate(2020, 1, 2), QTime(3, 4, 5), QTimeZone::UTC);
    QList<QByteArray> bytes;
    for( const QString &name : dngs )
    {
        QFile f(out.filePath(name));
        ASSERT_TRUE(f.open(QIODevice::ReadWrite));
        bytes << f.readAll();
        ASSERT_TRUE(f.setFileTime(stamp, QFileDevice::FileModificationTime));
    }

    BatchContext::setResumeEnabled(true);
    ASSERT_EQ(0, BatchRunner::run(clip, dir.path()));
    const QStringList after = out.entryList(QStringList() << QStringLiteral("*.dng"), QDir::Files, QDir::Name);
    ASSERT_TRUE(after == dngs);
    for( int i = 0; i < dngs.size(); ++i )
    {
        const QFileInfo info(out.filePath(dngs.at(i)));
        ASSERT_TRUE(info.lastModified().toUTC() == stamp);
        QFile f(info.filePath());
        ASSERT_TRUE(f.open(QIODevice::ReadOnly));
        ASSERT_TRUE(f.readAll() == bytes.at(i));
    }
    ASSERT_EQ(0, (int)out.entryList(QStringList() << QStringLiteral("*.partial"), QDir::Files | QDir::Hidden).size());
}

/* Behaviour that must not change: the GUI's CDNG export (exportCdngSequence with a progress callback, batch mode
 * off) now goes through partial-then-rename too. With the async writer off and on, every frame it counts is a file
 * under its final name and no *.partial is left. */
TEST(CdngSequenceExport, AGuiModeExportPublishesEveryFrameAndNoPartial)
{
    RestoreBatchRunFlags restore;
    BatchContext::setBatchMode(false);
    const QByteArray before = qgetenv("MLVAPP_CDNG_EXPORT_ASYNC_WRITER");
    const bool hadBefore = qEnvironmentVariableIsSet("MLVAPP_CDNG_EXPORT_ASYNC_WRITER");
    const char *modes[] = { "0", "1" };
    for( const char *async : modes )
    {
        MlvPipelineFixture fixture;
        QString error;
        ASSERT_TRUE(fixture.openTinyDualIso(&error));
        QTemporaryDir dir;
        ASSERT_TRUE(dir.isValid());
        qputenv("MLVAPP_CDNG_EXPORT_ASYNC_WRITER", QByteArray(async));
        int callbacks = 0;
        const uint32_t frames = getMlvFrames(fixture.video()) < 3 ? getMlvFrames(fixture.video()) : 3;
        ASSERT_TRUE(frames >= 1);
        const ProcessResult result = CdngSequenceExport::exportCdngSequence(
            fixture.video(), dir.path(), QStringLiteral("G"), CODEC_CDNG, CODEC_CNDG_DEFAULT, 1, frames,
            STRETCH_H_100, STRETCH_V_100, false, false,
            [&callbacks](int, int) { ++callbacks; return true; });
        if( hadBefore ) qputenv("MLVAPP_CDNG_EXPORT_ASYNC_WRITER", before);
        else qunsetenv("MLVAPP_CDNG_EXPORT_ASYNC_WRITER");
        ASSERT_TRUE(result.success);
        ASSERT_TRUE(callbacks > 0);
        const QDir out(QDir(dir.path()).filePath(QStringLiteral("G")));
        const int files = (int)out.entryList(QStringList() << QStringLiteral("*.dng"), QDir::Files).size();
        ASSERT_EQ((int)frames, result.framesExported);
        ASSERT_EQ(result.framesExported, files);
        ASSERT_EQ(0, (int)out.entryList(QStringList() << QStringLiteral("*.partial"), QDir::Files | QDir::Hidden).size());
    }
}

/* adversary b8c1326a A1: a --resume run must not delete a partial whose writer is still running (a second export of
 * the same clip): that writer's rename would fail and its frame be lost. A partial whose writer is gone is still
 * swept. The live writer here is this very process (its pid in the .<pid>-<n>.partial token); 999999999 is no
 * process on Windows (ids are multiples of 4 well below it) or POSIX (pid_max is at most 4194304). */
TEST(CdngSequenceExport, ResumeKeepsALiveWritersPartial)
{
    RestoreBatchRunFlags restore;
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    BatchContext::setBatchMode(true);
    BatchContext::setSkipErrors(false);
    BatchContext::setMaxFrames(2);
    BatchContext::setResumeEnabled(false);
    BatchContext::setReceiptPath(repo_file_path(QStringLiteral("tests/fixtures/receipts/tiny_dual_iso_preview.marxml")));
    const QString clip = repo_file_path(QStringLiteral("tests/fixtures/clips/tiny_dual_iso.mlv"));
    ASSERT_EQ(0, BatchRunner::run(clip, dir.path()));

    QDir out(QDir(dir.path()).filePath(QFileInfo(clip).completeBaseName()));
    const QStringList dngs = out.entryList(QStringList() << QStringLiteral("*.dng"), QDir::Files, QDir::Name);
    ASSERT_TRUE(dngs.size() >= 1);
    const QString first = out.filePath(dngs.first());
    ASSERT_TRUE(QFile::remove(first));
    const QString live = first + QStringLiteral(".%1-1.partial").arg(QCoreApplication::applicationPid());
    const QString dead = first + QStringLiteral(".999999999-1.partial");
    for( const QString &p : { live, dead } )
    {
        QFile partial(p);
        ASSERT_TRUE(partial.open(QIODevice::WriteOnly));
        partial.write("half a frame");
    }

    BatchContext::setResumeEnabled(true);
    ASSERT_EQ(0, BatchRunner::run(clip, dir.path()));
    ASSERT_TRUE(QFileInfo(first).isFile());
    ASSERT_TRUE(QFileInfo(live).isFile());
    ASSERT_TRUE(!QFileInfo(dead).exists());
    ASSERT_EQ(1, (int)out.entryList(QStringList() << QStringLiteral("*.partial"), QDir::Files | QDir::Hidden).size());
}

/* adversary b8c1326a A1, the liveness rule itself: this process is alive, a pid that is no process is not, and a
 * partial without a .<pid>-<n> token (an older writer's) has no owner to keep it. */
TEST(CdngSequenceExport, APartialsWriterIsAliveOnlyWhileItsProcessRuns)
{
    const unsigned long self = (unsigned long)QCoreApplication::applicationPid();
    ASSERT_EQ(1, dngPartialWriterIsAlive(self));
    ASSERT_EQ(0, dngPartialWriterIsAlive(999999999ul));
    ASSERT_EQ(0, dngPartialWriterIsAlive(0ul));
    ASSERT_TRUE(BatchRunner::resumePartialWriterIsAlive(QStringLiteral("A_000001.dng.%1-3.partial").arg(self)));
    ASSERT_TRUE(!BatchRunner::resumePartialWriterIsAlive(QStringLiteral("A_000001.dng.999999999-3.partial")));
    ASSERT_TRUE(!BatchRunner::resumePartialWriterIsAlive(QStringLiteral("A_000001.dng.partial")));
    ASSERT_TRUE(!BatchRunner::resumePartialWriterIsAlive(QStringLiteral("A_000001.dng.99999999999-3.partial")));
}

/* adversary 86382f40 A3: a liveness query that FAILS cannot see the writer, so it counts as alive; only an answer that
 * the process is gone (Windows: OpenProcess ERROR_INVALID_PARAMETER, or a signalled handle; POSIX: kill ESRCH) lets a
 * resume sweep delete its partial. Every query answer in the generated ranges is checked against that rule. */
TEST(CdngSequenceExport, APartialsWriterIsDeadOnlyWhenTheQuerySaysItIsGone)
{
    const unsigned long kInvalidParameter = 87ul; /* ERROR_INVALID_PARAMETER */
    const unsigned long kWaitObject0 = 0ul;       /* WAIT_OBJECT_0 */
    QList<unsigned long> openErrors;
    for( unsigned long e = 0; e <= 1500ul; ++e ) openErrors << e; /* covers 5 ACCESS_DENIED, 1450 NO_SYSTEM_RESOURCES */
    openErrors << 0x8007000Eul << 0xFFFFFFFFul;
    for( const unsigned long e : openErrors )
        ASSERT_EQ(e == kInvalidParameter ? 0 : 1, dngPartialWriterAliveFromWin32Query(0, e, 0ul));
    QList<unsigned long> waits;
    waits << 0ul << 0x80ul << 0x102ul << 0xC0ul << 0xFFFFFFFFul; /* OBJECT_0, ABANDONED, TIMEOUT, IO_COMPLETION, FAILED */
    for( const unsigned long w : waits )
        ASSERT_EQ(w == kWaitObject0 ? 0 : 1, dngPartialWriterAliveFromWin32Query(1, 0ul, w));
    ASSERT_EQ(1, dngPartialWriterAliveFromKill(0, 0));
    for( int err = 0; err <= 200; ++err )
        ASSERT_EQ(err == ESRCH ? 0 : 1, dngPartialWriterAliveFromKill(-1, err));
}

namespace {
std::string replaceTestBytes(const QString &path)
{
    QFile f(path);
    return f.open(QIODevice::ReadOnly) ? f.readAll().toStdString() : std::string("<missing>");
}

int replaceTestPartials(const QString &folder)
{
    return (int)QDir(folder).entryList(QStringList() << QStringLiteral("*.partial"), QDir::Files | QDir::Hidden).size();
}

/* r4: the bytes of the folder's one partial file; "<n partials>" when there is not exactly one. */
std::string replaceTestOnlyPartialBytes(const QString &folder)
{
    const QStringList partials =
        QDir(folder).entryList(QStringList() << QStringLiteral("*.partial"), QDir::Files | QDir::Hidden);
    if( partials.size() != 1 ) return "<" + std::to_string(partials.size()) + " partials>";
    return replaceTestBytes(QDir(folder).filePath(partials.first()));
}

/* Writes `bytes` through dngOpenPartial / dngCommitPartial to finalName; the commit's result, or -1 when no partial. */
int replaceTestExport(const QByteArray &finalName, const char *bytes)
{
    char *partial = nullptr;
    FILE *f = dngOpenPartial(finalName.constData(), &partial);
    if( !f ) return -1;
    fputs(bytes, f);
    return dngCommitPartial(f, partial, finalName.constData(), 0);
}

struct ReplaceFailureSeamOff
{
    ~ReplaceFailureSeamOff() { dngSetReplaceFailureForTesting(0); dngSetReplaceAddNameHookForTesting(nullptr); }
};

/* The file (not the name) `path` is: Windows volume serial + file index, POSIX st_dev + st_ino. Empty when unknown. */
std::string replaceTestFileIdentity(const QString &path)
{
#ifdef Q_OS_WIN
    const HANDLE h = CreateFileW(reinterpret_cast<LPCWSTR>(QDir::toNativeSeparators(path).utf16()), 0,
                                 FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                 FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if( h == INVALID_HANDLE_VALUE ) return std::string();
    BY_HANDLE_FILE_INFORMATION info;
    const BOOL ok = GetFileInformationByHandle(h, &info);
    CloseHandle(h);
    if( !ok ) return std::string();
    return std::to_string(info.dwVolumeSerialNumber) + ":" + std::to_string(info.nFileIndexHigh) + ":"
         + std::to_string(info.nFileIndexLow);
#else
    struct stat st;
    if( stat(QFile::encodeName(path).constData(), &st) != 0 ) return std::string();
    return std::to_string((unsigned long long)st.st_dev) + ":" + std::to_string((unsigned long long)st.st_ino);
#endif
}

void replaceTestWriteFile(const QString &path, const char *bytes)
{
    QFile f(path);
    if( f.open(QIODevice::WriteOnly) ) f.write(bytes);
}

#ifdef Q_OS_WIN
/* The narrow path as the writer addresses it (CP_ACP, made absolute, \\?\ prefixed), so the hook reaches the same file
 * past MAX_PATH. Empty on failure. */
std::wstring replaceTestLongPathW(const char *path)
{
    const int chars = MultiByteToWideChar(CP_ACP, 0, path, -1, nullptr, 0);
    if( chars <= 0 ) return std::wstring();
    std::wstring wide((size_t)chars, L'\0');
    if( MultiByteToWideChar(CP_ACP, 0, path, -1, &wide[0], chars) <= 0 ) return std::wstring();
    const DWORD need = GetFullPathNameW(wide.c_str(), 0, nullptr, nullptr);
    if( need == 0 ) return std::wstring();
    std::wstring full((size_t)need, L'\0');
    const DWORD got = GetFullPathNameW(wide.c_str(), need, &full[0], nullptr);
    if( got == 0 || got >= need ) return std::wstring();
    full.resize(got);
    std::wstring out(full.size() + 9, L'\0');
    if( dngLongPathFromFullPathW(full.c_str(), &out[0], out.size()) ) return std::wstring();
    out.resize(wcslen(out.c_str()));
    return out;
}
#endif

int g_replaceTestAddNameCalls = 0;
/* r7 (adversary 2c37cbc5 A1): the bytes "another process" writes into the file it puts under a taken name (stages 17-24,
 * 27, 31, 32); nullptr = "other writer's final". Stage 31 gives it the writer's own frame bytes. */
const char *g_replaceTestOtherBytes = nullptr;
/* stage 13: whether the rewritten file was still held open (pinned) when its aside name had been removed (Linux only,
 * read from /proc/self/fd; -1 = not checked) */
int g_replaceTestPinnedAfterRemove = -1;

#ifdef Q_OS_LINUX
int replaceTestDeletedNameStillOpen(const char *path)
{
    const std::string wanted = std::string(path) + " (deleted)";
    QDir fds(QStringLiteral("/proc/self/fd"));
    const QStringList entries = fds.entryList(QDir::NoDotAndDotDot | QDir::AllEntries | QDir::System);
    for( const QString &entry : entries )
    {
        char target[8192];
        const QByteArray link = QFile::encodeName(fds.filePath(entry));
        const ssize_t got = readlink(link.constData(), target, sizeof(target) - 1);
        if( got <= 0 ) continue;
        target[got] = '\0';
        if( wanted == target ) return 1;
    }
    return 0;
}
#endif

/* DNG-PUBLISH-RACE-HARDEN-1 r2: the "another process" of seam stages 8, 9, 11 and 12, in TEST code (the hub ruling on
 * OWNER-FOOTAGE-NO-HARDLINK-1 keeps every hard-link creation out of the product source). Gives `existing` the extra name
 * `newName` (a real hard link: POSIX link(), Windows CreateHardLinkW, which the writer's deny-all handle does not block).
 * Past PATH_MAX it links folder-relative (both names share a folder). A failure adds nothing, and the test then fails. */
/* r9 (G7, seam stage 34): how many times "another process" held a name open without delete sharing, and the thread that
 * lets it go after g_replaceTestHoldMs (joined by the test) */
int g_replaceTestHolds = 0;
int g_replaceTestHoldMs = 30;
std::thread g_replaceTestHolder;

void replaceTestAddName(const char *existing, const char *newName)
{
    ++g_replaceTestAddNameCalls;
    if( existing && !newName )
    {
        /* stage 34 (r9, G7): another process (a scanner, a sync client) opens the name without delete sharing and lets
         * it go a moment later. Only the first name that exists is held. */
#ifdef Q_OS_WIN
        if( g_replaceTestHolds > 0 ) return;
        const std::wstring held = replaceTestLongPathW(existing);
        if( held.empty() ) return;
        const HANDLE h = CreateFileW(held.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                     OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if( h == INVALID_HANDLE_VALUE ) return;
        ++g_replaceTestHolds;
        const int holdMs = g_replaceTestHoldMs;
        g_replaceTestHolder = std::thread([h, holdMs]() { Sleep((DWORD)holdMs); CloseHandle(h); });
#else
        /* stage 41 (r11, adversary 4a99a657 A1): another writer re-exports the final in place (its file, emptied and
         * written, as dng_copy_into_existing_final does) with the bytes the test gives it */
        if( g_replaceTestOtherBytes )
        {
            QFile inPlace(QFile::decodeName(existing));
            if( inPlace.open(QIODevice::ReadWrite | QIODevice::Truncate) ) inPlace.write(g_replaceTestOtherBytes);
        }
#endif
        return;
    }
    if( existing && strcmp(existing, newName) == 0 )
    {
        /* stages 17, 18 (r3, adversary 7c02dc03 A1/A2): another process moves the writer's file away from this name
         * (to "<name>.moved-away") and puts its own new file under the name */
        const QString target = QFile::decodeName(newName);
        const QString movedAway = target + QStringLiteral(".moved-away");
#ifdef Q_OS_WIN
        if( !MoveFileExW(reinterpret_cast<LPCWSTR>(QDir::toNativeSeparators(target).utf16()),
                         reinterpret_cast<LPCWSTR>(QDir::toNativeSeparators(movedAway).utf16()), 0) )
            return;
#else
        if( rename(newName, QFile::encodeName(movedAway).constData()) != 0 ) return;
#endif
        QFile other(target);
        if( other.open(QIODevice::NewOnly) )
            other.write(g_replaceTestOtherBytes ? g_replaceTestOtherBytes : "other writer's final");
        return;
    }
    if( !existing )
    {
        /* stage 13: another writer creates a new file under the freed aside name */
#ifdef Q_OS_LINUX
        g_replaceTestPinnedAfterRemove = replaceTestDeletedNameStillOpen(newName);
#endif
        const QString target = QFile::decodeName(newName);
        if( QFileInfo::exists(target) )
        {
            /* stage 14: another writer publishes its own final over this name (a new file, renamed into place) */
            const QString staged = target + QStringLiteral(".other-staged");
            replaceTestWriteFile(staged, "other writer's final");
#ifdef Q_OS_WIN
            MoveFileExW(reinterpret_cast<LPCWSTR>(QDir::toNativeSeparators(staged).utf16()),
                        reinterpret_cast<LPCWSTR>(QDir::toNativeSeparators(target).utf16()), MOVEFILE_REPLACE_EXISTING);
#else
            (void)rename(QFile::encodeName(staged).constData(), newName);
#endif
            return;
        }
        QFile other(target);
        if( other.open(QIODevice::NewOnly) ) other.write("other writer's partial");
        return;
    }
#ifdef Q_OS_WIN
    const std::wstring from = replaceTestLongPathW(existing);
    const std::wstring to = replaceTestLongPathW(newName);
    if( !from.empty() && !to.empty() ) CreateHardLinkW(to.c_str(), from.c_str(), nullptr);
#else
    if( link(existing, newName) == 0 || errno != ENAMETOOLONG ) return;
    const char *slash = strrchr(existing, '/');
    if( !slash ) return;
    const std::string folder(existing, (size_t)(slash - existing));
    const int dirfd = open(folder.empty() ? "/" : folder.c_str(), O_RDONLY | O_DIRECTORY);
    if( dirfd < 0 ) return;
    const char *newSlash = strrchr(newName, '/');
    (void)linkat(dirfd, slash + 1, dirfd, newSlash ? newSlash + 1 : newName, 0);
    close(dirfd);
#endif
}

/* Installs replaceTestAddName for one test and removes it (and the stage) again at scope exit. */
struct ReplaceAddNameHookOn
{
    ReplaceAddNameHookOn()
    {
        g_replaceTestAddNameCalls = 0;
        g_replaceTestPinnedAfterRemove = -1;
        g_replaceTestOtherBytes = nullptr;
        g_replaceTestHolds = 0;
        g_replaceTestHoldMs = 30;
        dngSetReplaceAddNameHookForTesting(replaceTestAddName);
    }
    ~ReplaceAddNameHookOn()
    {
        if( g_replaceTestHolder.joinable() ) g_replaceTestHolder.join();
        dngSetReplaceAddNameHookForTesting(nullptr);
        dngSetReplaceFailureForTesting(0);
        g_replaceTestOtherBytes = nullptr;
    }
};
}

/* adversary c5d51302 A1 (INAPP-BATCH-SPLIT-B-RUNNER-1 r7): a re-export over an existing final writes INTO that final, as
 * the base's fopen did, so the final keeps its file (inode) and with it its owner, group, mode and every ACL entry (a
 * POSIX ACL, a Windows DACL). A partial created in the folder (which inherits the folder's default ACL entries) never
 * replaces it. r8 (adversary dea6e562 A2): the proof is the final's file identity (it was a hard link's bytes before;
 * a final with a second name is now refused, AReExportRefusesAFinalThatHasASecondName). */
TEST(CdngSequenceExport, AReExportWritesIntoTheExistingFinal)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString finalPath = QDir(dir.path()).filePath(QStringLiteral("A_000000.dng"));
    replaceTestWriteFile(finalPath, "old final bytes");
    const std::string identityBefore = replaceTestFileIdentity(finalPath);
    ASSERT_TRUE(!identityBefore.empty());
    ASSERT_EQ(0, replaceTestExport(finalPath.toLocal8Bit(), "new frame"));
    ASSERT_EQ(std::string("new frame"), replaceTestBytes(finalPath));
    ASSERT_EQ(identityBefore, replaceTestFileIdentity(finalPath));
    ASSERT_EQ(0, replaceTestPartials(dir.path()));
    /* a new final is still published whole by the rename */
    const QString freshPath = QDir(dir.path()).filePath(QStringLiteral("A_000001.dng"));
    ASSERT_EQ(0, replaceTestExport(freshPath.toLocal8Bit(), "fresh frame"));
    ASSERT_EQ(std::string("fresh frame"), replaceTestBytes(freshPath));
    ASSERT_EQ(0, replaceTestPartials(dir.path()));
}

/* INAPP-BATCH-SPLIT-B-RUNNER-1 r8 (adversary dea6e562 A2): a final with a second name (a hard link) shares its file with
 * that name, so writing the new frame into it would write under the other name too: an interrupted write would leave
 * that name damaged, and two jobs exporting the two names would interleave their bytes in the one file. Such a final is
 * refused: the commit returns DNG_COMMIT_FINAL_HAS_LINKS, nothing is written, both names keep their old bytes and their
 * file, and no partial is left. Once the second name is gone the same re-export writes the final in place. */
TEST(CdngSequenceExport, AReExportRefusesAFinalThatHasASecondName)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString finalPath = QDir(dir.path()).filePath(QStringLiteral("A_000000.dng"));
    const QString aliasPath = QDir(dir.path()).filePath(QStringLiteral("B_000000.dng"));
    replaceTestWriteFile(finalPath, "old final bytes");
    std::error_code ec;
    std::filesystem::create_hard_link(std::filesystem::path(finalPath.toStdWString()),
                                      std::filesystem::path(aliasPath.toStdWString()), ec);
    if( ec ) SKIP_TEST("the file system has no hard links");
    const std::string identity = replaceTestFileIdentity(finalPath);
    ASSERT_TRUE(!identity.empty());
    ASSERT_EQ(identity, replaceTestFileIdentity(aliasPath));

    ASSERT_EQ(DNG_COMMIT_FINAL_HAS_LINKS, replaceTestExport(finalPath.toLocal8Bit(), "new frame X"));
    ASSERT_EQ(std::string("old final bytes"), replaceTestBytes(finalPath));
    ASSERT_EQ(std::string("old final bytes"), replaceTestBytes(aliasPath));
    ASSERT_EQ(identity, replaceTestFileIdentity(finalPath));
    ASSERT_EQ(identity, replaceTestFileIdentity(aliasPath));
    ASSERT_EQ(0, replaceTestPartials(dir.path()));
    /* the other job, exporting the second name, is refused the same way */
    ASSERT_EQ(DNG_COMMIT_FINAL_HAS_LINKS, replaceTestExport(aliasPath.toLocal8Bit(), "new frame Y"));
    ASSERT_EQ(std::string("old final bytes"), replaceTestBytes(finalPath));
    ASSERT_EQ(std::string("old final bytes"), replaceTestBytes(aliasPath));
    ASSERT_EQ(0, replaceTestPartials(dir.path()));

    ASSERT_TRUE(QFile::remove(aliasPath));
    ASSERT_EQ(0, replaceTestExport(finalPath.toLocal8Bit(), "new frame X"));
    ASSERT_EQ(std::string("new frame X"), replaceTestBytes(finalPath));
    ASSERT_EQ(identity, replaceTestFileIdentity(finalPath));
    ASSERT_EQ(0, replaceTestPartials(dir.path()));
}

/* INAPP-BATCH-SPLIT-B-RUNNER-1 r8 (adversary 1b65e7a6 A1): a final that is a symbolic link names another file, so a
 * replace written through it would truncate that file under its own name (and an interruption would leave it damaged
 * where resume trusts it). It is refused like a second hard link: nothing is written, the link stays a link. */
TEST(CdngSequenceExport, AReExportRefusesAFinalThatIsASymbolicLink)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString targetPath = QDir(dir.path()).filePath(QStringLiteral("B_000000.dng"));
    const QString finalPath = QDir(dir.path()).filePath(QStringLiteral("A_000000.dng"));
    replaceTestWriteFile(targetPath, "complete B frame");
    std::error_code ec;
    std::filesystem::create_symlink(std::filesystem::path(targetPath.toStdWString()),
                                    std::filesystem::path(finalPath.toStdWString()), ec);
    if( ec ) SKIP_TEST("this host cannot create a symbolic link");
    ASSERT_EQ(DNG_COMMIT_FINAL_HAS_LINKS, replaceTestExport(finalPath.toLocal8Bit(), "new frame"));
    ASSERT_EQ(std::string("complete B frame"), replaceTestBytes(targetPath));
    ASSERT_TRUE(QFileInfo(finalPath).isSymLink());
    ASSERT_EQ(0, replaceTestPartials(dir.path()));
}

#ifdef Q_OS_UNIX
/* r8 (adversary 1b65e7a6 A2): under a umask that removes the owner's read bit the partial is created write-only, so it
 * cannot be opened again by name; the replace reads it back through the stream it was written with, and the existing
 * final still takes the new bytes and keeps its mode. */
TEST(CdngSequenceExport, AReExportUnderAUmaskWithoutOwnerReadStillReplacesTheFinal)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString finalPath = QDir(dir.path()).filePath(QStringLiteral("A_000000.dng"));
    replaceTestWriteFile(finalPath, "old final bytes");
    const QByteArray finalName = QFile::encodeName(finalPath);
    ASSERT_EQ(0, chmod(finalName.constData(), 0640));
    const mode_t oldMask = umask(0400);
    const int rc = replaceTestExport(finalName, "new frame");
    umask(oldMask);
    ASSERT_EQ(0, rc);
    ASSERT_EQ(std::string("new frame"), replaceTestBytes(finalPath));
    struct stat st;
    ASSERT_EQ(0, stat(finalName.constData(), &st));
    ASSERT_EQ(0640, (int)(st.st_mode & 0777));
    ASSERT_EQ(0, replaceTestPartials(dir.path()));
}
#endif

/* adversary c5d51302 A2: a step of the replace that fails fails the frame (the export never reports success) and leaves
 * the existing final as it was when the final could not be reached; no partial is left behind. */
TEST(CdngSequenceExport, AReplaceThatCannotOpenTheFinalFailsTheFrameAndKeepsTheFinal)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ReplaceFailureSeamOff seamOff;
    const QString finalPath = QDir(dir.path()).filePath(QStringLiteral("A_000000.dng"));
    {
        QFile f(finalPath);
        ASSERT_TRUE(f.open(QIODevice::WriteOnly));
        f.write("old final bytes");
    }
    dngSetReplaceFailureForTesting(1);
    ASSERT_EQ(1, replaceTestExport(finalPath.toLocal8Bit(), "new frame"));
    ASSERT_EQ(std::string("old final bytes"), replaceTestBytes(finalPath));
    ASSERT_EQ(0, replaceTestPartials(dir.path()));
}

/* adversary c5d51302 A2: a write into the existing final that fails fails the frame, and the damaged final is removed,
 * so --resume (which takes a final under its name as whole) exports that frame again; no partial is left behind. */
TEST(CdngSequenceExport, AReplaceWhoseWriteFailsFailsTheFrameAndLeavesNoDamagedFinal)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ReplaceFailureSeamOff seamOff;
    const QString finalPath = QDir(dir.path()).filePath(QStringLiteral("A_000000.dng"));
    {
        QFile f(finalPath);
        ASSERT_TRUE(f.open(QIODevice::WriteOnly));
        f.write("old final bytes");
    }
    dngSetReplaceFailureForTesting(2);
    ASSERT_EQ(1, replaceTestExport(finalPath.toLocal8Bit(), "new frame"));
    ASSERT_TRUE(!QFileInfo::exists(finalPath));
    ASSERT_EQ(0, replaceTestPartials(dir.path()));
}

/* DNG-PUBLISH-RACE-HARDEN-1 (adversary 646e6838 A3): any process that can see the aside name can give it a second name
 * (POSIX link(); Windows CreateHardLinkW, which a deny-all handle does not block) after the open-time count. The count
 * is read again under the held handle right before the truncation; a second name found there (seam stage 3) refuses
 * the frame with nothing written: the final keeps its bytes and its file, and no partial is left. */
TEST(CdngSequenceExport, AReExportRefusesAFinalLinkedAfterTheOpenTimeCheck)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ReplaceFailureSeamOff seamOff;
    const QString finalPath = QDir(dir.path()).filePath(QStringLiteral("A_000000.dng"));
    replaceTestWriteFile(finalPath, "old final bytes");
    const std::string identity = replaceTestFileIdentity(finalPath);
    ASSERT_TRUE(!identity.empty());
    dngSetReplaceFailureForTesting(3);
    ASSERT_EQ(DNG_COMMIT_FINAL_HAS_LINKS, replaceTestExport(finalPath.toLocal8Bit(), "new frame"));
    ASSERT_EQ(std::string("old final bytes"), replaceTestBytes(finalPath));
    ASSERT_EQ(identity, replaceTestFileIdentity(finalPath));
    ASSERT_EQ(0, replaceTestPartials(dir.path()));
}

/* DNG-PUBLISH-RACE-HARDEN-1 (adversary 646e6838 A3): a second name added between the check and the truncation (the gap
 * no check can close) is found after the last write (seam stage 4). The frame fails typed, nothing is published: the
 * written file never goes back under the final's name (the final's name is absent, --resume exports it again). */
TEST(CdngSequenceExport, AReExportThatGainsASecondNameDuringTheWriteFailsTyped)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ReplaceFailureSeamOff seamOff;
    const QString finalPath = QDir(dir.path()).filePath(QStringLiteral("A_000000.dng"));
    replaceTestWriteFile(finalPath, "old final bytes");
    dngSetReplaceFailureForTesting(4);
    ASSERT_EQ(DNG_COMMIT_FINAL_HAS_LINKS, replaceTestExport(finalPath.toLocal8Bit(), "new frame"));
    ASSERT_TRUE(!QFileInfo::exists(finalPath));
    ASSERT_EQ(0, replaceTestPartials(dir.path()));
}

/* DNG-PUBLISH-RACE-HARDEN-1 (adversary 646e6838 A3): a truncation that reports failure after it took effect (seam
 * stage 6) has damaged the final's file: the size read again differs, so the file is removed, never put back under
 * the final's name. */
TEST(CdngSequenceExport, ATruncateThatFailsAfterTakingEffectNeverRestoresADamagedFinal)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ReplaceFailureSeamOff seamOff;
    const QString finalPath = QDir(dir.path()).filePath(QStringLiteral("A_000000.dng"));
    replaceTestWriteFile(finalPath, "old final bytes");
    dngSetReplaceFailureForTesting(6);
    ASSERT_NE(0, replaceTestExport(finalPath.toLocal8Bit(), "new frame"));
    ASSERT_TRUE(!QFileInfo::exists(finalPath));
    ASSERT_EQ(0, replaceTestPartials(dir.path()));
}

/* DNG-PUBLISH-RACE-HARDEN-1 (adversary 646e6838 A3): a truncation that fails without effect (seam stage 7: the size
 * read again is unchanged) leaves the final untouched: it goes back under its name with its bytes and its file. */
TEST(CdngSequenceExport, ATruncateThatFailsWithoutEffectKeepsTheFinal)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ReplaceFailureSeamOff seamOff;
    const QString finalPath = QDir(dir.path()).filePath(QStringLiteral("A_000000.dng"));
    replaceTestWriteFile(finalPath, "old final bytes");
    const std::string identity = replaceTestFileIdentity(finalPath);
    ASSERT_TRUE(!identity.empty());
    dngSetReplaceFailureForTesting(7);
    ASSERT_EQ(1, replaceTestExport(finalPath.toLocal8Bit(), "new frame"));
    ASSERT_EQ(std::string("old final bytes"), replaceTestBytes(finalPath));
    ASSERT_EQ(identity, replaceTestFileIdentity(finalPath));
    ASSERT_EQ(0, replaceTestPartials(dir.path()));
}

/* DNG-PUBLISH-RACE-HARDEN-1 (adversary 646e6838 A1): where the file system has no hard links, a final is published only
 * by an atomic no-replace rename. The rule over that rename's answer: published, the name exists, refused because the
 * system has no such rename (no primitive compiled, ENOSYS, EINVAL, ENOTSUP, EOPNOTSUPP), or another failure. No answer
 * leads to a rename that replaces. */
TEST(CdngSequenceExport, NoLinkPublishOutcomeRefusesWithoutAnAtomicNoReplaceRename)
{
    ASSERT_EQ(0, dngNoLinkPublishOutcome(0, 0, 1));
    ASSERT_EQ(1, dngNoLinkPublishOutcome(-1, EEXIST, 1));
    ASSERT_EQ(3, dngNoLinkPublishOutcome(-1, ENOSYS, 1));
    ASSERT_EQ(3, dngNoLinkPublishOutcome(-1, EINVAL, 1));
#ifdef ENOTSUP
    ASSERT_EQ(3, dngNoLinkPublishOutcome(-1, ENOTSUP, 1));
#endif
#ifdef EOPNOTSUPP
    ASSERT_EQ(3, dngNoLinkPublishOutcome(-1, EOPNOTSUPP, 1));
#endif
    ASSERT_EQ(2, dngNoLinkPublishOutcome(-1, EACCES, 1));
    ASSERT_EQ(2, dngNoLinkPublishOutcome(-1, EROFS, 1));
    ASSERT_EQ(2, dngNoLinkPublishOutcome(-1, ENOSPC, 1));
    ASSERT_EQ(2, dngNoLinkPublishOutcome(-1, ENAMETOOLONG, 1)); /* left after the folder-relative form */
    for( const int err : { 0, EEXIST, ENOSYS, EINVAL, EACCES, EROFS } )
        ASSERT_EQ(3, dngNoLinkPublishOutcome(err == 0 ? 0 : -1, err, 0)); /* no primitive compiled */
}

/* DNG-PUBLISH-RACE-HARDEN-1 (adversary 646e6838 A1): a new final that cannot be published without the risk of replacing
 * a final that appears meanwhile (seam stage 5: no hard links and no atomic no-replace rename) fails typed: nothing is
 * published, the partial is deleted, errno ENOTSUP. */
TEST(CdngSequenceExport, ANewFinalWithoutAnAtomicNoReplacePublicationFailsTyped)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ReplaceFailureSeamOff seamOff;
    const QString freshPath = QDir(dir.path()).filePath(QStringLiteral("A_000001.dng"));
    dngSetReplaceFailureForTesting(5);
    errno = 0;
    ASSERT_EQ(DNG_COMMIT_NO_ATOMIC_PUBLISH, replaceTestExport(freshPath.toLocal8Bit(), "fresh frame"));
    ASSERT_EQ(ENOTSUP, errno);
    ASSERT_TRUE(!QFileInfo::exists(freshPath));
    ASSERT_EQ(0, replaceTestPartials(dir.path()));
}

/* DNG-PUBLISH-RACE-HARDEN-1 r1 (adversary 550fbb1f A1): another process links the aside back to the FINAL's own name in
 * the gap no check can close (seam stage 8 makes that real hard link while the new frame is written). The commit fails
 * typed and the final's name does not stay on the written file: it is taken away (after checking it still names this
 * file), so the final is absent and --resume exports it again. No partial or tokened name is left. */
TEST(CdngSequenceExport, AFinalNameLinkedBackDuringTheWriteIsTakenAway)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ReplaceAddNameHookOn addName;
    const QString finalPath = QDir(dir.path()).filePath(QStringLiteral("A_000000.dng"));
    replaceTestWriteFile(finalPath, "old final bytes");
    dngSetReplaceFailureForTesting(8);
    ASSERT_EQ(DNG_COMMIT_FINAL_HAS_LINKS, replaceTestExport(finalPath.toLocal8Bit(), "new frame"));
    ASSERT_EQ(1, g_replaceTestAddNameCalls);
    ASSERT_TRUE(!QFileInfo::exists(finalPath));
    ASSERT_EQ(0, replaceTestPartials(dir.path()));
}

/* DNG-PUBLISH-RACE-HARDEN-1 r2 (hub ruling on OWNER-FOOTAGE-NO-HARDLINK-1): the writer never adds a name itself. With no
 * hook installed, stage 8 has no "other process": the frame publishes normally and the final has exactly one name. */
TEST(CdngSequenceExport, TheWriterAddsNoNameWhenNoTestHookIsInstalled)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ReplaceFailureSeamOff seamOff;
    dngSetReplaceAddNameHookForTesting(nullptr);
    const QString finalPath = QDir(dir.path()).filePath(QStringLiteral("A_000000.dng"));
    replaceTestWriteFile(finalPath, "old final bytes");
    dngSetReplaceFailureForTesting(8);
    ASSERT_EQ(0, replaceTestExport(finalPath.toLocal8Bit(), "new frame"));
    ASSERT_EQ(std::string("new frame"), replaceTestBytes(finalPath));
    std::error_code linkCountError;
    const auto names = std::filesystem::hard_link_count(std::filesystem::path(finalPath.toStdWString()), linkCountError);
    ASSERT_TRUE(!linkCountError);
    ASSERT_EQ(1, (int)names);
    ASSERT_EQ(0, replaceTestPartials(dir.path()));
}

/* DNG-PUBLISH-RACE-HARDEN-1 r1 (adversary 550fbb1f A2): a second name added in the gap (seam stage 9 makes a real hard
 * link `<final>.seam-link` after the truncation) and then a write that fails: the names are still read after the
 * copy, so the frame fails typed (DNG_COMMIT_FINAL_HAS_LINKS), not with the generic 1; the final is absent and no partial
 * is left. */
TEST(CdngSequenceExport, ACopyThatFailsAfterALateSecondNameFailsTyped)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ReplaceAddNameHookOn addName;
    const QString finalPath = QDir(dir.path()).filePath(QStringLiteral("A_000000.dng"));
    replaceTestWriteFile(finalPath, "old final bytes");
    dngSetReplaceFailureForTesting(9);
    ASSERT_EQ(DNG_COMMIT_FINAL_HAS_LINKS, replaceTestExport(finalPath.toLocal8Bit(), "new frame"));
    ASSERT_EQ(1, g_replaceTestAddNameCalls);
    ASSERT_TRUE(!QFileInfo::exists(finalPath));
    ASSERT_TRUE(QFileInfo::exists(finalPath + QStringLiteral(".seam-link")));
    ASSERT_EQ(0, replaceTestPartials(dir.path()));
}

/* DNG-PUBLISH-RACE-HARDEN-1 r1 (adversary 550fbb1f A2 sibling): a truncation that took effect and reports failure, with
 * a second name seen on the size read that follows (seam stage 10), is a typed refusal too, and the damaged file never
 * goes back under the final's name. */
TEST(CdngSequenceExport, ATruncateFailureThatSeesASecondNameFailsTyped)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ReplaceFailureSeamOff seamOff;
    const QString finalPath = QDir(dir.path()).filePath(QStringLiteral("A_000000.dng"));
    replaceTestWriteFile(finalPath, "old final bytes");
    dngSetReplaceFailureForTesting(10);
    ASSERT_EQ(DNG_COMMIT_FINAL_HAS_LINKS, replaceTestExport(finalPath.toLocal8Bit(), "new frame"));
    ASSERT_TRUE(!QFileInfo::exists(finalPath));
    ASSERT_EQ(0, replaceTestPartials(dir.path()));
}

/* DNG-PUBLISH-RACE-HARDEN-1 r1 (adversary 2a283ffb A2): a write fails, the names read after the copy show one, and only
 * then is the aside linked back to the final's name (seam stage 11, a real hard link before the cleanup). The cleanup
 * still finds the final's name on the damaged file and takes it away: typed refusal, final absent, no partial. */
TEST(CdngSequenceExport, AFinalNameLinkedBackAfterTheLastCheckIsStillTakenAway)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ReplaceAddNameHookOn addName;
    const QString finalPath = QDir(dir.path()).filePath(QStringLiteral("A_000000.dng"));
    replaceTestWriteFile(finalPath, "old final bytes");
    dngSetReplaceFailureForTesting(11);
    ASSERT_EQ(DNG_COMMIT_FINAL_HAS_LINKS, replaceTestExport(finalPath.toLocal8Bit(), "new frame"));
    ASSERT_EQ(1, g_replaceTestAddNameCalls);
    ASSERT_TRUE(!QFileInfo::exists(finalPath));
    ASSERT_EQ(0, replaceTestPartials(dir.path()));
}

/* DNG-PUBLISH-RACE-HARDEN-1 r1 (adversary 2a283ffb A3): when the final's name is on the written file and cannot be
 * taken away (seam stage 12: the move is refused, as an exhausted inode table or a Windows reader without delete sharing
 * would), the commit does not claim the final was removed: it fails with the generic 1, and the final's name is still
 * there. No partial is left. */
TEST(CdngSequenceExport, AFinalNameThatCannotBeTakenAwayIsNotReportedRemoved)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ReplaceAddNameHookOn addName;
    const QString finalPath = QDir(dir.path()).filePath(QStringLiteral("A_000000.dng"));
    replaceTestWriteFile(finalPath, "old final bytes");
    dngSetReplaceFailureForTesting(12);
    ASSERT_EQ(1, replaceTestExport(finalPath.toLocal8Bit(), "new frame"));
    ASSERT_EQ(1, g_replaceTestAddNameCalls);
    ASSERT_TRUE(QFileInfo::exists(finalPath));
    ASSERT_EQ(0, replaceTestPartials(dir.path()));
}

/* DNG-PUBLISH-RACE-HARDEN-1 r2 (adversary d7fb14c2 A2; A1 on Linux): as stage 11 (the final's name is linked back onto
 * the damaged file after the last count), and right after this writer removes its aside name another writer creates a
 * file under that freed name (seam stage 13; two hosts sharing the folder can hold the same pid and counter). The
 * take-away never replaces that file: the move onto the aside name is no-replace, so it fails, the final's name stays
 * on the damaged file and the commit fails with the generic 1 (never "removed"). The other writer's file keeps its
 * bytes. A1: while this runs the rewritten file is still pinned open (Linux: a "(deleted)" entry in /proc/self/fd), so
 * its inode cannot be recycled into a final another writer publishes and then be mistaken for this file. */
TEST(CdngSequenceExport, ATakeAwayNeverReplacesAFileCreatedUnderTheFreedAsideName)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ReplaceAddNameHookOn addName;
    const QString finalPath = QDir(dir.path()).filePath(QStringLiteral("A_000000.dng"));
    replaceTestWriteFile(finalPath, "old final bytes");
    dngSetReplaceFailureForTesting(13);
    ASSERT_EQ(1, replaceTestExport(finalPath.toLocal8Bit(), "new frame"));
    ASSERT_EQ(2, g_replaceTestAddNameCalls);
    ASSERT_TRUE(QFileInfo::exists(finalPath));
    const QStringList partials =
        QDir(dir.path()).entryList(QStringList() << QStringLiteral("*.partial"), QDir::Files | QDir::Hidden);
    ASSERT_EQ(1, (int)partials.size());
    ASSERT_EQ(std::string("other writer's partial"), replaceTestBytes(QDir(dir.path()).filePath(partials.first())));
#ifdef Q_OS_LINUX
    ASSERT_EQ(1, g_replaceTestPinnedAfterRemove);
#endif
}

/* DNG-PUBLISH-RACE-HARDEN-1 r2 (adversary 5d26a69f A1): the final's name is found on the damaged file, then another
 * writer publishes its own final under that name before the take-away moves it (seam stage 14). The take-away moves
 * that other final aside, sees it is not this file and puts it back no-clobber, which consumes the aside name; another
 * writer then creates a file under the freed aside name. That file is never removed (the base removed the aside name
 * again after the move). The other writer's final keeps its bytes under the final's name. */
TEST(CdngSequenceExport, AnAsideNameConsumedByAPublicationIsNeverRemovedAgain)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ReplaceAddNameHookOn addName;
    const QString finalPath = QDir(dir.path()).filePath(QStringLiteral("A_000000.dng"));
    replaceTestWriteFile(finalPath, "old final bytes");
    dngSetReplaceFailureForTesting(14);
    ASSERT_EQ(DNG_COMMIT_FINAL_HAS_LINKS, replaceTestExport(finalPath.toLocal8Bit(), "new frame"));
    ASSERT_EQ(3, g_replaceTestAddNameCalls);
    ASSERT_EQ(std::string("other writer's final"), replaceTestBytes(finalPath));
    const QStringList partials =
        QDir(dir.path()).entryList(QStringList() << QStringLiteral("*.partial"), QDir::Files | QDir::Hidden);
    ASSERT_EQ(1, (int)partials.size());
    ASSERT_EQ(std::string("other writer's partial"), replaceTestBytes(QDir(dir.path()).filePath(partials.first())));
}

/* DNG-PUBLISH-RACE-HARDEN-1 r3 (adversary b8af20ff A1): as stage 11, and while the take-away holds the damaged file
 * under the freed aside name (after the move, before its removal) another process links that name back to the final's
 * name (seam stage 15, a real hard link). The base removed the aside and reported the final removed although the final's
 * name was on the damaged file again. The final's name is now asked again after the aside is gone and taken away once
 * more: typed refusal, final absent, no partial. */
TEST(CdngSequenceExport, AFinalNameLinkedBackThroughTheAsideDuringTheTakeAwayIsTakenAwayAgain)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ReplaceAddNameHookOn addName;
    const QString finalPath = QDir(dir.path()).filePath(QStringLiteral("A_000000.dng"));
    replaceTestWriteFile(finalPath, "old final bytes");
    dngSetReplaceFailureForTesting(15);
    ASSERT_EQ(DNG_COMMIT_FINAL_HAS_LINKS, replaceTestExport(finalPath.toLocal8Bit(), "new frame"));
    ASSERT_EQ(2, g_replaceTestAddNameCalls);
    ASSERT_TRUE(!QFileInfo::exists(finalPath));
    ASSERT_EQ(0, replaceTestPartials(dir.path()));
}

/* DNG-PUBLISH-RACE-HARDEN-1 r3 (adversary b8af20ff A2, take-away sibling): as stage 11, and the removal of the aside
 * name fails without effect (seam stage 16: every removal of a name of this file answers EIO and changes nothing). The
 * aside still names the damaged file, so a name can still be linked through it: the commit never reports the final
 * removed. It fails with the generic 1; the final's name and the aside both remain (and, under the same seam, the
 * commit's own partial: its cleanup is a checked removal too). */
TEST(CdngSequenceExport, AnAsideThatCannotBeRemovedIsNeverReportedRemoved)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ReplaceAddNameHookOn addName;
    const QString finalPath = QDir(dir.path()).filePath(QStringLiteral("A_000000.dng"));
    replaceTestWriteFile(finalPath, "old final bytes");
    dngSetReplaceFailureForTesting(16);
    ASSERT_EQ(1, replaceTestExport(finalPath.toLocal8Bit(), "new frame"));
    ASSERT_EQ(1, g_replaceTestAddNameCalls);
    ASSERT_TRUE(QFileInfo::exists(finalPath));
    ASSERT_EQ(2, replaceTestPartials(dir.path()));
}

/* DNG-PUBLISH-RACE-HARDEN-1 r3 (adversary 7c02dc03 A1): a write fails after the truncation, and before the cleanup
 * removes the aside another process puts its own file under that name (seam stage 17: a new file renamed over it). The
 * cleanup asks which file the name is before removing it, so that file is never removed; this writer's damaged file is
 * off every name, the final is absent and the frame fails (generic 1). */
TEST(CdngSequenceExport, ACleanupNeverRemovesAFileAnotherProcessPutUnderTheAsideName)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ReplaceAddNameHookOn addName;
    const QString finalPath = QDir(dir.path()).filePath(QStringLiteral("A_000000.dng"));
    replaceTestWriteFile(finalPath, "old final bytes");
    dngSetReplaceFailureForTesting(17);
    ASSERT_EQ(1, replaceTestExport(finalPath.toLocal8Bit(), "new frame"));
    ASSERT_EQ(1, g_replaceTestAddNameCalls);
    ASSERT_TRUE(!QFileInfo::exists(finalPath));
    const QStringList partials =
        QDir(dir.path()).entryList(QStringList() << QStringLiteral("*.partial"), QDir::Files | QDir::Hidden);
    ASSERT_EQ(1, (int)partials.size());
    ASSERT_EQ(std::string("other writer's final"), replaceTestBytes(QDir(dir.path()).filePath(partials.first())));
}

#ifndef Q_OS_WIN
/* DNG-PUBLISH-RACE-HARDEN-1 r3 (adversary 7c02dc03 A2): a new final is published by link(), and before the partial's
 * name is removed another process puts its own file under that name (seam stage 18). The removal is bound to the
 * partial's identity read on its handle before the link, so that file is never removed: the frame is published (0) and
 * the other file keeps its bytes. POSIX only (Windows publishes by one atomic move); compiled on Linux/macOS CI. */
TEST(CdngSequenceExport, APublicationNeverRemovesAFileAnotherProcessPutUnderThePartialName)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ReplaceAddNameHookOn addName;
    const QString freshPath = QDir(dir.path()).filePath(QStringLiteral("A_000001.dng"));
    dngSetReplaceFailureForTesting(18);
    ASSERT_EQ(0, replaceTestExport(QFile::encodeName(freshPath), "fresh frame"));
    ASSERT_EQ(1, g_replaceTestAddNameCalls);
    ASSERT_EQ(std::string("fresh frame"), replaceTestBytes(freshPath));
    const QStringList partials =
        QDir(dir.path()).entryList(QStringList() << QStringLiteral("*.partial"), QDir::Files | QDir::Hidden);
    ASSERT_EQ(1, (int)partials.size());
    ASSERT_EQ(std::string("other writer's final"), replaceTestBytes(QDir(dir.path()).filePath(partials.first())));
}
#endif

#ifndef Q_OS_WIN
/* DNG-PUBLISH-RACE-HARDEN-1 r3 (adversary b8af20ff A2): a new final is published by link(); the removal of the partial's
 * own name then fails without effect (seam stage 16, EIO). The base hid that failure: the commit reported success and
 * left the partial as the final's second name, so every later re-export of that final was refused. The commit now fails
 * the frame instead of reporting a publication that did not consume its source name; r11 (Grok G11 sibling): typed,
 * DNG_COMMIT_PARTIAL_LEFT (r3 to r10: the generic 1). Windows publishes by one atomic move (no second name), so the row is
 * POSIX only. */
TEST(CdngSequenceExport, ANewFinalWhosePartialNameCannotBeRemovedFailsTheFrame)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ReplaceFailureSeamOff seamOff;
    const QString freshPath = QDir(dir.path()).filePath(QStringLiteral("A_000001.dng"));
    dngSetReplaceFailureForTesting(16);
    ASSERT_EQ(DNG_COMMIT_PARTIAL_LEFT, replaceTestExport(QFile::encodeName(freshPath), "fresh frame"));
    ASSERT_EQ(std::string("fresh frame"), replaceTestBytes(freshPath));
    ASSERT_EQ(1, replaceTestPartials(dir.path()));
}
#endif

/* DNG-PUBLISH-RACE-HARDEN-1 r4 (sol B2, adversary 2d3ca47a A2): another process takes the closed partial's name before it
 * is published (seam stage 19). Its file is never published as this frame and never removed: the frame fails, no final
 * appears, and that file keeps its name and bytes. */
TEST(CdngSequenceExport, AFileSwappedOntoThePartialNameIsNeverPublished)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ReplaceAddNameHookOn addName;
    const QString freshPath = QDir(dir.path()).filePath(QStringLiteral("A_000001.dng"));
    dngSetReplaceFailureForTesting(19);
    ASSERT_EQ(1, replaceTestExport(QFile::encodeName(freshPath), "fresh frame"));
    ASSERT_EQ(1, g_replaceTestAddNameCalls);
    ASSERT_TRUE(!QFileInfo::exists(freshPath));
    ASSERT_EQ(std::string("other writer's final"), replaceTestOnlyPartialBytes(dir.path()));
}

/* r4 (sol B2, adversary 2d3ca47a A2): the same swap after the last check of the name (seam stage 20). Windows moves the
 * file by its handle, so this writer's file is published, not the other one. POSIX links by name: the final is then read
 * back and the frame fails. r7 (adversary 2c37cbc5 A4): the final's name is left on the other file. Nothing shows which
 * process made it (another writer can publish its own file from that same partial name), so it is never removed. */
TEST(CdngSequenceExport, AFileSwappedOntoThePartialNameAfterTheCheckIsNeverReportedPublished)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ReplaceAddNameHookOn addName;
    const QString freshPath = QDir(dir.path()).filePath(QStringLiteral("A_000001.dng"));
    dngSetReplaceFailureForTesting(20);
    const int committed = replaceTestExport(QFile::encodeName(freshPath), "fresh frame");
    ASSERT_EQ(1, g_replaceTestAddNameCalls);
#ifdef Q_OS_WIN
    ASSERT_EQ(std::string("fresh frame"), replaceTestBytes(freshPath));
    ASSERT_EQ(0, committed);
#else
    ASSERT_EQ(1, committed);
    ASSERT_EQ(std::string("other writer's final"), replaceTestBytes(freshPath));
#endif
    ASSERT_EQ(std::string("other writer's final"), replaceTestOnlyPartialBytes(dir.path()));
}

/* r4 (sol B3, adversary 2d3ca47a A3): the partial's identity cannot be read and the write failed; another process then
 * takes the closed partial's name (seam stage 21). The name is never removed blind: that file keeps its bytes and the
 * outcome says a partial is left. */
TEST(CdngSequenceExport, APartialOfUnknownIdentityIsNeverRemovedByName)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ReplaceAddNameHookOn addName;
    const QByteArray freshName = QFile::encodeName(QDir(dir.path()).filePath(QStringLiteral("A_000001.dng")));
    dngSetReplaceFailureForTesting(21);
    char *partial = nullptr;
    FILE *f = dngOpenPartial(freshName.constData(), &partial);
    ASSERT_TRUE(f != nullptr);
    fputs("fresh frame", f);
    ASSERT_EQ(DNG_COMMIT_PARTIAL_LEFT, dngCommitPartial(f, partial, freshName.constData(), 1));
    ASSERT_EQ(1, g_replaceTestAddNameCalls);
    ASSERT_TRUE(!QFileInfo::exists(QFile::decodeName(freshName)));
    ASSERT_EQ(std::string("other writer's final"), replaceTestOnlyPartialBytes(dir.path()));
}

/* r4 (sol B2/B3): with no readable identity a complete frame cannot be shown to be the file that would be published, so
 * nothing is published, a new final stays absent, an existing one keeps its bytes, and the partial is left. */
TEST(CdngSequenceExport, APartialOfUnknownIdentityIsNeverPublished)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ReplaceFailureSeamOff seamOff;
    const QString freshPath = QDir(dir.path()).filePath(QStringLiteral("A_000001.dng"));
    dngSetReplaceFailureForTesting(21);
    ASSERT_EQ(DNG_COMMIT_PARTIAL_LEFT, replaceTestExport(QFile::encodeName(freshPath), "fresh frame"));
    ASSERT_TRUE(!QFileInfo::exists(freshPath));
    ASSERT_EQ(std::string("fresh frame"), replaceTestOnlyPartialBytes(dir.path()));
    replaceTestWriteFile(freshPath, "old final bytes");
    ASSERT_EQ(DNG_COMMIT_PARTIAL_LEFT, replaceTestExport(QFile::encodeName(freshPath), "new frame"));
    ASSERT_EQ(std::string("old final bytes"), replaceTestBytes(freshPath));
}

/* r4 (class sweep): the finished aside's name is taken by another process before it is renamed over the final (seam stage
 * 22). The other file is never renamed over the final: the frame fails, the final is absent and that file is kept. */
TEST(CdngSequenceExport, AFileSwappedOntoTheAsideNameIsNeverRenamedOverTheFinal)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ReplaceAddNameHookOn addName;
    const QString finalPath = QDir(dir.path()).filePath(QStringLiteral("A_000000.dng"));
    replaceTestWriteFile(finalPath, "old final bytes");
    dngSetReplaceFailureForTesting(22);
    ASSERT_EQ(1, replaceTestExport(QFile::encodeName(finalPath), "new frame"));
    ASSERT_EQ(1, g_replaceTestAddNameCalls);
    ASSERT_TRUE(!QFileInfo::exists(finalPath));
    ASSERT_EQ(std::string("other writer's final"), replaceTestOnlyPartialBytes(dir.path()));
}

/* r4 (class sweep): another writer publishes its final first, so the closed partial is opened again by name to be copied
 * into it, and another process has taken that name (seam stage 23). The other file's bytes are never copied: the frame
 * fails and the other writer's final keeps its bytes. */
TEST(CdngSequenceExport, AFileSwappedOntoTheClosedPartialIsNeverCopiedIntoAFinal)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ReplaceAddNameHookOn addName;
    const QString freshPath = QDir(dir.path()).filePath(QStringLiteral("A_000001.dng"));
    dngSetReplaceFailureForTesting(23);
    ASSERT_EQ(1, replaceTestExport(QFile::encodeName(freshPath), "fresh frame"));
    ASSERT_EQ(2, g_replaceTestAddNameCalls);
    ASSERT_EQ(std::string("other writer's partial"), replaceTestBytes(freshPath));
    ASSERT_EQ(std::string("other writer's final"), replaceTestOnlyPartialBytes(dir.path()));
}

/* r4 (class sweep): another process takes the aside name right after the final was moved there (seam stage 24). Its file
 * is never opened and truncated: the frame fails and that file keeps its bytes. */
TEST(CdngSequenceExport, AFileSwappedOntoTheAsideNameIsNeverTruncated)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ReplaceAddNameHookOn addName;
    const QString finalPath = QDir(dir.path()).filePath(QStringLiteral("A_000000.dng"));
    replaceTestWriteFile(finalPath, "old final bytes");
    dngSetReplaceFailureForTesting(24);
    ASSERT_EQ(1, replaceTestExport(QFile::encodeName(finalPath), "new frame"));
    ASSERT_EQ(1, g_replaceTestAddNameCalls);
    ASSERT_TRUE(!QFileInfo::exists(finalPath));
    ASSERT_EQ(std::string("other writer's final"), replaceTestOnlyPartialBytes(dir.path()));
}

/* r4 (adversary 8b16bb02 A4): the frame is written into the existing final but the partial cannot be removed (seam stage
 * 25). That is not reported as success: the outcome says a partial is left. */
TEST(CdngSequenceExport, AReplaceThatLeavesItsPartialBehindIsNotSuccess)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ReplaceFailureSeamOff seamOff;
    const QString finalPath = QDir(dir.path()).filePath(QStringLiteral("A_000000.dng"));
    replaceTestWriteFile(finalPath, "old final bytes");
    dngSetReplaceFailureForTesting(25);
    ASSERT_EQ(DNG_COMMIT_PARTIAL_LEFT, replaceTestExport(QFile::encodeName(finalPath), "new frame"));
    ASSERT_EQ(std::string("new frame"), replaceTestBytes(finalPath));
    ASSERT_EQ(std::string("new frame"), replaceTestOnlyPartialBytes(dir.path()));
}

/* r5 (opus key3 B1 on 83a8c497): the rule for a final just published by name. A different or unreadable number alone
 * never decides. r7 (adversary 2c37cbc5 A1): the third argument is now `attrs_same` (the final's link count, size, mode,
 * owner and modification time equal the held file's). Equal bytes alone no longer prove this file (another writer's
 * frame has the same bytes), and unreadable bytes never prove it: the same number, or equal bytes together with equal
 * attributes and a partial name not shown taken. Every input is listed. */
TEST(CdngSequenceExport, PublishedFinalOutcomeNeverFailsOnTheFileNumberAlone)
{
    ASSERT_EQ(0, dngPublishedFinalOutcome(0, 1, 1, 1));  /* sshfs, SMB noserverino: a number per name, nothing else differs */
    ASSERT_EQ(0, dngPublishedFinalOutcome(0, 1, 1, -1)); /* a no-replace rename: the partial's name is gone by design */
    ASSERT_EQ(2, dngPublishedFinalOutcome(0, 0, 0, 0));  /* control: another program's file */
    ASSERT_EQ(2, dngPublishedFinalOutcome(0, 0, 1, 1));  /* control: the final was replaced after the link */
    for( int number = -1; number <= 1; ++number )
        for( int bytes = -1; bytes <= 1; ++bytes )
            for( int attrs = -1; attrs <= 1; ++attrs )
                for( int source = -1; source <= 1; ++source )
                {
                    const bool ours = number == 1 || ( bytes == 1 && attrs == 1 && source != 0 );
                    ASSERT_EQ(ours ? 0 : 2, dngPublishedFinalOutcome(number, bytes, attrs, source));
                }
}

/* r7 (adversary 2c37cbc5 A1, the rows the stage-20/27 tests could not give: their foreign file has other bytes). A foreign
 * final with the SAME bytes as this writer's frame: an independent file put under the partial's name after its check and
 * then linked (its link count and the partial's number differ from the held file's), and a final moved away after the
 * link and replaced by another file (the held file keeps its risen count under the other name). Neither is this writer's
 * file: before r7 equal bytes alone, or unreadable bytes with a risen count, returned 0 (published). */
TEST(CdngSequenceExport, AForeignFinalWithTheSameBytesIsNeverReportedPublished)
{
    ASSERT_EQ(2, dngPublishedFinalOutcome(0, 1, 0, 0));  /* the foreign file was linked: same bytes, other attributes */
    ASSERT_EQ(2, dngPublishedFinalOutcome(0, 1, 0, 1));  /* the final replaced after the link by same-bytes file */
    ASSERT_EQ(2, dngPublishedFinalOutcome(0, 1, 1, 0));  /* the partial's name is another file's now */
    ASSERT_EQ(2, dngPublishedFinalOutcome(0, -1, 1, 1)); /* the final cannot be read: nothing shows it is this file */
    ASSERT_EQ(2, dngPublishedFinalOutcome(-1, -1, -1, -1));
}

/* r9 (HUB RULING 2026-12-04T18:14:28Z, G5): the rename path (a volume without hard links, renameat2 RENAME_NOREPLACE).
 * Another process puts a file with this writer's bytes, mode and owner under the partial's name after its check, in the
 * same second; the rename publishes it. Its modification and change times differ from the held file's only below the
 * second. Before r9 the times were compared to the second, so attrs_same was 1 and the commit reported the foreign file
 * as this writer's published frame (dngPublishedFinalOutcome(0, 1, 1, -1) == 0). */
TEST(CdngSequenceExport, AForeignFileWithTheSameBytesInTheSameSecondIsNotThisFile)
{
    const long long second = 1764892800LL;
    /* held file written at .123456789, the foreign file at .987654321: one second, other nanoseconds */
    const int times = dngFileTimesSame(second, 123456789, second, 123456789, second, 987654321, second, 987654321, 1);
    ASSERT_EQ(0, times);
    ASSERT_EQ(2, dngPublishedFinalOutcome(0, 1, times, -1));
    /* the change time alone differs (the foreign file's modification time was set back to the writer's) */
    ASSERT_EQ(0, dngFileTimesSame(second, 5, second, 5, second, 5, second, 6, 1));
    /* control: the writer's own file reads the same times under both names */
    ASSERT_EQ(1, dngFileTimesSame(second, 5, second, 7, second, 5, second, 7, 1));
    ASSERT_EQ(0, dngPublishedFinalOutcome(0, 1, 1, -1));
    /* seconds only known: equal seconds are equal (the documented residual), a different change second is not */
    ASSERT_EQ(1, dngFileTimesSame(second, 0, second, 0, second, 0, second, 0, 0));
    ASSERT_EQ(0, dngFileTimesSame(second, 0, second, 0, second, 0, second + 1, 0, 0));
    /* exactness oracle: generated inputs against tuple equality of (seconds, nanoseconds) of both times */
    unsigned long long seed = 0x9E3779B97F4A7C15ULL;
    for( int i = 0; i < 20000; ++i )
    {
        long long v[8];
        for( int k = 0; k < 8; ++k )
        {
            seed = seed * 6364136223846793005ULL + 1442695040888963407ULL;
            const long long small = (long long)((seed >> 33) % 3ULL); /* collisions are frequent on purpose */
            v[k] = (k % 2 == 0) ? second + small : (long long)small * 333333333LL;
        }
        const int known = (int)((seed >> 20) & 1ULL);
        const bool oracle = known
            ? std::tie(v[0], v[1], v[2], v[3]) == std::tie(v[4], v[5], v[6], v[7])
            : ( v[0] == v[4] && v[2] == v[6] );
        ASSERT_EQ(oracle ? 1 : 0, dngFileTimesSame(v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7], known));
    }
}

/* r10 (Grok G8, hub ACK 7429209284): the same rename path on vfat, read by a Linux build (DNG_ST_NSEC_KNOWN 1). FAT keeps
 * the modification time to 2 s, so the nanoseconds read 0 on both sides, and another process's file with this writer's
 * bytes written in the same 2-second window reads the same times. Before r10 the build-time switch took those equal
 * times as proof and the commit reported the foreign file as this writer's published frame. Now the times are not proven
 * for the volume, so only the per-writer token (written into the partial, checked on the final name) can prove it, and
 * the foreign file does not carry it. */
TEST(CdngSequenceExport, AForeignFileWithTheSameBytesInTheSameTwoSecondsAndZeroNanosecondsIsNotThisFile)
{
    const long long second = 1764892800LL; /* even: one FAT 2-second step */
    const int times = dngFileTimesSame(second, 0, second, 0, second, 0, second, 0, 1);
    ASSERT_EQ(1, times); /* the times cannot tell the two files apart */
    /* r12 (adversary f792e342 A1): the POSIX publication passes times_proven 0 on every volume (dngFileTimesProven is
     * removed: a coarse kernel clock stamps arbitrary nanoseconds, so no reading of them proves the volume fine) */
    const int proven = 0;
    /* the foreign file under the final's name: same bytes, same attributes, no token (rename: source -1) */
    ASSERT_EQ(2, dngPublishedFinalProofOutcome(0, 1, times, -1, proven, 0));
    /* the token could not be read back: nothing proves this file either */
    ASSERT_EQ(2, dngPublishedFinalProofOutcome(0, 1, times, -1, proven, -1));
    /* r12 (adversary f792e342 A1): the pass's input. One coarse tick, mtime = ctime = (1764892800, 3333333): equal times,
     * nanoseconds that are not a whole millisecond (r10's rule called that proven), link counts 2 and 2, the partial's
     * name still this file (source 1), a final reporting a number of its own, and no token. RED at f792e342: the times
     * read proven (1) and this answered 0, a foreign file reported as this writer's. Now not proven: 2. */
    ASSERT_EQ(1, dngFileTimesSame(second, 3333333LL, second, 3333333LL, second, 3333333LL, second, 3333333LL, 1));
    ASSERT_EQ(2, dngPublishedFinalProofOutcome(0, 1, 1, 1, proven, -1));
    ASSERT_EQ(2, dngPublishedFinalProofOutcome(0, 1, 1, 1, proven, 0));
    /* controls: the writer's own file carries its token (the path of every volume that grants flock); the held file's
     * number alone still proves it (the path of a volume without flock, which gets no token) */
    ASSERT_EQ(0, dngPublishedFinalProofOutcome(0, 1, 1, -1, 0, 1));
    ASSERT_EQ(0, dngPublishedFinalProofOutcome(0, 1, 1, 1, 0, 1));
    ASSERT_EQ(0, dngPublishedFinalProofOutcome(1, -1, -1, -1, 0, -1));
    /* a final that does not end in the token is never this file, whatever else matches */
    ASSERT_EQ(2, dngPublishedFinalProofOutcome(1, 1, 1, 1, 1, 0));
}

/* r10 (G8, FIX-ROUND-CLASS-SWEEP-1 item 4): both rules against an exact oracle over generated and exhaustive inputs. */
TEST(CdngSequenceExport, WriterProofRulesMatchTheirOracle)
{
    for( int number = -1; number <= 1; ++number )
        for( int bytes = -1; bytes <= 1; ++bytes )
            for( int attrs = -1; attrs <= 1; ++attrs )
                for( int source = -1; source <= 1; ++source )
                    for( int proven = -1; proven <= 1; ++proven )
                        for( int token = -1; token <= 1; ++token )
                        {
                            const bool ours = token != 0
                                && ( number == 1
                                     || ( bytes == 1 && attrs == 1 && source != 0 && ( proven == 1 || token == 1 ) ) );
                            ASSERT_EQ(ours ? 0 : 2,
                                      dngPublishedFinalProofOutcome(number, bytes, attrs, source, proven, token));
                        }
    /* r12 (adversary f792e342 A1): the times-proven half of this oracle went with dngFileTimesProven. What the product
     * passes now (times_proven 0), over generated equal times of one coarse tick with any nanoseconds: a final with a
     * number of its own and no token (or another token) is never this file, whatever else matches; with this writer's
     * token it is exactly when bytes and attributes match and the partial's name is not another file's. */
    unsigned long long seed = 0xD1B54A32D192ED03ULL;
    for( int i = 0; i < 20000; ++i )
    {
        seed = seed * 6364136223846793005ULL + 1442695040888963407ULL;
        const long long sec = 1700000000LL + (long long)( ( seed >> 20 ) % 100000000ULL );
        const long long nsec = (long long)( ( seed >> 11 ) % 1000000000ULL );
        const int times = dngFileTimesSame(sec, nsec, sec, nsec, sec, nsec, sec, nsec, 1);
        ASSERT_EQ(1, times);
        const int source = (int)( ( seed >> 3 ) % 3ULL ) - 1;
        const int token = (int)( ( seed >> 9 ) % 3ULL ) - 1;
        const bool oracle = token == 1 && source != 0;
        ASSERT_EQ(oracle ? 0 : 2, dngPublishedFinalProofOutcome(0, 1, times, source, 0, token));
    }
}

/* r16 (adversary 9b682a88 A2, TIMING-BOUND-SWEEP-TEST-BEFORE-LEGS-1): a fake monotonic clock for the budgeted retry
 * loops. Each try takes tryNs, each sleep wakes lateNs after the time asked, and the lock (or the name) is free for a try
 * that starts at or after freeAt. No real sleep is taken. */
struct RetrySim
{
    long long now = 0;
    long long tryNs = 0;
    long long lateNs = 0;
    long long freeAt = 0;
    long long lastTryStart = -1;
    long long maxTryStart = -1;
    long long asked = 0;
    long long maxAsk = 0;
    int tries = 0;
    bool stuckClock = false;
    long long budgetMark = 1LL << 62; /* tries that start at or after this are counted */
    int triesAtOrAfterMark = 0;
};
static const long long kRetrySimNever = 1LL << 62;
static long long retrySimNow(void *ctx)
{
    const RetrySim *s = static_cast<const RetrySim *>(ctx);
    return s->stuckClock ? 0 : s->now;
}
static void retrySimSleep(void *ctx, long long ns)
{
    RetrySim *s = static_cast<RetrySim *>(ctx);
    s->asked += ns;
    if( ns > s->maxAsk ) s->maxAsk = ns;
    s->now += ns + s->lateNs;
}
static int retrySimTry(void *ctx)
{
    RetrySim *s = static_cast<RetrySim *>(ctx);
    const long long start = s->now;
    s->tries++;
    s->lastTryStart = start;
    if( start > s->maxTryStart ) s->maxTryStart = start;
    if( start >= s->budgetMark ) s->triesAtOrAfterMark++;
    s->now += s->tryNs;
    return start >= s->freeAt ? 1 : 0;
}
/* the Windows removal loop of dng_remove_name_of_file (src/dng/dng.c), retry part only: 8 tries, a wait before each of
 * the first 7 retries (2 ... 100 ms) within the 226 ms budget. 0 removed, 1 left. */
static int retrySimRemovalLoop(RetrySim &s)
{
    static const long long waitMs[7] = { 2, 4, 8, 16, 32, 64, 100 };
    const long long started = retrySimNow(&s);
    long long slept = 0;
    for( int attempt = 0; attempt < 8; ++attempt )
    {
        if( retrySimTry(&s) ) return 0;
        if( attempt < 7 && dngRetryWait(started, &slept, waitMs[attempt] * 1000000LL, 226000000LL, retrySimNow,
                                        retrySimSleep, &s) != 0 )
            break;
    }
    return 1;
}

/* r16 (A2): the wait rule against its oracle over every small input */
TEST(CdngSequenceExport, RetryWaitMatchesItsOracle)
{
    for( long long budget = 0; budget <= 40; ++budget )
        for( long long step = -2; step <= 12; ++step )
            for( long long elapsed = -3; elapsed <= 45; ++elapsed )
            {
                const long long e = elapsed < 0 ? 0 : elapsed;
                const long long st = step < 1 ? 1 : step;
                const long long oracle = e >= budget ? -1 : std::min(st, budget - e);
                ASSERT_EQ(oracle, dngRetryWaitNs(elapsed, step, budget));
            }
}

/* r16 (adversary 9b682a88 A2): the POSIX flock wait (10 ms steps, "3 s in all") counted only its 300 sleeps, so each
 * LOCK_NB call and each late wake-up came on top: with a 10 ms call it returned after about 6 s, with a 16 ms late
 * wake-up after 7.8 s. Swept here over the try time (0 to 4 s), the late wake-up (0 to 100 ms) and the moment the lock
 * frees (0 to 4 s in 25 ms steps, and never): no try starts later than 3 s plus one late wake-up, the loop returns
 * within 3 s plus one try plus one late wake-up, no sleep is longer than the step, and a lock that frees by 3 s minus
 * one try is always granted. RED with the clock ignored (the pre-r16 rule, sleeps alone count). */
TEST(CdngSequenceExport, ALockWaitEndsWithinItsBudgetForEveryTryTimeAndLateWakeUp)
{
    const long long ms = 1000000LL;
    const long long step = 10 * ms;
    const long long budget = 3000 * ms;
    const long long tryTimes[] = { 0, ms / 20, ms, 10 * ms, 500 * ms, 680 * ms, 750 * ms, 2999 * ms, 3000 * ms, 4000 * ms };
    const long long lateTimes[] = { 0, ms, 5 * ms, 16 * ms, 100 * ms };
    int points = 0;
    for( const long long tryNs : tryTimes )
        for( const long long lateNs : lateTimes )
            for( long long freeAt = 0; freeAt <= 4000 * ms + 25 * ms; freeAt += 25 * ms )
            {
                RetrySim s;
                s.tryNs = tryNs;
                s.lateNs = lateNs;
                s.freeAt = freeAt > 4000 * ms ? kRetrySimNever : freeAt;
                s.budgetMark = budget;
                const int granted = dngRetryWithinBudget(retrySimTry, step, budget, retrySimNow, retrySimSleep, &s);
                ASSERT_TRUE(s.now <= budget + lateNs + tryNs);
                ASSERT_TRUE(s.maxTryStart <= budget + lateNs);
                /* r16 (adversary 4d2b64fd A1): at most ONE try starts once the budget is spent, and it is the last */
                ASSERT_TRUE(s.triesAtOrAfterMark <= 1);
                if( s.triesAtOrAfterMark == 1 ) ASSERT_TRUE(s.lastTryStart >= budget);
                ASSERT_TRUE(s.maxAsk <= step);
                ASSERT_EQ(s.lastTryStart >= s.freeAt ? 1 : 0, granted);
                if( s.freeAt <= budget - tryNs ) ASSERT_EQ(1, granted);
                ++points;
            }
    ASSERT_EQ(10 * 5 * 162, points);
    /* r16 (adversary 4d2b64fd A1, by design, dng.h): on an exact clock with instant tries the last of the 300 sleeps
     * ends at the budget and is followed by its try, at 3 s itself; nothing starts after it */
    RetrySim exact;
    exact.freeAt = kRetrySimNever;
    ASSERT_EQ(0, dngRetryWithinBudget(retrySimTry, step, budget, retrySimNow, retrySimSleep, &exact));
    ASSERT_EQ(301, exact.tries);
    ASSERT_EQ(budget, exact.lastTryStart);
    ASSERT_EQ(budget, exact.now);
    ASSERT_EQ(budget, exact.asked);
}

/* r16 (A2) control: a clock that stands still (or cannot be read) still ends the wait, once the sleeps asked for reach
 * the budget: 300 sleeps of 10 ms, 301 tries. Passes before and after r16. */
TEST(CdngSequenceExport, ALockWaitOnAClockThatStandsStillEndsAfterItsSleeps)
{
    RetrySim s;
    s.stuckClock = true;
    s.tryNs = 1000000LL;
    s.freeAt = kRetrySimNever;
    ASSERT_EQ(0, dngRetryWithinBudget(retrySimTry, 10000000LL, 3000000000LL, retrySimNow, retrySimSleep, &s));
    ASSERT_EQ(3000000000LL, s.asked);
    ASSERT_EQ(301, s.tries);
}

/* r16 (A2 sibling, src/dng/dng.c Windows removal backoff): "226 ms in all, never more" counted only the waits asked
 * for; Sleep wakes on the timer tick (15.6 ms by default), so 7 waits took about 335 ms, plus each try. Swept over the
 * try time (0 to 20 ms), the late wake-up (0 to 31.25 ms) and the moment the name frees (0 to 400 ms in 5 ms steps, and
 * never): at most 8 tries, none later than 226 ms plus one late wake-up, the loop ends within 226 ms plus one try plus
 * one late wake-up, and a handle let go by 30 ms (ACleanupWaitsOutABriefForeignHandle) is always waited out. With an
 * exact clock and instant tries the waits are still 2, 4, ... 64, 100 ms. RED with the clock ignored. */
TEST(CdngSequenceExport, ARemovalBackoffEndsWithinItsBudgetForEveryTryTimeAndLateWakeUp)
{
    const long long ms = 1000000LL;
    const long long budget = 226 * ms;
    const long long tryTimes[] = { 0, ms / 20, ms, 5 * ms, 20 * ms };
    const long long lateTimes[] = { 0, ms, 15625000LL, 31250000LL };
    int points = 0;
    for( const long long tryNs : tryTimes )
        for( const long long lateNs : lateTimes )
            for( long long freeAt = 0; freeAt <= 405 * ms; freeAt += 5 * ms )
            {
                RetrySim s;
                s.tryNs = tryNs;
                s.lateNs = lateNs;
                s.freeAt = freeAt > 400 * ms ? kRetrySimNever : freeAt;
                s.budgetMark = budget;
                const int left = retrySimRemovalLoop(s);
                ASSERT_TRUE(s.tries <= 8);
                ASSERT_TRUE(s.now <= budget + lateNs + tryNs);
                ASSERT_TRUE(s.maxTryStart <= budget + lateNs);
                ASSERT_TRUE(s.triesAtOrAfterMark <= 1);
                if( s.triesAtOrAfterMark == 1 ) ASSERT_TRUE(s.lastTryStart >= budget);
                ASSERT_EQ(s.lastTryStart >= s.freeAt ? 0 : 1, left);
                if( s.freeAt <= 30 * ms ) ASSERT_EQ(0, left);
                ++points;
            }
    ASSERT_EQ(5 * 4 * 82, points);
    RetrySim exact;
    exact.freeAt = kRetrySimNever;
    ASSERT_EQ(1, retrySimRemovalLoop(exact));
    ASSERT_EQ(8, exact.tries);
    ASSERT_EQ(226 * ms, exact.asked);
    ASSERT_EQ(100 * ms, exact.maxAsk);
    ASSERT_EQ(226 * ms, exact.lastTryStart); /* the eighth try at 226 ms, as in r9 (adversary 4d2b64fd A1: by design) */
}

#ifndef Q_OS_WIN
/* r7 (adversary 2c37cbc5 A1): stage 27 with the writer's own bytes (seam stage 31). Another process puts an independent
 * file holding the same "fresh frame" bytes under the partial's name right before the link, on a drive that gives the
 * final a number of its own. The frame fails and that file keeps both names; this writer's file is never reported. */
TEST(CdngSequenceExport, AForeignFileWithTheSameBytesLinkedAsTheFinalIsRefused)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ReplaceAddNameHookOn addName;
    g_replaceTestOtherBytes = "fresh frame";
    const QString freshPath = QDir(dir.path()).filePath(QStringLiteral("A_000001.dng"));
    dngSetReplaceFailureForTesting(31);
    ASSERT_EQ(1, replaceTestExport(QFile::encodeName(freshPath), "fresh frame"));
    ASSERT_EQ(1, g_replaceTestAddNameCalls);
    ASSERT_EQ(std::string("fresh frame"), replaceTestBytes(freshPath));
    ASSERT_EQ(std::string("fresh frame"), replaceTestOnlyPartialBytes(dir.path()));
}
#endif

namespace {
/* r11 (Grok G11 prevention, G12 a): exports frames of different lengths through dngOpenPartial / dngCommitPartial under
 * seam `stage`, then re-exports the first one over its existing final, and checks every final's exact size and bytes
 * after each commit: a leftover (a writer token, a stale tail of a longer frame) cannot pass. No partial is left. */
void replaceTestEveryFinalIsExactlyItsFrame(int stage)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ReplaceFailureSeamOff seamOff;
    dngSetReplaceFailureForTesting(stage);
    const char *frames[] = { "frame one, the longest of the three", "frame two", "f3" };
    QStringList paths;
    for( int i = 0; i < 3; ++i )
    {
        paths << QDir(dir.path()).filePath(QStringLiteral("A_%1.dng").arg(i + 1, 6, 10, QLatin1Char('0')));
        /* r14: minitest's ASSERT_EQ is a do { } while (0) statement and takes no streamed message (r11's `<< "frame "
         * << i` did not compile, so hosted pipeline_tests went red); the frame index rides in the compared values. */
        ASSERT_EQ(std::to_string(i) + ":0",
                  std::to_string(i) + ":" + std::to_string(replaceTestExport(QFile::encodeName(paths.last()), frames[i])));
    }
    ASSERT_EQ(0, replaceTestExport(QFile::encodeName(paths.first()), "re-export"));
    const char *expected[] = { "re-export", frames[1], frames[2] };
    for( int i = 0; i < 3; ++i )
    {
        ASSERT_EQ(std::to_string(i) + ":" + std::to_string((qint64)strlen(expected[i])),
                  std::to_string(i) + ":" + std::to_string(QFileInfo(paths[i]).size()));
        ASSERT_EQ(std::to_string(i) + ":" + std::string(expected[i]), std::to_string(i) + ":" + replaceTestBytes(paths[i]));
    }
    ASSERT_EQ(0, replaceTestPartials(dir.path()));
}
}

/* r11 (Grok G11 prevention): every host, the default path. */
TEST(CdngSequenceExport, EveryFinalHoldsExactlyItsFrameAfterCommit)
{
    replaceTestEveryFinalIsExactlyItsFrame(0);
}

#ifndef Q_OS_WIN
/* r11 (Grok G12 a): the per-writer token path end to end. Seam stage 37 makes the held file's times unproven (a vfat or
 * exFAT volume read by a Linux build), so every new final is published with the token at its end and must have it cut
 * off again: each final is byte-identical to its frame, with no token left. */
TEST(CdngSequenceExport, ATokenedPublicationLeavesEveryFinalExactlyItsFrame)
{
    replaceTestEveryFinalIsExactlyItsFrame(37);
}

#if defined(Q_OS_LINUX) || defined(Q_OS_MACOS)
/* r11 (Grok G12 b): the stage-31 attack on the token path. Seam stage 38: coarse times (as 37), no hard links (vfat), and
 * right before the no-replace rename another process moves this writer's partial away and puts its own file with this
 * writer's exact bytes under the partial's name; the rename publishes that file. Bytes, link count, size, mode, owner
 * and the times (one FAT step) all match and the number differs, as it does for two files. RED at d8c0cceb (no token):
 * dngPublishedFinalOutcome(0, 1, 1, -1) == 0, so the commit reported the foreign file as this frame (0). Now the final
 * does not end in this writer's token: dng_publish_no_clobber refuses it (2, the commit's generic 1), the foreign file
 * is left untouched under the final's name, and this writer's file has its token cut off again. */
TEST(CdngSequenceExport, AForeignSameBytesFileRenamedAsTheFinalOnACoarseTimeVolumeIsRefused)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ReplaceAddNameHookOn addName;
    g_replaceTestOtherBytes = "fresh frame";
    const QString freshPath = QDir(dir.path()).filePath(QStringLiteral("A_000001.dng"));
    dngSetReplaceFailureForTesting(38);
    ASSERT_EQ(1, replaceTestExport(QFile::encodeName(freshPath), "fresh frame"));
    ASSERT_EQ(1, g_replaceTestAddNameCalls);
    ASSERT_EQ((qint64)11, QFileInfo(freshPath).size());
    ASSERT_EQ(std::string("fresh frame"), replaceTestBytes(freshPath));
    const QStringList moved =
        QDir(dir.path()).entryList(QStringList() << QStringLiteral("*.moved-away"), QDir::Files | QDir::Hidden);
    ASSERT_EQ(1, moved.size());
    ASSERT_EQ(std::string("fresh frame"), replaceTestBytes(QDir(dir.path()).filePath(moved.first())));
}

/* r11 (adversary 4a99a657 A1): seam stage 41: coarse times, no hard links; this writer's final is published by the
 * no-replace rename and proven by its token, and before the token is cut off another writer re-exports that final in
 * place with a longer frame. RED at 4a99a657: the truncate to this writer's length cut that frame to its first 11
 * bytes. Now the file no longer ends in this writer's token, so nothing is cut: the other writer's frame stands whole. */
TEST(CdngSequenceExport, AnInPlaceReExportBeforeTheTokenIsCutIsNeverTruncated)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ReplaceAddNameHookOn addName;
    const char *other = "another writer's longer frame!!!"; /* 32 bytes */
    g_replaceTestOtherBytes = other;
    const QString freshPath = QDir(dir.path()).filePath(QStringLiteral("A_000001.dng"));
    dngSetReplaceFailureForTesting(41);
    ASSERT_EQ(0, replaceTestExport(QFile::encodeName(freshPath), "fresh frame"));
    ASSERT_EQ(1, g_replaceTestAddNameCalls);
    ASSERT_EQ((qint64)strlen(other), QFileInfo(freshPath).size());
    ASSERT_EQ(std::string(other), replaceTestBytes(freshPath));
    ASSERT_EQ(0, replaceTestPartials(dir.path()));
}

/* r11 (adversary 4a99a657 A3): seam stage 42: coarse times, no hard links, the renamed final reports a number of its own
 * and cannot be read back (EIO), so its read-back answers 2, and the token cannot be cut off. RED at 4a99a657: the 2 was
 * returned before any removal, so the commit failed with the generic 1 and the final kept the frame plus 16 token bytes.
 * Now the final's name, which may hold this tokened file, is removed while it names this file:
 * DNG_COMMIT_TOKEN_FINAL_REMOVED, nothing under the final's name, no partial. */
TEST(CdngSequenceExport, AnUnprovenTokenedFinalWhoseTokenCannotBeCutIsRemoved)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ReplaceFailureSeamOff seamOff;
    const QString freshPath = QDir(dir.path()).filePath(QStringLiteral("A_000001.dng"));
    dngSetReplaceFailureForTesting(42);
    ASSERT_EQ(DNG_COMMIT_TOKEN_FINAL_REMOVED, replaceTestExport(QFile::encodeName(freshPath), "fresh frame"));
    ASSERT_FALSE(QFileInfo::exists(freshPath));
    ASSERT_EQ(0, replaceTestPartials(dir.path()));
}
#endif

/* r11 (Grok G11 c): seam stage 39: a new final is published with the token (coarse times, as 37), and the truncate that
 * cuts the token off fails without effect. The final's name, which held the frame followed by the 16 token bytes, is
 * removed while it names this file: DNG_COMMIT_TOKEN_FINAL_REMOVED, nothing under the final's name, no partial. Before
 * r11 this was the generic 1 with the tokened final left in place. */
TEST(CdngSequenceExport, ATokenThatCannotBeCutOffRemovesThePublishedFinal)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ReplaceFailureSeamOff seamOff;
    const QString freshPath = QDir(dir.path()).filePath(QStringLiteral("A_000001.dng"));
    dngSetReplaceFailureForTesting(39);
    ASSERT_EQ(DNG_COMMIT_TOKEN_FINAL_REMOVED, replaceTestExport(QFile::encodeName(freshPath), "fresh frame"));
    ASSERT_FALSE(QFileInfo::exists(freshPath));
    ASSERT_EQ(0, replaceTestPartials(dir.path()));
}

/* r11 (Grok G11 c): seam stage 40: as 39, and no name of the file can be removed either (as 25). The final is left and
 * flagged: DNG_COMMIT_TOKEN_FINAL_LEFT, and the exact bytes under its name are the frame followed by 16 token bytes,
 * the same file as the partial name that is left too. */
TEST(CdngSequenceExport, ATokenedFinalThatCannotBeRemovedIsFlagged)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ReplaceFailureSeamOff seamOff;
    const QString freshPath = QDir(dir.path()).filePath(QStringLiteral("A_000001.dng"));
    dngSetReplaceFailureForTesting(40);
    ASSERT_EQ(DNG_COMMIT_TOKEN_FINAL_LEFT, replaceTestExport(QFile::encodeName(freshPath), "fresh frame"));
    const std::string left = replaceTestBytes(freshPath);
    ASSERT_EQ((size_t)(11 + 16), left.size());
    ASSERT_EQ((qint64)(11 + 16), QFileInfo(freshPath).size());
    ASSERT_EQ(std::string("fresh frame"), left.substr(0, 11));
    ASSERT_EQ(left, replaceTestOnlyPartialBytes(dir.path()));
    ASSERT_EQ(replaceTestFileIdentity(freshPath),
              replaceTestFileIdentity(QDir(dir.path()).filePath(
                  QDir(dir.path()).entryList(QStringList() << QStringLiteral("*.partial"), QDir::Files | QDir::Hidden)
                      .value(0))));
}

/* r12 (adversary 6f85d955 A1, f792e342 A1): seam stage 43: coarse times (as 37) on a volume that grants no flock. A
 * token there could not be cut off under the lock (an in-place re-export by another writer could sit between the check
 * and the cut, which 6f85d955 did unlocked), so none is written: the new final is published by link() and proven by
 * the held file's number alone. Commit 0, the final is exactly the frame (no token bytes), no partial. */
TEST(CdngSequenceExport, ANoFlockVolumeWritesNoTokenAndProvesTheFinalByItsNumber)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ReplaceFailureSeamOff seamOff;
    const QString freshPath = QDir(dir.path()).filePath(QStringLiteral("A_000001.dng"));
    dngSetReplaceFailureForTesting(43);
    ASSERT_EQ(0, replaceTestExport(QFile::encodeName(freshPath), "fresh frame"));
    ASSERT_EQ((qint64)11, QFileInfo(freshPath).size());
    ASSERT_EQ(std::string("fresh frame"), replaceTestBytes(freshPath));
    ASSERT_EQ(0, replaceTestPartials(dir.path()));
}

/* r12 (adversary 6f85d955 A1, the rewrite side): seam stage 43 on a re-export over an existing final. The partial's
 * token is cut unlocked (it was never published: the link found the final), and the in-place rewrite of the existing
 * final is never done without the lock. RED at 6f85d955: the final was rewritten unlocked (0, "re-export"). Now the
 * final keeps its exact old bytes and the frame fails (1), no partial. */
TEST(CdngSequenceExport, ANoFlockVolumeNeverRewritesAnExistingFinalInPlace)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ReplaceFailureSeamOff seamOff;
    const QString finalPath = QDir(dir.path()).filePath(QStringLiteral("A_000001.dng"));
    ASSERT_EQ(0, replaceTestExport(QFile::encodeName(finalPath), "old frame"));
    dngSetReplaceFailureForTesting(43);
    ASSERT_EQ(1, replaceTestExport(QFile::encodeName(finalPath), "re-export"));
    ASSERT_EQ((qint64)9, QFileInfo(finalPath).size());
    ASSERT_EQ(std::string("old frame"), replaceTestBytes(finalPath));
    ASSERT_EQ(0, replaceTestPartials(dir.path()));
}

/* r12 (adversary 6f85d955 A1, the class sibling): seam stage 44: coarse times, hard links, the token cannot be cut off
 * (as 39), and right before the tokened final's name is removed another writer re-exports that final in place with a
 * longer frame (as 41). RED at 6f85d955: the removal, bound to this file's identity, which the in-place rewrite keeps,
 * deleted that writer's published frame (DNG_COMMIT_TOKEN_FINAL_REMOVED, nothing under the name). Now the removal runs
 * under the flock and only while this file still ends in this writer's token: the other writer's frame stands whole. */
TEST(CdngSequenceExport, AnInPlaceReExportBeforeATokenedFinalIsRemovedStands)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ReplaceAddNameHookOn addName;
    const char *other = "another writer's longer frame!!!"; /* 32 bytes */
    g_replaceTestOtherBytes = other;
    const QString freshPath = QDir(dir.path()).filePath(QStringLiteral("A_000001.dng"));
    dngSetReplaceFailureForTesting(44);
    ASSERT_EQ(0, replaceTestExport(QFile::encodeName(freshPath), "fresh frame"));
    ASSERT_EQ(1, g_replaceTestAddNameCalls);
    ASSERT_EQ((qint64)strlen(other), QFileInfo(freshPath).size());
    ASSERT_EQ(std::string(other), replaceTestBytes(freshPath));
    ASSERT_EQ(0, replaceTestPartials(dir.path()));
}

/* r13 (adversary 433136df A1): a failed frame's partial is removed (dngCommitPartial with write_failed 1), and right
 * after dng_name_identity shows the partial's name to be this file another process moves this file to
 * "<partial>.moved-away" and puts its own file under the partial's name (seam stage 32, the input of the finding; the
 * Windows row ACleanupNeverRemovesAFileSwappedOntoTheNameAfterItsCheck covers the handle form). RED at 433136df: POSIX
 * removed the name by its spelling (remove(path)) and deleted the other process's file. Now the name is moved onto the
 * writer's private name and checked there: the other file is never removed and stands under the partial's name. */
static void replaceTestSwappedCleanup(int stage)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ReplaceAddNameHookOn addName;
    const QByteArray freshName = QFile::encodeName(QDir(dir.path()).filePath(QStringLiteral("A_000000.dng")));
    char *partial = nullptr;
    FILE *f = dngOpenPartial(freshName.constData(), &partial);
    ASSERT_TRUE(f != nullptr);
    const QString partialPath = QFile::decodeName(partial);
    const QString movedAway = partialPath + QStringLiteral(".moved-away");
    fputs("draft", f);
    dngSetReplaceFailureForTesting(stage);
    ASSERT_EQ(1, dngCommitPartial(f, partial, freshName.constData(), 1));
    ASSERT_EQ(1, g_replaceTestAddNameCalls);
    /* the other process's file is whole under the partial's name; this writer's file is where that process moved it */
    ASSERT_EQ(std::string("other writer's final"), replaceTestBytes(partialPath));
    ASSERT_EQ(std::string("draft"), replaceTestBytes(movedAway));
    /* nothing else: no private name of this writer's is left (the partial's name, held by the other file, is the one) */
    ASSERT_EQ(1, replaceTestPartials(dir.path()));
    ASSERT_TRUE(!QFileInfo::exists(freshName));
}

TEST(CdngSequenceExport, APosixCleanupNeverRemovesAFileSwappedOntoTheNameAfterItsCheck)
{
    replaceTestSwappedCleanup(32);
}

/* r13 (A1, the moment the finding names): seam stage 45: the swap happens after the pin is shown to be this file, right
 * before the move, so the move takes the other process's file onto the writer's private name. RED at 433136df: no such
 * moment existed and the hook was never called (the removal deleted the partial: 0 calls). Now the moved file is shown
 * not to be this one and is given the partial's name back with no replace. */
TEST(CdngSequenceExport, AFileSwappedOntoTheNameRightBeforeItIsMovedAsideIsPutBack)
{
    replaceTestSwappedCleanup(45);
}

/* r13 (A1): seam stage 46: as 45 on a system without an atomic no-replace rename: the private name is reserved O_EXCL
 * and the rename replaces only that reservation; the other file is put back by a hard link and the private name goes. */
TEST(CdngSequenceExport, AFileSwappedOntoTheNameIsPutBackWithoutANoReplaceRename)
{
    replaceTestSwappedCleanup(46);
}
#endif

#ifdef Q_OS_WIN
/* r7 (adversary 2c37cbc5 A3): a failed frame's partial is removed, and right after its identity is checked another
 * process tries to move it away and put its own file under the partial's name (seam stage 32, the hook form of 17/18).
 * Windows removes the name through the checked handle, opened without delete sharing, so the move cannot happen and no
 * other file is ever deleted. Before r7 the name was removed by its spelling (_wremove) and the other file was deleted. */
TEST(CdngSequenceExport, ACleanupNeverRemovesAFileSwappedOntoTheNameAfterItsCheck)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ReplaceAddNameHookOn addName;
    const QByteArray freshName = QFile::encodeName(QDir(dir.path()).filePath(QStringLiteral("A_000000.dng")));
    char *partial = nullptr;
    FILE *f = dngOpenPartial(freshName.constData(), &partial);
    ASSERT_TRUE(f != nullptr);
    const QString partialPath = QFile::decodeName(partial);
    const QString movedAway = partialPath + QStringLiteral(".moved-away");
    fputs("draft", f);
    dngSetReplaceFailureForTesting(32);
    ASSERT_EQ(1, dngCommitPartial(f, partial, freshName.constData(), 1));
    ASSERT_EQ(1, g_replaceTestAddNameCalls);
    /* the other process never got the name (the checked handle has no delete sharing), so nothing of its was deleted */
    ASSERT_TRUE(!QFileInfo::exists(movedAway));
    ASSERT_TRUE(!QFileInfo::exists(partialPath));
}

/* r9 (HUB RULING 2026-12-04T18:14:28Z, G6): stage 11 (the final's name is linked back onto the damaged file after the last
 * count) on a volume without FileDispositionInfoEx (seam stage 33, as on FAT): every checked removal takes the older
 * FileDispositionInfo. The take-away still ends typed: the final's name is taken off the damaged file, nothing is
 * published, and the folder is empty once the commit returns. Before r9 the older call left the removed aside name in
 * the folder ("delete pending") while the writer's pin was open, the take-away's move onto it failed, and the commit
 * ended with the generic 1 and the final's name on the damaged file. */
TEST(CdngSequenceExport, ATakeAwayWithoutPosixDeleteStaysTyped)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ReplaceAddNameHookOn addName;
    const QString finalPath = QDir(dir.path()).filePath(QStringLiteral("A_000000.dng"));
    replaceTestWriteFile(finalPath, "old final bytes");
    dngSetReplaceFailureForTesting(33);
    ASSERT_EQ(DNG_COMMIT_FINAL_HAS_LINKS, replaceTestExport(finalPath.toLocal8Bit(), "new frame"));
    ASSERT_EQ(1, g_replaceTestAddNameCalls);
    ASSERT_TRUE(!QFileInfo::exists(finalPath));
    ASSERT_EQ(0, (int)QDir(dir.path()).entryList(QDir::Files | QDir::Hidden | QDir::System).size());
}

/* r9 (G6 control): with no failure, a re-export and a new final on such a volume (seam stage 35) succeed and leave
 * nothing but the finals. */
TEST(CdngSequenceExport, ExportsWithoutPosixDeleteLeaveOnlyTheFinals)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ReplaceFailureSeamOff seamOff;
    const QString finalPath = QDir(dir.path()).filePath(QStringLiteral("A_000000.dng"));
    const QString freshPath = QDir(dir.path()).filePath(QStringLiteral("A_000001.dng"));
    replaceTestWriteFile(finalPath, "old final bytes");
    dngSetReplaceFailureForTesting(35);
    ASSERT_EQ(0, replaceTestExport(finalPath.toLocal8Bit(), "new frame"));
    ASSERT_EQ(0, replaceTestExport(freshPath.toLocal8Bit(), "fresh frame"));
    ASSERT_EQ(std::string("new frame"), replaceTestBytes(finalPath));
    ASSERT_EQ(std::string("fresh frame"), replaceTestBytes(freshPath));
    ASSERT_EQ(2, (int)QDir(dir.path()).entryList(QDir::Files | QDir::Hidden | QDir::System).size());
}

/* r9 (HUB RULING 2026-12-04T18:14:28Z, G7): a re-export over an existing final, and right before the closed partial is
 * removed another process (a scanner, a sync client) holds it open without delete sharing for 30 ms (seam stage 34). The
 * removal waits a short bounded while and then removes it: the frame is a success, the final holds the new frame, and no
 * partial is left. Before r9 the eight tries ran back to back with no wait, all inside the 30 ms, and the frame failed with
 * DNG_COMMIT_PARTIAL_LEFT although the final held the new frame. */
TEST(CdngSequenceExport, ACleanupWaitsOutABriefForeignHandle)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ReplaceAddNameHookOn addName;
    const QString finalPath = QDir(dir.path()).filePath(QStringLiteral("A_000000.dng"));
    replaceTestWriteFile(finalPath, "old final bytes");
    dngSetReplaceFailureForTesting(34);
    ASSERT_EQ(0, replaceTestExport(finalPath.toLocal8Bit(), "new frame"));
    if( g_replaceTestHolder.joinable() ) g_replaceTestHolder.join();
    ASSERT_EQ(1, g_replaceTestHolds);
    ASSERT_EQ(std::string("new frame"), replaceTestBytes(finalPath));
    ASSERT_EQ(0, replaceTestPartials(dir.path()));
}

/* r9 (G7 control): a handle held far longer than the bounded wait (2 s) still ends with the typed DNG_COMMIT_PARTIAL_LEFT,
 * the final holding the new frame: the wait is bounded, never unbounded. */
TEST(CdngSequenceExport, ACleanupWaitIsBounded)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ReplaceAddNameHookOn addName;
    g_replaceTestHoldMs = 2000;
    const QString finalPath = QDir(dir.path()).filePath(QStringLiteral("A_000000.dng"));
    replaceTestWriteFile(finalPath, "old final bytes");
    dngSetReplaceFailureForTesting(34);
    const qint64 started = QDateTime::currentMSecsSinceEpoch();
    ASSERT_EQ(DNG_COMMIT_PARTIAL_LEFT, replaceTestExport(finalPath.toLocal8Bit(), "new frame"));
    const qint64 waited = QDateTime::currentMSecsSinceEpoch() - started;
    if( g_replaceTestHolder.joinable() ) g_replaceTestHolder.join();
    ASSERT_EQ(1, g_replaceTestHolds);
    ASSERT_TRUE(waited < 1500);
    ASSERT_EQ(std::string("new frame"), replaceTestBytes(finalPath));
}

/* r9 (adversary bfd76849 A1): whether the name `path` is in its folder; a "delete pending" name is (it answers
 * ERROR_ACCESS_DENIED), only a missing one is not */
static bool replaceTestNameInFolder(const char *path)
{
    const std::wstring w = replaceTestLongPathW(path);
    if( w.empty() ) return true;
    if( GetFileAttributesW(w.c_str()) != INVALID_FILE_ATTRIBUTES ) return true;
    const DWORD error = GetLastError();
    return error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND;
}

/* r9 (adversary bfd76849 A1): a re-export on a volume without FileDispositionInfoEx (seam 35) whose final leaf is 250
 * characters, so the partial's leaf is at the 255-character limit; another process holds the partial open (attributes
 * only, every sharing) until the commit returns. The removal moves the name off to a short name of its own in the folder,
 * so the partial's name is gone at once: success is reported only with that name gone. On bfd76849 the moved name was
 * the partial's leaf plus a suffix, past the limit, so it stayed "delete pending" and the commit still reported success. */
TEST(CdngSequenceExport, ExportsWithoutPosixDeleteFreeALongPartialNameWhileAnotherHandleIsOpen)
{
    /* the final's full path must stay under MAX_PATH (dngOpenPartial keeps the base's limit) while the partial's leaf
     * reaches 255, so the folder is a short one at the drive root (C:\o\ in the adversary's input) */
    QTemporaryDir dir(QDir::rootPath() + QStringLiteral("dngA1-XXXXXX"));
    if( !dir.isValid() ) SKIP_TEST("this host cannot create a folder at the drive root");
    ReplaceFailureSeamOff seamOff;
    const int leafChars = 259 - (int)QDir::toNativeSeparators(dir.path()).size() - 1;
    ASSERT_TRUE(leafChars > 230);
    const QString finalPath = QDir(dir.path()).filePath(QString(leafChars - 4, QLatin1Char('a')) + QStringLiteral(".dng"));
    const QByteArray finalName = QFile::encodeName(finalPath);
    replaceTestWriteFile(finalPath, "old final bytes");
    char *partial = nullptr;
    FILE *f = dngOpenPartial(finalName.constData(), &partial);
    ASSERT_TRUE(f != nullptr);
    const QByteArray partialName(partial);
    const int partialLeafStart = qMax(partialName.lastIndexOf('\\'), partialName.lastIndexOf('/')) + 1;
    ASSERT_EQ(255, (int)(partialName.size() - partialLeafStart));
    fputs("new frame", f);
    const std::wstring partialW = replaceTestLongPathW(partial);
    const HANDLE held = CreateFileW(partialW.c_str(), FILE_READ_ATTRIBUTES,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                    FILE_ATTRIBUTE_NORMAL, nullptr);
    ASSERT_TRUE(held != INVALID_HANDLE_VALUE);
    dngSetReplaceFailureForTesting(35);
    const int ret = dngCommitPartial(f, partial, finalName.constData(), 0);
    const bool partialNamed = replaceTestNameInFolder(partialName.constData());
    CloseHandle(held);
    ASSERT_EQ(0, ret);
    ASSERT_TRUE(!partialNamed);
    ASSERT_EQ(std::string("new frame"), replaceTestBytes(finalPath));
    ASSERT_EQ(1, (int)QDir(dir.path()).entryList(QDir::Files | QDir::Hidden | QDir::System).size());
}

/* r9 (adversary bfd76849 A1): as above with an ordinary name, but the name cannot be moved off either (seam 36), so the
 * older call leaves it "delete pending" while the other handle is open. That is never success: the frame is reported
 * DNG_COMMIT_PARTIAL_LEFT (the final holds the new frame), and the name goes once the other handle closes. */
TEST(CdngSequenceExport, ExportsWithoutPosixDeleteReportAPartialNameThatStaysDeletePending)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ReplaceFailureSeamOff seamOff;
    const QString finalPath = QDir(dir.path()).filePath(QStringLiteral("A_000000.dng"));
    const QByteArray finalName = QFile::encodeName(finalPath);
    replaceTestWriteFile(finalPath, "old final bytes");
    char *partial = nullptr;
    FILE *f = dngOpenPartial(finalName.constData(), &partial);
    ASSERT_TRUE(f != nullptr);
    const QByteArray partialName(partial);
    fputs("new frame", f);
    const std::wstring partialW = replaceTestLongPathW(partial);
    const HANDLE held = CreateFileW(partialW.c_str(), FILE_READ_ATTRIBUTES,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                    FILE_ATTRIBUTE_NORMAL, nullptr);
    ASSERT_TRUE(held != INVALID_HANDLE_VALUE);
    dngSetReplaceFailureForTesting(36);
    const int ret = dngCommitPartial(f, partial, finalName.constData(), 0);
    const bool partialNamed = replaceTestNameInFolder(partialName.constData());
    CloseHandle(held);
    ASSERT_EQ(DNG_COMMIT_PARTIAL_LEFT, ret);
    ASSERT_TRUE(partialNamed);
    ASSERT_EQ(std::string("new frame"), replaceTestBytes(finalPath));
    ASSERT_TRUE(!replaceTestNameInFolder(partialName.constData()));
    ASSERT_EQ(1, (int)QDir(dir.path()).entryList(QDir::Files | QDir::Hidden | QDir::System).size());
}
#endif

#ifndef Q_OS_WIN
/* r5 (opus key3 B1): no other process acts, but the published final reports a file number of its own (seam stage 26, as
 * sshfs and SMB noserverino do). The frame is published: success, the whole frame under the final's name, no partial. */
TEST(CdngSequenceExport, ANewFinalWithAFileNumberOfItsOwnIsPublished)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ReplaceFailureSeamOff seamOff;
    const QString freshPath = QDir(dir.path()).filePath(QStringLiteral("A_000001.dng"));
    dngSetReplaceFailureForTesting(26);
    ASSERT_EQ(0, replaceTestExport(QFile::encodeName(freshPath), "fresh frame"));
    ASSERT_EQ(std::string("fresh frame"), replaceTestBytes(freshPath));
    ASSERT_EQ(0, replaceTestPartials(dir.path()));
}

/* r5 control: on such a drive another process's file really was linked (seam stage 27). Its bytes differ, so the frame
 * fails, and that file keeps both names: no number shows that one of them is this writer's to remove. */
TEST(CdngSequenceExport, AForeignFinalWithAFileNumberOfItsOwnIsRefusedAndLeft)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ReplaceAddNameHookOn addName;
    const QString freshPath = QDir(dir.path()).filePath(QStringLiteral("A_000001.dng"));
    dngSetReplaceFailureForTesting(27);
    ASSERT_EQ(1, replaceTestExport(QFile::encodeName(freshPath), "fresh frame"));
    ASSERT_EQ(1, g_replaceTestAddNameCalls);
    ASSERT_EQ(std::string("other writer's final"), replaceTestBytes(freshPath));
    ASSERT_EQ(std::string("other writer's final"), replaceTestOnlyPartialBytes(dir.path()));
}
#endif

/* r5 (fable B1 on 83a8c497): a plain re-export with no other process, where emptying and writing the final's file changes
 * its file number (seam stage 28, a FAT driver that makes the number out of the start cluster). The number is read again
 * on the held file before every later comparison, so the writer's own file never fails its own check. */
TEST(CdngSequenceExport, AReExportWhoseRewriteChangesTheFileNumberIsPublished)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ReplaceFailureSeamOff seamOff;
    const QString finalPath = QDir(dir.path()).filePath(QStringLiteral("A_000000.dng"));
    replaceTestWriteFile(finalPath, "old final bytes");
    dngSetReplaceFailureForTesting(28);
    ASSERT_EQ(0, replaceTestExport(QFile::encodeName(finalPath), "new frame"));
    ASSERT_EQ(std::string("new frame"), replaceTestBytes(finalPath));
    ASSERT_EQ(0, replaceTestPartials(dir.path()));
}

/* r6 (sibling of fable B1 on 83a8c497, Windows side found in r5b): as stage 11 (a write fails and the final's name is
 * linked back onto the damaged file after the last count), and the take-away's own move of that name onto the aside
 * changes the file's number (seam stage 29, a FAT or exFAT volume that makes the number out of the directory slot). The
 * number is read again on the held file after that move (POSIX descriptor, Windows HANDLE), so the moved file is still
 * known as this writer's and removed; read before the move, it looked like another writer's final and was put back under
 * the final's name while the commit reported the final removed. */
TEST(CdngSequenceExport, ATakeAwayWhoseOwnMoveChangesTheFileNumberStillRemovesTheFinalName)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ReplaceAddNameHookOn addName;
    const QString finalPath = QDir(dir.path()).filePath(QStringLiteral("A_000000.dng"));
    replaceTestWriteFile(finalPath, "old final bytes");
    dngSetReplaceFailureForTesting(29);
    ASSERT_EQ(DNG_COMMIT_FINAL_HAS_LINKS, replaceTestExport(finalPath.toLocal8Bit(), "new frame"));
    ASSERT_EQ(1, g_replaceTestAddNameCalls);
    ASSERT_TRUE(!QFileInfo::exists(finalPath));
    ASSERT_EQ(0, replaceTestPartials(dir.path()));
}

/* r6 (adversary 2c37cbc5 A2): a write fails and the final's name is linked back onto the damaged file before the names
 * are counted again (the count is 2, so the commit would give the typed "final removed"), on a drive that gives each name a number of its own (seam stage 30: the final's name reads one more
 * than the held file). A different number is not proof that the final is another writer's while the held file still
 * has a name, so the take-away cannot show the final off this file: the frame fails with the generic 1, never the typed
 * "final removed", and the final's name is still there. Before r6 the different number alone ended the take-away with
 * the typed refusal while the final named the damaged file. */
TEST(CdngSequenceExport, AFinalNameWithANumberOfItsOwnIsNotReportedRemoved)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ReplaceAddNameHookOn addName;
    const QString finalPath = QDir(dir.path()).filePath(QStringLiteral("A_000000.dng"));
    replaceTestWriteFile(finalPath, "old final bytes");
    dngSetReplaceFailureForTesting(30);
    ASSERT_EQ(1, replaceTestExport(finalPath.toLocal8Bit(), "new frame"));
    ASSERT_EQ(1, g_replaceTestAddNameCalls);
    ASSERT_TRUE(QFileInfo::exists(finalPath));
    ASSERT_EQ(0, replaceTestPartials(dir.path()));
}

namespace {
/* r4 (B1 of all three keys on 2d3ca47a): the static functions of a C source that are called above their first declaration
 * as one platform compiles it. `windows` picks which side of an `#if _WIN32` style block counts; any other condition
 * counts as compiled. Comments, strings and directives are left out. */
QStringList helpersCalledBeforeTheirDeclaration(const QString &source, bool windows)
{
    QString text = source;
    text.replace(QStringLiteral("\r\n"), QStringLiteral("\n"));
    QString code;
    for( int i = 0; i < text.size(); )
    {
        const QChar c = text.at(i);
        const QChar next = i + 1 < text.size() ? text.at(i + 1) : QChar();
        if( c == QLatin1Char('/') && ( next == QLatin1Char('*') || next == QLatin1Char('/') ) )
        {
            const bool block = next == QLatin1Char('*');
            const int at = (int)text.indexOf(block ? QStringLiteral("*/") : QStringLiteral("\n"), i + 2);
            const int end = at < 0 ? (int)text.size() : ( block ? at + 2 : at );
            for( ; i < end; ++i )
                if( text.at(i) == QLatin1Char('\n') ) code += QLatin1Char('\n');
            continue;
        }
        if( c == QLatin1Char('"') || c == QLatin1Char('\'') )
        {
            for( ++i; i < text.size() && text.at(i) != c && text.at(i) != QLatin1Char('\n'); ++i )
                if( text.at(i) == QLatin1Char('\\') ) ++i;
            ++i;
            code += QLatin1Char('0');
            continue;
        }
        code += c;
        ++i;
    }
    enum { On, Off, Unknown };
    QList<int> blocks;
    QHash<QString, int> firstCall, firstDeclaration;
    /* r9 (adversary bfd76849 A2): a parenthesized name, (late)(1), is a call too; r11 (adversary 4a99a657 A4): so is a
     * name in any number of parentheses, ((late))(1) */
    const QRegularExpression call(QStringLiteral("\\b([A-Za-z_]\\w*)(?:\\s*\\))*\\s*\\("));
    const QRegularExpression declaration(QStringLiteral("^static\\b[^=;{(]*?\\b([A-Za-z_]\\w*)\\s*\\("));
    const QStringList lines = code.split(QLatin1Char('\n'));
    bool continued = false;
    for( int n = 0; n < lines.size(); ++n )
    {
        const QString line = lines.at(n).trimmed();
        const bool directive = continued || line.startsWith(QLatin1Char('#'));
        if( !continued && directive )
        {
            const QString d = line.mid(1).trimmed();
            if( d.startsWith(QLatin1String("if")) )
            {
                const bool aboutWindows = d.contains(QLatin1String("WIN32"));
                const bool negated = d.startsWith(QLatin1String("ifndef")) || d.contains(QLatin1Char('!'));
                blocks.append(!aboutWindows ? Unknown : ( negated != windows ? On : Off ));
            }
            else if( d.startsWith(QLatin1String("elif")) && !blocks.isEmpty() )
                blocks.last() = blocks.last() == On ? Off : Unknown;
            else if( d.startsWith(QLatin1String("else")) && !blocks.isEmpty() )
                blocks.last() = blocks.last() == On ? Off : ( blocks.last() == Off ? On : Unknown );
            else if( d.startsWith(QLatin1String("endif")) && !blocks.isEmpty() )
                blocks.removeLast();
        }
        continued = directive && line.endsWith(QLatin1Char('\\'));
        if( directive || blocks.contains(Off) ) continue;
        /* r9 (adversary bfd76849 A2): the trimmed line, so an indented static definition is a declaration */
        const QRegularExpressionMatch declared = declaration.match(line);
        if( declared.hasMatch() && !firstDeclaration.contains(declared.captured(1)) )
            firstDeclaration.insert(declared.captured(1), n + 1);
        QRegularExpressionMatchIterator calls = call.globalMatch(lines.at(n));
        while( calls.hasNext() )
        {
            const QString name = calls.next().captured(1);
            if( !firstCall.contains(name) ) firstCall.insert(name, n + 1);
        }
    }
    QStringList early;
    for( auto it = firstDeclaration.constBegin(); it != firstDeclaration.constEnd(); ++it )
        if( firstCall.value(it.key(), it.value()) < it.value() )
            early << QStringLiteral("%1 called at line %2, declared at line %3")
                         .arg(it.key()).arg(firstCall.value(it.key())).arg(it.value());
    early.sort();
    return early;
}
}

TEST(CdngSequenceExport, EveryStaticHelperOfTheDngWriterIsDeclaredBeforeItsFirstCallOnEveryPlatform)
{
    /* controls: the 2d3ca47a shape, and a declaration only the other platform sees, are found; the fix is not */
    const QString callInElse = QStringLiteral("#if defined(_WIN32) || defined(__WIN32)\nint a(void) { return 0; }\n#else\n"
                                              "int a(void) { return late(1); }\n#endif\nstatic int late(int x) { return x; }\n");
    ASSERT_EQ(0, (int)helpersCalledBeforeTheirDeclaration(callInElse, true).size());
    ASSERT_EQ(1, (int)helpersCalledBeforeTheirDeclaration(callInElse, false).size());
    const QString forward = QStringLiteral("static int late(int x);\n");
    ASSERT_EQ(0, (int)helpersCalledBeforeTheirDeclaration(forward + callInElse, false).size());
    const QString forwardOnWindows = QStringLiteral("#ifdef _WIN32\n") + forward + QStringLiteral("#endif\n");
    ASSERT_EQ(1, (int)helpersCalledBeforeTheirDeclaration(forwardOnWindows + callInElse, false).size());
    const QString commented = QStringLiteral("/* late(1) */ // late(2)\n") + QStringLiteral("static int late(int x);\n");
    ASSERT_EQ(0, (int)helpersCalledBeforeTheirDeclaration(commented, false).size());
    /* r9 (adversary bfd76849 A2): an indented static definition, and a call through a parenthesized name, are seen */
    const QString indented = QStringLiteral("int a(void) { return late(1); }\n static int late(int x) { return x; }\n");
    ASSERT_EQ(1, (int)helpersCalledBeforeTheirDeclaration(indented, false).size());
    ASSERT_EQ(1, (int)helpersCalledBeforeTheirDeclaration(indented, true).size());
    const QString parenthesized = QStringLiteral("int a(void) { return (late)(1); }\nstatic int late(int x) { return x; }\n");
    ASSERT_EQ(1, (int)helpersCalledBeforeTheirDeclaration(parenthesized, false).size());
    /* r11 (adversary 4a99a657 A4): RED at 4a99a657 (the regex allowed one closing parenthesis): 0 found */
    const QString doubled = QStringLiteral("int a(void) { return ((late))(1); }\nstatic int late(int x) { return x; }\n");
    ASSERT_EQ(1, (int)helpersCalledBeforeTheirDeclaration(doubled, false).size());
    ASSERT_EQ(1, (int)helpersCalledBeforeTheirDeclaration(doubled, true).size());

    QFile file(repo_file_path(QStringLiteral("src/dng/dng.c")));
    ASSERT_TRUE(file.open(QIODevice::ReadOnly));
    const QString source = QString::fromUtf8(file.readAll());
    ASSERT_TRUE(source.contains(QStringLiteral("static void dng_seam_add_name(")));
    ASSERT_EQ(std::string(), helpersCalledBeforeTheirDeclaration(source, true).join(QLatin1String("; ")).toStdString());
    ASSERT_EQ(std::string(), helpersCalledBeforeTheirDeclaration(source, false).join(QLatin1String("; ")).toStdString());
}

#ifdef Q_OS_UNIX
/* DNG-PUBLISH-RACE-HARDEN-1 r1 (adversary 2a283ffb A1): the same take-away where the aside's path is longer than
 * PATH_MAX (the final's path fits): the names are compared folder-relative, so the final is still taken away. Compiled
 * on Linux/macOS CI; run only where pipeline_tests runs on a POSIX host. */
TEST(CdngSequenceExport, AFinalNameLinkedBackIsTakenAwayOnAPathLongerThanPathMax)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ReplaceAddNameHookOn addName;
    QString deep = dir.path();
    const int deepTarget = 4090 - 13; /* the final "<deep>/A_000000.dng" is then 4090 bytes, its aside over 4096 */
    while( deep.toUtf8().size() + 1 + 250 + 2 <= deepTarget ) deep += QLatin1Char('/') + QString(250, QLatin1Char('a'));
    const int filler = deepTarget - (int)deep.toUtf8().size() - 1;
    if( filler < 1 || filler > 250 ) SKIP_TEST("cannot shape the deep folder");
    deep += QLatin1Char('/') + QString(filler, QLatin1Char('b'));
    if( !QDir().mkpath(deep) ) SKIP_TEST("cannot create the deep folder");
    const QString finalPath = deep + QStringLiteral("/A_000000.dng");
    replaceTestWriteFile(finalPath, "old final bytes");
    ASSERT_TRUE(QFileInfo::exists(finalPath));
    dngSetReplaceFailureForTesting(11);
    ASSERT_EQ(DNG_COMMIT_FINAL_HAS_LINKS, replaceTestExport(QFile::encodeName(finalPath), "new frame"));
    ASSERT_EQ(1, g_replaceTestAddNameCalls);
    ASSERT_TRUE(!QFileInfo::exists(finalPath));
    ASSERT_EQ(0, replaceTestPartials(deep));
}
#endif

#ifdef Q_OS_UNIX
/* DNG-PUBLISH-RACE-HARDEN-1 (adversary 646e6838 A1): a final this writer cannot open for writing is refused before it is
 * moved aside, so it never depends on the restore (which, where no atomic no-replace publication exists, keeps the
 * aside rather than risk a clobber, and would leave the user's final under a tokened partial name). With seam stage 5
 * the final is still intact. Compiled on Linux/macOS CI; run only where pipeline_tests runs on a POSIX host. */
TEST(CdngSequenceExport, AReadOnlyFinalIsRefusedBeforeItIsMoved)
{
    if( geteuid() == 0 ) SKIP_TEST("root opens a read-only file for writing");
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ReplaceFailureSeamOff seamOff;
    const QString finalPath = QDir(dir.path()).filePath(QStringLiteral("A_000000.dng"));
    replaceTestWriteFile(finalPath, "old final bytes");
    const QByteArray finalName = QFile::encodeName(finalPath);
    ASSERT_EQ(0, chmod(finalName.constData(), 0444));
    const std::string identity = replaceTestFileIdentity(finalPath);
    ASSERT_TRUE(!identity.empty());
    ASSERT_EQ(1, replaceTestExport(finalName, "new frame"));
    ASSERT_EQ(std::string("old final bytes"), replaceTestBytes(finalPath));
    ASSERT_EQ(identity, replaceTestFileIdentity(finalPath));
    ASSERT_EQ(0, replaceTestPartials(dir.path()));
    dngSetReplaceFailureForTesting(5);
    ASSERT_EQ(1, replaceTestExport(finalName, "new frame"));
    ASSERT_EQ(std::string("old final bytes"), replaceTestBytes(finalPath));
    ASSERT_EQ(identity, replaceTestFileIdentity(finalPath));
    ASSERT_EQ(0, replaceTestPartials(dir.path()));
}
#endif

#ifdef Q_OS_UNIX
/* adversary c5d51302 A1: while a re-export's partial is written it holds the new frame, so it is created owner-only
 * (0600 under the umask): a folder's default ACL cannot open it to a named group (the group bits of the create mode set
 * the ACL mask), and no metadata call that could fail (fchmod, fchown) is made on it (A2). */
TEST(CdngSequenceExport, AReplacingPartialIsPrivateWhileItIsWritten)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const mode_t oldMask = umask(022);
    const QByteArray finalName = QFile::encodeName(QDir(dir.path()).filePath(QStringLiteral("A_000000.dng")));
    {
        QFile f(QString::fromUtf8(finalName));
        ASSERT_TRUE(f.open(QIODevice::WriteOnly));
        f.write("old");
    }
    ASSERT_EQ(0, chmod(finalName.constData(), 0640));
    char *partial = nullptr;
    FILE *f = dngOpenPartial(finalName.constData(), &partial);
    umask(oldMask);
    ASSERT_TRUE(f != nullptr);
    struct stat st;
    const int statRc = stat(partial, &st);
    fputs("frame", f);
    ASSERT_EQ(0, dngCommitPartial(f, partial, finalName.constData(), 0));
    ASSERT_EQ(0, statRc);
    ASSERT_EQ(0600, (int)(st.st_mode & 0777));
    ASSERT_EQ(0, stat(finalName.constData(), &st));
    ASSERT_EQ(0640, (int)(st.st_mode & 0777));
}
#endif

/* adversary 6689da93 A1: on network storage a partial's pid may be another host's process, which this host cannot see,
 * so the resume sweep removes no tokened partial there. Local paths and file systems stay swept as before. */
TEST(CdngSequenceExport, NetworkStorageIsRecognisedForTheResumeSweep)
{
    const QStringList remoteTypes = { QStringLiteral("nfs"), QStringLiteral("nfs4"), QStringLiteral("NFS"),
                                      QStringLiteral("cifs"), QStringLiteral("smb3"), QStringLiteral("smbfs"),
                                      QStringLiteral("afpfs"), QStringLiteral("webdav"), QStringLiteral("9p"),
                                      QStringLiteral("ceph"), QStringLiteral("glusterfs"), QStringLiteral("lustre"),
                                      QStringLiteral("fuse.sshfs"), QStringLiteral("afs"), QStringLiteral("davfs") };
    for( const QString &t : remoteTypes )
        ASSERT_TRUE(BatchRunner::resumeFolderIsNetworkStorage(QStringLiteral("/mnt/export/A"), t.toLatin1(), false));
    const QStringList localTypes = { QStringLiteral("ext4"), QStringLiteral("xfs"), QStringLiteral("btrfs"),
                                     QStringLiteral("apfs"), QStringLiteral("hfs"), QStringLiteral("NTFS"),
                                     QStringLiteral("ReFS"), QStringLiteral("tmpfs"), QStringLiteral("zfs"),
                                     QStringLiteral("fuseblk"), QString() };
    for( const QString &t : localTypes )
        ASSERT_TRUE(!BatchRunner::resumeFolderIsNetworkStorage(QStringLiteral("/data/export/A"), t.toLatin1(), false));
    ASSERT_TRUE(BatchRunner::resumeFolderIsNetworkStorage(QStringLiteral("C:/out/A"), QByteArray("NTFS"), true));
    ASSERT_TRUE(BatchRunner::resumeFolderIsNetworkStorage(QStringLiteral("//server/share/A"), QByteArray("NTFS"), false));
    ASSERT_TRUE(BatchRunner::resumeFolderIsNetworkStorage(QStringLiteral("\\\\server\\share\\A"), QByteArray(), false));
    ASSERT_TRUE(BatchRunner::resumeFolderIsNetworkStorage(QStringLiteral("\\\\?\\UNC\\server\\share\\A"), QByteArray(), false));
    ASSERT_TRUE(!BatchRunner::resumeFolderIsNetworkStorage(QStringLiteral("\\\\?\\C:\\out\\A"), QByteArray("NTFS"), false));
    ASSERT_TRUE(!BatchRunner::resumeFolderIsNetworkStorage(QStringLiteral("//?/C:/out/A"), QByteArray("NTFS"), false));
    ASSERT_TRUE(!BatchRunner::resumeFolderIsNetworkStorage(QStringLiteral("C:/out/A"), QByteArray("NTFS"), false));
}

/* adversary b8c1326a A3: a clip name may hold a line feed (a legal POSIX file-name byte). The partial of its long frame
 * name, shortened to 255 by dngPartialFilenameFor, is still found by the resume sweep. */
TEST(CdngSequenceExport, ResumeFindsAShortenedPartialOfAClipNameWithALineFeed)
{
    const QString base = QString(100, QLatin1Char('a')) + QStringLiteral("\n") + QString(143, QLatin1Char('b'));
    const QByteArray finalName = (base + QStringLiteral("_000001.dng")).toLatin1();
    std::string partial(dngPartialFilenameBytes(finalName.constData()), '\0');
    ASSERT_EQ(0, dngPartialFilenameForRules(finalName.constData(), 4242ul, 1ul, "/", &partial[0], partial.size()));
    partial.resize(strlen(partial.c_str()));
    ASSERT_EQ((size_t)255, partial.size());
    const QString leaf = QString::fromLatin1(QByteArray::fromStdString(partial));
    ASSERT_TRUE(leaf.contains(QLatin1Char('\n')));
    ASSERT_TRUE(BatchRunner::isResumePartialOf(leaf, base));
}