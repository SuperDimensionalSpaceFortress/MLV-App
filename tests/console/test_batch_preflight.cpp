/* IN-APP-BATCH-ORCHESTRATOR-PARITY-1: the Batch Queue preflight, ported from the orchestrator's
 * PreflightValidator.
 *
 *  - every kept and added check fires on a faked filesystem (PreflightProbes), and a clean queue has no
 *    issues;
 *  - the space check sums the queue's estimates per drive and blocks the job that tips it over;
 *  - the pure size estimate follows the CDNG writer's packing (header + width*height*bits/8 per frame);
 *  - the real write probe creates and removes its file in a QTemporaryDir. */

#include "../common/minitest.h"

#include "../../platform/qt/BatchPreflight.h"

#include <QDir>
#include <QHash>
#include <QSet>
#include <QStringList>
#include <QTemporaryDir>

#include <limits>
#include <string>

using namespace batch_preflight;

namespace {

const qint64 kGiB = 1024LL * 1024 * 1024;

/* An in-memory filesystem behind PreflightProbes. Paths are absolute in both Windows and POSIX form. */
struct FakeFs
{
    QSet<QString> files;
    QSet<QString> dirs;
    QSet<QString> unreadable;
    QSet<QString> unwritable;
    QSet<QString> mkpathFails;
    QHash<QString, PreflightReceiptRefs> receipts;
    QSet<QString> badReceipts;
    QHash<QString, PreflightVolume> volumes; /* keyed by root prefix */
    QStringList made;
    QStringList writeProbed;
    int receiptReads = 0;

    PreflightProbes probes()
    {
        PreflightProbes p;
        p.fileExists = [this]( const QString &path ) { return files.contains( path ); };
        p.fileReadable = [this]( const QString &path ) { return files.contains( path ) && !unreadable.contains( path ); };
        p.dirExists = [this]( const QString &path ) { return dirs.contains( path ); };
        p.canWrite = [this]( const QString &dir, QString *error ) {
            writeProbed << dir;
            if( unwritable.contains( dir ) )
            {
                if( error ) *error = QStringLiteral("Access is denied");
                return false;
            }
            return true;
        };
        p.makePath = [this]( const QString &dir, QString *error ) {
            if( mkpathFails.contains( dir ) )
            {
                if( error ) *error = QStringLiteral("drive not ready");
                return false;
            }
            made << dir;
            dirs.insert( dir );
            return true;
        };
        p.volume = [this]( const QString &dir ) {
            PreflightVolume best;
            int bestLength = -1;
            for( auto it = volumes.constBegin(); it != volumes.constEnd(); ++it )
            {
                if( dir.startsWith( it.key() ) && it.key().size() > bestLength )
                {
                    best = it.value();
                    bestLength = it.key().size();
                }
            }
            return best;
        };
        p.readReceipt = [this]( const QString &path, PreflightReceiptRefs *refs, QString *error ) {
            ++receiptReads;
            if( badReceipts.contains( path ) || !receipts.contains( path ) )
            {
                if( error ) *error = QStringLiteral("XML parse error");
                return false;
            }
            *refs = receipts.value( path );
            return true;
        };
        return p;
    }

