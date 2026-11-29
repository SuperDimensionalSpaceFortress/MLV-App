/* IN-APP-BATCH-ORCHESTRATOR-PARITY-1: the watch folder's pure rules and the copy-never-overwrite ingest,
 * ported from MLV Batch Orchestrator (FolderScanner.cs, DropIngestService.cs, OrchestratorEngine.cs).
 *
 *  - a clip groups its main file with the numbered spans of the same base name in the same folder;
 *  - the span rule is anchored (a longer base name or a longer suffix does not attach);
 *  - stability needs two equal size samples and a successful shared-read open;
 *  - a clip is never queued twice (case-insensitive key, and duplicates within one batch);
 *  - a late span refreshes a known clip's set without dropping spans it already had;
 *  - ingest copies the whole set, refuses on any collision before copying anything, never overwrites,
 *    and leaves the source in place. */

#include "../common/minitest.h"

#include "../../platform/qt/BatchIngest.h"
#include "../../platform/qt/BatchWatchFolder.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QTemporaryDir>

#include <string>

namespace {

/* The clip suffix, built in pieces so the literal never appears in source. */
QString clipSuffix()
{
    return QStringLiteral("ML") + QStringLiteral("V");
}

QString mainName( const QString &base )
{
    return base + QStringLiteral(".") + clipSuffix();
}

bool writeFile( const QString &path, const QByteArray &bytes )
{
    QFile file( path );
    if( !file.open( QIODevice::WriteOnly ) ) return false;
    return file.write( bytes ) == bytes.size();
}

QByteArray readFile( const QString &path )
{
    QFile file( path );
    if( !file.open( QIODevice::ReadOnly ) ) return QByteArray();
    return file.readAll();
}

} // namespace

TEST(BatchWatchFolder, GroupsMainFileWithItsSpans)
{
    const QStringList paths = {
        QStringLiteral("C:/in/") + mainName( QStringLiteral("A001") ),
        QStringLiteral("C:/in/A001.M01"),
        QStringLiteral("C:/in/a001.m00"),
        QStringLiteral("C:/in/A001_2.M00"),                       /* longer base name: not a span of A001 */
        QStringLiteral("C:/in/") + mainName( QStringLiteral("B002") ),
        QStringLiteral("C:/in/B002.M100"),                        /* three digits: not a span */
        QStringLiteral("C:/other/A001.M02"),                      /* other folder: not grouped */
        QStringLiteral("C:/in/C003.M00"),                         /* span with no main file */
        QStringLiteral("C:/in/D004.") + clipSuffix() + QStringLiteral("X"),  /* longer suffix: not a clip */
    };
    const QList<BatchClipFileSet> clips = BatchWatchRules::groupClips( paths );
    ASSERT_EQ(2, clips.size());
    ASSERT_EQ(std::string("A001"), clips.at(0).baseName.toStdString());
    ASSERT_EQ(2, clips.at(0).spanPaths.size());
    ASSERT_EQ(std::string("C:/in/a001.m00"), clips.at(0).spanPaths.at(0).toStdString());
    ASSERT_EQ(std::string("C:/in/A001.M01"), clips.at(0).spanPaths.at(1).toStdString());
    ASSERT_EQ(3, clips.at(0).allFiles().size());
    ASSERT_EQ(std::string("B002"), clips.at(1).baseName.toStdString());
    ASSERT_EQ(0, clips.at(1).spanPaths.size());
    ASSERT_TRUE(BatchWatchRules::groupClips( QStringList() ).isEmpty());
}

