#include "../../src/batch/CdngSequenceExport.h"
#include "../../src/batch/BatchContext.h"
#include "../../src/batch/BatchPrompts.h"
#include "../../src/batch/BatchRunner.h"
#include "../../src/dng/dng.h"

#include <cstdio>
#include <string>
#include "../common/minitest.h"
#include "../common/repo_paths.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QTemporaryDir>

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
    ASSERT_EQ(0, out.entryList(QStringList() << QStringLiteral("*.partial"), QDir::Files).size());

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
    ASSERT_EQ(0, out.entryList(QStringList() << QStringLiteral("*.partial"), QDir::Files).size());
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
    ASSERT_EQ(0, QDir(dir.path()).entryList(QStringList() << QStringLiteral("*.partial"), QDir::Files).size());
}

/* sol r5 A1: a rendered partial name is new on every call and never the plain marker name, which a clip called
 * "take.mlvapp-partial" would export to. */
TEST(CdngSequenceExport, RenderedPartialNamesNeverMatchAnOutputName)
{
    const QString a = BatchRunner::renderedPartialPathFor(QStringLiteral("D:/out/take.mp4"));
    const QString b = BatchRunner::renderedPartialPathFor(QStringLiteral("D:/out/take.mp4"));
    ASSERT_TRUE(a != b);
    ASSERT_TRUE(a != QStringLiteral("D:/out/take.mlvapp-partial.mp4"));
    ASSERT_TRUE(a.startsWith(QStringLiteral("D:/out/take.mlvapp-partial-")));
    ASSERT_TRUE(a.endsWith(QStringLiteral(".mp4")));
    ASSERT_TRUE(BatchRunner::renderedPartialPathFor(QString()).isEmpty());
}