    void addVolume( const QString &root, const QString &display, qint64 available )
    {
        PreflightVolume v;
        v.ok = true;
        v.root = root;
        v.displayName = display;
        v.bytesAvailable = available;
        volumes.insert( root, v );
    }
};

/* A drive with 1 TiB free, a card folder with two clips, and an existing destination. */
FakeFs baseFs()
{
    FakeFs fs;
    fs.dirs << QStringLiteral("/media/card") << QStringLiteral("/media/out") << QStringLiteral("/media");
    fs.files << QStringLiteral("/media/card/A001.raw") << QStringLiteral("/media/card/A002.raw");
    fs.addVolume( QStringLiteral("/media"), QStringLiteral("D:"), 1024 * kGiB );
    return fs;
}

BatchJob makeJob( const QString &id, const QString &output, const QStringList &clipPaths )
{
    BatchJob job;
    job.id = id;
    job.name = id;
    job.outputPath = output;
    for( const QString &path : clipPaths )
    {
        BatchJobClip clip;
        clip.path = path;
        job.clips << clip;
    }
    return job;
}

PreflightInput input( const BatchJob &job, qint64 bytes = 0 )
{
    PreflightInput in;
    in.job = job;
    in.estimatedBytes = bytes;
    return in;
}

PreflightInput standardInput( qint64 bytes = 0 )
{
    return input( makeJob( QStringLiteral("j1"), QStringLiteral("/media/out"),
                           { QStringLiteral("/media/card/A001.raw"), QStringLiteral("/media/card/A002.raw") } ), bytes );
}

int countCode( const QList<PreflightIssue> &issues, const char *code )
{
    int n = 0;
    for( const PreflightIssue &issue : issues )
    {
        if( issue.code == QLatin1String( code ) ) ++n;
    }
    return n;
}

const PreflightIssue *findCode( const QList<PreflightIssue> &issues, const char *code )
{
    for( const PreflightIssue &issue : issues )
    {
        if( issue.code == QLatin1String( code ) ) return &issue;
    }
    return nullptr;
}

std::string codes( const QList<PreflightIssue> &issues )
{
    QStringList list;
    for( const PreflightIssue &issue : issues ) list << issue.code;
    return list.join( QStringLiteral(",") ).toStdString();
}

void expectBlocker( const QList<PreflightIssue> &issues, const char *code, const char *jobId )
{
    const PreflightIssue *issue = findCode( issues, code );
    ASSERT_TRUE( issue != nullptr );
    ASSERT_TRUE( issue->severity == PreflightSeverity::Blocker );
    ASSERT_EQ( std::string( jobId ), issue->jobId.toStdString() );
    ASSERT_FALSE( issue->message.isEmpty() );
    ASSERT_TRUE( issue->message.contains( QLatin1Char(':') ) ); /* problem: suggested fix */
}

void expectWarning( const QList<PreflightIssue> &issues, const char *code )
{
    const PreflightIssue *issue = findCode( issues, code );
    ASSERT_TRUE( issue != nullptr );
    ASSERT_TRUE( issue->severity == PreflightSeverity::Warning );
    ASSERT_FALSE( issue->message.isEmpty() );
}

} // namespace

/* ---- clean queue ---- */

TEST(BatchPreflight, CleanQueueHasNoIssues)
{
    FakeFs fs = baseFs();
    const QList<PreflightIssue> issues = run( { standardInput( 50 * kGiB ) }, fs.probes() );
    ASSERT_EQ( std::string(), codes( issues ) );
    ASSERT_FALSE( hasBlockers( issues ) );
    ASSERT_EQ( std::string("/media/out"), fs.writeProbed.value( 0 ).toStdString() );
}

/* ---- job shape ---- */

TEST(BatchPreflight, JobWithoutClipsIsBlocked)
{
    FakeFs fs = baseFs();
    const QList<PreflightIssue> issues = run( { input( makeJob( QStringLiteral("j1"), QStringLiteral("/media/out"), {} ) ) },
                                              fs.probes() );
    expectBlocker( issues, "JOB_NO_CLIPS", "j1" );
}

TEST(BatchPreflight, CutInAfterCutOutIsBlocked)
{
    FakeFs fs = baseFs();
    PreflightInput in = standardInput();
    in.job.cutIn = 200;
    in.job.cutOut = 100;
    expectBlocker( run( { in }, fs.probes() ), "CUT_RANGE_INVALID", "j1" );

    in.job.cutIn = 0; /* 0 = the receipt's own range */
    ASSERT_EQ( 0, countCode( run( { in }, fs.probes() ), "CUT_RANGE_INVALID" ) );
}

/* ---- destination (FOLDER_EMPTY / FOLDER_INVALID / FOLDER_MISSING / FOLDER_CREATED / FOLDER_NOT_WRITABLE) ---- */

TEST(BatchPreflight, EmptyDestinationIsBlocked)
{
    FakeFs fs = baseFs();
    PreflightInput in = standardInput();
    in.job.outputPath = QStringLiteral("   ");
    expectBlocker( run( { in }, fs.probes() ), "OUTPUT_EMPTY", "j1" );
}