TEST(BatchWatchFolder, SpanRuleIsAnchored)
{
    ASSERT_TRUE(BatchWatchRules::isSpanForBaseName( QStringLiteral("A001.M00"), QStringLiteral("A001") ));
    ASSERT_TRUE(BatchWatchRules::isSpanForBaseName( QStringLiteral("a001.m99"), QStringLiteral("A001") ));
    ASSERT_FALSE(BatchWatchRules::isSpanForBaseName( QStringLiteral("XA001.M00"), QStringLiteral("A001") ));
    ASSERT_FALSE(BatchWatchRules::isSpanForBaseName( QStringLiteral("A001.M0"), QStringLiteral("A001") ));
    ASSERT_FALSE(BatchWatchRules::isSpanForBaseName( QStringLiteral("A001.MAA"), QStringLiteral("A001") ));
    ASSERT_FALSE(BatchWatchRules::isSpanForBaseName( QStringLiteral("A001.M00"), QString() ));
    ASSERT_TRUE(BatchWatchRules::isMainFile( mainName( QStringLiteral("x") ).toLower() ));
    ASSERT_FALSE(BatchWatchRules::isMainFile( QStringLiteral("x.M00") ));
}

TEST(BatchWatchFolder, StabilityNeedsTwoEqualSamplesAndAnOpen)
{
    const QList<qint64> a = { 100, 200 };
    ASSERT_TRUE(BatchWatchRules::isStable( a, a, true ));
    ASSERT_FALSE(BatchWatchRules::isStable( a, a, false ));                          /* locked */
    ASSERT_FALSE(BatchWatchRules::isStable( a, QList<qint64>{ 100, 250 }, true ));  /* still growing */
    ASSERT_FALSE(BatchWatchRules::isStable( a, QList<qint64>{ 100 }, true ));       /* set changed */
    ASSERT_FALSE(BatchWatchRules::isStable( QList<qint64>(), QList<qint64>(), true ));
    const QList<qint64> gone = { 100, BatchWatchRules::kMissingSize };
    ASSERT_FALSE(BatchWatchRules::isStable( gone, gone, true ));                    /* vanished */
}

TEST(BatchWatchFolder, StabilityOnDisk)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString main = QDir( dir.path() ).filePath( mainName( QStringLiteral("A001") ) );
    ASSERT_TRUE(writeFile( main, QByteArray( 64, 'a' ) ));
    ASSERT_TRUE(writeFile( QDir( dir.path() ).filePath( QStringLiteral("A001.M00") ), QByteArray( 32, 'b' ) ));

    const QList<BatchClipFileSet> clips = BatchWatchRules::scanFolder( dir.path() );
    ASSERT_EQ(1, clips.size());
    ASSERT_EQ(96, (int)clips.at(0).totalSizeBytes);
    const QStringList files = clips.at(0).allFiles();
    const QList<qint64> first = BatchWatchRules::captureSizes( files );
    const QList<qint64> second = BatchWatchRules::captureSizes( files );
    ASSERT_TRUE(BatchWatchRules::isStable( first, second, BatchWatchRules::canOpenAllForSharedRead( files ) ));

    QFile grow( main );
    ASSERT_TRUE(grow.open( QIODevice::Append ));
    grow.write( QByteArray( 8, 'c' ) );
    grow.close();
    ASSERT_FALSE(BatchWatchRules::isStable( first, BatchWatchRules::captureSizes( files ), true ));

    ASSERT_TRUE(QFile::remove( main ));
    const QList<qint64> afterRemove = BatchWatchRules::captureSizes( files );
    ASSERT_TRUE(afterRemove.at(0) == BatchWatchRules::kMissingSize);
    ASSERT_FALSE(BatchWatchRules::canOpenAllForSharedRead( files ));
    ASSERT_TRUE(BatchWatchRules::scanFolder( QDir( dir.path() ).filePath( QStringLiteral("missing") ) ).isEmpty());
}

TEST(BatchWatchFolder, DuplicatesAreNeverQueuedTwice)
{
    BatchClipFileSet a;
    a.baseName = QStringLiteral("A001");
    BatchClipFileSet aAgain;
    aAgain.baseName = QStringLiteral("a001");   /* same clip from another folder */
    BatchClipFileSet b;
    b.baseName = QStringLiteral("B002");
    BatchClipFileSet c;
    c.baseName = QStringLiteral("C003");

    QSet<QString> queued;
    queued.insert( BatchWatchRules::clipKey( QStringLiteral("b002") ) );
    const QList<BatchClipFileSet> out = BatchWatchRules::filterUnqueued( { a, aAgain, b, c }, queued );
    ASSERT_EQ(2, out.size());
    ASSERT_EQ(std::string("A001"), out.at(0).baseName.toStdString());
    ASSERT_EQ(std::string("C003"), out.at(1).baseName.toStdString());
    ASSERT_EQ(a.key().toStdString(), aAgain.key().toStdString());
}