TEST(BatchPreflight, RelativeDestinationIsBlocked)
{
    FakeFs fs = baseFs();
    PreflightInput in = standardInput();
    in.job.outputPath = QStringLiteral("exports/today");
    expectBlocker( run( { in }, fs.probes() ), "OUTPUT_NOT_ABSOLUTE", "j1" );
}

TEST(BatchPreflight, DestinationThatIsAFileIsBlocked)
{
    FakeFs fs = baseFs();
    fs.files << QStringLiteral("/media/report");
    PreflightInput in = standardInput();
    in.job.outputPath = QStringLiteral("/media/report");
    const QList<PreflightIssue> issues = run( { in }, fs.probes() );
    expectBlocker( issues, "OUTPUT_IS_FILE", "j1" );
    ASSERT_EQ( 0, countCode( issues, "OUTPUT_NOT_WRITABLE" ) );
}

TEST(BatchPreflight, MissingDestinationWarnsOnCheckAndProbesItsParent)
{
    FakeFs fs = baseFs();
    PreflightInput in = standardInput();
    in.job.outputPath = QStringLiteral("/media/new/deeper/");
    const QList<PreflightIssue> issues = run( { in }, fs.probes() );
    expectWarning( issues, "OUTPUT_MISSING" );
    ASSERT_FALSE( hasBlockers( issues ) );
    ASSERT_TRUE( fs.made.isEmpty() );
    ASSERT_EQ( std::string("/media"), fs.writeProbed.value( 0 ).toStdString() );
}

TEST(BatchPreflight, MissingDestinationIsCreatedOnStart)
{
    FakeFs fs = baseFs();
    PreflightInput in = standardInput();
    in.job.outputPath = QStringLiteral("/media/new");
    PreflightOptions start;
    start.createMissingDirectories = true;
    const QList<PreflightIssue> issues = run( { in }, fs.probes(), start );
    ASSERT_EQ( std::string(), codes( issues ) );
    ASSERT_EQ( std::string("/media/new"), fs.made.value( 0 ).toStdString() );

    fs.mkpathFails << QStringLiteral("/media/other");
    in.job.outputPath = QStringLiteral("/media/other");
    expectBlocker( run( { in }, fs.probes(), start ), "OUTPUT_CREATE_FAILED", "j1" );
}

TEST(BatchPreflight, UnwritableDestinationIsBlocked)
{
    FakeFs fs = baseFs();
    fs.unwritable << QStringLiteral("/media/out");
    const QList<PreflightIssue> issues = run( { standardInput() }, fs.probes() );
    expectBlocker( issues, "OUTPUT_NOT_WRITABLE", "j1" );
    ASSERT_TRUE( findCode( issues, "OUTPUT_NOT_WRITABLE" )->message.contains( QStringLiteral("Access is denied") ) );

    PreflightOptions noWrite;
    noWrite.checkWritable = false;
    ASSERT_EQ( 0, countCode( run( { standardInput() }, fs.probes(), noWrite ), "OUTPUT_NOT_WRITABLE" ) );
}

/* ---- clips (INPUT_NOT_READABLE) ---- */

TEST(BatchPreflight, MissingEmptyAndUnreadableClipsAreBlocked)
{
    FakeFs fs = baseFs();
    fs.unreadable << QStringLiteral("/media/card/A002.raw");
    PreflightInput in = input( makeJob( QStringLiteral("j1"), QStringLiteral("/media/out"),
                                        { QStringLiteral("/media/card/A001.raw"), QStringLiteral("/media/card/A002.raw"),
                                          QStringLiteral("/media/card/GONE.raw"), QString() } ) );
    in.job.namingRule = QStringLiteral("{clip}_{index}");
    const QList<PreflightIssue> issues = run( { in }, fs.probes() );
    expectBlocker( issues, "CLIP_NOT_READABLE", "j1" );
    expectBlocker( issues, "CLIP_MISSING", "j1" );
    expectBlocker( issues, "CLIP_PATH_EMPTY", "j1" );
    ASSERT_TRUE( findCode( issues, "CLIP_MISSING" )->message.contains( QStringLiteral("GONE.raw") ) );
}

/* ---- receipts (RECEIPT_MISSING / RECEIPT_INVALID) ---- */

TEST(BatchPreflight, MissingAndUnreadableReceiptsAreBlocked)
{
    FakeFs fs = baseFs();
    fs.files << QStringLiteral("/media/grades/broken.marxml");
    fs.badReceipts << QStringLiteral("/media/grades/broken.marxml");
    PreflightInput in = standardInput();
    in.job.receiptPath = QStringLiteral("/media/grades/job.marxml");
    in.job.clips[1].receiptPath = QStringLiteral("/media/grades/broken.marxml");
    const QList<PreflightIssue> issues = run( { in }, fs.probes() );
    expectBlocker( issues, "RECEIPT_MISSING", "j1" );
    expectBlocker( issues, "RECEIPT_UNREADABLE", "j1" );
}

TEST(BatchPreflight, SharedReceiptIsReadOnceAndReportedOncePerJob)
{
    FakeFs fs = baseFs();
    const QString grade = QStringLiteral("/media/grades/look.marxml");
    fs.files << grade;
    PreflightReceiptRefs refs;
    refs.lutEnabled = true;
    refs.lutName = QStringLiteral("/media/luts/missing.cube");
    fs.receipts.insert( grade, refs );
    PreflightInput a = standardInput();
    a.job.clips[0].receiptPath = grade;
    a.job.clips[1].receiptPath = grade;
    PreflightInput b = input( makeJob( QStringLiteral("j2"), QStringLiteral("/media/out2"), { QStringLiteral("/media/card/A001.raw") } ) );
    b.job.receiptPath = grade;
    fs.dirs << QStringLiteral("/media/out2");
    const QList<PreflightIssue> issues = run( { a, b }, fs.probes() );
    ASSERT_EQ( 2, countCode( issues, "LUT_MISSING" ) ); /* once for j1, once for j2 */
    ASSERT_EQ( 1, fs.receiptReads );
}

/* ---- LUT and dark frame named by a receipt (added) ---- */

TEST(BatchPreflight, ReceiptLutMustExistAndBeACube)
{
    FakeFs fs = baseFs();
    const QString grade = QStringLiteral("/media/grades/look.marxml");
    fs.files << grade << QStringLiteral("/media/luts/look.3dl");
    PreflightReceiptRefs refs;
    refs.lutEnabled = true;
    refs.lutName = QStringLiteral("/media/luts/gone.cube");
    fs.receipts.insert( grade, refs );
    PreflightInput in = standardInput();
    in.job.receiptPath = grade;
    QList<PreflightIssue> issues = run( { in }, fs.probes() );
    expectBlocker( issues, "LUT_MISSING", "j1" );
    ASSERT_TRUE( findCode( issues, "LUT_MISSING" )->message.contains( QStringLiteral("gone.cube") ) );

    refs.lutName = QStringLiteral("/media/luts/look.3dl");
    fs.receipts.insert( grade, refs );
    expectBlocker( run( { in }, fs.probes() ), "LUT_UNSUPPORTED", "j1" );

    refs.lutEnabled = false; /* a disabled LUT is never loaded */
    refs.lutName = QStringLiteral("/media/luts/gone.cube");
    fs.receipts.insert( grade, refs );
    ASSERT_EQ( std::string(), codes( run( { in }, fs.probes() ) ) );
}