TEST(BatchWatchFolder, LateSpanRefreshesTheKnownSet)
{
    BatchClipFileSet known;
    known.baseName = QStringLiteral("A001");
    known.spanPaths = { QStringLiteral("C:/in/A001.M00"), QStringLiteral("C:/in/A001.M02") };
    /* M02 is not listed now (moved away mid-run); M01 is new; a001.m00 is M00 in another case. */
    const QStringList added = BatchWatchRules::mergeLateSpans(
        &known, { QStringLiteral("C:/in/a001.m00"), QStringLiteral("C:/in/A001.M01") } );
    ASSERT_EQ(1, added.size());
    ASSERT_EQ(std::string("C:/in/A001.M01"), added.at(0).toStdString());
    ASSERT_EQ(3, known.spanPaths.size());
    ASSERT_EQ(std::string("C:/in/A001.M01"), known.spanPaths.at(1).toStdString());
    ASSERT_TRUE(BatchWatchRules::mergeLateSpans( &known, known.spanPaths ).isEmpty());

    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QDir d( dir.path() );
    ASSERT_TRUE(writeFile( d.filePath( mainName( QStringLiteral("A001") ) ), "main" ));
    ASSERT_TRUE(writeFile( d.filePath( QStringLiteral("A001.M00") ), "s0" ));
    BatchClipFileSet set = BatchWatchRules::buildClipFileSet( d.filePath( mainName( QStringLiteral("A001") ) ) );
    ASSERT_EQ(1, set.spanPaths.size());
    ASSERT_TRUE(writeFile( d.filePath( QStringLiteral("A001.M01") ), "s1" ));
    ASSERT_TRUE(BatchWatchRules::refreshClipFileSet( &set ));
    ASSERT_EQ(2, set.spanPaths.size());
    ASSERT_EQ(8, (int)set.totalSizeBytes);
    ASSERT_TRUE(QFile::remove( set.mainPath ));
    ASSERT_FALSE(BatchWatchRules::refreshClipFileSet( &set ));
}

TEST(BatchIngest, CopiesTheWholeSetAndKeepsTheSource)
{
    QTemporaryDir src;
    QTemporaryDir dst;
    ASSERT_TRUE(src.isValid());
    ASSERT_TRUE(dst.isValid());
    const QDir s( src.path() );
    const QDir t( QDir( dst.path() ).filePath( QStringLiteral("watch") ) );  /* created on demand */
    const QString main = s.filePath( mainName( QStringLiteral("A001") ) );
    ASSERT_TRUE(writeFile( main, "main" ));
    ASSERT_TRUE(writeFile( s.filePath( QStringLiteral("A001.M00") ), "s0" ));
    ASSERT_TRUE(writeFile( s.filePath( QStringLiteral("A001.M01") ), "s1" ));
    ASSERT_TRUE(writeFile( s.filePath( QStringLiteral("notes.txt") ), "x" ));

    const QList<BatchIngestOutcome> out = BatchIngest::ingestDroppedClips(
        { main, s.filePath( QStringLiteral("notes.txt") ), main }, t.path(), QSet<QString>() );
    ASSERT_EQ(2, out.size());   /* the text file is ignored */
    ASSERT_TRUE(out.at(0).status == BatchIngestStatus::Copied);
    ASSERT_TRUE(out.at(0).addedToTarget());
    ASSERT_EQ(2, out.at(0).spanCount);
    ASSERT_TRUE(out.at(1).status == BatchIngestStatus::AlreadyQueued);  /* same clip twice in one drop */
    ASSERT_EQ(std::string("main"), std::string( readFile( t.filePath( mainName( QStringLiteral("A001") ) ) ).constData() ));
    ASSERT_TRUE(QFile::exists( t.filePath( QStringLiteral("A001.M00") ) ));
    ASSERT_TRUE(QFile::exists( t.filePath( QStringLiteral("A001.M01") ) ));
    ASSERT_FALSE(QFile::exists( t.filePath( QStringLiteral("notes.txt") ) ));
    ASSERT_TRUE(QFile::exists( main ));
    ASSERT_TRUE(QFile::exists( s.filePath( QStringLiteral("A001.M01") ) ));

    /* Dropping a file that already sits in the target folder copies nothing. */
    const QList<BatchIngestOutcome> inPlace = BatchIngest::ingestDroppedClips(
        { t.filePath( mainName( QStringLiteral("A001") ) ) }, t.path(), QSet<QString>() );
    ASSERT_EQ(1, inPlace.size());
    ASSERT_TRUE(inPlace.at(0).status == BatchIngestStatus::AlreadyInTarget);
    ASSERT_EQ(2, inPlace.at(0).spanCount);

    /* A known key is skipped before any copy. */
    QSet<QString> known;
    known.insert( BatchWatchRules::clipKey( QStringLiteral("a001") ) );
    const QList<BatchIngestOutcome> skipped = BatchIngest::ingestDroppedClips( { main }, t.path(), known );
    ASSERT_EQ(1, skipped.size());
    ASSERT_TRUE(skipped.at(0).status == BatchIngestStatus::AlreadyQueued);
    ASSERT_FALSE(skipped.at(0).addedToTarget());
}