TEST(BatchPreflight, ReceiptExternalDarkFrameMustExist)
{
    FakeFs fs = baseFs();
    const QString grade = QStringLiteral("/media/grades/df.marxml");
    const QString clipExt = QStringLiteral(".ml") + QStringLiteral("v");
    const QString darkFrame = QStringLiteral("/media/df/dark") + clipExt;
    fs.files << grade << QStringLiteral("/media/df/dark.dng");
    PreflightReceiptRefs refs;
    refs.darkFrameMode = 1;
    refs.darkFrameFileName = darkFrame;
    fs.receipts.insert( grade, refs );
    PreflightInput in = standardInput();
    in.job.clips[0].receiptPath = grade;
    expectBlocker( run( { in }, fs.probes() ), "DARK_FRAME_MISSING", "j1" );

    fs.files << darkFrame;
    ASSERT_EQ( std::string(), codes( run( { in }, fs.probes() ) ) );

    refs.darkFrameFileName = QStringLiteral("/media/df/dark.dng");
    fs.receipts.insert( grade, refs );
    expectBlocker( run( { in }, fs.probes() ), "DARK_FRAME_UNSUPPORTED", "j1" );

    refs.darkFrameMode = 2; /* internal: no file */
    refs.darkFrameFileName.clear();
    fs.receipts.insert( grade, refs );
    ASSERT_EQ( std::string(), codes( run( { in }, fs.probes() ) ) );

    refs.darkFrameMode = 1; /* external with no file named */
    fs.receipts.insert( grade, refs );
    expectBlocker( run( { in }, fs.probes() ), "DARK_FRAME_MISSING", "j1" );
}

/* ---- nesting (FOLDER_ROLE_COLLISION / FOLDER_NESTED_IN_INPUT / INPUT_NESTED_IN_ROLE) ---- */

TEST(BatchPreflight, DestinationAndSourceNestingWarns)
{
    FakeFs fs = baseFs();
    fs.dirs << QStringLiteral("/media/card/exports");
    PreflightInput in = standardInput();

    in.job.outputPath = QStringLiteral("/media/card");
    QList<PreflightIssue> issues = run( { in }, fs.probes() );
    expectWarning( issues, "DEST_IS_SOURCE_FOLDER" );
    ASSERT_EQ( 1, countCode( issues, "DEST_IS_SOURCE_FOLDER" ) ); /* once per source folder, not per clip */

    in.job.outputPath = QStringLiteral("/media/card/exports");
    expectWarning( run( { in }, fs.probes() ), "DEST_INSIDE_SOURCE" );

    in.job.outputPath = QStringLiteral("/media");
    issues = run( { in }, fs.probes() );
    expectWarning( issues, "SOURCE_INSIDE_DEST" );
    ASSERT_FALSE( hasBlockers( issues ) );

    /* a sibling whose name only starts the same is not nested */
    fs.dirs << QStringLiteral("/media/card2");
    in.job.outputPath = QStringLiteral("/media/card2");
    ASSERT_EQ( std::string(), codes( run( { in }, fs.probes() ) ) );
}

/* ---- output names (added): batch_job::outputNameFor and collisions across the queue ---- */

TEST(BatchPreflight, NamingRuleThatLeavesTheDestinationIsBlocked)
{
    FakeFs fs = baseFs();
    PreflightInput in = standardInput();
    in.job.namingRule = QStringLiteral("sub/{clip}");
    expectBlocker( run( { in }, fs.probes() ), "OUTPUT_NAME_INVALID", "j1" );
}

TEST(BatchPreflight, TwoJobsWritingTheSameOutputAreBlocked)
{
    FakeFs fs = baseFs();
    PreflightInput a = standardInput();
    PreflightInput b = input( makeJob( QStringLiteral("j2"), QStringLiteral("/media/out/"), { QStringLiteral("/media/card/A001.raw") } ) );
    const QList<PreflightIssue> issues = run( { a, b }, fs.probes() );
    expectBlocker( issues, "OUTPUT_NAME_COLLISION", "j2" );
    ASSERT_EQ( 1, countCode( issues, "OUTPUT_NAME_COLLISION" ) );
    const QString message = findCode( issues, "OUTPUT_NAME_COLLISION" )->message;
    ASSERT_TRUE( message.contains( QStringLiteral("\"j1\"") ) );
    ASSERT_TRUE( message.contains( QStringLiteral("\"j2\"") ) );

    /* {job} in the rule separates them */
    b.job.namingRule = QStringLiteral("{job}_{clip}");
    ASSERT_EQ( 0, countCode( run( { a, b }, fs.probes() ), "OUTPUT_NAME_COLLISION" ) );
}

TEST(BatchPreflight, RuleWithoutClipOrIndexCollidesInsideOneJob)
{
    FakeFs fs = baseFs();
    PreflightInput in = standardInput();
    in.job.namingRule = QStringLiteral("{job}");
    expectBlocker( run( { in }, fs.probes() ), "OUTPUT_NAME_COLLISION", "j1" );

    in.job.namingRule = QStringLiteral("{job}_{index:3}");
    ASSERT_EQ( 0, countCode( run( { in }, fs.probes() ), "OUTPUT_NAME_COLLISION" ) );
}

TEST(BatchPreflight, CdngFolderAndRenderedFileWithOneNameDoNotCollide)
{
    FakeFs fs = baseFs();
    PreflightInput a = standardInput();
    PreflightInput b = standardInput();
    b.job.id = QStringLiteral("j2");
    b.job.name = QStringLiteral("j2");
    b.job.exportFormat = QStringLiteral("rendered");
    b.job.renderedContainer = QStringLiteral("mov");
    ASSERT_EQ( 0, countCode( run( { a, b }, fs.probes() ), "OUTPUT_NAME_COLLISION" ) );
}

/* ---- disk space (LOW_DISK_SPACE / EXPORT_ESTIMATE_EXCEEDS_FREE_SPACE / DISK_SPACE_UNAVAILABLE) ---- */

TEST(BatchPreflight, QueueEstimateIsSummedPerDriveAndBlocksTheJobThatOverflows)
{
    FakeFs fs = baseFs();
    fs.volumes.clear();
    fs.addVolume( QStringLiteral("/media"), QStringLiteral("D:"), 380 * kGiB );
    fs.dirs << QStringLiteral("/media/out2");
    PreflightInput a = standardInput( 200 * kGiB );
    PreflightInput b = input( makeJob( QStringLiteral("j2"), QStringLiteral("/media/out2"), { QStringLiteral("/media/card/A001.raw") } ),
                              212 * kGiB );
    const QList<PreflightIssue> issues = run( { a, b }, fs.probes() );
    expectBlocker( issues, "EXPORT_ESTIMATE_EXCEEDS_FREE_SPACE", "j2" );
    ASSERT_EQ( 1, countCode( issues, "EXPORT_ESTIMATE_EXCEEDS_FREE_SPACE" ) );
    ASSERT_EQ( 0, countCode( issues, "LOW_DISK_SPACE" ) );
    const QString message = findCode( issues, "EXPORT_ESTIMATE_EXCEEDS_FREE_SPACE" )->message;
    ASSERT_TRUE( message.contains( QStringLiteral("Output drive D: needs 412.0 GB") ) );
    ASSERT_TRUE( message.contains( QStringLiteral("has 380.0 GB: choose another drive") ) );

    /* on separate drives each fits */
    fs.addVolume( QStringLiteral("/media/out2"), QStringLiteral("E:"), 380 * kGiB );
    ASSERT_EQ( 0, countCode( run( { a, b }, fs.probes() ), "EXPORT_ESTIMATE_EXCEEDS_FREE_SPACE" ) );
}

TEST(BatchPreflight, LowSpaceAfterTheQueueWarns)
{
    FakeFs fs = baseFs();
    fs.volumes.clear();
    fs.addVolume( QStringLiteral("/media"), QStringLiteral("D:"), 100 * kGiB );
    QList<PreflightIssue> issues = run( { standardInput( 95 * kGiB ) }, fs.probes() );
    expectWarning( issues, "LOW_DISK_SPACE" );
    ASSERT_TRUE( findCode( issues, "LOW_DISK_SPACE" )->jobId.isEmpty() );
    ASSERT_FALSE( hasBlockers( issues ) );

    /* unknown estimate: only the absolute floor */
    fs.volumes.clear();
    fs.addVolume( QStringLiteral("/media"), QStringLiteral("D:"), 4 * kGiB );
    expectWarning( run( { standardInput( 0 ) }, fs.probes() ), "LOW_DISK_SPACE" );
    PreflightOptions noSpace;
    noSpace.checkDiskSpace = false;
    ASSERT_EQ( std::string(), codes( run( { standardInput( 0 ) }, fs.probes(), noSpace ) ) );
}