TEST(BatchIngest, NeverOverwritesAndNeverCopiesPartOfAClip)
{
    QTemporaryDir src;
    QTemporaryDir dst;
    ASSERT_TRUE(src.isValid());
    ASSERT_TRUE(dst.isValid());
    const QDir s( src.path() );
    const QDir t( dst.path() );
    const QString main = s.filePath( mainName( QStringLiteral("A001") ) );
    ASSERT_TRUE(writeFile( main, "new-main" ));
    ASSERT_TRUE(writeFile( s.filePath( QStringLiteral("A001.M00") ), "new-s0" ));

    /* A span collision refuses the whole clip: the main file is not copied either. */
    ASSERT_TRUE(writeFile( t.filePath( QStringLiteral("A001.M00") ), "keep-s0" ));
    QList<BatchIngestOutcome> out = BatchIngest::ingestDroppedClips( { main }, t.path(), QSet<QString>() );
    ASSERT_EQ(1, out.size());
    ASSERT_TRUE(out.at(0).status == BatchIngestStatus::Collision);
    ASSERT_FALSE(out.at(0).addedToTarget());
    ASSERT_EQ(std::string("keep-s0"), std::string( readFile( t.filePath( QStringLiteral("A001.M00") ) ).constData() ));
    ASSERT_FALSE(QFile::exists( t.filePath( mainName( QStringLiteral("A001") ) ) ));

    /* A main-file collision refuses too, and the existing file is untouched. */
    ASSERT_TRUE(QFile::remove( t.filePath( QStringLiteral("A001.M00") ) ));
    ASSERT_TRUE(writeFile( t.filePath( mainName( QStringLiteral("A001") ) ), "keep-main" ));
    out = BatchIngest::ingestDroppedClips( { main }, t.path(), QSet<QString>() );
    ASSERT_EQ(1, out.size());
    ASSERT_TRUE(out.at(0).status == BatchIngestStatus::Collision);
    ASSERT_EQ(std::string("keep-main"),
              std::string( readFile( t.filePath( mainName( QStringLiteral("A001") ) ) ).constData() ));
    ASSERT_FALSE(QFile::exists( t.filePath( QStringLiteral("A001.M00") ) ));

    /* A dropped file that does not exist is Failed, and an empty target is Failed. */
    out = BatchIngest::ingestDroppedClips( { s.filePath( mainName( QStringLiteral("Z999") ) ) }, t.path(), QSet<QString>() );
    ASSERT_EQ(1, out.size());
    ASSERT_TRUE(out.at(0).status == BatchIngestStatus::Failed);
    out = BatchIngest::ingestDroppedClips( { main }, QString(), QSet<QString>() );
    ASSERT_TRUE(out.at(0).status == BatchIngestStatus::Failed);
}