TEST(BatchPreflight, UnreadableFreeSpaceWarns)
{
    FakeFs fs = baseFs();
    fs.volumes.clear();
    const QList<PreflightIssue> issues = run( { standardInput( 10 * kGiB ) }, fs.probes() );
    expectWarning( issues, "DISK_SPACE_UNAVAILABLE" );
    ASSERT_EQ( std::string("j1"), findCode( issues, "DISK_SPACE_UNAVAILABLE" )->jobId.toStdString() );
}

/* ---- the pure size estimate ---- */

TEST(BatchPreflight, CdngEstimateFollowsTheWriterPacking)
{
    const qint64 perFrame = kDngHeaderBytes + 4096LL * 2160 * 14 / 8;
    ASSERT_EQ( perFrame * 100, estimateCdngBytes( 4096, 2160, 14, 100, QStringLiteral("uncompressed") ) );
    ASSERT_EQ( perFrame * 100, estimateCdngBytes( 4096, 2160, 14, 100, QString() ) );
    ASSERT_EQ( perFrame * 100, estimateCdngBytes( 4096, 2160, 14, 100, QStringLiteral("fast-pass") ) );

    const qint64 lossless = estimateCdngBytes( 4096, 2160, 14, 100, QStringLiteral("lossless") );
    const qint64 expected = static_cast<qint64>( ( kDngHeaderBytes + 4096.0 * 2160 * 14 / 8 * kLosslessRatio ) * 100 + 0.5 );
    ASSERT_EQ( expected, lossless );
    ASSERT_TRUE( lossless < perFrame * 100 );

    ASSERT_EQ( static_cast<qint64>( 0 ), estimateCdngBytes( 0, 2160, 14, 100, QString() ) );
    ASSERT_EQ( static_cast<qint64>( 0 ), estimateCdngBytes( 4096, 2160, 0, 100, QString() ) );
    ASSERT_EQ( static_cast<qint64>( 0 ), estimateCdngBytes( 4096, 2160, 14, 0, QString() ) );
    ASSERT_EQ( static_cast<qint64>( 0 ), estimateCdngBytes( 4096, 2160, 17, 100, QString() ) );
}

TEST(BatchPreflight, SourceFallbackUsesTheOrchestratorMultiplier)
{
    ASSERT_EQ( 12 * kGiB, estimateFromSourceBytes( kGiB ) );
    ASSERT_EQ( 3 * kGiB, estimateFromSourceBytes( kGiB, 3 ) );
    ASSERT_EQ( kGiB, estimateFromSourceBytes( kGiB, 0 ) );
    ASSERT_EQ( static_cast<qint64>( 0 ), estimateFromSourceBytes( -5 ) );
    ASSERT_EQ( std::numeric_limits<qint64>::max(), estimateFromSourceBytes( std::numeric_limits<qint64>::max() / 2 ) );
    ASSERT_EQ( std::string("412.0 GB"), formatBytes( 412 * kGiB ).toStdString() );
}

/* ---- the real probes ---- */

TEST(BatchPreflight, RealWriteProbeLeavesNoFileBehind)
{
    QTemporaryDir dir;
    ASSERT_TRUE( dir.isValid() );
    const PreflightProbes probes = realProbes();
    QString error;
    ASSERT_TRUE( probes.dirExists( dir.path() ) );
    ASSERT_TRUE( probes.canWrite( dir.path(), &error ) );
    ASSERT_TRUE( QDir( dir.path() ).entryList( QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot ).isEmpty() );
    ASSERT_FALSE( probes.canWrite( QDir( dir.path() ).filePath( QStringLiteral("absent") ), &error ) );
    ASSERT_FALSE( error.isEmpty() );

    const PreflightVolume volume = probes.volume( dir.path() );
    ASSERT_TRUE( volume.ok );
    ASSERT_TRUE( volume.bytesAvailable > 0 );

    PreflightInput in;
    in.job.id = QStringLiteral("real");
    in.job.outputPath = dir.path();
    const QList<PreflightIssue> issues = run( { in } );
    ASSERT_EQ( 0, countCode( issues, "OUTPUT_NOT_WRITABLE" ) );
    ASSERT_EQ( 1, countCode( issues, "JOB_NO_CLIPS" ) );
}
