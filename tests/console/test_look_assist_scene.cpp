// LOOK-ASSIST-SCENE-CLASSIFY-1: Look Assist scene classification and white balance.
//
// The tracked daylight fixture (tests/fixtures/clips/*_dual_iso.mlv: ISO 100, 1/2150 s, f/5.6 =
// EV100 16) used to be classified NIGHT: its RAW thumbnail is a flat floor (median 37, p05 35,
// p95 37 -- the sensor black offset), and display statistics cannot tell an under-exposed day
// from a night. The recorded exposure can. The solved white balance (8594 K, tint -23) was also
// accepted although it left the daylight locus.
//
// These tests pin: (1) EV100 from the clip metadata, (2) the daylight fixture is NOT night while
// the same statistics WITHOUT metadata still read exactly as before, (3) synthetic day / night /
// tungsten / mixed frames, (4) white balance stays neutral on a neutral patch and inside the
// daylight window, (5) clips that were already classified correctly are bit-for-bit unchanged
// (sweep against a verbatim copy of the previous classifier), and (6) CPU and CUDA cannot
// diverge: the headless CPU applier and the GUI (which drives the CUDA/GL display path too) call
// the ONE shared implementation and define no classifier of their own.
#include "../common/minitest.h"
#include "../common/repo_paths.h"

#include "../../src/batch/LookAssistAnalysis.h"
#include "../../src/batch/ReceiptApplier.h"
#include "../../src/batch/CdngSequenceExport.h"
#include "../../src/batch/LookAssistRecoveryModel.h"
#include "../../src/batch/RawLevelsValidator.h"
#include "../../src/batch/ReceiptLoader.h"
#include "../../platform/qt/ClipOpenAbortPolicy.h"
#include "../../platform/qt/ExportReceiptClone.h"
#include "../../platform/qt/KeptGradeSteps.h"
#include "../../platform/qt/PlaybackPrepInFlightGate.h"
#include "../../platform/qt/ResizeStillDrawingWait.h"
#include "../../platform/qt/LookAssistAnalysisCache.h"
#include "../../platform/qt/DualIsoPatternMapping.h"
#include "../../platform/qt/LookAssistLifecyclePolicy.h"
#include "../../platform/qt/LookAssistAnalysisPump.h"
#include "../../platform/qt/VisualCaptureSourceGuard.h"

#include <QFile>
#include <QMutex>
#include <QRegularExpression>
#include <QString>
#include <QStringList>
#include <QTemporaryDir>
#include <QXmlStreamReader>
#include <QTextStream>
#include <QVector>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <vector>

using namespace lookassist;

namespace
{

// Measured from the tracked fixtures through the same thumbnail path the app uses.
LookAssistStats fixtureRawStats()
{
    LookAssistStats s;
    s.median = 37; s.p05 = 35; s.p95 = 37; s.p99 = 38;
    s.dynamicRange = s.p95 - s.p05;
    s.clipLow = 0.0; s.clipHigh = 0.0;
    s.medianR = 33; s.medianG = 38; s.medianB = 38;
    s.balanceR = 33; s.balanceG = 38; s.balanceB = 38;
    s.balanceSamples = 40680;
    return s;
}

// Verbatim copy of the classifier before this card -- the reference for "no regression".
LookAssistScene legacyClassify( const LookAssistStats &stats )
{
    if( stats.p95 >= 220.0 || stats.clipHigh > 0.015 )
        return LookAssistScene::BrightSun;
    if( stats.median < 60.0 )
    {
        if( stats.clipHigh > 0.006 || stats.p99 >= 236.0 || stats.p95 >= 185.0 )
            return LookAssistScene::ArtificialLights;
        return LookAssistScene::Night;
    }
    return LookAssistScene::Shade;
}

LookAssistStats withEv( LookAssistStats s, double iso, double shutterUs, double apertureX100 )
{
    lookAssistSetSceneEv100( &s, iso, shutterUs, apertureX100 );
    return s;
}

// The daylight fixture as the app sees it AFTER the picture check: ISO 100, 1/2150 s, f/5.6 (EV100 16) and
// a rendered picture that corroborates it (see DaylightNeedsThePictureNotJustTheExposure).
LookAssistStats daylightFixture()
{
    LookAssistStats s = withEv( fixtureRawStats(), 100, 465, 560 );
    s.daylightPictureEvidence = true;
    return s;
}

// Frame of w*h pixels filled by fn(x, y) -> {r,g,b}.
template<class F>
LookAssistStats analyzeFrame( int w, int h, F fn )
{
    std::vector<unsigned char> rgb( static_cast<size_t>( w ) * h * 3 );
    for( int y = 0; y < h; ++y )
        for( int x = 0; x < w; ++x )
        {
            const auto px = fn( x, y );
            unsigned char *p = &rgb[( static_cast<size_t>( y ) * w + x ) * 3];
            p[0] = px[0]; p[1] = px[1]; p[2] = px[2];
        }
    return analyzeLookAssistThumbnail( rgb.data(), w, h );
}

// The processed picture a render callback would return, built from per-pixel luma (grey).
template<class F>
LookAssistStats renderedPicture( int w, int h, F lumaAt )
{
    return analyzeFrame( w, h, [&]( int x, int y ) {
        const int l = lumaAt( x, y );
        return std::vector<int>{ l, l, l }; } );
}

QString readRepoFile( const QString &relativePath )
{
    const QString path = repo_file_path( relativePath );
    QFile file( path );
    if( path.isEmpty() || !file.open( QIODevice::ReadOnly | QIODevice::Text ) ) return QString();
    QTextStream stream( &file );
    return stream.readAll();
}

} // namespace

TEST(LookAssistScene, FailedBalanceRecoveryUsesOnlyBoundedLinearPredictions)
{
    QJsonObject json{{"schema",1},{"projects",8},{"illuminants",100},{"useRidge",true},
                     {"mean",QJsonArray{0.,0.}},{"scale",QJsonArray{.2,.2}},
                     {"slope",QJsonArray{-500.,-250.}},{"intercept",5000},
                     {"indoorK",4600},{"warmLimit",1.5}};
    const auto model = RecoveryModel::parse( json );
    ASSERT_EQ( 4600, model.candidate( {}, 6000 ) );
    ASSERT_EQ( 4250, model.candidate( {true,.2,.2}, 6000 ) );
    ASSERT_EQ( 4000, model.candidate( {true,.6,.6}, 6000 ) );
    ASSERT_EQ( 4600, model.candidate( {true,.7,.1}, 6000 ) );
    ASSERT_EQ( 6000, model.candidate( {true,-.4,-.4}, 6000 ) );
    ASSERT_EQ( 3200, model.candidate( {}, 3200 ) );
    json["scale"] = QJsonArray{0.};
    ASSERT_EQ( 6000, RecoveryModel::parse(json).candidate( {}, 6000 ) );
    ASSERT_EQ( 6000, RecoveryModel::parse({}).candidate( {}, 6000 ) );

    std::vector<uint16_t> pixels( 3*2048, 8192 );
    ASSERT_FALSE( recoveryIlluminant( pixels.data(), 2048, 8192 ).valid );
    for( int i=0; i<2048; ++i )
    {
        const int value = 10 + ( i%512 );
        pixels[3*i] += 2*value;
        pixels[3*i+1] += value;
        pixels[3*i+2] += value;
    }
    const auto light = recoveryIlluminant( pixels.data(), 2048, 8192 );
    ASSERT_TRUE( light.valid );
    ASSERT_NEAR( std::log(2.), light.gray, 1e-6 );
    ASSERT_NEAR( std::log(2.), light.white, 1e-6 );
}

TEST(LookAssistScene, BalanceRecoveryMustImproveWarmthWithoutNewFailures)
{
    LookAssistStats before;
    before.visibleSamples=1200; before.median=41; before.p95=110; before.p99=124;
    before.visibleMeanR=86; before.visibleMeanG=49; before.visibleMeanB=21;
    RecoveryModel model;
    model.warmLimit = 1.5;
    ASSERT_TRUE( model.excessiveWarmth( before ) );
    ASSERT_FALSE( lookAssistFloorBalanceImproves( before, before, 32, 4000 ) );
    auto after=before;
    after.visibleMeanR=81; after.visibleMeanG=51; after.visibleMeanB=39;
    ASSERT_FALSE( model.excessiveWarmth( after ) );
    // A warm background can hide a magenta cast. The observed nearly neutral
    // pixels are required evidence before approving this particular frame.
    ASSERT_FALSE( lookAssistFloorBalanceImproves( before, after, 32, 4000 ) );
    after.balanceSamples=130;
    after.balanceR=50; after.balanceG=47; after.balanceB=48;
    ASSERT_TRUE( lookAssistFloorBalanceImproves( before, after, 32, 4000 ) );
    after.greenArtifactRatio=.15;
    ASSERT_FALSE( lookAssistFloorBalanceImproves( before, after, 32, 4000 ) );
    after.greenArtifactRatio=0; after.magentaArtifactRatio=.04;
    ASSERT_FALSE( lookAssistFloorBalanceImproves( before, after, 32, 4000 ) );
    after.magentaArtifactRatio=0; after.channelClipHigh=.01;
    ASSERT_FALSE( lookAssistFloorBalanceImproves( before, after, 32, 4000 ) );
    after.channelClipHigh=0; after.median=12;
    ASSERT_FALSE( lookAssistFloorBalanceImproves( before, after, 32, 4000 ) );
    after.median=41; after.visibleMeanB=90;
    ASSERT_FALSE( lookAssistFloorBalanceImproves( before, after, 32, 4000 ) );
}

TEST(LookAssistScene, GuiAndBatchRecoverOnlyAfterRestoringTheBaseline)
{
    const auto window = readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") );
    const auto batch = readRepoFile( QStringLiteral("src/batch/ReceiptApplier.cpp") );
    for( const auto &src : {window,batch} )
    {
        ASSERT_TRUE( src.contains("lookAssistResolveNightWithDaylightPatch(") );
        ASSERT_TRUE( src.contains("checkMixedLight( wbRequest,") );
    }
    const int restore = window.indexOf( "restoreLookAssistSafetyBaseline( receipt, safeChromaSmooth," );
    const int recovery = window.indexOf( "ReceiptApplier::recoverLookAssistFloor(", restore );
    ASSERT_TRUE( restore>0 && recovery>restore );
    ASSERT_TRUE( window.indexOf("!recoveredFloor && automatedLookBudgetAvailable() && tryRetryLookAssistOnBrighterProcessedFrame", recovery)>recovery );
    ASSERT_TRUE( window.contains("&& !floorNeedsLivePicture") );
    const int rollback = batch.indexOf("restoreHeadlessLookAssistBaseline( receipt );");
    ASSERT_TRUE( rollback>0 && batch.indexOf("recoverLookAssistFloor( *receipt", rollback)>rollback );
}

TEST(LookAssistScene, CachedFilmGradesRetainUndoAndRejectEditsToTheLiveCurve)
{
    const auto gui = readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") );
    ASSERT_TRUE( gui.contains( QStringLiteral("grade.setGradationCurve( ui->labelCurves->configuration() )") ) );
    ASSERT_TRUE( gui.contains( QStringLiteral("entry.restoreCurve = receipt->lookAssistBaselineGradationCurve();") ) );
    ASSERT_TRUE( gui.contains( QStringLiteral("receipt->setLookAssistBaselineGradationCurve( cached.restoreCurve );") ) );
    const QString original = ReceiptSettings().gradationCurve();
    const QString edited = QStringLiteral("0;0;0.5;0.2;1;1;");
    for( auto flavor : { LookAssistFlavor::Film, LookAssistFlavor::Vision50d, LookAssistFlavor::Alexa } )
    {
        LookAssistAnalysisCache cache;
        LookAssistAnalysisCacheEntry entry;
        entry.key.receiptIdentity = &cache;
        entry.key.flavorId = static_cast<int>( flavor );
        entry.key.inputCurve = original;
        entry.restoreCurve = original;
        entry.gradationCurve = lookAssistGradationCurveForFlavor( flavor, LookAssistScene::Shade );
        cache.insert( entry );
        LookAssistAnalysisCacheEntry hit;
        ASSERT_TRUE( cache.lookup( entry.key, &hit ) );
        ASSERT_TRUE( lookAssistGradationCurveAfterFilmRestore( hit.gradationCurve, hit.restoreCurve ) == original );
        ASSERT_TRUE( lookAssistGradationCurveAfterFilmRestore( edited, hit.restoreCurve ) == edited );
        entry.key.inputCurve = edited;
        ASSERT_FALSE( cache.lookup( entry.key, &hit ) );
    }
}

TEST(LookAssistScene, PrivateSolvesRespectImportValidationOptOut)
{
    const auto gui = readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") );
    const auto worker = readRepoFile( QStringLiteral("platform/qt/SessionThumbnailLookAssistWorker.h") );
    const int gate = gui.indexOf( QStringLiteral("if( useExportAnchor )") );
    const int policy = gui.indexOf( QStringLiteral("const rawlevels::Policy policy = rawLevelsImportPolicy( false );"), gate );
    ASSERT_TRUE( gate >= 0 && policy > gate && policy < gui.indexOf( QStringLiteral("m_lookAssistPump.call("), gate ) );
    ASSERT_TRUE( gui.contains( QStringLiteral("job.rawPolicy = rawLevelsImportPolicy( false );") ) );
    ASSERT_TRUE( worker.contains( QStringLiteral("resolveReceiptRawLevels(&result.gradedReceipt, mlv, job.rawPolicy)") ) );
}

TEST(LookAssistScene, EvidenceIdIsLocalToOneRenderedExport)
{
    const auto batch = readRepoFile( QStringLiteral("src/batch/BatchRunner.cpp") );
    const auto applier = readRepoFile( QStringLiteral("src/batch/ReceiptApplier.cpp") );
    const int start = batch.indexOf( QStringLiteral("int BatchRunner::exportRenderedVideoFile(") );
    const int id = batch.indexOf( QStringLiteral("const QString evidenceId ="), start );
    const int solve = batch.indexOf( QStringLiteral("ReceiptApplier::applyHeadlessLookAssist("), start );
    ASSERT_TRUE( start >= 0 && id > start && solve > id );
    ASSERT_TRUE( batch.mid( id, solve - id ).contains( QStringLiteral("QUuid::createUuid()") ) );
    ASSERT_TRUE( batch.mid( solve, batch.indexOf( QLatin1Char(';'), solve ) - solve ).contains( QStringLiteral("evidenceId") ) );
    ASSERT_TRUE( applier.contains( QStringLiteral("\"run_id\", evidenceId") ) );
    ASSERT_TRUE( batch.contains( QStringLiteral("\"run_id\", evidenceId") ) );
}

TEST(LookAssistScene, EvidenceDoesNotUseOrReplaceOwnerMaps)
{
    const auto core = readRepoFile( QStringLiteral("src/mlv/video_mlv.c") );
    const auto gui = readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") );
    const auto batch = readRepoFile( QStringLiteral("src/batch/BatchRunner.cpp") );
    ASSERT_TRUE( core.count( QStringLiteral("open_mode == MLV_OPEN_MAPP && !mlvLookAssistEvidenceEnabled()") ) == 2 );
    ASSERT_TRUE( core.contains( QStringLiteral("&& !mlvLookAssistEvidenceEnabled())\n    {\n        if(!load_mapp") ) );
    ASSERT_TRUE( gui.contains( QStringLiteral("QStringLiteral(\"clip\"), QFileInfo( clipPath ).absoluteFilePath()") ) );
    const int refuse = batch.indexOf( QStringLiteral("if( exportDigest.isEmpty()") );
    ASSERT_TRUE( refuse > 0 && batch.indexOf( QStringLiteral("return 4;"), refuse )
                 < batch.indexOf( QStringLiteral("BatchRunner::publishRenderedOutput( partialPath, finalPath )"), refuse ) );
}

TEST(LookAssistScene, CompareSourceOnlyAfterInitialisingOriginalLevels)
{
    const auto gui = readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") );
    const int open = gui.indexOf( QStringLiteral("SessionThumbnailLookAssistWorker::openPrivateClip( path, mlvappEffectiveWorkerThreadCount() )") );
    const int init = gui.indexOf( QStringLiteral("setMlvProcessing( video.get(), processing.get() )"), open );
    const int guard = gui.indexOf( QStringLiteral("lookAssistOpenIdentity( video.get() ) != sourceIdentity"), open );
    ASSERT_TRUE( open > 0 && init > open && guard > init );
}

TEST(LookAssistScene, RecoveryReplayIncludesProbeInputs)
{
    const auto gui = readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") );
    const auto cache = readRepoFile( QStringLiteral("platform/qt/LookAssistAnalysisCache.h") );
    ASSERT_TRUE( gui.contains( QStringLiteral("key.probeInputs = { receipt->exrMode()") ) );
    ASSERT_TRUE( cache.contains( QStringLiteral("probeInputs == other.probeInputs") ) );
    LookAssistAnalysisCacheEntry entry;
    entry.key.receiptIdentity = &entry;
    entry.key.probeInputs = { 0, 1, 1 };
    LookAssistAnalysisCache store;
    store.insert( entry );
    entry.key.probeInputs[0] = 1;
    ASSERT_TRUE( !store.contains( entry.key ) );
}

TEST(LookAssistScene, ExportRecordsTheResolvedExecutableForFraming)
{
    const auto batch = readRepoFile( QStringLiteral("src/batch/BatchRunner.cpp") );
    ASSERT_TRUE( batch.contains( QStringLiteral("{ \"ffmpeg_executable\", preflightPlan.ffmpegBinaryPlan.resolvedExecutable }") ) );
    ASSERT_TRUE( batch.contains( QStringLiteral("{ \"stretch_x\", metadata.stretchFactorX }") ) );
    ASSERT_TRUE( batch.contains( QStringLiteral("{ \"stretch_y\", metadata.stretchFactorY }") ) );
}

TEST(LookAssistScene, LegacyGradationCanEndAtChannelBoundary)
{
    std::unique_ptr<processingObject_t> processing( new processingObject_t{} );
    ReceiptSettings receipt;
    for( const QString &curve : {
        QStringLiteral("0.5;0.5?0;0;1;1;?0;0;1;1;?0;0;1;1;?"),
        QStringLiteral("0;0;1;1?0;0;1;1?0;0;1;1?0.5;0.5"),
        QStringLiteral("0;0;1;1?0;0;1;1?0;0;1;1?0;0;1;1") } )
    {
        receipt.setGradationCurve( curve );
        ASSERT_TRUE( ReceiptApplier::applyLookAssistGradeToProcessing( &receipt, processing.get() ) );
    }
    receipt.setGradationCurve( QStringLiteral("0.5?0;0;1;1?0;0;1;1?0;0;1;1") );
    ASSERT_TRUE( !ReceiptApplier::applyLookAssistGradeToProcessing( &receipt, processing.get() ) );
}

TEST(LookAssistScene, LegacyBlueRequiresCompleteFiniteCoordinates)
{
    ReceiptSettings receipt;
    for( const auto &tail : { QStringLiteral("1"), QStringLiteral("1;"),
                              QStringLiteral("1;nan"), QStringLiteral("oops;1") } )
    {
        const auto broken = QStringLiteral("0;0;1;1?0;0;1;1?0;0;") + tail + QStringLiteral("?");
        receipt.setGradationCurve( broken );
        ASSERT_TRUE( receipt.gradationCurve() == broken );
    }
}

TEST(LookAssistScene, ThrowingProbeLeavesMixedLightFallbackAvailable)
{
    LookAssistWhiteBalanceRequest request{};
    LookAssistStats raw{}, meter{};
    request.stats = &raw;
    request.patch.valid = false;
    request.renderTungstenBalance = []( double, int, int, LookAssistRenderedPicture * ) -> bool {
        throw std::bad_alloc();
    };
    bool threw = false, accepted = false;
    try { accepted = ReceiptApplier::checkMixedLight( request, meter ); }
    catch(...) { threw = true; }
    ASSERT_FALSE( threw || accepted );
    ASSERT_TRUE( bool( request.renderTungstenBalance ) );
    const auto gui = readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") );
    ASSERT_TRUE( gui.contains( QStringLiteral("guardedLookAssistSolve( rendered,") ) );
}

TEST(LookAssistScene, MissingFrameDigestBlocksEvidencePublication)
{
    const uint16_t sample = 1;
    ASSERT_TRUE( ReceiptApplier::frameDigest( &sample, size_t( INT_MAX ) / 2 + 1 ).isEmpty() );
    const auto batch = readRepoFile( QStringLiteral("src/batch/BatchRunner.cpp") );
    const int check = batch.indexOf( QStringLiteral("frameHash.size() != 64") );
    ASSERT_TRUE( check >= 0 && check < batch.indexOf( QStringLiteral("decodedRgb.append(") ) );
    ASSERT_TRUE( batch.contains( QStringLiteral("decodedRgb.size() != framesToExport") ) );
}

TEST(LookAssistScene, ExtraGradationChannelsRefusedBeforeInstallation)
{
    auto curve = QStringLiteral("0;0;1;0.2;?0;0;1;1;?0;0;1;1;?0;0;1;1;?0;0;1;1;");
    ASSERT_FALSE( ReceiptSettings::normalizeGradation( curve ) );
    const auto finalGrade = readRepoFile( QStringLiteral("src/batch/ReceiptGradeApplier.cpp") );
    const int check = finalGrade.indexOf( QStringLiteral("ReceiptSettings::normalizeGradation(") );
    ASSERT_TRUE( check >= 0 && check < finalGrade.indexOf( QStringLiteral("applyGradationCurve( processing, receipt->") ) );
}

TEST(LookAssistScene, ResumedCdngBindsExposureAndBalance)
{
    double wb[3] = { 1.1, 1.0, 1.4 };
    const QString original = CdngSequenceExport::lookAssistResumeGrade( 295, wb );
    ASSERT_TRUE( original == CdngSequenceExport::lookAssistResumeGrade( 295, wb ) );
    ASSERT_TRUE( original != CdngSequenceExport::lookAssistResumeGrade( 296, wb ) );
    for( double &value : wb )
    {
        const double saved = value;
        value += 0.000001;
        ASSERT_TRUE( original != CdngSequenceExport::lookAssistResumeGrade( 295, wb ) );
        value = saved;
    }
    const auto batch = readRepoFile( QStringLiteral("src/batch/BatchRunner.cpp") );
    const int record = batch.indexOf( QStringLiteral("std::string levelsRecord = batch_resume::rawLevelsRecord(") );
    const int grade = batch.indexOf( QStringLiteral("CdngSequenceExport::lookAssistResumeGrade("), record );
    ASSERT_TRUE( record >= 0 && grade > record && grade < batch.indexOf( QStringLiteral("std::string priorRecord;"), record ) );
}

TEST(LookAssistScene, ReadableFileOfDifferentSizeIsAMismatch)
{
    const auto batch = readRepoFile( QStringLiteral("src/batch/BatchRunner.cpp") );
    ASSERT_TRUE( batch.contains( QStringLiteral("publishedDigest.isEmpty() && !sizeChanged") ) );
}

TEST(LookAssistScene, EmptyBlueChannelSurvivesWidgetRoundTrip)
{
    std::unique_ptr<processingObject_t> processing( new processingObject_t{} );
    ReceiptSettings receipt;
    const QString legacy = QStringLiteral("0;0;1;1;?0;0;1;1;?0;0;1;1;?");
    receipt.setGradationCurve( legacy );
    ASSERT_TRUE( receipt.gradationCurve() == legacy + QStringLiteral("?") );
    ASSERT_TRUE( ReceiptApplier::applyLookAssistGradeToProcessing( &receipt, processing.get() ) );
    receipt.setGradationCurve( receipt.gradationCurve() );
    ASSERT_TRUE( receipt.gradationCurve() == legacy + QStringLiteral("?") );
    receipt.setGradationCurve( legacy.chopped( 1 ) );
    ASSERT_TRUE( !ReceiptApplier::applyLookAssistGradeToProcessing( &receipt, processing.get() ) );
}

TEST(LookAssistScene, OptionalSolveExceptionsLeaveFallbackAvailable)
{
    bool solved = true;
    guardedLookAssistSolve( solved, []() { throw std::bad_alloc(); } )();
    ASSERT_FALSE( solved );
    guardedLookAssistSolve( solved, [&]() { solved = true; throw 1; } )();
    ASSERT_FALSE( solved );
    guardedLookAssistSolve( solved, [&]() { solved = true; } )();
    ASSERT_TRUE( solved );
}

TEST(LookAssistScene, PrivateOpenAndRecoveryRecheckOriginalDeadline)
{
    const auto gui = readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") );
    const auto batch = readRepoFile( QStringLiteral("src/batch/ReceiptApplier.cpp") );
    const int gate = gui.indexOf( QStringLiteral("if( useExportAnchor )") );
    const int open = gui.indexOf( QStringLiteral("openPrivateClip( path,"), gate );
    const int apply = gui.indexOf( QStringLiteral("ReceiptApplier::applyToMlv( &grade,"), open );
    const int solve = gui.indexOf( QStringLiteral("solved = ReceiptApplier::applyHeadlessLookAssist("), apply );
    ASSERT_TRUE( gate > 0 && open > gate && apply > open && solve > apply );
    ASSERT_TRUE( gui.mid( open, apply - open ).contains( "expired()" ) );
    ASSERT_TRUE( gui.mid( apply, solve - apply ).contains( "expired()" ) );
    ASSERT_TRUE( batch.contains( "&displayStats, &displayMeterSamples, {}, expired" ) );
    ASSERT_TRUE( batch.simplified().contains(
        "&dynamicCurve, expired, nullptr, {}, nullptr, nullptr, &measuredCut, receipt )" ) );
    const int light = batch.indexOf( "static RecoveryIlluminant measureRecoveryLight(" );
    const int decode = batch.indexOf( "prepare_area_average_downscale_thumnail_source_cachefree(", light );
    const int balance = batch.indexOf( "tryRecoveryBalance( [&]", decode );
    const int model = batch.indexOf( "const auto model = readRecoveryModel( expired );", balance );
    const int probe = batch.indexOf( "measureRecoveryLight( video, processing, frame, scale, width*height, expired )", model );
    ASSERT_TRUE( light > 0 && decode > light && balance > decode && model > balance && probe > model );
    ASSERT_TRUE( batch.mid( light, decode - light ).contains( "expired()" ) );
    ASSERT_TRUE( batch.mid( balance, model - balance ).contains( "expired()" ) );
    const int loader = batch.indexOf( "static RecoveryModel readRecoveryModel(" );
    const int openFile = batch.indexOf( "file.open(", loader );
    const int size = batch.indexOf( "file.size()", openFile );
    const int read = batch.indexOf( "file.read(", size );
    ASSERT_TRUE( loader > 0 && openFile > loader && size > openFile && read > size );
    ASSERT_TRUE( batch.mid( openFile, size - openFile ).contains( "timedOut()" ) );
    ASSERT_TRUE( batch.mid( size, read - size ).contains( "timedOut()" ) );
    ASSERT_TRUE( batch.contains( "preparedCache->levelsClone && !( expired && expired() )" ) );
}

TEST(LookAssistScene, PrivateSolveAndWorkerRejectUnmatchedDarkCalibration)
{
    const auto gui = readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") );
    const auto worker = readRepoFile( QStringLiteral("platform/qt/DynamicLookAssistSampler.h") );
    ASSERT_TRUE( gui.contains( "ReceiptApplier::snapshotLiveDarkFrame( job.receipt," ) );
    ASSERT_TRUE( gui.contains( "ReceiptApplier::snapshotLiveDarkFrame( grade," ) );
    ASSERT_TRUE( gui.contains( "expectedDarkFrame != ReceiptApplier::loadedDarkFrameDigest( video.get() )" ) );
    ASSERT_FALSE( gui.contains( "&& !privateLookNeedsExternalDarkFrame( m_pMlvObject, receipt )" ) );
    ASSERT_TRUE( gui.contains( "job.expectedDarkFrame" ) );
    ASSERT_TRUE( worker.contains( "task.job.expectedDarkFrame" ) );
    ASSERT_TRUE( worker.contains( "parallelWorkerCount = task.job.requireDarkFrame ? 1 :" ) );
    ASSERT_TRUE( worker.contains( "task.isolated && !task.job.requireDarkFrame" ) );
    ASSERT_TRUE( worker.contains( "ReceiptApplier::loadedDarkFrameDigest(" ) );
}

TEST(LookAssistScene, PrivateGradeReusesOnlyFreshVerifiedMeasurements)
{
    const auto src = readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") );
    const auto applier = readRepoFile( QStringLiteral("src/batch/ReceiptApplier.cpp") );
    const int saved = applier.indexOf( QStringLiteral("dynamic_curve source=saved") );
    const int complete = applier.indexOf( QStringLiteral("if( result && measuredCut )"), saved );
    const int stamp = applier.indexOf( QStringLiteral("result->measuredAnchor = frameIndex;") );
    ASSERT_TRUE( saved > 0 && complete > saved && stamp > complete );
    const int verify = src.indexOf( QStringLiteral("sampleMatchesExpectedSource( expectedStamp, measuredStamp )") );
    const int proof = src.indexOf( QStringLiteral("m_completedLookSample = { solveTarget, measuredGeneration"), verify );
    const int apply = src.indexOf( QStringLiteral("applyLookAssistEntry( receipt, requestedFrame, entry );") );
    ASSERT_TRUE( verify > 0 && proof > verify && apply > proof );
    ASSERT_TRUE( src.contains( QStringLiteral("solveGeneration == m_dynamicLookAssistSampler.generation()") ) );
    // It proves the grade on screen only when both clips decode the same RAW state, and only once that grade is on screen.
    const QString flat = src.simplified();
    ASSERT_EQ( 1, flat.count( QStringLiteral(
        "m_privateLookMeasuredAsOnScreen = m_pMlvObject->llrawproc "
        "&& DynamicLookAssistSampler::measuredAsOnScreen( measuredRaw, *m_pMlvObject->llrawproc );") ) );
    ASSERT_EQ( 1, flat.count( QStringLiteral(
        "if( std::exchange( m_privateLookMeasuredAsOnScreen, false ) ) bindPrivateLookToGradeOnScreen(); "
        "bool dynamicSamplingStartedAsync = false;") ) );
    const int bind = flat.indexOf( QStringLiteral("void MainWindow::bindPrivateLookToGradeOnScreen() {") );
    const int read = flat.indexOf( QStringLiteral("const QByteArray grade = dynamicSamplingGrade( &cal ); if( grade.isEmpty() ) return;"), bind );
    const int settled = flat.indexOf( QStringLiteral("if( !look_assist_lifecycle::dualIsoAutoCalibrationSettledForSampling("), read );
    const int bound = flat.indexOf( QStringLiteral("m_completedLookSample.grade = look_assist_lifecycle::sampledGrade("), settled );
    ASSERT_TRUE( bind > 0 && read > bind && settled > read && bound > settled );
    ASSERT_TRUE( bound < flat.indexOf( QStringLiteral("void MainWindow::applyLookAssistEntry("), bind ) );
}

TEST(LookAssistScene, ParityCaptureWaitsForMeasuredCurveAndRechecksBeforeWriting)
{
    const auto src = readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") );
    const int settle = src.indexOf( QStringLiteral("auto settleLookAssistForProfile =") );
    const int wait = src.indexOf( QStringLiteral("if( !waitForAutomatedLookAssist( \"profile-receipt\" ) )"), settle );
    const int complete = src.indexOf( QStringLiteral("-complete diagnostics_valid="), settle );
    const int capture = src.indexOf( QStringLiteral("if( lookAssistSettleSmokeRan && ACTIVE_RECEIPT"), complete );
    const int ready = src.indexOf( QStringLiteral("!profileVisit.sameVisit( automatedLookTarget() ) || !automatedLookState().ready()"), capture );
    const int snapshot = src.indexOf( QStringLiteral("ReceiptSettings snapshot = *ACTIVE_RECEIPT;"), capture );
    ASSERT_TRUE( settle >= 0 && wait > settle && complete > wait );
    ASSERT_TRUE( capture > complete && ready > capture && snapshot > ready );
}

TEST(LookAssistScene, OptionalSolvesGuardWorkerCallbacksAndRespectDeadlines)
{
    const auto gui = readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") );
    for( const auto &result : {QStringLiteral("solved"), QStringLiteral("rendered"), QStringLiteral("recoveredFloor")} )
    {
        const QString deadline = result == QStringLiteral("rendered") ? QStringLiteral("automatedLookWorkDeadline()")
                                                                       : QStringLiteral("deadline");
        ASSERT_TRUE( gui.contains( QStringLiteral("if( !m_lookAssistPump.call( ") + deadline
                                   + QStringLiteral(", guardedLookAssistSolve( ") + result + QStringLiteral(",") ) );
    }
}

TEST(LookAssistScene, LegacyGradationCanResetOneChannel)
{
    std::unique_ptr<processingObject_t> processing( new processingObject_t{} );
    ReceiptSettings receipt;
    const QString identity = QStringLiteral("1e-5;1e-5;1;1;");
    const QString tail = QStringLiteral("?") + identity + QStringLiteral("?") + identity;
    for( const QString &reset : { QStringLiteral("0.5;0.5;"), QString() } )
    {
        receipt.setGradationCurve( identity + QStringLiteral("?") + reset + tail );
        ASSERT_TRUE( ReceiptApplier::applyLookAssistGradeToProcessing( &receipt, processing.get() ) );
    }
    receipt.setGradationCurve( identity + QStringLiteral("?0.5;") + tail );
    ASSERT_TRUE( !ReceiptApplier::applyLookAssistGradeToProcessing( &receipt, processing.get() ) );
}

TEST(LookAssistScene, ModelChangesCannotReplaySafetyFallback)
{
    LookAssistAnalysisCache cache;
    LookAssistAnalysisCacheEntry entry;
    entry.key.receiptIdentity = &entry;
    entry.temperature = 6000;
    cache.insert( entry );
    ASSERT_TRUE( cache.contains( entry.key ) );
    // An installation, removal or replacement of the optional model can
    // change the next fallback without changing any receipt fields.
    entry.safetyFallback = true;
    cache.insert( entry );
    LookAssistAnalysisCacheEntry result;
    ASSERT_TRUE( !cache.contains( entry.key ) );
    ASSERT_TRUE( !cache.lookup( entry.key, &result ) );
    entry.temperature = 4000;
    cache.insert( entry );
    ASSERT_TRUE( !cache.lookup( entry.key, &result ) );
    entry.safetyFallback = false;
    cache.insert( entry );
    ASSERT_TRUE( cache.lookup( entry.key, &result ) );
    ASSERT_EQ( 4000, result.temperature );
}

TEST(LookAssistScene, OptionalProcessingAllocationCanFailBeforeDefaultSetters)
{
    const auto source = readRepoFile( QStringLiteral("src/processing/raw_processing.c") );
    const int allocation = source.indexOf( QStringLiteral("processing = calloc( 1, sizeof(processingObject_t) )") );
    const int check = source.indexOf( QStringLiteral("if (!processing) return NULL;"), allocation );
    ASSERT_TRUE( allocation > 0 && check > allocation
                 && check < source.indexOf( QStringLiteral("processing->filter ="), allocation ) );
    const int init = source.indexOf( QStringLiteral("processing = alloc_processing_object_buffers();") );
    const int guard = source.indexOf( QStringLiteral("if (!processing) return NULL;"), init );
    ASSERT_TRUE( init > check && guard > init
                 && guard < source.indexOf( QStringLiteral("processing->exr_mode ="), init ) );
}

TEST(LookAssistScene, MeterExrEndsBeforeDynamicAndThumbnailClones)
{
    const auto applier = readRepoFile( QStringLiteral("src/batch/ReceiptApplier.cpp") );
    const auto worker = readRepoFile( QStringLiteral("platform/qt/SessionThumbnailLookAssistWorker.h") );
    const int restored = applier.lastIndexOf( QStringLiteral("meterExr.restore();") );
    const int thumb = worker.indexOf( QStringLiteral("meterExr.restore();") );
    ASSERT_TRUE( restored > 0 && restored < applier.indexOf( QStringLiteral("if( !headlessSafetyFallback && receipt->lookAssistDynamic() )") ) );
    ASSERT_TRUE( thumb > 0 && thumb < worker.indexOf( QStringLiteral("processingObject_t *thumbClone = processingCloneForAnalysis(proc)") ) );
}

TEST(LookAssistScene, RecoveryInstallsExportExrMode)
{
    const auto applier = readRepoFile( QStringLiteral("src/batch/ReceiptApplier.cpp") );
    const auto renderer = readRepoFile( QStringLiteral("src/batch/ReceiptGradeApplier.cpp") );
    const auto thumbnail = readRepoFile( QStringLiteral("platform/qt/SessionThumbnailLookAssistWorker.h") );
    const int mode = applier.indexOf( QStringLiteral("meterExr( processingObject, manualDaytime( mlvObject, stats ), receipt->exrMode() )") );
    ASSERT_TRUE( mode > 0 && mode < applier.indexOf( QStringLiteral("processedThumbnailAtExposure( mlvObject, frameIndex, colorDownscaleFactor"), mode ) );
    const int preview = thumbnail.indexOf( QStringLiteral("proc, ReceiptApplier::manualDaytime(mlv, stats), result.gradedReceipt.exrMode()") );
    ASSERT_TRUE( preview > 0 && preview < thumbnail.indexOf( QStringLiteral("const int colorDs ="), preview ) );
    ASSERT_TRUE( applier.contains( QStringLiteral("applyReceiptExrMode( candidate.exrMode(), clone.get() )") ) );
    ASSERT_TRUE( renderer.contains( QStringLiteral("applyReceiptExrMode( receipt->exrMode(), processing )") ) );
    std::unique_ptr<processingObject_t> stage( new processingObject_t{} );
    ReceiptSettings grade;
    grade.setExrMode( false );
    ReceiptApplier::applyReceiptExrMode( grade.exrMode(), stage.get() );
    ASSERT_EQ( 1, stage->exr_mode );
    grade.setExrMode( true );
    ReceiptApplier::applyReceiptExrMode( grade.exrMode(), stage.get() );
    ASSERT_EQ( 0, stage->exr_mode );
}

TEST(LookAssistScene, LinearisationTableParticipatesInOpenIdentity)
{
    std::unique_ptr<mlvObject_t> clip( new mlvObject_t{} );
    const auto without = ReceiptApplier::lookAssistMetadataDigest( clip.get() );
    std::vector<uint16_t> curve( MLV_LINEARISE_LUT_ENTRIES );
    curve[7936] = 1984;
    curve[8192] = 2048;
    clip->linearise_lut = curve.data();
    const auto with = ReceiptApplier::lookAssistMetadataDigest( clip.get() );
    ASSERT_TRUE( with != without );
    auto copy = curve;
    clip->linearise_lut = copy.data();
    ASSERT_TRUE( with == ReceiptApplier::lookAssistMetadataDigest( clip.get() ) );
    copy.back() = 1;
    ASSERT_TRUE( with != ReceiptApplier::lookAssistMetadataDigest( clip.get() ) );
}

TEST(LookAssistScene, MetadataChangesInvalidatePrivateSolve)
{
    const auto gui = readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") );
    ASSERT_TRUE( gui.contains( QStringLiteral("ReceiptApplier::lookAssistMetadataDigest( clip )") ) );
    std::unique_ptr<mlvObject_t> clip( new mlvObject_t{} );
    clip->RTCI.tm_hour = 12;
    const QString original = ReceiptApplier::lookAssistMetadataDigest( clip.get() );
    clip->RTCI.tm_hour = 23;
    ASSERT_TRUE( original != ReceiptApplier::lookAssistMetadataDigest( clip.get() ) );
    clip->RTCI.tm_hour = 12;
    clip->RAWI.raw_info.black_level = 2048;
    ASSERT_TRUE( original == ReceiptApplier::lookAssistMetadataDigest( clip.get() ) );
    clip->EXPO.isoValue = 3200;
    ASSERT_TRUE( original != ReceiptApplier::lookAssistMetadataDigest( clip.get() ) );
}

TEST(LookAssistScene, FailedDynamicDecodeFailsTheParityCommand)
{
    const auto gui = readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") );
    const int extra = gui.indexOf( QStringLiteral("exportDecoded = !mlvLastRenderDecodeFailed()") );
    const int guard = gui.indexOf( QStringLiteral("pass = pass && exportDecoded && !exportDigest.isEmpty()"), extra );
    const int result = gui.indexOf( QStringLiteral("report.insert( QStringLiteral(\"pass\"), pass )"), extra );
    ASSERT_TRUE( extra > 0 && guard > extra && result > guard );
}

TEST(LookAssistScene, SubsecondSourceChangesInvalidateReplay)
{
    const auto gui = readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") );
    ASSERT_TRUE( gui.contains( QStringLiteral("info.st_mtim.tv_nsec") ) );
    ASSERT_TRUE( gui.contains( QStringLiteral("info.st_mtimespec.tv_nsec") ) );
    LookAssistAnalysisCacheEntry entry;
    entry.key.receiptIdentity = &entry;
    entry.key.sourceIdentity = QStringLiteral("index:3:77:2048:1798016400:100000000");
    LookAssistAnalysisCache store;
    store.insert( entry );
    auto updated = entry.key;
    updated.sourceIdentity = QStringLiteral("index:3:77:2048:1798016400:900000000");
    ASSERT_TRUE( !store.contains( updated ) );
}

TEST(LookAssistScene, AuthoredToningPreventsFloorRecovery)
{
    ReceiptSettings grade;
    grade.setTone( 0 );
    grade.setToningStrength( 100 );
    ASSERT_TRUE( ReceiptApplier::floorRecoveryBlocked( grade ) );
    grade.setToningStrength( 0 );
    ASSERT_TRUE( !ReceiptApplier::floorRecoveryBlocked( grade ) );
}

TEST(LookAssistScene, CacheBindsTheOpenClipAndIndex)
{
    const auto gui = readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") );
    const auto cache = readRepoFile( QStringLiteral("platform/qt/LookAssistAnalysisCache.h") );
    ASSERT_TRUE( gui.contains( QStringLiteral("key.sourceIdentity = lookAssistOpenIdentity( m_pMlvObject )") ) );
    ASSERT_TRUE( cache.contains( QStringLiteral("sourceIdentity == other.sourceIdentity") ) );
    LookAssistAnalysisCacheEntry entry;
    entry.key.receiptIdentity = &entry;
    entry.key.sourceIdentity = QStringLiteral("index-a:volume:take-a");
    LookAssistAnalysisCache store;
    store.insert( entry );
    auto next = entry.key;
    ASSERT_TRUE( store.contains( next ) );
    next.sourceIdentity = QStringLiteral("index-a:volume:take-b");
    ASSERT_TRUE( !store.contains( next ) );
    next.sourceIdentity = QStringLiteral("index-b:volume:take-a");
    ASSERT_TRUE( !store.contains( next ) );
}

TEST(LookAssistScene, RecoveryRequiresRepresentedTransferAndTone)
{
    ReceiptSettings grade;
    ASSERT_TRUE( !ReceiptApplier::floorRecoveryBlocked( grade ) );
    const auto profiles = readRepoFile( QStringLiteral("src/processing/image_profiles.c") );
    const QString standard = QStringLiteral("(x < 0.0) ? 0 : pow(x / (1.0 + x), 1/3.15)");
    ASSERT_TRUE( profiles.contains( standard ) );
    grade.setTransferFunction( standard );
    ASSERT_TRUE( !ReceiptApplier::floorRecoveryBlocked( grade ) );
    grade.setTransferFunction( QStringLiteral("1") );
    ASSERT_TRUE( ReceiptApplier::floorRecoveryBlocked( grade ) );
    grade.setTransferFunction( QString() );
    grade.setGamma( 1 );
    ASSERT_TRUE( ReceiptApplier::floorRecoveryBlocked( grade ) );
    grade.setGamma( 315 );
    grade.setSaturation( 100 );
    ASSERT_TRUE( ReceiptApplier::floorRecoveryBlocked( grade ) );
}

TEST(LookAssistScene, CacheDoesNotReplayRecoveryAcrossAdjustmentChanges)
{
    LookAssistAnalysisCacheKey key;
    key.receiptIdentity = &key;
    LookAssistAnalysisCacheEntry entry;
    entry.key = key;
    LookAssistAnalysisCache cache;
    cache.insert( entry );
    ASSERT_TRUE( cache.lookup( key, &entry ) );
    ReceiptSettings grade;
    ASSERT_TRUE( !ReceiptApplier::floorRecoveryBlocked( grade ) );
    for( int i = 0; i < 4; ++i )
    {
        grade.setGradientEnabled( i == 0 );
        grade.setVignetteStrength( i == 1 ? 10 : 0 );
        grade.setFilterEnabled( i == 2 );
        grade.setLutEnabled( i == 3 );
        key.recoveryBlocked = ReceiptApplier::floorRecoveryBlocked( grade );
        ASSERT_TRUE( key.recoveryBlocked && !cache.lookup( key, &entry ) );
    }
    const auto gui = readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") );
    ASSERT_TRUE( gui.contains( QStringLiteral("key.recoveryBlocked =") ) );
}

TEST(LookAssistScene, PrivateReopenChecksTheOrderedFrameIndex)
{
    const auto gui = readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") );
    frame_index_t frames[2]{};
    frames[1].frame_offset = 128;
    const QString original = ReceiptApplier::lookAssistVideoIndexDigest( frames, 2 );
    ASSERT_TRUE( !original.isEmpty() );
    std::swap( frames[0], frames[1] );
    ASSERT_TRUE( original != ReceiptApplier::lookAssistVideoIndexDigest( frames, 2 ) );
    frames[1].chunk_num = 1;
    std::swap( frames[0], frames[1] );
    ASSERT_TRUE( original != ReceiptApplier::lookAssistVideoIndexDigest( frames, 2 ) );
    const int identity = gui.indexOf( QStringLiteral("static QString lookAssistOpenIdentity(") );
    const auto body = gui.mid( identity, gui.indexOf( QStringLiteral("return identity;"), identity ) - identity );
    ASSERT_TRUE( identity > 0 && body.contains( QStringLiteral("lookAssistVideoIndexDigest(") ) );
}

TEST(LookAssistScene, ExportTrimRetainsSingleKeyAndClampsDynamicKeys)
{
    const auto trim = export_receipt::computeDynamicPendingTrimDelta(250, 6300, 8, 200, 6000, 3);
    int exp = 200, kelvin = 6000, tint = 3;
    QString keys;
    ASSERT_TRUE( !export_receipt::applyPendingTrimToSampledGrade( keys, exp, kelvin, tint, trim ) );
    keys = QStringLiteral("0:200:6000:3;12:380:9900:99");
    ASSERT_TRUE( export_receipt::applyPendingTrimToSampledGrade( keys, exp, kelvin, tint, trim ) );
    ASSERT_TRUE( keys == QStringLiteral("0:250:6300:8;12:400:10000:100") );
    ASSERT_TRUE( exp == 200 && kelvin == 6000 && tint == 3 );
    keys = QStringLiteral("0:200:6000:3");
    ASSERT_TRUE( export_receipt::applyPendingTrimToSampledGrade( keys, exp, kelvin, tint, trim ) );
    ASSERT_TRUE( exp == 250 && kelvin == 6300 && tint == 8 );
    ASSERT_TRUE( keys == QStringLiteral("0:250:6300:8") );
}

TEST(LookAssistScene, ExportAppliesPendingTrimToPrivateOrCachedSolveOnce)
{
    const auto gui = readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") );
    const int begin = gui.indexOf( QStringLiteral("void MainWindow::applyLookAssistEntry(") );
    const int pending = gui.indexOf( QStringLiteral("m_exportPendingDynamicTrims.find( receipt )"), begin );
    const int trim = gui.indexOf( QStringLiteral("export_receipt::applyPendingTrimToSampledGrade("), pending );
    const int consume = gui.indexOf( QStringLiteral("m_exportPendingDynamicTrims.erase( pending )"), trim );
    ASSERT_TRUE( begin > 0 && pending > begin && trim > pending && consume > trim
              && consume < gui.indexOf( QStringLiteral("receipt->setExposure( cached.exposure )"), begin ) );
}

TEST(LookAssistScene, ExportEvidenceBindsSpatialAndRawSettingsAndRenderedSamples)
{
    const auto batch = readRepoFile( QStringLiteral("src/batch/BatchRunner.cpp") );
    const auto apply = readRepoFile( QStringLiteral("src/batch/ReceiptApplier.cpp") );
    const auto gui = readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") );
    ASSERT_TRUE( apply.contains( QStringLiteral("addValue( p->sh_masking )") ) );
    ASSERT_TRUE( apply.contains( QStringLiteral("raw->diso_frblending") ) );
    ASSERT_TRUE( apply.contains( QStringLiteral("raw->diso_alias_map") ) );
    const int render = batch.indexOf( QStringLiteral("getMlvProcessedFrame16( mlvObject, frameIndex, frameBuffer") );
    const int digest = batch.indexOf( QStringLiteral("ReceiptApplier::frameDigest("), render );
    ASSERT_TRUE( digest > render && digest < batch.indexOf( QStringLiteral("if( scaled )"), render ) );
    ASSERT_TRUE( gui.contains( QStringLiteral("ReceiptApplier::frameDigest(") ) );
}

TEST(LookAssistScene, EvidenceIncludesEnabledLocalAdjustments)
{
    std::unique_ptr<processingObject_t> p( new processingObject_t{} );
    const QString plain = ReceiptApplier::gradationDigest( p.get() );
    ASSERT_TRUE( !plain.isEmpty() );
    p->gradient_enable = 1;
    ASSERT_TRUE( ReceiptApplier::gradationDigest( p.get() ).isEmpty() );
    uint16_t mask[] = { 0, 65535 };
    p->gradient_mask = mask;
    p->gradient_mask_pixels = 2;
    p->gradient_exposure_stops = 4;
    const QString gradient = ReceiptApplier::gradationDigest( p.get() );
    ASSERT_TRUE( !gradient.isEmpty() && gradient != plain );
    mask[0] = 1;
    ASSERT_TRUE( ReceiptApplier::gradationDigest( p.get() ) != gradient );
    mask[0] = 0;
    p->gradient_exposure_stops = 2;
    ASSERT_TRUE( ReceiptApplier::gradationDigest( p.get() ) != gradient );
    p->gradient_enable = 0;
    ASSERT_TRUE( ReceiptApplier::gradationDigest( p.get() ) == plain );
    p->vignette_strength = 10;
    ASSERT_TRUE( ReceiptApplier::gradationDigest( p.get() ).isEmpty() );
    float vignette[] = { 0.1f, 0.5f };
    p->vignette_mask = vignette;
    p->vignette_mask_pixels = 2;
    const QString edge = ReceiptApplier::gradationDigest( p.get() );
    ASSERT_TRUE( !edge.isEmpty() && edge != plain );
    vignette[1] = 0.7f;
    ASSERT_TRUE( ReceiptApplier::gradationDigest( p.get() ) != edge );
}

TEST(LookAssistScene, EvidencePreservesExistingRenderRecords)
{
    const auto batch = readRepoFile( QStringLiteral("src/batch/BatchRunner.cpp") );
    ASSERT_TRUE( !batch.contains( QStringLiteral("+ evidenceTag") ) );
    ASSERT_TRUE( batch.contains( QStringLiteral("\"start_record\", startRecord") ) );
    ASSERT_TRUE( batch.contains( QStringLiteral("\"verified_record\", verifiedRecord") ) );
}

TEST(LookAssistScene, RecoveryCannotCertifyAnUnrepresentedLutOrFilter)
{
    const auto applier = readRepoFile( QStringLiteral("src/batch/ReceiptApplier.cpp") );
    const int floor = applier.indexOf( QStringLiteral("bool ReceiptApplier::recoverLookAssistFloor(") );
    const int guard = applier.indexOf( QStringLiteral("if( floorRecoveryBlocked( grade ) ) return false;"), floor );
    ASSERT_TRUE( floor > 0 && guard > floor && guard < applier.indexOf( QStringLiteral("auto render ="), floor ) );
}

TEST(LookAssistScene, EvidenceChecksTheSameFileBeforeAndAfterDecode)
{
    const auto batch = readRepoFile( QStringLiteral("src/batch/BatchRunner.cpp") );
    const int before = batch.indexOf( QStringLiteral("const QString beforeDecodeDigest =") );
    const int decode = batch.indexOf( QStringLiteral("const DecodeProbeFacts decoded = decodeProbe("), before );
    const int after = batch.indexOf( QStringLiteral("exportDigest != beforeDecodeDigest"), decode );
    const int publish = batch.indexOf( QStringLiteral("BatchRunner::publishRenderedOutput( partialPath, finalPath )") );
    ASSERT_TRUE( before > 0 && decode > before && after > decode && publish > after );
}

TEST(LookAssistScene, ReopenedSolverChecksEverySourceHandleBeforeApplying)
{
    const auto gui = readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") );
    const int open = gui.indexOf( QStringLiteral("SessionThumbnailLookAssistWorker::openPrivateClip( path, mlvappEffectiveWorkerThreadCount() )") );
    const int guard = gui.indexOf( QStringLiteral("lookAssistOpenIdentity( video.get() ) != sourceIdentity"), open );
    const int solve = gui.indexOf( QStringLiteral("solved = ReceiptApplier::applyHeadlessLookAssist("), open );
    ASSERT_TRUE( open > 0 && guard > open && solve > guard );
}

TEST(LookAssistScene, CancelAfterDecodeStillPreventsPublication)
{
    const auto batch = readRepoFile( QStringLiteral("src/batch/BatchRunner.cpp") );
    const int hash = batch.indexOf( QStringLiteral("exportDigest != beforeDecodeDigest") );
    const int cancel = batch.indexOf( QStringLiteral("if( BatchRenderCancelScope::cancelled() ) return cancelAfterEncode();"), hash );
    const int publish = batch.indexOf( QStringLiteral("BatchRunner::publishRenderedOutput( partialPath, finalPath )") );
    ASSERT_TRUE( hash > 0 && cancel > hash && publish > cancel );
}

TEST(LookAssistScene, ParityRefusesCachedMapBeforeClipProbe)
{
    const auto gui = readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") );
    const int start = gui.indexOf( QStringLiteral("int MainWindow::runReceiptParity(") );
    const int check = gui.indexOf( QStringLiteral("mapInfo.exists() || mapInfo.isSymLink()"), start );
    const int refuse = gui.indexOf( QStringLiteral("return 3;"), check );
    ASSERT_TRUE( start >= 0 && check > start && refuse > check
                 && refuse < gui.indexOf( QStringLiteral("initMlvObjectWithClip("), start ) );
}

TEST(LookAssistScene, ParityScanIsScopedToTheImportingWindow)
{
    const auto header = readRepoFile( QStringLiteral("platform/qt/MainWindow.h") );
    const auto gui = readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") );
    ASSERT_TRUE( header.contains( QStringLiteral("\n    bool m_receiptParityScan = false;") ) );
    const int start = gui.indexOf( QStringLiteral("int MainWindow::runReceiptParity(") );
    const int scan = gui.indexOf( QStringLiteral("QScopedValueRollback<bool> scan( m_receiptParityScan, true )"), start );
    const int open = gui.indexOf( QStringLiteral("importNewMlv( clipPath );"), start );
    const int restore = gui.indexOf( QStringLiteral("ui->actionCreateMappFiles->setChecked( createMap );"), start );
    ASSERT_TRUE( start >= 0 && scan > start && open > scan && restore > open );
    ASSERT_TRUE( gui.indexOf( QLatin1Char('}'), scan ) > open
                 && gui.indexOf( QLatin1Char('}'), scan ) < restore );
    ASSERT_TRUE( gui.contains( QStringLiteral("if( m_receiptParityScan ) mlvOpenMode = MLV_OPEN_SCAN;") ) );
}

TEST(LookAssistScene, EvidenceRequiresDirectMetadataAndSuccessfulDecode)
{
    const auto core = readRepoFile( QStringLiteral("src/mlv/video_mlv.c") );
    const auto batch = readRepoFile( QStringLiteral("src/batch/BatchRunner.cpp") );
    const auto gui = readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") );
    const auto applier = readRepoFile( QStringLiteral("src/batch/ReceiptApplier.cpp") );
    ASSERT_TRUE( core.contains( QStringLiteral("open_mode != MLV_OPEN_SCAN") ) );
    ASSERT_TRUE( gui.contains( QStringLiteral("guiDecoded && headlessDecoded") ) );
    // Ordinary exports keep placeholders, evidence never accepts one.
    const int classify = batch.indexOf( QStringLiteral("warnUnreadableFrame = true;") );
    const int reject = batch.indexOf( QStringLiteral("if( receiptRejectDecodeEvidence( evidenceMode, mlvLastRenderDecodeFailed(), warnUnreadableFrame ) )"), classify );
    const int stop = batch.indexOf( QStringLiteral("writeFailed = true;"), reject );
    const int record = batch.indexOf( QStringLiteral("decodedRgb.append( frameHash );") );
    ASSERT_TRUE( classify >= 0 && reject > classify && stop > reject && record > stop );
    ASSERT_TRUE( core.contains( QStringLiteral("if (g_mlv_render_decode_depth && g_mlv_render_failed && mlvLookAssistEvidenceEnabled())") ) );
    ASSERT_TRUE( applier.contains( QStringLiteral("autoWhiteBalanceValid = false;") ) );
    ASSERT_TRUE( applier.contains( QStringLiteral("rejected-safety-fallback") ) );
}

TEST(LookAssistScene, ParityNeedsSignalAndPrivateFallbackRetainsWarning)
{
    const auto gui = readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") );
    const auto applier = readRepoFile( QStringLiteral("src/batch/ReceiptApplier.cpp") );
    ASSERT_TRUE( gui.contains( QStringLiteral("hasSignal && mismatched == 0") ) );
    ASSERT_TRUE( applier.contains( QStringLiteral("result->warning = safetyOutcome.finalWarning;") ) );
    ASSERT_TRUE( gui.contains( QStringLiteral("entry.warning = decision.warning;") ) );
    ASSERT_TRUE( gui.contains( QStringLiteral("m_lastLookAssistColorCastWarning = cached.warning;") ) );
}

TEST(LookAssistScene, VerifiedExportUsesPrivateOutputAndInstalledCurve)
{
    const auto batch = readRepoFile( QStringLiteral("src/batch/BatchRunner.cpp") );
    const int hash = batch.indexOf( QStringLiteral("verifiedDigest( partialPath )") );
    const int publish = batch.indexOf( QStringLiteral("if( !BatchRunner::publishRenderedOutput( partialPath, finalPath ) )") );
    ASSERT_TRUE( hash >= 0 && hash < publish );
    const int recheck = batch.indexOf( QStringLiteral("publishedDigest = verifiedDigest( finalPath )"), publish );
    ASSERT_TRUE( recheck > publish );
    const int unreadable = batch.indexOf( QStringLiteral("publishedDigest.isEmpty()"), recheck );
    const int mismatch = batch.indexOf( QStringLiteral("publishedDigest != exportDigest"), recheck );
    ASSERT_TRUE( unreadable > recheck && mismatch > unreadable );
    ASSERT_TRUE( batch.indexOf( QStringLiteral("published=true"), recheck ) > recheck );
    ASSERT_TRUE( recheck > publish && batch.indexOf( QStringLiteral("return 4;"), recheck )
                 < batch.indexOf( QStringLiteral("[BATCH] RENDER_VERIFIED"), publish ) );
    ASSERT_TRUE( batch.contains( QStringLiteral("if( !ReceiptApplier::applyLookAssistGradeToProcessing(") ) );
}

TEST(LookAssistScene, OptionalToneProbePreservesExposure)
{
    const auto applier = readRepoFile( QStringLiteral("src/batch/ReceiptApplier.cpp") );
    const int accepted = applier.indexOf( QStringLiteral("grade.setExposure( recovered );") );
    const int guarded = applier.indexOf( QStringLiteral("tryRecoveryBalance("), accepted );
    ASSERT_TRUE( accepted >= 0 && guarded > accepted && guarded < applier.indexOf( QStringLiteral("candidate.setShadows( 32 );"), accepted ) );
}

TEST(LookAssistScene, OptionalWhiteBalanceAllocationFailurePreservesExposure)
{
    ReceiptSettings grade;
    grade.setExposure( 400 );
    grade.setTemperature( 6000 );
    grade.setTint( 0 );
    tryRecoveryBalance( [&]() { throw std::bad_alloc(); } );
    ASSERT_EQ( 400, grade.exposure() );
    ASSERT_EQ( 6000, grade.temperature() );
    tryRecoveryBalance( [&]() { grade.setTint( 20 ); } );
    ASSERT_EQ( 20, grade.tint() );
}

TEST(LookAssistScene, ReceiptParityPreservesTheGradedSlidersOnBothPaths)
{
    const auto gui = readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") );
    const int start = gui.indexOf( QStringLiteral("int MainWindow::runReceiptParity(") );
    const int disable = gui.indexOf( QStringLiteral("guiReceipt.setLookAssistEnabled( false );"), start );
    const int freeze = gui.indexOf( QStringLiteral("guiReceipt.setLookAssistBaselineValid( false );"), disable );
    const int clone = gui.indexOf( QStringLiteral("ReceiptSettings headlessReceipt = guiReceipt;"), start );
    const int drain = gui.indexOf( QStringLiteral("disableMlvCaching( m_pMlvObject );"), clone );
    const int apply = gui.indexOf( QStringLiteral("setSliders( ACTIVE_RECEIPT, false );"), clone );
    ASSERT_TRUE( start >= 0 && disable > start && freeze > disable && clone > freeze );
    const int full = gui.indexOf( QStringLiteral("ui->actionFastOpen->setChecked( false );"), clone );
    const int load = gui.indexOf( QStringLiteral("importNewMlv( clipPath );"), clone );
    const int restore = gui.indexOf( QStringLiteral("ui->actionFastOpen->setChecked( fastOpen );"), load );
    ASSERT_TRUE( full > clone && load > full && restore > load );
    ASSERT_TRUE( drain > restore && apply > drain );
}

TEST(LookAssistScene, ManualDualIsoUsesExportDecisionBeforeGuiFrameScanAndRefinement)
{
    const auto gui = readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") );
    const int apply = gui.indexOf( QStringLiteral("void MainWindow::applyLookAssistToReceipt(") );
    const int gate = gui.indexOf( QStringLiteral("if( useExportAnchor )"), apply );
    const int scan = gui.indexOf( QStringLiteral("lookAssistShouldScanRepresentativeFrame( stats )"), apply );
    ASSERT_TRUE( apply >= 0 && gate > apply && scan > gate );
    const auto branch = gui.mid( gate, scan - gate );
    ASSERT_TRUE( branch.contains( "CdngSequenceExport::lookAssistAnalysisFrameIndex( cutIn, cutIn )" ) );
    ASSERT_TRUE( branch.contains( "grade.setCutIn( cutIn );" ) );
    const auto worker = readRepoFile( QStringLiteral("platform/qt/SessionThumbnailLookAssistWorker.h") );
    ASSERT_TRUE( worker.contains( "ReceiptApplier::useManualDualIsoAnchor(mlv)" ) );
    ASSERT_TRUE( worker.contains( "CdngSequenceExport::lookAssistAnalysisFrameIndex(cutIn, cutIn)" ) );
    ASSERT_TRUE( branch.contains( "reason=export_anchor_unavailable" ) );
    ASSERT_TRUE( branch.contains( QStringLiteral("ReceiptSettings grade = *receipt;") ) );
    ASSERT_TRUE( branch.contains( QStringLiteral("lookAssistFlavorName( currentLookAssistFlavor() )") ) );
    ASSERT_TRUE( branch.contains( QStringLiteral("openPrivateClip( path,") ) );
    ASSERT_TRUE( branch.contains( QStringLiteral("ReceiptApplier::applyHeadlessLookAssist(") ) );
    ASSERT_TRUE( branch.contains( QStringLiteral("&grade, video.get(), processing.get(), analysisFrame, false, &decision") ) );
    ASSERT_TRUE( branch.contains( QStringLiteral("copyLookAssistControls( entry, &grade );") ) );
    ASSERT_TRUE( branch.contains( QStringLiteral("entry.safetyFallback = decision.fallback;") ) );
    ASSERT_TRUE( branch.contains( QStringLiteral("applyLookAssistEntry( receipt, requestedFrame, entry );") ) );
    ASSERT_FALSE( branch.contains( QStringLiteral("setLookAssistBaseline") ) );
}

TEST(LookAssistScene, ManualDualIsoNeedsDaytimeAndPictureEvidence)
{
    LookAssistStats raw;
    raw.p05 = 31; raw.median = raw.p95 = raw.p99 = 32; raw.dynamicRange = 1;
    lookAssistSetSceneEv100( &raw, 100, 2518, 0, 1600 );
    ASSERT_TRUE( lookAssistManualDaytimeCandidate( raw, 12 ) );
    ASSERT_FALSE( lookAssistManualDaytimeCandidate( raw, 23 ) );
    ASSERT_FALSE( lookAssistManualDaytimeCandidate( raw, -1 ) );
    ASSERT_TRUE( classifyLookAssistScene( raw ) == LookAssistScene::Night );
    LookAssistStats meter;
    meter.p95 = 1; meter.p99 = 2;
    LookAssistRenderedPicture picture;
    picture.width = picture.height = 16;
    picture.rgb.assign( 16 * 16 * 3, 0 );
    auto mixed = [&]() {
        picture.stats = analyzeLookAssistThumbnail( picture.rgb.data(), 16, 16 );
        return lookAssistDaytimeMixedLight( raw, meter, picture );
    };
    ASSERT_FALSE( mixed() );
    for( int i = 0; i < 256; ++i )
    {
        picture.rgb[3*i] = 60; picture.rgb[3*i+1] = 40; picture.rgb[3*i+2] = 20;
    }
    ASSERT_FALSE( mixed() ); // a uniform orange field has no recoverable detail
    for( int i = 0; i < 256; ++i )
    {
        const int value = ( i % 4 == 0 ) ? 90 : 24;
        for( int c = 0; c < 3; ++c ) picture.rgb[3*i+c] = value;
    }
    ASSERT_TRUE( mixed() );
    for( int i = 0; i < 256; ++i )
    {
        picture.rgb[3*i] = 160; picture.rgb[3*i+1] = 120; picture.rgb[3*i+2] = 80;
    }
    ASSERT_FALSE( mixed() ); // genuine tungsten remains eligible for the tungsten solver
    raw.hasAsShotWb = true; raw.asShotTemperature = 3200;
    ASSERT_FALSE( lookAssistManualDaytimeCandidate( raw, 12 ) );
    raw.hasAsShotWb = false;
    lookAssistSetSceneEv100( &raw, 100, 2518, 280, 1600 );
    ASSERT_FALSE( lookAssistManualDaytimeCandidate( raw, 12 ) );
    lookAssistSetSceneEv100( &raw, 100, 30000, 0, 1600 );
    ASSERT_FALSE( lookAssistManualDaytimeCandidate( raw, 12 ) );

    for( int shutter : { 465, 737 } )
    {
        lookAssistSetSceneEv100( &raw, 100, shutter, 0, 1600 );
        ASSERT_TRUE( lookAssistManualDaytimeCandidate( raw, 8 ) );
        LookAssistStats post;
        post.median = 84; post.p95 = 160; post.balanceSamples = 800;
        meter.median = 6; meter.p95 = 48; meter.p99 = 57;
        LookAssistWhiteBalanceResolution wb;
        auto resolvePatch = [&]() {
            LookAssistStats sample = raw;
            const auto scene = lookAssistResolveNightWithDaylightPatch( sample, meter, wb, post );
            ASSERT_EQ( scene == LookAssistScene::Shade, sample.manualLensDaylightEvidence );
            return scene;
        };
        ASSERT_TRUE( resolvePatch() == LookAssistScene::Night );
        wb.autoValid = true; wb.source = QStringLiteral("processed-neutral-patch");
        wb.decision = QStringLiteral("accepted");
        wb.candidateTemperature = wb.temperature = shutter == 465 ? 6030 : 5970;
        ASSERT_TRUE( resolvePatch() == LookAssistScene::Shade );
        post.visibleSamples = 1600;
        post.greenArtifactRatio = 0.237;
        post.balanceR = post.balanceG = post.balanceB = 112;
        ASSERT_TRUE( resolvePatch() == LookAssistScene::Shade );
        raw.processedGreenArtifactRatio = 0.097;
        post.visibleMeanG = 5.6;
        ASSERT_TRUE( lookAssistManualDaytimeCandidate( raw, 8 ) );
        ASSERT_TRUE( resolvePatch() == LookAssistScene::Shade );
        post.visibleMeanG = 12;
        ASSERT_TRUE( resolvePatch() == LookAssistScene::Night );
        raw.processedGreenArtifactRatio = .20;
        ASSERT_FALSE( lookAssistManualDaytimeCandidate( raw, 8 ) );
        post.visibleMeanG = 0;
        raw.processedGreenArtifactRatio = 0;
        post.balanceG += 10;
        ASSERT_TRUE( resolvePatch() == LookAssistScene::Night );
        post.balanceG = 112;
        post.balanceSamples = 60;
        ASSERT_TRUE( resolvePatch() == LookAssistScene::Night );
        post.balanceSamples = 800;
        post.magentaArtifactRatio = 0.06;
        ASSERT_TRUE( resolvePatch() == LookAssistScene::Night );
        post.magentaArtifactRatio = 0;
        wb.candidateTemperature = 3500;
        ASSERT_TRUE( resolvePatch() == LookAssistScene::Night );
    }
}

TEST(LookAssistScene, RecoverOnlyVerifiedExposureAfterFloorRevert)
{
    LookAssistStats raw;
    raw.p05 = 31; raw.median = raw.p95 = raw.p99 = 32; raw.dynamicRange = 1;
    lookAssistSetSceneEv100( &raw, 100, 2518, 0, 1600 );
    LookAssistStats meter;
    meter.p95 = 1; meter.p99 = 2;
    LookAssistPostSafetyInput input;
    input.rawWhite = input.originalRawWhite = 6000;
    input.floorLiftedNight = input.canAnalyzeProcessedColor = input.chromaSmoothAutoApplied = true;
    const auto rejected = evaluateLookAssistPostSafety( input, 170, 0 );
    ASSERT_TRUE( rejected.action == LookAssistSafetyAction::RevertBaseline );
    LookAssistStats shown;
    shown.visibleSamples = 700; shown.median = 28; shown.p95 = 90; shown.p99 = 130;
    LookAssistStats toned = shown;
    toned.median = 38; toned.p95 = 116; toned.p99 = 155;
    ASSERT_TRUE( lookAssistFloorToneImproves( shown, toned, 64, 6000 ) );
    toned.channelClipHigh = 0.01;
    ASSERT_FALSE( lookAssistFloorToneImproves( shown, toned, 64, 6000 ) );
    toned.channelClipHigh = 0;
    toned.p05 = 25;
    ASSERT_FALSE( lookAssistFloorToneImproves( shown, toned, 64, 6000 ) );
    toned.p05 = 0; toned.median = 20;
    ASSERT_FALSE( lookAssistFloorToneImproves( shown, toned, 64, 6000 ) );
    int calls = 0;
    bool renderOk = true, clipTopRung = false;
    QString warning = rejected.warning;
    auto recover = [&]( int baseline ) {
        calls = 0;
        return lookAssistRecoverFloorExposure( raw, meter, input, warning, baseline, 64,
            [&]( int exposure, LookAssistStats *out ) {
                ++calls;
                *out = shown;
                if( clipTopRung && exposure == 400 ) out->channelClipHigh = 0.02;
                return renderOk;
            } );
    };
    ASSERT_EQ( 400, recover( 0 ) );
    ASSERT_EQ( 1, calls );
    clipTopRung = true;
    ASSERT_EQ( 350, recover( 0 ) );
    ASSERT_EQ( 2, calls );
    clipTopRung = false;
    shown.aboveVideoWhite = 0.003;
    ASSERT_EQ( 0, recover( 0 ) );
    ASSERT_EQ( 5, calls );
    shown.aboveVideoWhite = 0;
    shown.visibleMeanG = 80;
    ASSERT_EQ( 0, recover( 0 ) );
    shown.visibleMeanG = 0;
    shown.visibleSamples = 31;
    ASSERT_EQ( 0, recover( 0 ) );
    shown.visibleSamples = 700;
    renderOk = false;
    ASSERT_EQ( 0, recover( 0 ) );
    renderOk = true;
    ASSERT_EQ( 70, recover( 70 ) );
    ASSERT_EQ( 0, calls );
    input.rawWhite = 16000;
    ASSERT_EQ( 0, recover( 0 ) );
    input.rawWhite = 6000;
    input.autoWhiteBalanceValid = true;
    ASSERT_EQ( 0, recover( 0 ) );
    input.autoWhiteBalanceValid = false;
    input.postBalanceVerificationRequired = true;
    ASSERT_EQ( 0, recover( 0 ) );
    input.postBalanceVerificationRequired = false;
    meter.p95 = meter.p99 = 0;
    ASSERT_EQ( 0, recover( 0 ) );
    meter.p95 = 1; meter.p99 = 2;
    raw.p99 = 38; // M16-1243 must keep the existing safety fallback
    ASSERT_EQ( 0, recover( 0 ) );
    raw.p99 = 32;
    warning = QStringLiteral("global-blue-cast");
    ASSERT_EQ( 0, recover( 0 ) );
    ASSERT_EQ( 0, calls );
}

TEST(LookAssistScene, Ev100FromClipMetadata)
{
    double ev = 0.0;
    // The tracked fixtures: ISO 100, 465 us, f/5.6.
    ASSERT_TRUE( lookAssistSceneEv100( 100, 465, 560, &ev ) );
    ASSERT_NEAR( 16.0, ev, 0.1 );
    // Sunny 16: ISO 100, 1/100 s, f/16 -> EV100 ~14.6 (daylight); ISO 1600 reduces it by 4.
    ASSERT_TRUE( lookAssistSceneEv100( 100, 10000, 1600, &ev ) );
    ASSERT_NEAR( 14.64, ev, 0.05 );
    ASSERT_TRUE( lookAssistSceneEv100( 1600, 10000, 1600, &ev ) );
    ASSERT_NEAR( 10.64, ev, 0.05 );
    // A dim interior: ISO 3200, 1/50 s, f/2.8 -> log2(2.8^2 * 50) - 5 = 3.6.
    ASSERT_TRUE( lookAssistSceneEv100( 3200, 20000, 280, &ev ) );
    ASSERT_NEAR( 3.6, ev, 0.1 );
    // Missing or zero metadata is "unknown", never a guess.
    ASSERT_FALSE( lookAssistSceneEv100( 0, 465, 560, &ev ) );
    ASSERT_FALSE( lookAssistSceneEv100( 100, 0, 560, &ev ) );
    ASSERT_FALSE( lookAssistSceneEv100( 100, 465, 0, &ev ) );
    ASSERT_FALSE( lookAssistSceneEv100( 100, 465, 560, nullptr ) );
    LookAssistStats s;
    lookAssistSetSceneEv100( &s, 0, 0, 0 );
    ASSERT_FALSE( s.hasSceneEv100 );
}

TEST(LookAssistScene, DaylightFixtureIsNotNight)
{
    const LookAssistStats fixture = daylightFixture();
    ASSERT_TRUE( fixture.hasSceneEv100 );
    ASSERT_TRUE( lookAssistExposureIsDaylightBright( fixture ) );
    ASSERT_TRUE( lookAssistSceneIsDaylight( fixture ) );
    const LookAssistScene scene = classifyLookAssistScene( fixture );
    ASSERT_TRUE( scene != LookAssistScene::Night );
    ASSERT_TRUE( scene != LookAssistScene::ArtificialLights );
    ASSERT_TRUE( scene == LookAssistScene::Shade );   // dim RAW floor, daylight exposure AND picture: day

    // The exposure alone is NOT daylight (a night moon records the same EV): without the picture
    // evidence the same display statistics read exactly as before.
    const LookAssistStats exposureOnly = withEv( fixtureRawStats(), 100, 465, 560 );
    ASSERT_TRUE( lookAssistExposureIsDaylightBright( exposureOnly ) );
    ASSERT_FALSE( lookAssistSceneIsDaylight( exposureOnly ) );
    ASSERT_TRUE( classifyLookAssistScene( exposureOnly ) == LookAssistScene::Night );
    ASSERT_TRUE( classifyLookAssistScene( fixtureRawStats() ) == LookAssistScene::Night );

    // The preset for the daylight class lifts the picture but is not the night rescue.
    const LookAssistPreset day = presetForLookAssistScene( scene, fixture );
    const LookAssistPreset night = presetForLookAssistScene( LookAssistScene::Night, fixtureRawStats() );
    ASSERT_TRUE( day.exposure > 0 );
    ASSERT_TRUE( day.exposure <= 180 );
    ASSERT_TRUE( day.shadows < night.shadows );
}

TEST(LookAssistScene, DaylightNeedsThePictureNotJustTheExposure)
{
    // Round-2 blocker (sol): a bright-SUBJECT night shot -- the moon, ISO 200, 1/500 s, f/7.1 -- records
    // EV100 13.6 over a black sky. Its RAW thumbnail is a flat floor, exactly like the daylight fixture's,
    // so only the RENDERED picture can tell them apart.
    const LookAssistStats moonRaw = withEv( fixtureRawStats(), 200, 2000, 710 );
    ASSERT_NEAR( 13.62, moonRaw.sceneEv100, 0.05 );
    ASSERT_TRUE( lookAssistIsFlatFloorRawThumbnail( moonRaw ) );
    ASSERT_TRUE( classifyLookAssistScene( moonRaw ) == LookAssistScene::Night );     // legacy verdict
    ASSERT_TRUE( lookAssistDaylightNeedsPictureEvidence( moonRaw, LookAssistScene::Night ) );

    // Black sky (luma 6..10) with a small bright disc: rendered at the lift the daylight verdict would apply.
    int moonRenders = 0;
    double moonStops = -1.0;
    LookAssistStats moon = moonRaw;
    const LookAssistScene moonScene = resolveLookAssistScene( &moon, [&]( double stops, LookAssistStats *out ) {
        ++moonRenders;
        moonStops = stops;
        *out = renderedPicture( 64, 64, []( int x, int y ) {
            return ( ( x - 32 ) * ( x - 32 ) + ( y - 20 ) * ( y - 20 ) < 30 ) ? 238 : 6 + ( x + y ) % 5; } );
        return true; } );
    ASSERT_EQ( 1, moonRenders );
    // Judged at the exposure the daylight verdict WOULD apply (the Shade preset's lift of this floor).
    LookAssistStats hypothesis = moonRaw;
    hypothesis.daylightPictureEvidence = true;
    const double plannedStops = presetForLookAssistScene( LookAssistScene::Shade, hypothesis ).exposure / 100.0;
    ASSERT_TRUE( plannedStops > 1.0 && plannedStops <= 1.8 );
    ASSERT_NEAR( plannedStops, moonStops, 1e-9 );
    ASSERT_TRUE( moonScene == LookAssistScene::Night );
    ASSERT_FALSE( moon.daylightPictureEvidence );
    ASSERT_FALSE( lookAssistIsDaylightScene( moon, moonScene ) );
    // ... so the NIGHT rescue stays on, and no daylight window / prior / undamped solve applies.
    ASSERT_TRUE( lookAssistIsFloorLiftedNightThumbnail( moonScene, moon ) );
    ASSERT_TRUE( lookAssistShouldAnalyzeProcessedColor( moonScene, moon ) );
    ASSERT_EQ( 2000, lookAssistWhiteBalanceBounds( moon, moonScene ).minTemperature );
    int t = 0, tint = 0;
    lookAssistSetAsShotWhiteBalance( &moon, true, 5500, 0 );
    ASSERT_FALSE( lookAssistAsShotPrior( moon, moonScene, &t, &tint ) );
    ASSERT_FALSE( lookAssistDaylightSolveIsUndamped( moon, moonScene, true ) );
    ASSERT_EQ( presetForLookAssistScene( LookAssistScene::Night, moonRaw ).exposure,
               presetForLookAssistScene( moonScene, moon ).exposure );

    // A night noise floor lifted by the pipeline (everything luma ~36..50, narrow, below the lit band) is
    // not daylight either; nor is a picture that is lit over only a small part of the frame.
    LookAssistStats noise = moonRaw;
    ASSERT_TRUE( resolveLookAssistScene( &noise, []( double, LookAssistStats *out ) {
        *out = renderedPicture( 64, 64, []( int x, int y ) { return 36 + ( x * 3 + y ) % 15; } );
        return true; } ) == LookAssistScene::Night );
    LookAssistStats stage = moonRaw;   // a lit stage: 15 % of the frame bright mid-tones, the rest black
    ASSERT_TRUE( resolveLookAssistScene( &stage, []( double, LookAssistStats *out ) {
        *out = renderedPicture( 64, 64, []( int x, int ) { return x < 10 ? 140 : 8; } );
        return true; } ) == LookAssistScene::Night );

    // The band, by its edges: lit means >= 60 % mid-tones AND a median of 55..190.
    LookAssistStats edge;
    edge.midtoneFraction = 0.9; edge.median = 56.0;
    ASSERT_TRUE( lookAssistPictureCorroboratesDaylight( edge ) );
    edge.median = 54.0;
    ASSERT_FALSE( lookAssistPictureCorroboratesDaylight( edge ) );
    edge.median = 120.0; edge.midtoneFraction = 0.55;
    ASSERT_FALSE( lookAssistPictureCorroboratesDaylight( edge ) );
    edge.midtoneFraction = 0.65;
    ASSERT_TRUE( lookAssistPictureCorroboratesDaylight( edge ) );
    edge.median = 200.0;
    ASSERT_FALSE( lookAssistPictureCorroboratesDaylight( edge ) );

    // The tracked fixture's picture at its lift: median 77 (app profile render) / ~116 (app playback
    // render) / 140-147 (headless), 95-99 % mid-tones.
    LookAssistStats fixture = withEv( fixtureRawStats(), 100, 465, 560 );
    int fixtureRenders = 0;
    const LookAssistScene fixtureScene = resolveLookAssistScene( &fixture, [&]( double, LookAssistStats *out ) {
        ++fixtureRenders;
        *out = renderedPicture( 64, 64, []( int x, int y ) { return 70 + ( x + 2 * y ) % 24; } );
        return true; } );
    ASSERT_EQ( 1, fixtureRenders );
    ASSERT_TRUE( fixtureScene == LookAssistScene::Shade );
    ASSERT_TRUE( fixture.daylightPictureEvidence );
    ASSERT_TRUE( lookAssistIsDaylightScene( fixture, fixtureScene ) );

    // ND-filter daylight (ISO 100, 1/50 s, f/2.8 = EV100 8.6): the exposure cannot say daylight, so the
    // picture is never even consulted and the verdict is the legacy one (no regression vs master).
    LookAssistStats nd = withEv( fixtureRawStats(), 100, 20000, 280 );
    ASSERT_FALSE( lookAssistExposureIsDaylightBright( nd ) );
    int ndRenders = 0;
    ASSERT_TRUE( resolveLookAssistScene( &nd, [&]( double, LookAssistStats *out ) {
        ++ndRenders; *out = renderedPicture( 8, 8, []( int, int ) { return 100; } ); return true; } ) == LookAssistScene::Night );
    ASSERT_EQ( 0, ndRenders );

    // No exposure block, or a render that fails, or no render callback: legacy verdict, nothing guessed.
    LookAssistStats noMeta = fixtureRawStats();
    ASSERT_TRUE( resolveLookAssistScene( &noMeta, []( double, LookAssistStats * ) { return true; } ) == LookAssistScene::Night );
    LookAssistStats failing = withEv( fixtureRawStats(), 100, 465, 560 );
    ASSERT_TRUE( resolveLookAssistScene( &failing, []( double, LookAssistStats * ) { return false; } ) == LookAssistScene::Night );
    LookAssistStats noCallback = withEv( fixtureRawStats(), 100, 465, 560 );
    ASSERT_TRUE( resolveLookAssistScene( &noCallback, LookAssistRenderFn() ) == LookAssistScene::Night );

    // A usable (non-flat) RAW thumbnail is trusted as it is: no picture is rendered for it.
    LookAssistStats usableDark = withEv( analyzeFrame( 64, 64, []( int x, int ) {
        return std::vector<int>{ 20 + x / 2, 20 + x / 2, 20 + x / 2 }; } ), 100, 465, 560 );
    ASSERT_FALSE( lookAssistIsFlatFloorRawThumbnail( usableDark ) );
    int usableRenders = 0;
    ASSERT_TRUE( resolveLookAssistScene( &usableDark, [&]( double, LookAssistStats *out ) {
        ++usableRenders; *out = renderedPicture( 8, 8, []( int, int ) { return 100; } ); return true; } )
                 == legacyClassify( usableDark ) );
    ASSERT_EQ( 0, usableRenders );
}

TEST(LookAssistScene, SyntheticDayNightTungstenMixed)
{
    // Open-shade daylight: mid-grey scene, bright sky, EV100 12.5 (ISO 100, 1/250, f/4 ~ 12).
    const LookAssistStats day = withEv( analyzeFrame( 64, 64, []( int x, int ) {
        return std::vector<int>{ 110 + x / 4, 120 + x / 4, 135 + x / 4 }; } ), 100, 4000, 400 );
    ASSERT_TRUE( classifyLookAssistScene( day ) == LookAssistScene::Shade );

    // Hard sun: clipped highlights stay BrightSun, with or without metadata.
    const LookAssistStats sun = withEv( analyzeFrame( 64, 64, []( int x, int y ) {
        return ( x < 40 ) ? std::vector<int>{ 250, 250, 250 } : std::vector<int>{ 90, 100, 110 }; } ), 100, 500, 800 );
    ASSERT_TRUE( classifyLookAssistScene( sun ) == LookAssistScene::BrightSun );

    // True night: dark picture AND dark recorded exposure (ISO 3200, 1/30, f/1.8 -> EV100 ~ 0).
    const LookAssistStats dark = analyzeFrame( 64, 64, []( int x, int y ) {
        return std::vector<int>{ 12 + ( x + y ) % 5, 14 + ( x + y ) % 5, 18 + ( x + y ) % 5 }; } );
    ASSERT_TRUE( classifyLookAssistScene( dark ) == LookAssistScene::Night );
    ASSERT_TRUE( classifyLookAssistScene( withEv( dark, 3200, 33333, 180 ) ) == LookAssistScene::Night );

    // Tungsten / indoor: dim room, small bright lamp, warm; EV100 ~ 6 (ISO 1600, 1/50, f/1.8).
    const LookAssistStats tungsten = withEv( analyzeFrame( 64, 64, []( int x, int y ) {
        return ( x < 10 && y < 10 ) ? std::vector<int>{ 255, 240, 200 }
                                  : std::vector<int>{ 52 + ( x % 7 ), 38 + ( y % 5 ), 22 }; } ), 1600, 20000, 180 );
    ASSERT_TRUE( classifyLookAssistScene( tungsten ) == LookAssistScene::ArtificialLights );
    // ... and the white balance window is NOT narrowed for it: indoor light may be 2800 K.
    const LookAssistWhiteBalanceBounds indoor = lookAssistWhiteBalanceBounds( tungsten, LookAssistScene::ArtificialLights );
    ASSERT_EQ( 2000, indoor.minTemperature );
    ASSERT_EQ( 10000, indoor.maxTemperature );
    ASSERT_EQ( -100, indoor.minTint );
    ASSERT_EQ( 100, indoor.maxTint );

    // Mixed: half dark interior, half bright window, daylight exposure -> day, not night.
    const LookAssistStats mixed = withEv( analyzeFrame( 64, 64, []( int x, int ) {
        return ( x < 32 ) ? std::vector<int>{ 20, 20, 24 } : std::vector<int>{ 200, 205, 215 }; } ), 100, 2000, 560 );
    ASSERT_TRUE( classifyLookAssistScene( mixed ) != LookAssistScene::Night );
}

TEST(LookAssistScene, WhiteBalanceStaysNeutralAndInsideTheDaylightWindow)
{
    // A neutral grey patch (R=G=B) must request no correction at all.
    const LookAssistStats neutral = withEv( analyzeFrame( 64, 64, []( int, int ) {
        return std::vector<int>{ 118, 118, 118 }; } ), 100, 4000, 400 );
    const LookAssistPreset flat = presetForLookAssistScene( classifyLookAssistScene( neutral ), neutral );
    ASSERT_EQ( 0, flat.temperatureDelta );
    ASSERT_EQ( 0, flat.tintDelta );

    // A warm cast on the grey patch (R > B) is cooled; a blue cast is warmed; both are bounded.
    const LookAssistStats warm = withEv( analyzeFrame( 64, 64, []( int, int ) {
        return std::vector<int>{ 128, 118, 108 }; } ), 100, 4000, 400 );
    ASSERT_TRUE( presetForLookAssistScene( classifyLookAssistScene( warm ), warm ).temperatureDelta < 0 );
    const LookAssistStats cool = withEv( analyzeFrame( 64, 64, []( int, int ) {
        return std::vector<int>{ 108, 118, 128 }; } ), 100, 4000, 400 );
    ASSERT_TRUE( presetForLookAssistScene( classifyLookAssistScene( cool ), cool ).temperatureDelta > 0 );

    // The daylight window (clamp, never reject): a daylight clip cannot be tungsten (<4800 K) nor
    // carry a strong magenta tint (>+10); the warm end is the slider's own 10000 K because open
    // shade is legitimately 7500-10000 K. The window is MEASURED, not guessed: the fixture's neutral
    // deck solves at 9990 K / tint -35 (Lab chroma 4.8 rendered); the earlier 7500 K / tint -10
    // ceiling left it at chroma 17.3 and the 8594 K / -23 damped solve at 11.5 (lavender).
    const LookAssistStats fixture = daylightFixture();
    const LookAssistWhiteBalanceBounds day = lookAssistWhiteBalanceBounds( fixture, LookAssistScene::Shade );
    ASSERT_EQ( 4800, day.minTemperature );
    ASSERT_EQ( 10000, day.maxTemperature );
    ASSERT_EQ( -35, day.minTint );
    ASSERT_EQ( 10, day.maxTint );
    int temperature = 9990, tint = -35;   // the fixture's solved neutral deck: left alone
    lookAssistClampWhiteBalance( day, &temperature, &tint );
    ASSERT_EQ( 9990, temperature );
    ASSERT_EQ( -35, tint );
    temperature = 3000; tint = 30;        // tungsten-and-magenta in a daylight scene: clamped, not rejected
    lookAssistClampWhiteBalance( day, &temperature, &tint );
    ASSERT_EQ( 4800, temperature );
    ASSERT_EQ( 10, tint );
    temperature = 6150; tint = -4;
    lookAssistClampWhiteBalance( day, &temperature, &tint );
    ASSERT_EQ( 6150, temperature );
    ASSERT_EQ( -4, tint );
    const LookAssistWhiteBalanceBounds unknown = lookAssistWhiteBalanceBounds( fixtureRawStats(), LookAssistScene::Night );
    temperature = 8594; tint = -23;
    lookAssistClampWhiteBalance( unknown, &temperature, &tint );
    ASSERT_EQ( 8594, temperature );
    ASSERT_EQ( -23, tint );
}

TEST(LookAssistScene, ProcessedColourIsAnalysedForAnyFlatFloorThumbnailNotJustNight)
{
    // The defect: colour was read from the rendered picture only when the scene was NIGHT, so the day
    // the classifier stopped calling the daylight fixture night, no white balance ran on rendered
    // pixels and the base 6000 K stood (deck chroma 11.5 -> 22.4).
    const LookAssistStats flatDay = daylightFixture();
    ASSERT_TRUE( lookAssistIsFlatFloorRawThumbnail( flatDay ) );
    const LookAssistScene day = classifyLookAssistScene( flatDay );
    ASSERT_TRUE( day == LookAssistScene::Shade );
    ASSERT_TRUE( lookAssistShouldAnalyzeProcessedColor( day, flatDay ) );
    // The night-only rescue stays night-only.
    ASSERT_FALSE( lookAssistIsFloorLiftedNightThumbnail( day, flatDay ) );
    ASSERT_TRUE( lookAssistIsFloorLiftedNightThumbnail( LookAssistScene::Night, fixtureRawStats() ) );
    ASSERT_TRUE( lookAssistShouldAnalyzeProcessedColor( LookAssistScene::Night, fixtureRawStats() ) );

    // A usable thumbnail (real tonal spread) keeps reading colour from the RAW thumbnail.
    const LookAssistStats usable = withEv( analyzeFrame( 64, 64, []( int x, int ) {
        return std::vector<int>{ 40 + x, 50 + x, 60 + x }; } ), 100, 4000, 400 );
    ASSERT_FALSE( lookAssistIsFlatFloorRawThumbnail( usable ) );
    ASSERT_FALSE( lookAssistShouldAnalyzeProcessedColor( classifyLookAssistScene( usable ), usable ) );
}

TEST(LookAssistScene, FlatFloorGateIsNotWidenedToArtificialLightsOrBrightSun)
{
    // Flat-floor artificial-lights / bright-sun clips WITHOUT daylight evidence behave exactly as on
    // master: no processed-colour analysis (and so no auto chroma smoothing, no processed-patch white
    // balance), because the night-only fail-closed guards do not cover them.
    for( double median : { 26.0, 33.0, 40.0, 66.0 } )
        for( double p99 : { 40.0, 190.0, 240.0 } )
            for( double clipHigh : { 0.0, 0.01, 0.02 } )
            {
                LookAssistStats s = fixtureRawStats();
                s.median = median; s.p05 = 24; s.p95 = 40; s.p99 = p99; s.clipHigh = clipHigh;
                s.dynamicRange = s.p95 - s.p05;
                for( bool withExposure : { false, true } )
                {
                    const LookAssistStats t = withExposure ? withEv( s, 100, 465, 560 ) : s;   // EV only, no evidence
                    const LookAssistScene scene = classifyLookAssistScene( t );
                    ASSERT_TRUE( scene == legacyClassify( s ) );
                    ASSERT_EQ( lookAssistIsFloorLiftedNightThumbnail( scene, t ),
                               lookAssistShouldAnalyzeProcessedColor( scene, t ) );   // the master rule
                }
            }
    // The one addition: a flat floor in a corroborated daylight scene.
    const LookAssistStats day = daylightFixture();
    ASSERT_TRUE( lookAssistShouldAnalyzeProcessedColor( classifyLookAssistScene( day ), day ) );
}

TEST(LookAssistScene, DaylightFlatFloorGetsNoNightRescueExposure)
{
    // The night rescue measures the floor-lifted spread (median - p05 + 2). If that leaked into a
    // daylight clip, a 2-count spread would ask for a huge exposure.
    LookAssistStats tinySpread = daylightFixture();
    tinySpread.p05 = 36; tinySpread.dynamicRange = tinySpread.p95 - tinySpread.p05;   // spread of 1 count
    const LookAssistScene day = classifyLookAssistScene( tinySpread );
    ASSERT_TRUE( day == LookAssistScene::Shade );
    const LookAssistPreset p = presetForLookAssistScene( day, tinySpread );
    ASSERT_TRUE( p.exposure > 0 );
    ASSERT_TRUE( p.exposure <= 180 );
    // Independent of the spread: p05 anywhere in the flat band gives the same daylight exposure.
    for( double p05 : { 18.0, 25.0, 30.0, 35.0, 36.0 } )
    {
        LookAssistStats s = tinySpread;
        s.p05 = p05; s.dynamicRange = s.p95 - s.p05;
        ASSERT_EQ( p.exposure, presetForLookAssistScene( classifyLookAssistScene( s ), s ).exposure );
    }
    // The same statistics read as night DO get the (much larger) rescue.
    ASSERT_TRUE( presetForLookAssistScene( LookAssistScene::Night, fixtureRawStats() ).exposure > p.exposure );
}

TEST(LookAssistScene, DaylightSolveIsUndampedOnlyFromTheRenderedPicture)
{
    const LookAssistStats day = daylightFixture();
    ASSERT_TRUE( lookAssistDaylightSolveIsUndamped( day, LookAssistScene::Shade, true ) );
    ASSERT_FALSE( lookAssistDaylightSolveIsUndamped( day, LookAssistScene::Shade, false ) );   // raw patch: hedge as before
    ASSERT_FALSE( lookAssistDaylightSolveIsUndamped( day, LookAssistScene::Night, true ) );
    ASSERT_FALSE( lookAssistDaylightSolveIsUndamped( fixtureRawStats(), LookAssistScene::Night, true ) );
    ASSERT_FALSE( lookAssistDaylightSolveIsUndamped( fixtureRawStats(), LookAssistScene::Shade, true ) );   // no exposure metadata
}

TEST(LookAssistScene, DaylightSolveIsNotRejectedByTheThumbnailBrightnessCoinFlip)
{
    // The fixture's neutral-deck patch, measured in the real app: chroma 12-13, blue-amber +12..13,
    // luma 199.97 (receipt exposure) or 208.9 (exposure normalised). The correct solution is
    // 9990 K / tint -35 from base 6000 K / 0. The generic two-axis-swing rule rejected it from the
    // brighter of the two (luma >= 200) and accepted it from the dimmer: a coin flip on brightness.
    LookAssistAutoWhiteBalancePatch dim;
    dim.valid = true; dim.luma = 199.965; dim.chroma = 13.0; dim.greenAxis = -6.5; dim.blueAmberAxis = 13.0;
    LookAssistAutoWhiteBalancePatch bright = dim;
    bright.luma = 208.891; bright.chroma = 12.0; bright.greenAxis = -6.0; bright.blueAmberAxis = 12.0;
    ASSERT_TRUE( lookAssistAutoWhiteBalanceSolutionIsStable( dim, 6000, 0, 9990, -35 ) );
    ASSERT_FALSE( lookAssistAutoWhiteBalanceSolutionIsStable( bright, 6000, 0, 9990, -35 ) );   // generic rule, unchanged
    // A daylight solve from the rendered picture is bounded by the window instead: both accepted.
    ASSERT_TRUE( lookAssistAutoWhiteBalanceSolutionIsStable( dim, 6000, 0, 9990, -35, true ) );
    ASSERT_TRUE( lookAssistAutoWhiteBalanceSolutionIsStable( bright, 6000, 0, 9990, -35, true ) );
    // ... but the green-clamp / cooling guards still apply to it.
    LookAssistAutoWhiteBalancePatch neutralBright = bright;
    neutralBright.luma = 215.0; neutralBright.chroma = 5.0;
    ASSERT_FALSE( lookAssistAutoWhiteBalanceSolutionIsStable( neutralBright, 6000, 0, 6500, -35, true ) );
    ASSERT_FALSE( lookAssistAutoWhiteBalanceSolutionIsStable( LookAssistAutoWhiteBalancePatch(), 6000, 0, 9990, -35, true ) );
}

TEST(LookAssistScene, BlueSurfaceIsNotSolvedToTheRailUndamped)
{
    // A daylight solve skips the two-axis-swing rejection, so the patch itself must be able to be
    // neutral. A pale-blue sky / water patch (B-R +30, chroma 30 at luma 202) neutralised would drive
    // the picture to 10000 K / tint -35 undamped.
    LookAssistAutoWhiteBalancePatch blue;
    blue.valid = true; blue.luma = 202.0; blue.chroma = 30.0; blue.greenAxis = -2.0; blue.blueAmberAxis = 30.0;
    ASSERT_FALSE( lookAssistDaylightPatchIsNeutralEnough( blue ) );
    ASSERT_FALSE( lookAssistAutoWhiteBalanceSolutionIsStable( blue, 6000, 0, 9990, -35, true ) );
    LookAssistAutoWhiteBalancePatch paleBlue = blue;   // mildly blue: still not neutral
    paleBlue.chroma = 20.0; paleBlue.blueAmberAxis = 20.0; paleBlue.luma = 200.0;
    ASSERT_FALSE( lookAssistDaylightPatchIsNeutralEnough( paleBlue ) );
    // The tracked deck patch (real app: chroma 12-13, luma 200-209, B-R +12..13) is accepted.
    LookAssistAutoWhiteBalancePatch deck;
    deck.valid = true; deck.luma = 199.965; deck.chroma = 13.0; deck.greenAxis = -6.5; deck.blueAmberAxis = 13.0;
    ASSERT_TRUE( lookAssistDaylightPatchIsNeutralEnough( deck ) );
    ASSERT_TRUE( lookAssistAutoWhiteBalanceSolutionIsStable( deck, 6000, 0, 9990, -35, true ) );
    deck.luma = 208.891; deck.chroma = 12.0; deck.blueAmberAxis = 12.0;
    ASSERT_TRUE( lookAssistAutoWhiteBalanceSolutionIsStable( deck, 6000, 0, 9990, -35, true ) );

    // End to end through the ONE resolution: the solver answers 9990 K / -35 for the blue patch; the
    // result is MASTER's balance (its colour-balance default, inside the daylight window), NOT the rail.
    LookAssistStats day = daylightFixture();
    lookAssistSetAsShotWhiteBalance( &day, true, 6000, 0 );
    LookAssistWhiteBalanceRequest request;
    request.stats = &day; request.scene = LookAssistScene::Shade; request.patch = blue;
    request.solvedOnProcessedPicture = true; request.baseTemperature = 6000; request.baseTint = 0;
    LookAssistPreset preset = presetForLookAssistScene( LookAssistScene::Shade, day );
    const LookAssistPreset master = preset;
    const LookAssistWhiteBalanceResolution r = resolveLookAssistWhiteBalance(
        request, []( int, int, int *t, int *tint ) { *t = 9990; *tint = -35; }, &preset );
    ASSERT_FALSE( r.autoValid );
    ASSERT_TRUE( r.legacyBalance );
    ASSERT_TRUE( r.decision == QStringLiteral("legacy") );
    ASSERT_TRUE( r.source == QStringLiteral("master-balance") );
    const int masterT = qBound( 4800, 6000 + master.temperatureDelta, 10000 );
    const int masterN = qBound( -35, master.tintDelta, 10 );
    ASSERT_EQ( masterT, r.temperature );
    ASSERT_EQ( masterN, r.tint );
    ASSERT_EQ( master.temperatureDelta, preset.temperatureDelta );   // the preset is master's, untouched
    ASSERT_EQ( master.tintDelta, preset.tintDelta );
    ASSERT_EQ( 9990, r.candidateTemperature );   // reported, never applied
}

TEST(LookAssistScene, AsShotWhiteBalanceIsTheDaylightFallbackPrior)
{
    LookAssistStats s = daylightFixture();
    int temperature = 0, tint = 0;
    // No recorded white balance: no prior.
    ASSERT_FALSE( lookAssistAsShotPrior( s, LookAssistScene::Shade, &temperature, &tint ) );
    lookAssistSetAsShotWhiteBalance( &s, true, 5500, -3 );
    ASSERT_TRUE( lookAssistAsShotPrior( s, LookAssistScene::Shade, &temperature, &tint ) );
    ASSERT_EQ( 5500, temperature );
    ASSERT_EQ( -3, tint );
    // A tungsten as-shot on a daylight clip is clamped into the daylight bounds, not trusted raw.
    lookAssistSetAsShotWhiteBalance( &s, true, 3200, 30 );
    ASSERT_TRUE( lookAssistAsShotPrior( s, LookAssistScene::Shade, &temperature, &tint ) );
    ASSERT_EQ( 4800, temperature );
    ASSERT_EQ( 10, tint );
    // Never for night / artificial light / clips without daylight metadata.
    ASSERT_FALSE( lookAssistAsShotPrior( s, LookAssistScene::Night, &temperature, &tint ) );
    ASSERT_FALSE( lookAssistAsShotPrior( s, LookAssistScene::ArtificialLights, &temperature, &tint ) );
    LookAssistStats noMeta = fixtureRawStats();
    lookAssistSetAsShotWhiteBalance( &noMeta, true, 5500, 0 );
    ASSERT_FALSE( lookAssistAsShotPrior( noMeta, LookAssistScene::Shade, &temperature, &tint ) );
    lookAssistSetAsShotWhiteBalance( &s, false, 5500, 0 );
    ASSERT_FALSE( s.hasAsShotWb );
    ASSERT_FALSE( lookAssistAsShotPrior( s, LookAssistScene::Shade, &temperature, &tint ) );
}

TEST(LookAssistScene, ClipsWithoutExposureMetadataClassifyExactlyAsBefore)
{
    // Sweep a dense grid of statistics: with no EV100 the new classifier must equal the old one.
    int checked = 0;
    for( int median = 0; median <= 255; median += 5 )
        for( int p95 = 0; p95 <= 255; p95 += 15 )
            for( int p99 = 0; p99 <= 255; p99 += 17 )
                for( double clipHigh : { 0.0, 0.004, 0.007, 0.012, 0.02 } )
                {
                    LookAssistStats s;
                    s.median = median; s.p95 = p95; s.p99 = p99; s.clipHigh = clipHigh;
                    ASSERT_TRUE( classifyLookAssistScene( s ) == legacyClassify( s ) );
                    // Dim exposure metadata (night / indoor) never changes a verdict either.
                    ASSERT_TRUE( classifyLookAssistScene( withEv( s, 3200, 33333, 180 ) ) == legacyClassify( s ) );
                    ++checked;
                }
    ASSERT_TRUE( checked > 5000 );

    // Daylight EXPOSURE alone changes nothing (no picture evidence): every verdict is the legacy one.
    for( int median = 0; median <= 255; median += 5 )
        for( int p95 = 0; p95 <= 255; p95 += 15 )
        {
            LookAssistStats s;
            s.median = median; s.p95 = p95; s.p99 = p95;
            ASSERT_TRUE( classifyLookAssistScene( withEv( s, 100, 465, 560 ) ) == legacyClassify( s ) );
        }

    // With the picture's evidence the ONLY change is that night / artificial-lights / shade collapse
    // to shade (sun stays sun): every bright-sun verdict is preserved.
    for( int median = 0; median <= 255; median += 5 )
        for( int p95 = 0; p95 <= 255; p95 += 15 )
        {
            LookAssistStats s;
            s.median = median; s.p95 = p95; s.p99 = p95;
            const LookAssistScene before = legacyClassify( s );
            LookAssistStats day = withEv( s, 100, 465, 560 );
            day.daylightPictureEvidence = true;
            const LookAssistScene after = classifyLookAssistScene( day );
            if( before == LookAssistScene::BrightSun ) ASSERT_TRUE( after == LookAssistScene::BrightSun );
            else ASSERT_TRUE( after == LookAssistScene::Shade );
        }
}

TEST(LookAssistScene, CpuAndCudaShareOneClassifier)
{
    // Look Assist only ever writes the eight receipt sliders, so the CUDA/GL display path and the
    // CPU path see the same scene class iff the analysis is one implementation. The two
    // consumers (headless ReceiptApplier = CPU batch; MainWindow = GUI, both display paths) must
    // call the shared module and must not define a classifier or white-balance window of their own.
    const QString applier = readRepoFile( QStringLiteral("src/batch/ReceiptApplier.cpp") );
    const QString window = readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") );
    ASSERT_FALSE( applier.isEmpty() );
    ASSERT_FALSE( window.isEmpty() );
    for( const QString &source : { applier, window } )
    {
        ASSERT_TRUE( source.contains( QStringLiteral("LookAssistAnalysis.h") ) );
        ASSERT_TRUE( source.contains( QStringLiteral("lookAssistSetSceneEv100(") ) );
        ASSERT_TRUE( source.contains( QStringLiteral("lookAssistShouldAnalyzeProcessedColor(") ) );
        ASSERT_TRUE( source.contains( QStringLiteral("resolveLookAssistScene(") ) );
        ASSERT_TRUE( source.contains( QStringLiteral("resolveLookAssistWhiteBalance(") ) );
        ASSERT_TRUE( source.contains( QStringLiteral("presetForLookAssistScene(") ) );
        // The white-balance decision (solve -> stability -> damping -> prior -> clamp) lives ONCE, in
        // the shared module. A direct call to any step from a consumer is a second orchestration.
        ASSERT_FALSE( source.contains( QStringLiteral("lookAssistAutoWhiteBalanceSolutionIsStable(") ) );
        ASSERT_FALSE( source.contains( QStringLiteral("lookAssistAutoWhiteBalanceDampingFactor(") ) );
        ASSERT_FALSE( source.contains( QStringLiteral("lookAssistDaylightSolveIsUndamped(") ) );
        ASSERT_FALSE( source.contains( QStringLiteral("lookAssistAsShotPrior(") ) );
        ASSERT_FALSE( source.contains( QStringLiteral("classifyLookAssistScene(") ) );
        // A definition (return type at line start, body follows) would be a second implementation.
        const QRegularExpression ownDefinition( QStringLiteral(
            "^(static\\s+)?(LookAssistScene|LookAssistPreset|LookAssistStats|LookAssistWhiteBalanceBounds)\\s+"
            "(classifyLookAssistScene|presetForLookAssistScene|analyzeLookAssistThumbnail|lookAssistWhiteBalanceBounds)\\s*\\("),
            QRegularExpression::MultilineOption );
        ASSERT_FALSE( ownDefinition.match( source ).hasMatch() );
    }
    // Both builds compile the module.
    ASSERT_TRUE( readRepoFile( QStringLiteral("platform/qt/MLVApp.pro") ).contains( QStringLiteral("LookAssistAnalysis.cpp") ) );
    ASSERT_TRUE( readRepoFile( QStringLiteral("tests/pipeline/pipeline_tests.pro") ).contains( QStringLiteral("LookAssistAnalysis.cpp") ) );

    // And, as a pure function, the same statistics give the same decision every time.
    const LookAssistStats s = daylightFixture();
    const LookAssistScene a = classifyLookAssistScene( s );
    const LookAssistScene b = classifyLookAssistScene( s );
    ASSERT_TRUE( a == b );
    const LookAssistPreset pa = presetForLookAssistScene( a, s );
    const LookAssistPreset pb = presetForLookAssistScene( b, s );
    ASSERT_EQ( pa.exposure, pb.exposure );
    ASSERT_EQ( pa.temperatureDelta, pb.temperatureDelta );
    ASSERT_EQ( pa.tintDelta, pb.tintDelta );
}

TEST(LookAssistScene, OneWhiteBalanceDecisionForEveryPath)
{
    // GUI sync, GUI async and the headless applier differ only in the solver they hand over and the
    // control ranges. The ranges are the shared constants (MainWindow.ui is pinned to them) ...
    const QString ui = readRepoFile( QStringLiteral("platform/qt/MainWindow.ui") );
    ASSERT_FALSE( ui.isEmpty() );
    auto sliderRange = [&]( const char *name, int *minimum, int *maximum ) {
        const int at = ui.indexOf( QStringLiteral("name=\"%1\"").arg( QLatin1String( name ) ) );
        if( at < 0 ) return false;
        const QRegularExpression min( QStringLiteral("<property name=\"minimum\">\\s*<number>(-?\\d+)</number>") );
        const QRegularExpression max( QStringLiteral("<property name=\"maximum\">\\s*<number>(-?\\d+)</number>") );
        const QRegularExpressionMatch a = min.match( ui, at );
        const QRegularExpressionMatch b = max.match( ui, at );
        if( !a.hasMatch() || !b.hasMatch() ) return false;
        *minimum = a.captured( 1 ).toInt();
        *maximum = b.captured( 1 ).toInt();
        return true;
    };
    int tMin = 0, tMax = 0, nMin = 0, nMax = 0;
    ASSERT_TRUE( sliderRange( "horizontalSliderTemperature", &tMin, &tMax ) );
    ASSERT_TRUE( sliderRange( "horizontalSliderTint", &nMin, &nMax ) );
    ASSERT_EQ( kLookAssistTemperatureMin, tMin );
    ASSERT_EQ( kLookAssistTemperatureMax, tMax );
    ASSERT_EQ( kLookAssistTintMin, nMin );
    ASSERT_EQ( kLookAssistTintMax, nMax );

    // ... so the same input gives the same final white balance whichever path asks (receipt parity).
    LookAssistStats day = daylightFixture();
    lookAssistSetAsShotWhiteBalance( &day, true, 7000, 0 );
    const LookAssistStats night = fixtureRawStats();
    struct Case { const LookAssistStats *stats; LookAssistScene scene; bool processed; double luma, chroma, blueAmber; int solvedT, solvedTint; };
    const Case cases[] = {
        { &day, LookAssistScene::Shade, true, 205.0, 12.0, 12.0, 9990, -35 },   // the deck
        { &day, LookAssistScene::Shade, true, 202.0, 30.0, 30.0, 9990, -35 },   // blue surface
        { &day, LookAssistScene::Shade, true, 90.0, 5.0, 2.0, 6100, 4 },        // neutral mid patch
        { &day, LookAssistScene::Shade, false, 205.0, 12.0, 12.0, 9990, -35 },  // raw patch: damped
        { &night, LookAssistScene::Night, true, 120.0, 14.0, 8.0, 8594, -23 },
        { &night, LookAssistScene::Night, false, 120.0, 4.0, 3.0, 5200, 10 },
    };
    for( const Case &c : cases )
        for( int baseT : { 6000, 7000 } )
            for( bool havePatch : { true, false } )
            {
                LookAssistWhiteBalanceRequest headless;
                headless.stats = c.stats; headless.scene = c.scene; headless.solvedOnProcessedPicture = c.processed;
                headless.baseTemperature = baseT; headless.baseTint = 0;
                headless.patch.valid = havePatch;
                headless.patch.luma = c.luma; headless.patch.chroma = c.chroma;
                headless.patch.blueAmberAxis = c.blueAmber; headless.patch.greenAxis = -3.0;
                LookAssistWhiteBalanceRequest gui = headless;   // sync and async: the slider ranges
                gui.minTemperature = tMin; gui.maxTemperature = tMax; gui.minTint = nMin; gui.maxTint = nMax;
                int calls = 0;
                auto solver = [&]( int, int, int *t, int *tint ) { ++calls; *t = c.solvedT; *tint = c.solvedTint; };
                LookAssistPreset pa = presetForLookAssistScene( c.scene, *c.stats );
                LookAssistPreset pb = pa;
                const LookAssistWhiteBalanceResolution a = resolveLookAssistWhiteBalance( headless, solver, &pa );
                const LookAssistWhiteBalanceResolution b = resolveLookAssistWhiteBalance( gui, solver, &pb );
                ASSERT_EQ( havePatch ? 2 : 0, calls );
                ASSERT_EQ( a.temperature, b.temperature );
                ASSERT_EQ( a.tint, b.tint );
                ASSERT_EQ( a.autoValid, b.autoValid );
                ASSERT_TRUE( a.decision == b.decision );
                ASSERT_TRUE( a.source == b.source );
                ASSERT_EQ( pa.temperatureDelta, pb.temperatureDelta );
                ASSERT_EQ( pa.tintDelta, pb.tintDelta );
                // The preset describes what was applied.
                ASSERT_EQ( a.temperature, baseT + pa.temperatureDelta );
                ASSERT_EQ( a.tint, pa.tintDelta );
            }

    // The deck itself, with nothing to verify it by (no renderer): an undamped daylight solve is believed only for
    // a surface verified at the as-shot balance and at the solution (LOOK-ASSIST-SCENE-CLASSIFY-3), so this
    // clip takes master's path -- the accepted-undamped case is pinned below through the real renderer shape.
    LookAssistWhiteBalanceRequest deck;
    deck.stats = &day; deck.scene = LookAssistScene::Shade; deck.solvedOnProcessedPicture = true;
    deck.patch.valid = true; deck.patch.luma = 205.0; deck.patch.chroma = 12.0; deck.patch.blueAmberAxis = 12.0;
    LookAssistPreset preset = presetForLookAssistScene( LookAssistScene::Shade, day );
    const LookAssistWhiteBalanceResolution r = resolveLookAssistWhiteBalance(
        deck, []( int, int, int *t, int *tint ) { *t = 9990; *tint = -35; }, &preset );
    ASSERT_FALSE( r.autoValid );
    ASSERT_TRUE( r.legacyBalance );
    ASSERT_TRUE( r.initialPatchRefused );
    ASSERT_TRUE( r.temperature != 9990 );
}

TEST(LookAssistScene, WhiteBalanceDecoderIsSharedWithTheGui)
{
    // One mode-aware WBAL decoder (ReceiptApplier::asShotWhiteBalanceControls); the GUI's
    // setWhiteBalanceFromMlv delegates to it and carries no WBAL switch of its own.
    const QString window = readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") );
    ASSERT_TRUE( window.contains( QStringLiteral("ReceiptApplier::asShotWhiteBalanceControls(") ) );
    ASSERT_FALSE( window.contains( QStringLiteral("getMlvWbMode(") ) );
    ASSERT_FALSE( window.contains( QStringLiteral("getMlvWbKelvin(") ) );
    ASSERT_FALSE( window.contains( QStringLiteral("getMlvWbRgain(") ) );
}


// ---- LOOK-ASSIST-SCENE-CLASSIFY-2: corroborated daylight WITHOUT a trusted patch ----
//
// PR #221 r2 left such a clip on the as-shot prior (6000 K / tint 0 in the real app's profile-settle state:
// deck chroma 18.9 against master's 13.5). The refinement renders the picture at the white balance under test,
// steps it until it has neutral samples, runs the SAME patch search + solver + guards on it, and verifies by
// rendering at the solution. Round 2 (fable's blocker): every guard judges what the SURFACE IS, so a candidate
// surface must pass the near-neutral / not-blue-locus guard on the unstepped BASE picture too, and the
// verification measures that SAME surface. With nothing acquired the balance is MASTER's, not the prior.
//
// These tests drive resolveLookAssistWhiteBalance end to end over a synthetic scene whose rendered colours follow
// the white balance the way a real picture does -- EVERY surface, the water and sky included, moves with it (the
// r1 model painted the water a fixed 70/110/170, which hid the blocker). The renderer is the one the real
// consumers pass (GUI sync and headless both hand over renderBalance).
namespace
{

struct DeckScene
{
    int neutralTemperature = 6540;     // the white balance at which the deck renders neutral
    int neutralTint = -20;   // not on the -35 rail: a mid-tone near-neutral patch solved onto the rail is distrusted by design
    bool hasDeck = true;
    bool hasBlueSurface = false;   // a pale-blue pool: physically B-R +32 at the neutral white balance
    int width = 80;
    int height = 60;
    int downscale = 4;
    mutable int renders = 0;
    mutable int solveCalls = 0;
    mutable int solveRawX = -1;
    mutable int solveRawY = -1;
    // How a cast moves with the white balance: blue-amber per mired, green per tint unit. It moves EVERY surface.
    double blueAmberPerMired = 0.5;
    double greenPerTint = -0.15;

    bool onDeck( int x, int y ) const { return hasDeck && x >= 10 && x < 50 && y >= 30 && y < 45; }
    bool onBlue( int x, int y ) const { return hasBlueSurface && x >= 55 && x < 75 && y >= 5 && y < 25; }

    LookAssistRenderBalanceFn renderer() const
    {
        return [this]( double, int temperature, int tint, LookAssistRenderedPicture *out ) -> bool
        {
            ++renders;
            const double dMired = 1.0e6 / temperature - 1.0e6 / neutralTemperature;
            const double blueAmber = blueAmberPerMired * dMired;
            const double green = greenPerTint * ( tint - neutralTint );
            auto clamp = []( double v ) { return static_cast<unsigned char>( qBound( 0, qRound( v ), 255 ) ); };
            out->width = width;
            out->height = height;
            out->downscaleFactor = downscale;
            out->rgb.assign( static_cast<size_t>( width ) * height * 3, 0 );
            for( int y = 0; y < height; ++y )
                for( int x = 0; x < width; ++x )
                {
                    unsigned char *p = &out->rgb[( static_cast<size_t>( y ) * width + x ) * 3];
                    // The surface's own colour (physical, the same at every white balance) ...
                    double r = 70.0, g = 110.0, b = 170.0;                          // water / sky: blue
                    if( onDeck( x, y ) )      { r = 140.0; g = 140.0; b = 140.0; }  // concrete: neutral
                    else if( onBlue( x, y ) ) { r = 164.0; g = 180.0; b = 196.0; }  // pale-blue pool: B-R +32
                    // ... and the cast the white balance under test puts on it.
                    p[0] = clamp( r - blueAmber / 2.0 );
                    p[1] = clamp( g + green );
                    p[2] = clamp( b + blueAmber / 2.0 );
                }
            out->stats = analyzeLookAssistThumbnail( out->rgb.data(), width, height );
            return true;
        };
    }

    // The solver answers the white balance that makes the surface it is asked about neutral.
    LookAssistWhiteBalanceSolveFn solver( int wrongTemperature = 3000, int wrongTint = 30 ) const
    {
        return [this, wrongTemperature, wrongTint]( int rawX, int rawY, int *t, int *tint )
        {
            ++solveCalls;
            solveRawX = rawX;
            solveRawY = rawY;
            const int x = rawX / downscale;
            const int y = rawY / downscale;
            if( onDeck( x, y ) )      { *t = neutralTemperature; *tint = neutralTint; }
            else if( onBlue( x, y ) ) { *t = 12000; *tint = -60; }   // a pale-blue surface "neutralised": the rail
            else                      { *t = wrongTemperature; *tint = wrongTint; }
        };
    }
};

LookAssistStats daylightWithPrior( int temperature, int tint )
{
    LookAssistStats day = daylightFixture();
    lookAssistSetAsShotWhiteBalance( &day, true, temperature, tint );
    return day;
}

LookAssistWhiteBalanceRequest noPatchRequest( const LookAssistStats *stats, const DeckScene &scene )
{
    LookAssistWhiteBalanceRequest request;
    request.stats = stats;
    request.scene = LookAssistScene::Shade;
    request.solvedOnProcessedPicture = false;   // the base picture had no neutral samples: no patch was found
    request.baseTemperature = 6000;
    request.baseTint = 0;
    request.rawWidth = scene.width * scene.downscale;
    request.rawHeight = scene.height * scene.downscale;
    return request;
}

// What master applies for this clip: the colour-balance default of the preset, clamped like the receipt.
int masterTemperature( const LookAssistStats &stats, int baseTemperature )
{
    const LookAssistPreset master = presetForLookAssistScene( LookAssistScene::Shade, stats );
    return qBound( 4800, baseTemperature + master.temperatureDelta, 10000 );
}

int masterTint( const LookAssistStats &stats, int baseTint )
{
    const LookAssistPreset master = presetForLookAssistScene( LookAssistScene::Shade, stats );
    return qBound( -35, baseTint + master.tintDelta, 10 );
}

// A picture painted from a function of the pixel: the renderers of the hand-built scenes below.
template<class F>
void paintPicture( LookAssistRenderedPicture *out, int width, int height, int downscale, F colourAt )
{
    out->width = width;
    out->height = height;
    out->downscaleFactor = downscale;
    out->rgb.assign( static_cast<size_t>( width ) * height * 3, 0 );
    for( int y = 0; y < height; ++y )
        for( int x = 0; x < width; ++x )
        {
            const std::vector<int> c = colourAt( x, y );
            for( int k = 0; k < 3; ++k )
                out->rgb[( static_cast<size_t>( y ) * width + x ) * 3 + k] = static_cast<unsigned char>( qBound( 0, c[k], 255 ) );
        }
    out->stats = analyzeLookAssistThumbnail( out->rgb.data(), width, height );
}

// The request a consumer builds when the picture rendered at the EXISTING processing white balance has a neutral
// patch: the shared patch search ran on that picture, the renderer is the one the real consumers pass.
LookAssistWhiteBalanceRequest initialPatchRequest( const LookAssistStats *stats, const DeckScene &scene,
                                                   int existingTemperature, int existingTint )
{
    LookAssistWhiteBalanceRequest request = noPatchRequest( stats, scene );
    request.solvedOnProcessedPicture = true;
    request.renderBalance = scene.renderer();
    LookAssistRenderedPicture existing;
    scene.renderer()( 0.0, existingTemperature, existingTint, &existing );
    request.patch = findLookAssistAutoWhiteBalancePatch( existing.rgb.data(), existing.width, existing.height,
                                                         existing.downscaleFactor, request.rawWidth, request.rawHeight );
    return request;
}

// What the consumers' MASTER PASS computes for the same input: the clip is re-analysed with the recorded-exposure
// daylight hypothesis off (the scene is then master's own verdict, so the solve is the damped one).
LookAssistWhiteBalanceResolution masterPassResolution( const LookAssistWhiteBalanceRequest &daylightRequest,
                                                       const LookAssistStats &daylightStats,
                                                       const LookAssistWhiteBalanceSolveFn &solver,
                                                       LookAssistPreset *preset )
{
    LookAssistStats master = daylightStats;
    master.daylightPictureEvidence = false;
    const LookAssistScene masterScene = classifyLookAssistScene( master );
    LookAssistWhiteBalanceRequest request = daylightRequest;
    request.stats = &master;
    request.scene = masterScene;
    *preset = presetForLookAssistScene( masterScene, master );
    return resolveLookAssistWhiteBalance( request, solver, preset );
}

void expectMastersBalance( const LookAssistWhiteBalanceResolution &r, const LookAssistStats &stats, int baseTemperature, int baseTint )
{
    ASSERT_FALSE( r.autoValid );
    ASSERT_FALSE( r.refined );
    ASSERT_FALSE( r.refinePatchAcquired );
    ASSERT_TRUE( r.legacyBalance );
    ASSERT_TRUE( r.source == QStringLiteral("master-balance") );
    ASSERT_TRUE( r.decision == QStringLiteral("legacy") );
    ASSERT_EQ( masterTemperature( stats, baseTemperature ), r.temperature );
    ASSERT_EQ( masterTint( stats, baseTint ), r.tint );
}

} // namespace

TEST(LookAssistScene, ADaylightSurfaceThatIsNeutralAtBaseIsAcquiredAndVerified)
{
    // The as-shot prior is close to the deck's balance: the deck is a near-neutral surface in the BASE picture
    // already, so it is acquired from it (no probing), solved, and verified at the solution.
    DeckScene scene;
    const LookAssistStats day = daylightWithPrior( 6300, -15 );
    LookAssistWhiteBalanceRequest request = noPatchRequest( &day, scene );
    request.renderBalance = scene.renderer();
    LookAssistPreset preset = presetForLookAssistScene( LookAssistScene::Shade, day );
    const LookAssistWhiteBalanceResolution r = resolveLookAssistWhiteBalance( request, scene.solver(), &preset );

    ASSERT_TRUE( r.refineAttempted );
    ASSERT_TRUE( r.refined );
    ASSERT_TRUE( r.refinePatchAcquired );
    ASSERT_FALSE( r.legacyBalance );
    ASSERT_TRUE( r.autoValid );
    ASSERT_TRUE( r.source == QStringLiteral("rendered-neutral-patch") );
    ASSERT_TRUE( r.decision == QStringLiteral("accepted") );
    // The solver was asked about the DECK (the only neutral surface), exactly once, and its answer stands.
    ASSERT_EQ( 1, scene.solveCalls );
    ASSERT_TRUE( scene.onDeck( scene.solveRawX / scene.downscale, scene.solveRawY / scene.downscale ) );
    ASSERT_EQ( 6540, r.temperature );
    ASSERT_EQ( -20, r.tint );
    ASSERT_EQ( r.temperature, 6000 + preset.temperatureDelta );   // the preset describes what is applied
    ASSERT_EQ( r.tint, preset.tintDelta );
    ASSERT_EQ( 2, scene.renders );                // the base picture and the verification: no probe was needed
    ASSERT_TRUE( r.refineFinalPatchChroma <= 1.5 );          // that same deck at the result is neutral
    ASSERT_TRUE( r.refineStartPatchChroma >= r.refineFinalPatchChroma );
    ASSERT_FALSE( r.refineRefusedAtBase );
}

TEST(LookAssistScene, ASurfaceThatIsBlueAtBaseIsNeverAcquiredHoweverNeutralItLooksAfterStepping)
{
    // fable's hand-traced case (PR #222 key r1), now RUN, through the renderer the real consumers pass and a
    // scene in which everything moves with the white balance. The surface is physically neutral only at 9800 K;
    // at the as-shot 6000 K it renders 124/137/156 (B-R +32, past the guard's 20). Stepping warms the picture
    // and after one probe (7895 K) the same surface renders 134/139/146 -- near-neutral, passing the guard on
    // the STEPPED picture. It must not be believed: it is blue at BASE.
    DeckScene scene;
    scene.neutralTemperature = 9800;
    const LookAssistStats day = daylightWithPrior( 6000, 0 );
    LookAssistWhiteBalanceRequest request = noPatchRequest( &day, scene );
    request.renderBalance = scene.renderer();
    LookAssistPreset preset = presetForLookAssistScene( LookAssistScene::Shade, day );
    LookAssistRenderedPicture base;
    scene.renderer()( 0.0, 6000, 0, &base );
    ASSERT_EQ( 124, base.rgb[( 35 * scene.width + 20 ) * 3 + 0] );   // the hand trace: 124/137/156 at 6000 K
    ASSERT_EQ( 137, base.rgb[( 35 * scene.width + 20 ) * 3 + 1] );
    ASSERT_EQ( 156, base.rgb[( 35 * scene.width + 20 ) * 3 + 2] );
    LookAssistRenderedPicture stepped;
    scene.renderer()( 0.0, 7895, -12, &stepped );
    const LookAssistAutoWhiteBalancePatch steppedPatch = findLookAssistAutoWhiteBalancePatch(
        stepped.rgb.data(), stepped.width, stepped.height, stepped.downscaleFactor,
        request.rawWidth, request.rawHeight );
    ASSERT_TRUE( steppedPatch.valid );
    ASSERT_TRUE( lookAssistDaylightPatchIsNeutralEnough( steppedPatch ) );   // what the r1 refinement believed

    scene.renders = 0;
    const LookAssistWhiteBalanceResolution r = resolveLookAssistWhiteBalance( request, scene.solver(), &preset );
    ASSERT_TRUE( r.refineAttempted );
    ASSERT_TRUE( r.refineRefusedAtBase );
    ASSERT_TRUE( r.refineBaseSurfaceBlueAmber > 20.0 );     // measured at BASE: past the guard
    ASSERT_EQ( 0, scene.solveCalls );                       // the solver is never asked about it
    ASSERT_TRUE( scene.renders <= 3 );                      // and the walk stops rendering once it is refused
    expectMastersBalance( r, day, 6000, 0 );
    ASSERT_TRUE( r.temperature < 9800 );
}

TEST(LookAssistScene, APaleBlueSurfaceWithNoNeutralOneIsNotWalkedToTheRail)
{
    // No neutral surface at all: water, sky and a pale-blue pool (B-R +32 whatever the white balance). Stepping
    // towards the warm end of the window makes the pool near-neutral; its solver answer is the 10000 K / -35 rail.
    // The pool is blue at base, so it is never acquired and the clip keeps master's balance.
    for( int priorTemperature : { 5200, 6000, 7000 } )
    {
        DeckScene scene;
        scene.hasDeck = false;
        scene.hasBlueSurface = true;
        const LookAssistStats day = daylightWithPrior( priorTemperature, 0 );
        LookAssistWhiteBalanceRequest request = noPatchRequest( &day, scene );
        request.renderBalance = scene.renderer();
        LookAssistPreset preset = presetForLookAssistScene( LookAssistScene::Shade, day );
        const LookAssistWhiteBalanceResolution r = resolveLookAssistWhiteBalance( request, scene.solver(), &preset );
        ASSERT_TRUE( r.refineAttempted );
        ASSERT_EQ( 0, scene.solveCalls );
        expectMastersBalance( r, day, 6000, 0 );
    }
}

TEST(LookAssistScene, TheVerificationMeasuresTheSameSurfaceNotTheBestPatchAnywhere)
{
    // sol H2. At the solution a DIFFERENT surface (B) is the best patch and is perfectly neutral, while the
    // surface that was acquired and solved (A) has gone to a cast of 18. Comparing independently selected best
    // patches accepts that (0 <= 2 + slack); measuring A itself refuses it.
    const int W = 80, H = 60, D = 4;
    auto surfaceA = []( int x, int y ) { return x >= 10 && x < 50 && y >= 30 && y < 45; };
    auto surfaceB = []( int x, int y ) { return x >= 55 && x < 75 && y >= 30 && y < 45; };
    auto picture = [&]( bool atSolution, LookAssistRenderedPicture *out )
    {
        paintPicture( out, W, H, D, [&]( int x, int y ) -> std::vector<int> {
            if( surfaceA( x, y ) ) return atSolution ? std::vector<int>{ 130, 140, 148 } : std::vector<int>{ 140, 140, 142 };
            if( surfaceB( x, y ) ) return atSolution ? std::vector<int>{ 145, 145, 145 } : std::vector<int>{ 120, 124, 128 };
            return std::vector<int>{ 70, 110, 170 };
        } );
    };
    LookAssistRenderBalanceFn renderer = [&]( double, int t, int tint, LookAssistRenderedPicture *out ) -> bool
    {
        if( t == 6000 && tint == 0 ) picture( false, out );               // the base picture
        else if( t == 7500 && tint == -5 ) picture( true, out );          // the picture at the solver's answer
        else paintPicture( out, W, H, D, []( int, int ) { return std::vector<int>{ 70, 110, 170 }; } );   // a probe
        return true;
    };
    // The old comparison would have accepted: B is the best patch of the solution picture and is neutral.
    LookAssistRenderedPicture solution;
    picture( true, &solution );
    const LookAssistAutoWhiteBalancePatch best = findLookAssistAutoWhiteBalancePatch(
        solution.rgb.data(), W, H, D, W * D, H * D );
    ASSERT_TRUE( best.valid );
    ASSERT_TRUE( surfaceB( best.thumbnailX, best.thumbnailY ) );
    ASSERT_TRUE( lookAssistDaylightPatchIsNeutralEnough( best ) );

    const LookAssistStats day = daylightWithPrior( 6000, 0 );
    DeckScene geometry;
    LookAssistWhiteBalanceRequest request = noPatchRequest( &day, geometry );
    request.renderBalance = renderer;
    LookAssistPreset preset = presetForLookAssistScene( LookAssistScene::Shade, day );
    int solveCalls = 0;
    const LookAssistWhiteBalanceResolution r = resolveLookAssistWhiteBalance(
        request, [&]( int, int, int *t, int *tint ) { ++solveCalls; *t = 7500; *tint = -5; }, &preset );
    ASSERT_TRUE( solveCalls >= 1 );                          // surface A WAS acquired at base and solved ...
    ASSERT_TRUE( r.refineStartPatchChroma <= 3.0 );
    ASSERT_TRUE( r.refineFinalPatchChroma >= 17.0 );         // ... and measured itself at the solution: cast 18
    expectMastersBalance( r, day, 6000, 0 );                 // refused: master's balance
}

TEST(LookAssistScene, AnAcquisitionIsRefusedWhenItsSolutionLeavesTheSurfaceCastOrOutsideTheWindow)
{
    // (a) the solver answers a tungsten balance (3000 K / +30) for the deck: clamped into the window, and the
    // verification render (the deck is NOT neutral there) refuses it.
    {
        DeckScene scene;
        const LookAssistStats day = daylightWithPrior( 6300, -15 );
        LookAssistWhiteBalanceRequest request = noPatchRequest( &day, scene );
        request.renderBalance = scene.renderer();
        LookAssistPreset preset = presetForLookAssistScene( LookAssistScene::Shade, day );
        const LookAssistWhiteBalanceResolution r = resolveLookAssistWhiteBalance(
            request, [&]( int, int, int *t, int *tint ) { ++scene.solveCalls; *t = 3000; *tint = 30; }, &preset );
        ASSERT_FALSE( r.refinePatchAcquired );
        ASSERT_TRUE( r.source != QStringLiteral("rendered-neutral-patch") );
        ASSERT_TRUE( r.temperature >= 4800 && r.temperature <= 10000 );
        ASSERT_TRUE( r.tint >= -35 && r.tint <= 10 );
        expectMastersBalance( r, day, 6000, 0 );
    }
    // (b) the solver answers a balance at which the deck renders CAST (9990 K / -20 on a 6540 K deck).
    {
        DeckScene scene;
        const LookAssistStats day = daylightWithPrior( 6300, -15 );
        LookAssistWhiteBalanceRequest request = noPatchRequest( &day, scene );
        request.renderBalance = scene.renderer();
        LookAssistPreset preset = presetForLookAssistScene( LookAssistScene::Shade, day );
        const LookAssistWhiteBalanceResolution r = resolveLookAssistWhiteBalance(
            request, [&]( int, int, int *t, int *tint ) { *t = 9990; *tint = -20; }, &preset );
        ASSERT_FALSE( r.refinePatchAcquired );
        ASSERT_TRUE( r.temperature != 9990 );
        expectMastersBalance( r, day, 6000, 0 );
    }
    // (c) the solver answers a balance whose picture still has the deck near-neutral -- but MORE cast (chroma ~9)
    // than where it was found (chroma ~2): only the comparison with where the surface was found can refuse it.
    {
        DeckScene scene;
        const LookAssistStats day = daylightWithPrior( 6400, -15 );
        LookAssistWhiteBalanceRequest request = noPatchRequest( &day, scene );
        request.renderBalance = scene.renderer();
        LookAssistPreset preset = presetForLookAssistScene( LookAssistScene::Shade, day );
        const LookAssistWhiteBalanceResolution r = resolveLookAssistWhiteBalance(
            request, [&]( int, int, int *t, int *tint ) { *t = 5850; *tint = -20; }, &preset );
        ASSERT_FALSE( r.refinePatchAcquired );
        ASSERT_TRUE( r.refineStartPatchChroma > 0.0 );
        ASSERT_TRUE( r.refineFinalPatchChroma > r.refineStartPatchChroma + 0.75 );
        ASSERT_TRUE( r.temperature != 5850 );
        expectMastersBalance( r, day, 6000, 0 );
    }
}

TEST(LookAssistScene, WhateverTheSceneNothingAcquiredMeansMastersBalance)
{
    // The class rule: never worse than master. Over scenes with no neutral surface, only a blue one, a deck that
    // is blue at base, and an all-water frame, over a range of as-shot priors, every clip that acquires nothing
    // lands exactly on master's balance (inside the daylight window), never on the prior and never on a rail.
    for( int priorTemperature : { 4200, 5000, 6000, 7000 } )
        for( int priorTint : { -10, 0, 8 } )
            for( int variant = 0; variant < 3; ++variant )
            {
                DeckScene scene;
                if( variant == 0 ) scene.hasDeck = false;                              // all water
                if( variant == 1 ) { scene.hasDeck = false; scene.hasBlueSurface = true; }   // water + pale-blue pool
                if( variant == 2 ) scene.neutralTemperature = 9800;                    // a deck blue at the as-shot
                const LookAssistStats day = daylightWithPrior( priorTemperature, priorTint );
                LookAssistWhiteBalanceRequest request = noPatchRequest( &day, scene );
                request.renderBalance = scene.renderer();
                LookAssistPreset preset = presetForLookAssistScene( LookAssistScene::Shade, day );
                const LookAssistWhiteBalanceResolution r = resolveLookAssistWhiteBalance( request, scene.solver(), &preset );
                ASSERT_TRUE( r.refineAttempted );
                ASSERT_TRUE( r.refineRenders <= 9 );
                ASSERT_EQ( 0, scene.solveCalls );
                expectMastersBalance( r, day, 6000, 0 );
                ASSERT_TRUE( r.temperature >= 4800 && r.temperature <= 10000 );
            }
}

TEST(LookAssistScene, TheRefinementRunsOnlyWhereItIsMeantTo)
{
    DeckScene scene;
    // No renderer: nothing can be refined and nothing is rendered; the balance is master's (never the prior).
    {
        const LookAssistStats day = daylightWithPrior( 7000, 0 );
        LookAssistWhiteBalanceRequest request = noPatchRequest( &day, scene );
        LookAssistPreset preset = presetForLookAssistScene( LookAssistScene::Shade, day );
        const LookAssistWhiteBalanceResolution r = resolveLookAssistWhiteBalance( request, scene.solver(), &preset );
        ASSERT_FALSE( r.refineAttempted );
        ASSERT_EQ( 0, scene.renders );
        expectMastersBalance( r, day, 6000, 0 );
    }
    // Night / not corroborated daylight: master's behaviour, nothing rendered, no legacy flag (it never left master).
    {
        const LookAssistStats night = fixtureRawStats();
        LookAssistWhiteBalanceRequest request = noPatchRequest( &night, scene );
        request.scene = LookAssistScene::Night;
        request.renderBalance = scene.renderer();
        LookAssistPreset preset = presetForLookAssistScene( LookAssistScene::Night, night );
        const LookAssistWhiteBalanceResolution r = resolveLookAssistWhiteBalance( request, scene.solver(), &preset );
        ASSERT_FALSE( r.refineAttempted );
        ASSERT_FALSE( r.legacyBalance );
        ASSERT_EQ( 0, scene.renders );
        LookAssistStats uncorroborated = withEv( fixtureRawStats(), 100, 465, 560 );   // exposure says daylight, picture does not
        request.stats = &uncorroborated;
        request.scene = LookAssistScene::Night;
        preset = presetForLookAssistScene( LookAssistScene::Night, uncorroborated );
        resolveLookAssistWhiteBalance( request, scene.solver(), &preset );
        ASSERT_EQ( 0, scene.renders );
    }
    // A trusted patch was found and accepted: the refinement (which looks for a patch) does not run, and the
    // patch is verified on its own surface (LOOK-ASSIST-SCENE-CLASSIFY-3): the base picture and the solution.
    {
        const LookAssistStats day = daylightWithPrior( 6300, -15 );
        LookAssistWhiteBalanceRequest request = initialPatchRequest( &day, scene, 6300, -15 );
        ASSERT_TRUE( request.patch.valid );
        scene.renders = 0;
        LookAssistPreset preset = presetForLookAssistScene( LookAssistScene::Shade, day );
        const LookAssistWhiteBalanceResolution r = resolveLookAssistWhiteBalance( request, scene.solver(), &preset );
        ASSERT_TRUE( r.autoValid );
        ASSERT_FALSE( r.legacyBalance );
        ASSERT_FALSE( r.refineAttempted );
        ASSERT_EQ( 2, scene.renders );   // the as-shot base picture and the verification at the solution
        ASSERT_EQ( 6540, r.temperature );
    }
    // A renderer that fails: master's balance.
    {
        const LookAssistStats day = daylightWithPrior( 7000, 0 );
        LookAssistWhiteBalanceRequest request = noPatchRequest( &day, scene );
        request.renderBalance = []( double, int, int, LookAssistRenderedPicture * ) { return false; };
        LookAssistPreset preset = presetForLookAssistScene( LookAssistScene::Shade, day );
        const LookAssistWhiteBalanceResolution r = resolveLookAssistWhiteBalance( request, scene.solver(), &preset );
        ASSERT_FALSE( r.refineAttempted );
        expectMastersBalance( r, day, 6000, 0 );
    }
}

TEST(LookAssistScene, TheNarrowingSwitchRestoresMastersBalance)
{
    // sol H4 / fable: switching the refinement off must give MASTER's balance, not the as-shot prior. A scene in
    // which the refinement WOULD acquire the deck (6540 K / -20): off, nothing is rendered or solved and the
    // receipt is what master computes (its colour-balance default; the GUI then runs master's post-balance walk).
    for( int priorTemperature : { 4200, 6000, 6300, 7000 } )
    {
        DeckScene scene;
        const LookAssistStats day = daylightWithPrior( priorTemperature, 0 );
        LookAssistWhiteBalanceRequest request = noPatchRequest( &day, scene );
        request.renderBalance = scene.renderer();
        request.refineWithoutPatch = false;
        LookAssistPreset preset = presetForLookAssistScene( LookAssistScene::Shade, day );
        const LookAssistPreset master = preset;
        const LookAssistWhiteBalanceResolution r = resolveLookAssistWhiteBalance( request, scene.solver(), &preset );
        ASSERT_FALSE( r.refineAttempted );
        ASSERT_EQ( 0, scene.renders );
        ASSERT_EQ( 0, scene.solveCalls );
        expectMastersBalance( r, day, 6000, 0 );
        ASSERT_EQ( master.temperatureDelta, preset.temperatureDelta );
        ASSERT_EQ( master.tintDelta, preset.tintDelta );
    }
    // On: the same clip (prior near the deck) is acquired, so the switch is what decides.
    {
        DeckScene scene;
        const LookAssistStats day = daylightWithPrior( 6300, -15 );
        LookAssistWhiteBalanceRequest request = noPatchRequest( &day, scene );
        request.renderBalance = scene.renderer();
        ASSERT_TRUE( request.refineWithoutPatch == lookAssistRefineDaylightWithoutPatchEnabled() );
        request.refineWithoutPatch = true;
        LookAssistPreset preset = presetForLookAssistScene( LookAssistScene::Shade, day );
        const LookAssistWhiteBalanceResolution r = resolveLookAssistWhiteBalance( request, scene.solver(), &preset );
        ASSERT_TRUE( r.refinePatchAcquired );
        ASSERT_EQ( 6540, r.temperature );
    }
}

// ---- LOOK-ASSIST-SCENE-CLASSIFY-3: the INITIAL patch is judged on the surface too ----
//
// sol, PR #222 r2: the consumers find the initial patch on a picture rendered at the EXISTING processing white
// balance, so a surface that is blue at the as-shot balance but near-neutral under an existing / custom balance
// was accepted undamped (9800 K / -20) with no base guard and no same-surface verification, where master's damped
// solve gives 8470 K / -13. The same two guards the refinement applies now stand in front of that branch; a patch
// that fails either, or cannot be verified, is not believed and the clip takes MASTER's path.
TEST(LookAssistScene, ASurfaceThatIsBlueAtTheAsShotBalanceIsNotAcceptedUndampedFromTheInitialPatch)
{
    // sol's repro, RUN through the renderer the real consumers pass, in the scene where every surface (water and sky
    // too) moves with the white balance. Physically neutral only at 9800 K: 124/137/156 at the as-shot 6000 K
    // (B-R +32), 134/139/146 at the existing 7895 K / -12 balance (chroma 12, B-R +12: it passes the guard THERE).
    DeckScene scene;
    scene.neutralTemperature = 9800;
    const LookAssistStats day = daylightWithPrior( 6000, 0 );
    LookAssistWhiteBalanceRequest request = initialPatchRequest( &day, scene, 7895, -12 );
    ASSERT_TRUE( request.patch.valid );
    ASSERT_TRUE( scene.onDeck( request.patch.thumbnailX, request.patch.thumbnailY ) );
    ASSERT_TRUE( lookAssistDaylightPatchIsNeutralEnough( request.patch ) );          // what the initial branch believed
    ASSERT_TRUE( lookAssistAutoWhiteBalanceSolutionIsStable( request.patch, 6000, 0, 9800, -20, true ) );

    scene.renders = 0;
    LookAssistPreset preset = presetForLookAssistScene( LookAssistScene::Shade, day );
    const LookAssistWhiteBalanceResolution r = resolveLookAssistWhiteBalance( request, scene.solver(), &preset );
    // Not 9800 K / -20, and not accepted: refused at the as-shot base picture, no second chance from the refinement.
    ASSERT_FALSE( r.autoValid );
    ASSERT_TRUE( r.initialPatchChecked );
    ASSERT_TRUE( r.initialPatchRefused );
    ASSERT_TRUE( r.initialPatchRefusedAtBase );
    ASSERT_TRUE( r.initialPatchBaseBlueAmber > 20.0 );        // measured at BASE: 124/137/156
    ASSERT_FALSE( r.refineAttempted );
    ASSERT_EQ( 1, scene.renders );                             // the base picture only; nothing walked or verified
    ASSERT_EQ( 9800, r.candidateTemperature );                 // reported, never applied
    ASSERT_TRUE( r.temperature != 9800 );
    expectMastersBalance( r, day, 6000, 0 );                   // legacyBalance: the consumers re-run master's analysis

    // That master pass: the damped solve of the SAME patch, which is what master applied (sol: 8470 K / -13).
    LookAssistPreset masterPreset;
    const LookAssistWhiteBalanceResolution master = masterPassResolution( request, day, scene.solver(), &masterPreset );
    ASSERT_TRUE( master.autoValid );
    ASSERT_TRUE( master.decision == QStringLiteral("accepted-damped") );
    ASSERT_NEAR( 0.65, master.damping, 1e-9 );
    ASSERT_EQ( 8470, master.temperature );
    ASSERT_EQ( -13, master.tint );
    ASSERT_FALSE( master.legacyBalance );
}

TEST(LookAssistScene, AnInitialPatchThatIsNeutralAtTheAsShotBalanceAndAtTheSolutionKeepsTheUndampedSolve)
{
    // The state that IMPROVES on master: a real neutral surface (the deck) found on the initial picture is
    // near-neutral in the as-shot base picture, solved to its neutral balance, and verified on that same surface.
    DeckScene scene;
    const LookAssistStats day = daylightWithPrior( 6300, -15 );
    LookAssistWhiteBalanceRequest request = initialPatchRequest( &day, scene, 7000, -5 );
    ASSERT_TRUE( request.patch.valid );
    scene.renders = 0;
    LookAssistPreset preset = presetForLookAssistScene( LookAssistScene::Shade, day );
    const LookAssistWhiteBalanceResolution r = resolveLookAssistWhiteBalance( request, scene.solver(), &preset );
    ASSERT_TRUE( r.autoValid );
    ASSERT_TRUE( r.initialPatchChecked );
    ASSERT_FALSE( r.initialPatchRefused );
    ASSERT_FALSE( r.legacyBalance );
    ASSERT_FALSE( r.refineAttempted );
    ASSERT_TRUE( r.source == QStringLiteral("processed-neutral-patch") );
    ASSERT_TRUE( r.decision == QStringLiteral("accepted") );
    ASSERT_NEAR( 1.0, r.damping, 1e-9 );
    ASSERT_EQ( 6540, r.temperature );
    ASSERT_EQ( -20, r.tint );
    ASSERT_EQ( 2, scene.renders );                              // the base picture and the verification
    ASSERT_EQ( r.temperature, 6000 + preset.temperatureDelta );
    ASSERT_TRUE( r.initialPatchFinalChroma <= 1.5 );            // that same deck at the solution is neutral
    ASSERT_TRUE( r.initialPatchBaseChroma <= 10.0 );
}

TEST(LookAssistScene, AnInitialPatchWhoseSolutionLeavesTheSameSurfaceCastIsRefused)
{
    // The base surface is fine, but the solver's answer renders the SAME surface with a cast (a deck of 6540 K
    // solved to 9990 K / -20): the same-surface verification refuses it -- not the base guard.
    DeckScene scene;
    const LookAssistStats day = daylightWithPrior( 6300, -15 );
    LookAssistWhiteBalanceRequest request = initialPatchRequest( &day, scene, 7000, -5 );
    ASSERT_TRUE( request.patch.valid );
    LookAssistPreset preset = presetForLookAssistScene( LookAssistScene::Shade, day );
    const LookAssistWhiteBalanceResolution r = resolveLookAssistWhiteBalance(
        request, []( int, int, int *t, int *tint ) { *t = 9990; *tint = -20; }, &preset );
    ASSERT_FALSE( r.autoValid );
    ASSERT_TRUE( r.initialPatchRefused );
    ASSERT_FALSE( r.initialPatchRefusedAtBase );
    ASSERT_TRUE( r.initialPatchFinalChroma > request.patch.chroma + 0.75 );   // the deck, at the solution, is cast
    ASSERT_FALSE( r.refineAttempted );
    ASSERT_TRUE( r.temperature != 9990 );
    expectMastersBalance( r, day, 6000, 0 );
    // ... and it is NOT strictly neutral there (outside the 2.0 dead band), so the strict-neutral acceptance does not apply.
    LookAssistRenderedPicture atSolution;
    ASSERT_TRUE( scene.renderer()( 0.0, 9990, -20, &atSolution ) );
    const unsigned char *deck =
        &atSolution.rgb[( static_cast<size_t>( request.patch.thumbnailY ) * atSolution.width + request.patch.thumbnailX ) * 3];
    const double blueAmber = static_cast<double>( deck[2] ) - deck[0];
    const double green = deck[1] - ( static_cast<double>( deck[0] ) + deck[2] ) * 0.5;
    ASSERT_TRUE( std::fabs( blueAmber ) >= 2.0 || std::fabs( green ) >= 2.0 );
}

// LOOK-ASSIST-LARGE-F5-PATCH-UNVERIFIED-1: on the de-striped large fixture (f5 / f10) the initial patch is chroma 0 at the
// as-shot balance and chroma 1 at the solution, strictly inside the dead band. Chroma is whole 8-bit steps, so the 0.75
// slack alone refused it for one step; a strictly neutral surface at the solution carries no added cast and is believed.
// One surface fills the picture: grey at every balance but the solution, where it takes the colour under test.
namespace
{

struct OneSurfaceRun
{
    LookAssistWhiteBalanceResolution r;
    int renders = 0;
};

OneSurfaceRun resolveOneSurface( const LookAssistStats &day, int red, int green, int blue,
                                 const std::vector<int> &elsewhere = std::vector<int>{ 140, 140, 140 } )
{
    const int width = 80, height = 60, downscale = 4;
    const int solvedTemperature = 6600, solvedTint = -10;
    OneSurfaceRun run;
    auto render = [&]( int temperature, int tint, LookAssistRenderedPicture *out )
    {
        const bool atSolution = temperature == solvedTemperature && tint == solvedTint;
        paintPicture( out, width, height, downscale, [&]( int, int ) {
            return atSolution ? std::vector<int>{ red, green, blue } : elsewhere; } );
    };
    LookAssistWhiteBalanceRequest request;
    request.stats = &day;
    request.scene = LookAssistScene::Shade;
    request.solvedOnProcessedPicture = true;
    request.baseTemperature = 6000;
    request.baseTint = 0;
    request.rawWidth = width * downscale;
    request.rawHeight = height * downscale;
    request.renderBalance = [&]( double, int temperature, int tint, LookAssistRenderedPicture *out ) -> bool
    {
        ++run.renders;
        render( temperature, tint, out );
        return true;
    };
    LookAssistRenderedPicture existing;   // the consumer's picture at the existing balance
    render( 7000, -5, &existing );
    request.patch = findLookAssistAutoWhiteBalancePatch( existing.rgb.data(), width, height, downscale,
                                                         request.rawWidth, request.rawHeight );
    LookAssistPreset preset = presetForLookAssistScene( LookAssistScene::Shade, day );
    run.r = resolveLookAssistWhiteBalance(
        request, [&]( int, int, int *t, int *tint ) { *t = solvedTemperature; *tint = solvedTint; }, &preset );
    return run;
}

} // namespace

TEST(LookAssistScene, AnInitialPatchStrictlyNeutralAtTheSolutionIsNotRefusedForOneChromaStep)
{
    const LookAssistStats day = daylightWithPrior( 6300, -15 );
    // (a) chroma 0 at base, 140/141/140 at the solution: chroma 1 (> 0 + 0.75), B-R 0, G +1 -- strictly neutral.
    {
        const OneSurfaceRun run = resolveOneSurface( day, 140, 141, 140 );
        ASSERT_TRUE( run.r.initialPatchChecked );
        ASSERT_FALSE( run.r.initialPatchRefused );
        ASSERT_NEAR( 0.0, run.r.initialPatchBaseChroma, 1e-9 );
        ASSERT_NEAR( 1.0, run.r.initialPatchFinalChroma, 1e-9 );
        ASSERT_TRUE( run.r.autoValid );
        ASSERT_FALSE( run.r.legacyBalance );
        ASSERT_TRUE( run.r.source == QStringLiteral("processed-neutral-patch") );
        ASSERT_TRUE( run.r.decision == QStringLiteral("accepted") );
        ASSERT_NEAR( 1.0, run.r.damping, 1e-9 );   // the undamped solve is kept
        ASSERT_EQ( 6600, run.r.temperature );
        ASSERT_EQ( -10, run.r.tint );
        ASSERT_EQ( 2, run.renders );                // the base picture and the verification
    }
    // (b) the same, but 140/140/143 at the solution: chroma 3, B-R +3 -- outside the dead band, still refused.
    {
        const OneSurfaceRun run = resolveOneSurface( day, 140, 140, 143 );
        ASSERT_TRUE( run.r.initialPatchChecked );
        ASSERT_TRUE( run.r.initialPatchRefused );
        ASSERT_FALSE( run.r.initialPatchRefusedAtBase );
        ASSERT_NEAR( 3.0, run.r.initialPatchFinalChroma, 1e-9 );
        ASSERT_FALSE( run.r.autoValid );
        expectMastersBalance( run.r, day, 6000, 0 );
    }
}

// LOOK-ASSIST-STRICT-NEUTRAL-CHROMA2-PIN-1 (fable + sol, PR #392 r1): the strict-neutral exception forgives ONE chroma
// step of rise, as the test above is named, and only strictly inside the dead band (|B-R| < 2 and |G| < 2, strict).
// Integer channels strictly inside the band still reach chroma 2 (140/142/141: B-R +1, G +1.5), so the band alone forgave
// TWO steps from a grey find. Decision: 140/142/141 from a chroma-0 find is REFUSED -- a two-step rise is a rise; from a
// chroma-1 find it is one step and accepted. The exact +/-2 bars on both axes are pinned here too (they were held only by
// the pipeline fixture's f15), each from a chroma-1 find so that the dead band, not the step, is what refuses them.
TEST(LookAssistScene, TheStrictNeutralExceptionForgivesOneChromaStepOnlyStrictlyInsideTheDeadBand)
{
    const LookAssistStats day = daylightWithPrior( 6300, -15 );
    const auto expectRefused = [&]( const OneSurfaceRun &run, double baseChroma )
    {
        ASSERT_TRUE( run.r.initialPatchChecked );
        ASSERT_TRUE( run.r.initialPatchRefused );
        ASSERT_FALSE( run.r.initialPatchRefusedAtBase );          // refused by the verification, not the base guard
        ASSERT_NEAR( baseChroma, run.r.initialPatchBaseChroma, 1e-9 );
        ASSERT_NEAR( 2.0, run.r.initialPatchFinalChroma, 1e-9 );
        ASSERT_FALSE( run.r.autoValid );
        expectMastersBalance( run.r, day, 6000, 0 );
    };
    const auto expectAccepted = [&]( const OneSurfaceRun &run, double baseChroma )
    {
        ASSERT_TRUE( run.r.initialPatchChecked );
        ASSERT_FALSE( run.r.initialPatchRefused );
        ASSERT_NEAR( baseChroma, run.r.initialPatchBaseChroma, 1e-9 );
        ASSERT_NEAR( 2.0, run.r.initialPatchFinalChroma, 1e-9 );
        ASSERT_TRUE( run.r.autoValid );
        ASSERT_TRUE( run.r.decision == QStringLiteral("accepted") );
        ASSERT_EQ( 6600, run.r.temperature );
        ASSERT_EQ( -10, run.r.tint );
    };

    // From a grey find (chroma 0), every chroma-2 surface is a two-step rise and refused:
    expectRefused( resolveOneSurface( day, 140, 140, 142 ), 0.0 );   // B-R +2, G -1 (on the bar)
    expectRefused( resolveOneSurface( day, 142, 140, 140 ), 0.0 );   //   mirror: B-R -2, G -1
    expectRefused( resolveOneSurface( day, 140, 141, 142 ), 0.0 );   // B-R +2, G 0 (on the bar)
    expectRefused( resolveOneSurface( day, 142, 141, 140 ), 0.0 );   //   mirror: B-R -2, G 0
    expectRefused( resolveOneSurface( day, 140, 142, 141 ), 0.0 );   // B-R +1, G +1.5: strictly inside the band, two steps
    expectRefused( resolveOneSurface( day, 141, 139, 140 ), 0.0 );   //   mirror: B-R -1, G -1.5

    // From a chroma-1 find (140/141/140), a chroma-2 surface is one step; only the strict dead band decides:
    const std::vector<int> chromaOne{ 140, 141, 140 };
    expectAccepted( resolveOneSurface( day, 140, 142, 141, chromaOne ), 1.0 );   // B-R +1, G +1.5: inside, one step
    expectAccepted( resolveOneSurface( day, 141, 139, 140, chromaOne ), 1.0 );   //   mirror: B-R -1, G -1.5
    expectRefused( resolveOneSurface( day, 140, 140, 142, chromaOne ), 1.0 );    // B-R +2 exactly: |B-R| < 2 is strict
    expectRefused( resolveOneSurface( day, 142, 140, 140, chromaOne ), 1.0 );    //   mirror: B-R -2
    expectRefused( resolveOneSurface( day, 140, 142, 140, chromaOne ), 1.0 );    // G +2 exactly: |G| < 2 is strict
    expectRefused( resolveOneSurface( day, 141, 139, 141, chromaOne ), 1.0 );    //   mirror: G -2
}

TEST(LookAssistScene, AnInitialPatchThatCannotBeVerifiedIsMastersNotBelieved)
{
    DeckScene scene;
    const LookAssistStats day = daylightWithPrior( 6300, -15 );
    // (a) no renderer to ask
    {
        LookAssistWhiteBalanceRequest request = initialPatchRequest( &day, scene, 7000, -5 );
        request.renderBalance = LookAssistRenderBalanceFn();
        LookAssistPreset preset = presetForLookAssistScene( LookAssistScene::Shade, day );
        const LookAssistWhiteBalanceResolution r = resolveLookAssistWhiteBalance( request, scene.solver(), &preset );
        ASSERT_TRUE( r.initialPatchRefused );
        ASSERT_FALSE( r.autoValid );
        expectMastersBalance( r, day, 6000, 0 );
    }
    // (b) the narrowing switch is off: master's analysis everywhere, an initial patch included
    {
        LookAssistWhiteBalanceRequest request = initialPatchRequest( &day, scene, 7000, -5 );
        request.refineWithoutPatch = false;
        scene.renders = 0;
        LookAssistPreset preset = presetForLookAssistScene( LookAssistScene::Shade, day );
        const LookAssistWhiteBalanceResolution r = resolveLookAssistWhiteBalance( request, scene.solver(), &preset );
        ASSERT_TRUE( r.initialPatchRefused );
        ASSERT_EQ( 0, scene.renders );
        expectMastersBalance( r, day, 6000, 0 );
    }
    // (c) a renderer that fails
    {
        LookAssistWhiteBalanceRequest request = initialPatchRequest( &day, scene, 7000, -5 );
        request.renderBalance = []( double, int, int, LookAssistRenderedPicture * ) { return false; };
        LookAssistPreset preset = presetForLookAssistScene( LookAssistScene::Shade, day );
        const LookAssistWhiteBalanceResolution r = resolveLookAssistWhiteBalance( request, scene.solver(), &preset );
        ASSERT_TRUE( r.initialPatchRefused );
        expectMastersBalance( r, day, 6000, 0 );
    }
    // (d) no recorded as-shot balance: there is no as-shot base picture to judge the surface in
    {
        const LookAssistStats noPrior = [] { LookAssistStats s = daylightFixture(); lookAssistSetAsShotWhiteBalance( &s, false, 6000, 0 ); return s; }();
        LookAssistWhiteBalanceRequest request = initialPatchRequest( &noPrior, scene, 7000, -5 );
        LookAssistPreset preset = presetForLookAssistScene( LookAssistScene::Shade, noPrior );
        const LookAssistWhiteBalanceResolution r = resolveLookAssistWhiteBalance( request, scene.solver(), &preset );
        ASSERT_TRUE( r.initialPatchRefused );
        expectMastersBalance( r, noPrior, 6000, 0 );
    }
    // (e) the patch is not a pixel of the picture the renderer returns (a different thumbnail geometry)
    {
        LookAssistWhiteBalanceRequest request = initialPatchRequest( &day, scene, 7000, -5 );
        request.patch.thumbnailX = scene.width + 3;
        LookAssistPreset preset = presetForLookAssistScene( LookAssistScene::Shade, day );
        const LookAssistWhiteBalanceResolution r = resolveLookAssistWhiteBalance( request, scene.solver(), &preset );
        ASSERT_TRUE( r.initialPatchRefused );
        expectMastersBalance( r, day, 6000, 0 );
        request.patch.thumbnailX = 0;   // inside the picture, but rawX does not map from it
        request.patch.rawX = 5;
        preset = presetForLookAssistScene( LookAssistScene::Shade, day );
        ASSERT_TRUE( resolveLookAssistWhiteBalance( request, scene.solver(), &preset ).initialPatchRefused );
    }
}

TEST(LookAssistScene, TheInitialPatchGateLeavesEveryOtherPathAsItWas)
{
    DeckScene scene;
    // A RAW-thumbnail patch (not solved on the processed picture) is damped as before: nothing is rendered for it.
    {
        const LookAssistStats day = daylightWithPrior( 6300, -15 );
        LookAssistWhiteBalanceRequest request = initialPatchRequest( &day, scene, 7000, -5 );
        request.solvedOnProcessedPicture = false;
        scene.renders = 0;
        LookAssistPreset preset = presetForLookAssistScene( LookAssistScene::Shade, day );
        const LookAssistWhiteBalanceResolution r = resolveLookAssistWhiteBalance( request, scene.solver(), &preset );
        ASSERT_FALSE( r.initialPatchChecked );
        ASSERT_EQ( 0, scene.renders );
        ASSERT_TRUE( r.autoValid );
        ASSERT_TRUE( r.source == QStringLiteral("raw-neutral-patch") );
    }
    // Night / not corroborated daylight: master's own damped solve, no guard, nothing rendered.
    {
        LookAssistStats master = daylightWithPrior( 6300, -15 );
        master.daylightPictureEvidence = false;
        const LookAssistScene masterScene = classifyLookAssistScene( master );
        LookAssistWhiteBalanceRequest request = initialPatchRequest( &master, scene, 7000, -5 );
        request.scene = masterScene;
        scene.renders = 0;
        LookAssistPreset preset = presetForLookAssistScene( masterScene, master );
        const LookAssistWhiteBalanceResolution r = resolveLookAssistWhiteBalance( request, scene.solver(), &preset );
        ASSERT_FALSE( r.initialPatchChecked );
        ASSERT_EQ( 0, scene.renders );
        ASSERT_TRUE( r.autoValid );
        ASSERT_TRUE( r.source == QStringLiteral("processed-neutral-patch") );
        ASSERT_TRUE( r.damping < 0.999 || r.decision == QStringLiteral("accepted") );
    }
    // A patch the existing guards already reject (a pale-blue surface) still goes on to the refinement, as in #222.
    {
        DeckScene pool;
        pool.hasDeck = false;
        pool.hasBlueSurface = true;
        const LookAssistStats day = daylightWithPrior( 6000, 0 );
        LookAssistWhiteBalanceRequest request = initialPatchRequest( &day, pool, 12000, -60 );
        request.patch.valid = true;   // whatever the search found, it is on the pale-blue surface
        request.patch.thumbnailX = 60; request.patch.thumbnailY = 10;
        request.patch.rawX = 60 * pool.downscale + pool.downscale / 2;
        request.patch.rawY = 10 * pool.downscale + pool.downscale / 2;
        request.patch.luma = 180.0; request.patch.chroma = 32.0; request.patch.blueAmberAxis = 32.0;
        LookAssistPreset preset = presetForLookAssistScene( LookAssistScene::Shade, day );
        const LookAssistWhiteBalanceResolution r = resolveLookAssistWhiteBalance( request, pool.solver(), &preset );
        ASSERT_FALSE( r.initialPatchChecked );   // never "stable": the existing guard answered first
        ASSERT_TRUE( r.refineAttempted );
        ASSERT_FALSE( r.initialPatchRefused );
    }
}

TEST(LookAssistScene, BothConsumersTakeMastersPassForARefusedInitialPatch)
{
    // The consumers need no second branch: a refused initial patch reports legacyBalance, which both of them
    // already turn into the master pass (the clip re-analysed with the recorded-exposure hypothesis off).
    const QString applier = readRepoFile( QStringLiteral("src/batch/ReceiptApplier.cpp") );
    const QString window = readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") );
    ASSERT_TRUE( window.contains( QStringLiteral("if( wb.legacyBalance && !s_lookAssistMasterScenePass )") ) );
    ASSERT_TRUE( applier.contains( QStringLiteral("if( wb.legacyBalance && !masterScenePass )") ) );
    // The decision lives once, in the shared module (the consumers never judge a patch themselves).
    const QString analysis = readRepoFile( QStringLiteral("src/batch/LookAssistAnalysis.cpp") );
    ASSERT_EQ( 1, analysis.count( QStringLiteral("initialDaylightPatchIsVerified( request,") ) );
    for( const QString &source : { applier, window } )
    {
        ASSERT_FALSE( source.contains( QStringLiteral("initialDaylightPatchIsVerified(") ) );
        ASSERT_TRUE( source.contains( QStringLiteral("resolveLookAssistWhiteBalance(") ) );
    }
    // The async worker still passes no renderer, because a corroborated daylight scene never reaches it.
    ASSERT_TRUE( window.contains( QStringLiteral("lookAssistIsDaylightScene( stats, scene ) || s_lookAssistMasterScenePass") ) );
}

TEST(LookAssistScene, TheNarrowingSwitchIsTheOnlyGateInFrontOfTheRefinement)
{
    // The hub's pre-committed narrowing exit: one constant (and an environment variable that can only turn it
    // off). This pins that it is on and that nothing else gates the refinement (the analysis reads it in one
    // function; the consumers' requests take it from there).
    ASSERT_TRUE( kLookAssistRefineDaylightWithoutPatch );
    const QString analysis = readRepoFile( QStringLiteral("src/batch/LookAssistAnalysis.cpp") );
    ASSERT_EQ( 1, analysis.count( QStringLiteral("kLookAssistRefineDaylightWithoutPatch") ) );
    ASSERT_EQ( 1, analysis.count( QStringLiteral("MLVAPP_LOOK_ASSIST_REFINE_DAYLIGHT") ) );
    const QString window = readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") );
    // The consumers never name the switch: the request carries it (default: the function).
    ASSERT_EQ( 0, window.count( QStringLiteral("kLookAssistRefineDaylightWithoutPatch") ) );
    ASSERT_EQ( 0, window.count( QStringLiteral("lookAssistRefineDaylightWithoutPatchEnabled()") ) );
    const QString applier = readRepoFile( QStringLiteral("src/batch/ReceiptApplier.cpp") );
    ASSERT_EQ( 0, applier.count( QStringLiteral("kLookAssistRefineDaylightWithoutPatch") ) );
    // A clip that acquired nothing is re-analysed as MASTER analyses it (scene, exposure, colour source,
    // balance and -- GUI -- post-balance walk), in both consumers, and nowhere else.
    ASSERT_TRUE( window.contains( QStringLiteral("if( wb.legacyBalance && !s_lookAssistMasterScenePass )") ) );
    ASSERT_TRUE( window.contains( QStringLiteral("s_lookAssistMasterScenePass ? LookAssistRenderFn() : LookAssistRenderFn( renderProcessed )") ) );
    ASSERT_TRUE( applier.contains( QStringLiteral("if( wb.legacyBalance && !masterScenePass )") ) );
    ASSERT_TRUE( applier.contains( QStringLiteral("masterScenePass ? LookAssistRenderFn() : LookAssistRenderFn( renderProcessed )") ) );
    // The GUI's post-balance walk itself is untouched: a daylight scene is not walked, the master pass is not daylight.
    ASSERT_TRUE( window.contains( QStringLiteral("!daylightScene && ( !autoWhiteBalanceValid || useProcessedColorStats )") ) );
}

TEST(LookAssistScene, EveryConsumerReachesTheRefinementThroughTheOneDecision)
{
    // GUI sync and headless hand the shared decision a renderer (one definition, ReceiptApplier); the GUI's
    // async worker never renders -- a corroborated daylight scene is sent down the synchronous path BEFORE the
    // async dispatch, so sync and async cannot disagree. (Measured: the worker's isolated render is a different
    // picture from the live one, 25 against 62 on the same look.)
    const QString applier = readRepoFile( QStringLiteral("src/batch/ReceiptApplier.cpp") );
    const QString window = readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") );
    ASSERT_FALSE( applier.isEmpty() );
    ASSERT_FALSE( window.isEmpty() );
    ASSERT_TRUE( applier.contains( QStringLiteral("wbRequest.renderBalance = lookAssistBalanceRenderer(") ) );
    ASSERT_TRUE( window.contains( QStringLiteral("wbRequest.renderBalance = renderOnAnalysisWorker( ReceiptApplier::lookAssistBalanceRenderer(") ) );
    ASSERT_EQ( 1, window.count( QStringLiteral("wbRequest.renderBalance =") ) );   // sync only
    const int guard = window.indexOf( QStringLiteral("const bool daylightNeedsLivePicture") );
    const int dispatch = window.indexOf( QStringLiteral("if( !s_syncMode && !daylightNeedsLivePicture && !tungstenNeedsLivePicture )") );
    ASSERT_TRUE( guard > 0 );
    ASSERT_TRUE( dispatch > guard );
    const int worker = window.indexOf( QStringLiteral("std::thread([this,"), dispatch );
    const int workerEnd = window.indexOf( QStringLiteral("}).detach();"), worker );
    ASSERT_TRUE( worker > dispatch && workerEnd > worker );
    ASSERT_FALSE( window.mid( worker, workerEnd - worker ).contains( QStringLiteral("renderBalance") ) );
    ASSERT_FALSE( window.mid( worker, workerEnd - worker ).contains( QStringLiteral("lookAssistBalanceRenderer") ) );
}

// ---- LOOK-ASSIST-DISPLAY-METER-ALL-SCALES-1: one exposure decision at every playback scale ----

TEST(LookAssistDisplayMeterWiring, TheGuiRunsTheMeterAtEveryPlaybackScaleThroughTheSharedFunction)
{
    // d34da2b1 ran the display-space meter only at x2 (effectivePlaybackScaleFactorForRequest() == 2), so a
    // flat-floor dual-ISO clip got the display-metered exposure at x2 and the floor-metered p95 cap (under-
    // exposed) at x1/x3/x4. The meter reads no playback state, so the gate had nothing to protect: removing it
    // must not come back. MainWindow.cpp is not linked into console_tests, so this reads the source as text.
    const QString window = readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") );
    ASSERT_FALSE( window.isEmpty() );
    const int meterAt = window.indexOf( QStringLiteral("LookAssistStats displayStatsUi;") );
    const int meterEnd = window.indexOf( QStringLiteral("// [WB-TRACE] env-gated"), meterAt );
    ASSERT_TRUE( meterAt > 0 );
    ASSERT_TRUE( meterEnd > meterAt );
    const QString meter = window.mid( meterAt, meterEnd - meterAt );
    ASSERT_TRUE( meter.contains( QStringLiteral("displayStatsValidUi = ReceiptApplier::lookAssistDisplayMeter(") ) );
    // the analysis scale is the RAW-size downscale, not anything the viewport plays at
    ASSERT_TRUE( meter.contains( QStringLiteral("analysisFrame,\n                downscaleFactor,") )
              || meter.contains( QStringLiteral("analysisFrame,\r\n                downscaleFactor,") ) );
    // no scale gate of any spelling in front of it
    ASSERT_FALSE( meter.contains( QStringLiteral("PlaybackScale") ) );
    ASSERT_FALSE( meter.contains( QStringLiteral("playback_scale") ) );
    ASSERT_FALSE( meter.contains( QStringLiteral("== 2") ) );
    ASSERT_FALSE( meter.contains( QStringLiteral("useDisplayMeterExposureUi") ) );
    ASSERT_FALSE( window.contains( QStringLiteral("useDisplayMeterExposureUi") ) );
    // both preset consumers (async worker and sync fallback) get the metered stats, and so does the measure-only
    // window-lit check (LOOK-ASSIST-WINDOW-LIT-INTERIOR-1) on its copied preset
    ASSERT_EQ( 3, window.count( QStringLiteral("displayStatsValidUi ? &displayStatsUi : nullptr") ) );
    // the colour pictures stay judged at the scene's own lift, not at the metered exposure the daylight patch gates were
    // never calibrated at (measured: at the metered exposure the tracked daylight clips fell back to the night path)
    ASSERT_TRUE( window.contains( QStringLiteral("wbRequest.analysisExposure = presetForLookAssistScene( scene, stats, nullptr, nullptr, flavorForTheWalk ).exposure;") ) );
}

// ---------------------------------------------------------------------------------------------------------------
// LOOK-ASSIST-DIAG-LOGGING-1: the decisions that change the picture leave their inputs in the log. Observation only.
// ---------------------------------------------------------------------------------------------------------------
namespace
{

// The recorded-exposure-bright flat floor of the tracked fixture, resolved with a render callback that answers `luma`
// (< 0: the callback fails). Returns the stats AFTER resolveLookAssistScene, as the consumers log them.
LookAssistStats resolvedFlatFloor( const LookAssistStats &raw, int luma, int *renders = nullptr )
{
    LookAssistStats s = raw;
    int count = 0;
    resolveLookAssistScene( &s, [&]( double, LookAssistStats *out ) {
        ++count;
        if( luma < 0 ) return false;
        *out = renderedPicture( 64, 64, [luma]( int x, int y ) { return luma < 0 ? 0 : luma + ( x + 2 * y ) % 24; } );
        return true; } );
    if( renders ) *renders = count;
    return s;
}

QString evText( double iso, double shutterUs, double apertureX100 )
{
    double ev100 = 0.0;
    lookAssistSceneEv100( iso, shutterUs, apertureX100, &ev100 );
    return QString::number( floor( ev100 * 1000.0 ) / 1000.0, 'f', 3 );
}

// The keys of a "k=v k=v ..." field string, in order.
QStringList fieldKeys( const QString &fields )
{
    QStringList keys;
    for( const QString &token : fields.split( QLatin1Char(' '), Qt::SkipEmptyParts ) )
        keys << token.section( QLatin1Char('='), 0, 0 );
    return keys;
}

const QStringList kDecisionFieldKeys = {
    QStringLiteral("has_ev100"), QStringLiteral("ev100"), QStringLiteral("daylight_gate"), QStringLiteral("post_walk_ran"),
    QStringLiteral("post_walk_branch"), QStringLiteral("post_walk_recovery"), QStringLiteral("display_meter_ran"),
    QStringLiteral("playback_scale"), QStringLiteral("ev100_bound"), QStringLiteral("ev100_source"),
    QStringLiteral("surface_search"), QStringLiteral("surface_search_balance") };

} // namespace

TEST(LookAssistScene, DecisionLogNamesTheDaylightGateAndTheExposureInputs)
{
    // (a) The tracked daylight fixture: exposure bright, flat floor, legacy night, the rendered picture corroborates.
    int renders = 0;
    const LookAssistStats daylight = resolvedFlatFloor( withEv( fixtureRawStats(), 100, 465, 560 ), 70, &renders );
    ASSERT_EQ( 1, renders );
    ASSERT_TRUE( daylight.daylightPictureEvidence );
    LookAssistDecisionTrace asked;
    asked.pictureEvidenceAsked = true;
    ASSERT_TRUE( lookAssistDecisionLogFields( daylight, asked )
                 == QStringLiteral("has_ev100=1 ev100=%1 daylight_gate=pass post_walk_ran=0 post_walk_branch=none "
                                   "post_walk_recovery=NA display_meter_ran=0 playback_scale=NA ev100_bound=NA "
                                   "ev100_source=recorded surface_search=not-run surface_search_balance=NA")
                        .arg( evText( 100, 465, 560 ) ) );
    ASSERT_TRUE( evText( 100, 465, 560 ).startsWith( QStringLiteral("16.") ) );

    // (b) No exposure block: has_ev100=0, the EV is NA, the first conjunct is what failed, and no picture was rendered.
    const LookAssistStats noMeta = resolvedFlatFloor( fixtureRawStats(), 70, &renders );
    ASSERT_EQ( 0, renders );
    ASSERT_TRUE( lookAssistDecisionLogFields( noMeta, asked )
                 == QStringLiteral("has_ev100=0 ev100=NA daylight_gate=exposure post_walk_ran=0 post_walk_branch=none "
                                   "post_walk_recovery=NA display_meter_ran=0 playback_scale=NA ev100_bound=NA "
                                   "ev100_source=none surface_search=not-run surface_search_balance=NA") );

    // ND-filter daylight (EV100 8.6): the metadata is there, it is just not daylight-bright -> the same gate.
    const LookAssistStats nd = resolvedFlatFloor( withEv( fixtureRawStats(), 100, 20000, 280 ), 70, &renders );
    ASSERT_EQ( 0, renders );
    ASSERT_TRUE( lookAssistDecisionLogFields( nd, asked ).startsWith(
        QStringLiteral("has_ev100=1 ev100=%1 daylight_gate=exposure ").arg( evText( 100, 20000, 280 ) ) ) );
    ASSERT_TRUE( evText( 100, 20000, 280 ).startsWith( QStringLiteral("8.") ) );

    // Exposure bright but the RAW thumbnail is usable (not a flat floor): the second conjunct.
    const LookAssistStats usable = resolvedFlatFloor( withEv( analyzeFrame( 64, 64, []( int x, int ) {
        return std::vector<int>{ 20 + x / 2, 20 + x / 2, 20 + x / 2 }; } ), 100, 465, 560 ), 70, &renders );
    ASSERT_EQ( 0, renders );
    ASSERT_TRUE( lookAssistDecisionLogFields( usable, asked ).contains( QStringLiteral("daylight_gate=flatfloor ") ) );

    // Exposure bright, flat floor, but the legacy verdict is neither night nor artificial lights (a bright flat floor
    // reads shade): the third conjunct.
    LookAssistStats brightFloor = fixtureRawStats();
    brightFloor.median = 64; brightFloor.p05 = 60; brightFloor.p95 = 68; brightFloor.p99 = 69;
    brightFloor.dynamicRange = 8; brightFloor.medianR = brightFloor.medianG = brightFloor.medianB = 64;
    brightFloor = withEv( brightFloor, 100, 465, 560 );
    ASSERT_TRUE( lookAssistIsFlatFloorRawThumbnail( brightFloor ) );
    ASSERT_TRUE( classifyLookAssistScene( brightFloor ) == LookAssistScene::Shade );
    const LookAssistStats legacyShade = resolvedFlatFloor( brightFloor, 70, &renders );
    ASSERT_EQ( 0, renders );
    ASSERT_TRUE( lookAssistDecisionLogFields( legacyShade, asked ).contains( QStringLiteral("daylight_gate=legacy ") ) );

    // Every non-picture conjunct held and the picture said no (a dark field), or could not say (the render failed):
    // the last conjunct. With no picture asked for (the master pass) it is n/a, not "picture".
    const LookAssistStats darkField = resolvedFlatFloor( withEv( fixtureRawStats(), 100, 465, 560 ), 8, &renders );
    ASSERT_EQ( 1, renders );
    ASSERT_FALSE( darkField.daylightPictureEvidence );
    ASSERT_TRUE( lookAssistDecisionLogFields( darkField, asked ).contains( QStringLiteral("daylight_gate=picture ") ) );
    const LookAssistStats failedRender = resolvedFlatFloor( withEv( fixtureRawStats(), 100, 465, 560 ), -1, &renders );
    ASSERT_EQ( 1, renders );
    ASSERT_TRUE( lookAssistDecisionLogFields( failedRender, asked ).contains( QStringLiteral("daylight_gate=picture ") ) );
    LookAssistStats masterPass = withEv( fixtureRawStats(), 100, 465, 560 );
    resolveLookAssistScene( &masterPass, LookAssistRenderFn() );
    LookAssistDecisionTrace notAsked;   // the default trace is the master pass / headless one
    ASSERT_TRUE( lookAssistDecisionLogFields( masterPass, notAsked ).contains( QStringLiteral("daylight_gate=n/a ") ) );
    // ... while an earlier failing conjunct is still named in the master pass.
    ASSERT_TRUE( lookAssistDecisionLogFields( noMeta, notAsked ).contains( QStringLiteral("daylight_gate=exposure ") ) );
}

TEST(LookAssistScene, DecisionLogRecordsThePostBalanceWalkAndTheDisplayMeter)
{
    // (c) A flat-floor NIGHT verdict (the M16 case: no metadata, exposure gate failed) with the GUI's walk run.
    const LookAssistStats night = resolvedFlatFloor( fixtureRawStats(), 70 );
    ASSERT_TRUE( classifyLookAssistScene( night ) == LookAssistScene::Night );
    LookAssistDecisionTrace trace;
    trace.pictureEvidenceAsked = true;
    trace.playbackScaleFactor = 4;           // the owner legs force scale 4: the display meter runs there too
    trace.displayMeterRan = true;

    // walk entered, nothing moved
    trace.postWalkRan = true;
    ASSERT_TRUE( lookAssistDecisionLogFields( night, trace )
                 == QStringLiteral("has_ev100=0 ev100=NA daylight_gate=exposure post_walk_ran=1 post_walk_branch=none "
                                   "post_walk_recovery=NA display_meter_ran=1 playback_scale=4 ev100_bound=NA "
                                   "ev100_source=none surface_search=not-run surface_search_balance=NA") );
    // the step loop moved it
    trace.postWalkBranch = LookAssistPostWalkBranch::Steps;
    ASSERT_TRUE( lookAssistDecisionLogFields( night, trace ).contains(
        QStringLiteral("post_walk_ran=1 post_walk_branch=steps post_walk_recovery=NA ") ) );
    // the green-artifact cleanup raised the tint
    trace.postWalkBranch = LookAssistPostWalkBranch::Cleanup;
    ASSERT_TRUE( lookAssistDecisionLogFields( night, trace ).contains(
        QStringLiteral("post_walk_ran=1 post_walk_branch=cleanup post_walk_recovery=NA ") ) );
    // the warning-recovery table settled on a pair (the M16 clip: 250 / 22)
    trace.postWalkBranch = LookAssistPostWalkBranch::Recovery;
    trace.recoveryTemperatureDelta = 250;
    trace.recoveryTintDelta = 22;
    ASSERT_TRUE( lookAssistDecisionLogFields( night, trace ).contains(
        QStringLiteral("post_walk_ran=1 post_walk_branch=recovery post_walk_recovery=250/22 display_meter_ran=1 playback_scale=4") ) );
    trace.recoveryTemperatureDelta = -500;
    trace.recoveryTintDelta = -35;
    ASSERT_TRUE( lookAssistDecisionLogFields( night, trace ).contains( QStringLiteral("post_walk_recovery=-500/-35 ") ) );
    // a stale pair is never printed for another branch
    trace.postWalkBranch = LookAssistPostWalkBranch::Steps;
    ASSERT_TRUE( lookAssistDecisionLogFields( night, trace ).contains( QStringLiteral("post_walk_recovery=NA ") ) );

    // the display meter ran at scale 2
    LookAssistDecisionTrace metered;
    metered.displayMeterRan = true;
    metered.playbackScaleFactor = 2;
    ASSERT_TRUE( lookAssistDecisionLogFields( night, metered ).contains(
        QStringLiteral("display_meter_ran=1 playback_scale=2 ev100_bound=") ) );
    // ... the meter runs at EVERY scale (LOOK-ASSIST-DISPLAY-METER-ALL-SCALES-1): a run at a scale other than 2
    // reads display_meter_ran=1 and names its own scale, never 0 and never 2
    for( const int scale : { 1, 3, 4, 8 } )
    {
        LookAssistDecisionTrace atScale;
        atScale.displayMeterRan = true;
        atScale.playbackScaleFactor = scale;
        ASSERT_TRUE( lookAssistDecisionLogFields( night, atScale ).contains(
            QStringLiteral("display_meter_ran=1 playback_scale=%1 ev100_bound=").arg( scale ) ) );
    }
    // ... and the flag stays 0 only when the meter produced no samples (or in no-playback batch: scale NA)
    metered.displayMeterRan = false;
    metered.playbackScaleFactor = 1;
    ASSERT_TRUE( lookAssistDecisionLogFields( night, metered ).contains(
        QStringLiteral("display_meter_ran=0 playback_scale=1 ev100_bound=") ) );
    LookAssistDecisionTrace batch;
    batch.displayMeterRan = true;
    ASSERT_TRUE( lookAssistDecisionLogFields( night, batch ).contains(
        QStringLiteral("display_meter_ran=1 playback_scale=NA ev100_bound=") ) );
}

namespace {

// The walk's bookkeeping exactly as MainWindow drives it: steps, then cleanup, then the recovery table.
// stepsMoved / cleanupRaised say whether that branch changed the balance; recoveryAdopted whether the table adopted a
// candidate (recoveryT / recoveryS is the pair the table would have adopted, or the pair left in place).
QString walkFields( bool stepsMoved, bool cleanupRaised, bool recoveryEntered, bool recoveryAdopted,
                    int recoveryT = 250, int recoveryS = 22 )
{
    LookAssistDecisionTrace trace;
    trace.postWalkRan = true;
    lookAssistTraceWalkSteps( &trace, stepsMoved );
    if( cleanupRaised ) lookAssistTraceWalkCleanup( &trace );
    if( recoveryEntered ) lookAssistTraceWalkRecovery( &trace, recoveryAdopted, recoveryT, recoveryS );
    return lookAssistDecisionLogFields( LookAssistStats(), trace );
}

} // namespace

TEST(LookAssistScene, WalkTraceRecordsOnlyTheBranchThatChangedTheBalance)
{
    // The GUI walk calls these same helpers (the wiring test pins that), so this is the walk's branch/pair logic.
    // no change at all
    ASSERT_TRUE( walkFields( false, false, false, false ).contains(
        QStringLiteral("post_walk_ran=1 post_walk_branch=none post_walk_recovery=NA ") ) );
    // steps only
    ASSERT_TRUE( walkFields( true, false, false, false ).contains(
        QStringLiteral("post_walk_branch=steps post_walk_recovery=NA ") ) );
    // steps then the green-artifact cleanup: cleanup is the last branch that changed the balance
    ASSERT_TRUE( walkFields( true, true, false, false ).contains(
        QStringLiteral("post_walk_branch=cleanup post_walk_recovery=NA ") ) );
    // cleanup without a step that moved
    ASSERT_TRUE( walkFields( false, true, false, false ).contains(
        QStringLiteral("post_walk_branch=cleanup post_walk_recovery=NA ") ) );
    // the recovery table ADOPTED a candidate: recovery and that pair, over steps and cleanup
    ASSERT_TRUE( walkFields( true, true, true, true, 250, 22 ).contains(
        QStringLiteral("post_walk_branch=recovery post_walk_recovery=250/22 ") ) );
    ASSERT_TRUE( walkFields( false, false, true, true, -500, -35 ).contains(
        QStringLiteral("post_walk_branch=recovery post_walk_recovery=-500/-35 ") ) );

    // The table was ENTERED but adopted nothing: whatever the walk had before stands, and the (steps/cleanup) pair is
    // not reported as the table's, even when it equals one of the table's own entries.
    ASSERT_TRUE( walkFields( true, false, true, false, 250, 22 ).contains(
        QStringLiteral("post_walk_branch=steps post_walk_recovery=NA ") ) );
    ASSERT_TRUE( walkFields( true, true, true, false, 250, 22 ).contains(
        QStringLiteral("post_walk_branch=cleanup post_walk_recovery=NA ") ) );
    ASSERT_TRUE( walkFields( false, false, true, false, 300, 12 ).contains(
        QStringLiteral("post_walk_branch=none post_walk_recovery=NA ") ) );
    ASSERT_FALSE( walkFields( true, true, true, false, 250, 22 ).contains( QStringLiteral("branch=recovery") ) );
    ASSERT_FALSE( walkFields( true, true, true, false, 250, 22 ).contains( QStringLiteral("recovery=250/22") ) );

    // A null trace is a no-op, not a crash (the formatter's own callers always pass one).
    lookAssistTraceWalkSteps( nullptr, true );
    lookAssistTraceWalkCleanup( nullptr );
    lookAssistTraceWalkRecovery( nullptr, true, 1, 2 );
}

TEST(LookAssistScene, Ev100IsNeverRoundedAcrossTheDaylightThreshold)
{
    // ISO 100, f/4, 1/128 s (7813 us): EV100 10.9999. Rounded to 2 or 3 decimals it would print 11.0, next to
    // daylight_gate=exposure (the gate sees 10.9999 < 11). The log truncates at three decimals instead.
    LookAssistStats justBelow = withEv( fixtureRawStats(), 100, 7813, 400 );
    ASSERT_TRUE( justBelow.hasSceneEv100 );
    ASSERT_TRUE( justBelow.sceneEv100 < 11.0 && justBelow.sceneEv100 > 10.99 );
    ASSERT_FALSE( lookAssistExposureIsDaylightBright( justBelow ) );
    LookAssistDecisionTrace trace;
    const QString below = lookAssistDecisionLogFields( justBelow, trace );
    ASSERT_TRUE( below.contains( QStringLiteral("ev100=10.999 daylight_gate=exposure ") ) );
    // At and above the threshold the printed value never reads below 11 while the gate says bright (and vice versa).
    for( double shutterUs : { 31250.0, 31249.0, 31251.0, 7813.0, 7812.0 } )
    {
        const LookAssistStats s = withEv( fixtureRawStats(), 100, shutterUs, shutterUs > 10000 ? 800 : 400 );
        const QString text = lookAssistDecisionLogFields( s, trace ).section( QLatin1Char(' '), 1, 1 );
        const bool printedAtLeast11 = text.startsWith( QStringLiteral("ev100=11.") );
        ASSERT_TRUE( printedAtLeast11 == lookAssistExposureIsDaylightBright( s ) );
    }
}

TEST(LookAssistScene, DecisionLogFieldsAreTheseTwelveInThisOrder)
{
    // Dropping, renaming or reordering any field fails here (and the exact-string tests above).
    LookAssistDecisionTrace trace;
    trace.postWalkRan = true;
    trace.postWalkBranch = LookAssistPostWalkBranch::Recovery;
    trace.displayMeterRan = true;
    trace.playbackScaleFactor = 2;
    for( const LookAssistStats &s : { fixtureRawStats(), daylightFixture() } )
    {
        const QString fields = lookAssistDecisionLogFields( s, trace );
        ASSERT_TRUE( fieldKeys( fields ) == kDecisionFieldKeys );
        ASSERT_FALSE( fields.startsWith( QLatin1Char(' ') ) );   // the caller owns the separator
        ASSERT_FALSE( fields.endsWith( QLatin1Char(' ') ) );
    }
}

TEST(LookAssistScene, TheGateHelperIsTheDecisionNotACopyOfIt)
{
    // lookAssistDaylightNeedsPictureEvidence is now built on lookAssistDaylightGate. Prove it is the same boolean as
    // the conjunction it replaced (verbatim below) over every combination of the four inputs.
    const auto previous = []( const LookAssistStats &s, LookAssistScene legacy ) {
        return !s.daylightPictureEvidence
            && lookAssistExposureIsDaylightBright( s )
            && lookAssistIsFlatFloorRawThumbnail( s )
            && ( legacy == LookAssistScene::Night || legacy == LookAssistScene::ArtificialLights ); };

    LookAssistStats usable = analyzeFrame( 64, 64, []( int x, int ) {
        return std::vector<int>{ 20 + x / 2, 20 + x / 2, 20 + x / 2 }; } );
    const LookAssistStats thumbnails[] = { fixtureRawStats(), usable };
    const double isos[] = { 0.0, 100.0, 1600.0 };
    const double shutters[] = { 0.0, 465.0, 20000.0 };
    const LookAssistScene scenes[] = { LookAssistScene::Night, LookAssistScene::ArtificialLights,
                                       LookAssistScene::Shade, LookAssistScene::BrightSun };
    int combinations = 0;
    for( const LookAssistStats &thumbnail : thumbnails )
        for( double iso : isos )
            for( double shutter : shutters )
                for( bool evidence : { false, true } )
                    for( LookAssistScene legacy : scenes )
                    {
                        LookAssistStats s = withEv( thumbnail, iso, shutter, 560 );
                        s.daylightPictureEvidence = evidence;
                        ASSERT_TRUE( lookAssistDaylightNeedsPictureEvidence( s, legacy ) == previous( s, legacy ) );
                        // The named gate agrees: Open exactly when only the picture is left to decide.
                        ASSERT_TRUE( ( lookAssistDaylightGate( s, legacy ) == LookAssistDaylightGate::Open )
                                     == ( lookAssistExposureIsDaylightBright( s ) && lookAssistIsFlatFloorRawThumbnail( s )
                                          && ( legacy == LookAssistScene::Night || legacy == LookAssistScene::ArtificialLights ) ) );
                        ++combinations;
                    }
    ASSERT_EQ( 2 * 3 * 3 * 2 * 4, combinations );
}

TEST(LookAssistScene, BothConsumersAppendTheDecisionFieldsAndChangeNothingElse)
{
    const QString applier = readRepoFile( QStringLiteral("src/batch/ReceiptApplier.cpp") );
    const QString window = readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") );
    ASSERT_FALSE( applier.isEmpty() );
    ASSERT_FALSE( window.isEmpty() );

    // GUI: the result line keeps every existing field in its order and gains the shared fields at the very end.
    const QString guiPrefix = QStringLiteral(
        "analysis=raw scene=%1 median=%2 p05=%3 p95=%4 p99=%5 clip_low=%6 clip_high=%7 balance_samples=%8 preset_exp=%9 "
        "preset_contrast=%10 preset_pivot=%11 preset_shadows=%12 preset_highlights=%13 preset_vibrance=%14 "
        "preset_temp_delta=%15 preset_tint_delta=%16 final_temp=%17 final_tint=%18 thumb=%19x%20 downscale=%21 "
        "color_thumb=%22x%23 color_downscale=%24 frame=%25 last_serial=%26 last_frame=%27 next_serial=%28 %29 flavor=%30\")");
    ASSERT_EQ( 1, window.count( guiPrefix ) );
    ASSERT_EQ( 1, window.count( QStringLiteral("lookAssistDecisionLogFields( stats, decisionTrace )") ) );
    const int guiResult = window.indexOf( QStringLiteral("QStringLiteral(\"look_assist.apply.result\")") );
    ASSERT_TRUE( guiResult > 0 );
    ASSERT_TRUE( window.indexOf( QStringLiteral("lookAssistDecisionLogFields( stats, decisionTrace )"), guiResult ) > guiResult );

    // Headless: the "applied" line keeps its fields and gains the same shared fields at the end.
    ASSERT_EQ( 1, applier.count( QStringLiteral("initialPatchBaseChroma=%37 initialPatchFinalChroma=%38 %39 flavor=%40\\n\"") ) );
    ASSERT_EQ( 1, applier.count( QStringLiteral("lookAssistDecisionLogFields( stats, decisionTrace )") ) );
    ASSERT_TRUE( applier.contains( QStringLiteral("decisionTrace.pictureEvidenceAsked = !masterScenePass;") ) );
    // The headless applier has no walk and no playback scale: it must not claim either. It does run the display meter
    // (LOOK-ASSIST-DISPLAY-METER-ALL-SCALES-1), so it records displayMeterRan with the samples, once.
    ASSERT_FALSE( applier.contains( QStringLiteral("decisionTrace.postWalk") ) );
    ASSERT_FALSE( applier.contains( QStringLiteral("decisionTrace.playbackScaleFactor") ) );
    const int headlessMeter = applier.indexOf( QStringLiteral("const bool displayStatsValid = lookAssistDisplayMeter(") );
    ASSERT_TRUE( headlessMeter > 0 );
    const int headlessRan = applier.indexOf( QStringLiteral("decisionTrace.displayMeterRan = true;"), headlessMeter );
    ASSERT_TRUE( headlessRan > headlessMeter && headlessRan - headlessMeter < 400 );
    ASSERT_EQ( 1, applier.count( QStringLiteral("decisionTrace.displayMeterRan = true;") ) );

    // GUI: each input is recorded where it is decided, and only there.
    ASSERT_TRUE( window.contains( QStringLiteral("decisionTrace.pictureEvidenceAsked = !s_lookAssistMasterScenePass;") ) );
    // The meter has no scale gate (LOOK-ASSIST-DISPLAY-METER-ALL-SCALES-1): the trace carries the real effective scale
    // and display_meter_ran follows the meter's own result, so it reads 1 at every scale the meter produces samples.
    ASSERT_EQ( 1, window.count( QStringLiteral("decisionTrace.playbackScaleFactor = effectivePlaybackScaleFactorForRequest();") ) );
    ASSERT_FALSE( window.contains( QStringLiteral("displayMeterPlaybackScaleUi") ) );
    const int meterCall = window.indexOf( QStringLiteral("displayStatsValidUi = ReceiptApplier::lookAssistDisplayMeter(") );
    ASSERT_TRUE( meterCall > 0 );
    const int scaleTrace = window.indexOf( QStringLiteral("decisionTrace.playbackScaleFactor = effectivePlaybackScaleFactorForRequest();") );
    ASSERT_TRUE( scaleTrace > 0 && scaleTrace < meterCall );
    const int meterValid = window.indexOf( QStringLiteral("if( displayStatsValidUi )"), meterCall );
    ASSERT_TRUE( meterValid > meterCall );
    const int meterRan = window.indexOf( QStringLiteral("decisionTrace.displayMeterRan = true;"), meterValid );
    ASSERT_TRUE( meterRan > meterValid && meterRan - meterValid < 120 );   // set with the samples, not elsewhere
    ASSERT_EQ( 1, window.count( QStringLiteral("decisionTrace.displayMeterRan = true;") ) );
    const int walk = window.indexOf( QStringLiteral("if( refinePostBalance )") );
    ASSERT_TRUE( walk > 0 );
    const int walkRan = window.indexOf( QStringLiteral("decisionTrace.postWalkRan = true;"), walk );
    const int walkSteps = window.indexOf( QStringLiteral("lookAssistTraceWalkSteps( &decisionTrace, adjustedPostBalance );"), walk );
    const int walkCleanup = window.indexOf( QStringLiteral("lookAssistTraceWalkCleanup( &decisionTrace );"), walk );
    const int walkRecovery = window.indexOf( QStringLiteral("lookAssistTraceWalkRecovery( &decisionTrace, recoveryAdopted,"), walk );
    ASSERT_TRUE( walkRan > walk && walkSteps > walkRan && walkCleanup > walkSteps && walkRecovery > walkCleanup );
    ASSERT_EQ( 1, window.count( QStringLiteral("decisionTrace.postWalkRan = true;") ) );
    ASSERT_EQ( 1, window.count( QStringLiteral("lookAssistTraceWalkSteps(") ) );
    ASSERT_EQ( 1, window.count( QStringLiteral("lookAssistTraceWalkCleanup(") ) );
    ASSERT_EQ( 1, window.count( QStringLiteral("lookAssistTraceWalkRecovery(") ) );
    // The branch and the recovery pair are written ONLY through the helpers (whose rules the unit test below pins).
    ASSERT_FALSE( window.contains( QStringLiteral("decisionTrace.postWalkBranch") ) );
    ASSERT_FALSE( window.contains( QStringLiteral("decisionTrace.recoveryTemperatureDelta") ) );
    ASSERT_FALSE( window.contains( QStringLiteral("decisionTrace.recoveryTintDelta") ) );
    // The adoption flag is raised inside the candidate-adoption branch, once, and nowhere else: entering the table
    // is not adopting from it.
    ASSERT_EQ( 1, window.count( QStringLiteral("recoveryAdopted = true;") ) );
    ASSERT_EQ( 1, window.count( QStringLiteral("bool recoveryAdopted = false;") ) );
    const int adoption = window.indexOf( QStringLiteral("if( candidateScore + 1.0 < bestScore )"), walk );
    const int adoptedFlag = window.indexOf( QStringLiteral("recoveryAdopted = true;"), walk );
    ASSERT_TRUE( adoption > walk && adoptedFlag > adoption && adoptedFlag - adoption < 400 );
    ASSERT_TRUE( walkRecovery > adoptedFlag );
    // The walk's own gate and its recovery table are untouched by this card.
    ASSERT_TRUE( window.contains( QStringLiteral("!daylightScene && ( !autoWhiteBalanceValid || useProcessedColorStats )") ) );
    ASSERT_TRUE( window.contains( QStringLiteral("qMakePair( 250, 22 ),") ) );
}

// ---------------------------------------------------------------------------------------------------------------
// LOOK-ASSIST-WINDOW-LIT-INTERIOR-1: a window-lit interior is not night.
// The owner clip (M16-1243): flat-floor RAW thumbnail (median 32), no recorded exposure, night verdict; its processed
// neutral patch (luma 208, chroma 6, B-R +6) solved 9930 K / -33, ACCEPTED undamped, and the night walk then replaced
// it with the 250 / +22 recovery pair (blue-magenta). Synthetic here: the RAW floor is the tracked fixture's, the
// picture is a dark room with a window whose colour follows the white balance under test.
// ---------------------------------------------------------------------------------------------------------------
namespace
{

struct WindowRoom
{
    int neutralKelvin = 9930;     // the balance at which the window surface renders exactly neutral
    int neutralTint = -33;
    int baseKelvin = 6000;        // the receipt's balance the patch picture was rendered at
    int baseTint = 0;
    double baseBlueAmber = 6.0;   // the window surface at the base balance: B-R and G-(R+B)/2 (the logged patch)
    double baseGreen = 1.0;
    int windowLuma = 210;
    // The floor (LOOK-ASSIST-M16-CAST-1 r2): 0 = the dark unlit room every earlier pin was written on. Otherwise a lit floor
    // band (y 36..63, 44 % of the frame) of this luma that answers the balance exactly as the window does, scaled to its
    // luma: lit by the window's own light (wallLitByWindow), or neutral at (wallKelvin, wallTint).
    int wallLuma = 0;
    int wallKelvin = 0;
    int wallTint = 0;
    bool wallLitByWindow = true;
};

const int kRoomW = 96;
const int kRoomH = 64;
const int kRoomDownscale = 3;

// The window surface at a white balance: its casts shrink linearly (in mired / tint) to zero at the neutral balance.
std::vector<int> windowSurface( const WindowRoom &room, int kelvin, int tint )
{
    const double span = 1.0e6 / room.baseKelvin - 1.0e6 / room.neutralKelvin;
    const double moved = 1.0e6 / room.baseKelvin - 1.0e6 / kelvin;
    const double blueAmber = span == 0.0 ? room.baseBlueAmber : room.baseBlueAmber * ( 1.0 - moved / span );
    const int tintSpan = room.neutralTint - room.baseTint;
    const double green = tintSpan == 0 ? room.baseGreen
                                       : room.baseGreen * ( 1.0 - (double)( tint - room.baseTint ) / tintSpan );
    const double l = room.windowLuma;
    return { qBound( 0, (int)qRound( l - blueAmber / 2.0 - green / 3.0 ), 255 ),
             qBound( 0, (int)qRound( l + 2.0 * green / 3.0 ), 255 ),
             qBound( 0, (int)qRound( l + blueAmber / 2.0 - green / 3.0 ), 255 ) };
}

// The lit floor at a white balance: the window's response (B-R per mired, G per tint unit) about the floor's own neutral,
// scaled from the window's luma to the floor's.
std::vector<int> wallSurface( const WindowRoom &room, int kelvin, int tint )
{
    const double span = 1.0e6 / room.baseKelvin - 1.0e6 / room.neutralKelvin;
    const double miredSlope = span == 0.0 ? 0.0 : room.baseBlueAmber / span;
    const int tintSpan = room.neutralTint - room.baseTint;
    const double tintSlope = tintSpan == 0 ? 0.0 : -room.baseGreen / tintSpan;
    const int wallKelvin = room.wallLitByWindow ? room.neutralKelvin : room.wallKelvin;
    const int wallTint = room.wallLitByWindow ? room.neutralTint : room.wallTint;
    const double scale = (double)room.wallLuma / room.windowLuma;
    const double blueAmber = miredSlope * ( 1.0e6 / kelvin - 1.0e6 / wallKelvin ) * scale;
    const double green = tintSlope * ( tint - wallTint ) * scale;
    const double l = room.wallLuma;
    return { qBound( 0, (int)qRound( l - blueAmber / 2.0 - green / 3.0 ), 255 ),
             qBound( 0, (int)qRound( l + 2.0 * green / 3.0 ), 255 ),
             qBound( 0, (int)qRound( l + blueAmber / 2.0 - green / 3.0 ), 255 ) };
}

// The room: luma 6..20 everywhere, a 20 x 20 window (6.5 % of the frame) at x 70..89, y 8..27, and (wallLuma > 0) a lit
// floor at y 36..63.
LookAssistRenderedPicture roomPicture( const WindowRoom &room, int kelvin, int tint )
{
    LookAssistRenderedPicture p;
    p.width = kRoomW;
    p.height = kRoomH;
    p.downscaleFactor = kRoomDownscale;
    p.rgb.resize( (size_t)kRoomW * kRoomH * 3 );
    const std::vector<int> w = windowSurface( room, kelvin, tint );
    const std::vector<int> f = room.wallLuma > 0 ? wallSurface( room, kelvin, tint ) : std::vector<int>();
    for( int y = 0; y < kRoomH; ++y )
        for( int x = 0; x < kRoomW; ++x )
        {
            const bool inWindow = x >= 70 && x < 90 && y >= 8 && y < 28;
            const bool onFloor = room.wallLuma > 0 && y >= 36;
            const int d = 6 + ( x + 2 * y ) % 15;
            unsigned char *px = &p.rgb[( (size_t)y * kRoomW + x ) * 3];
            px[0] = (unsigned char)( inWindow ? w[0] : onFloor ? f[0] : d );
            px[1] = (unsigned char)( inWindow ? w[1] : onFloor ? f[1] : d );
            px[2] = (unsigned char)( inWindow ? w[2] : onFloor ? f[2] : d + 3 );
        }
    p.stats = analyzeLookAssistThumbnail( p.rgb.data(), kRoomW, kRoomH );
    return p;
}

struct WindowLitRun
{
    LookAssistStats stats;
    LookAssistScene scene = LookAssistScene::Night;
    LookAssistStats color;
    LookAssistAutoWhiteBalancePatch patch;
    LookAssistPreset preset;
    LookAssistWhiteBalanceResolution wb;
    LookAssistWindowLitCheck check;
};

enum class Renderer { Room, None, CastAtBase, OtherGeometry, FailsAfterVerification };

// The night path exactly as the consumers run it up to the walk: scene, processed colour, patch search on the patch
// picture, the one white-balance decision with `solved` as the solver's answer, then (applyRule) the window check.
// colorP95 >= 0 replaces the patch picture's p95 (the live rule's lit-picture conjunct reads it).
WindowLitRun runWindowLit( const LookAssistStats &raw, const WindowRoom &room, int solvedKelvin, int solvedTint,
                           bool applyRule = true, bool processedSolve = true, Renderer renderer = Renderer::Room,
                           double colorP95 = -1.0, const LookAssistRenderBalanceFn &displayRenderer = LookAssistRenderBalanceFn() )
{
    WindowLitRun r;
    r.stats = raw;
    r.scene = resolveLookAssistScene( &r.stats, []( double, LookAssistStats *out ) {
        *out = renderedPicture( 8, 8, []( int, int ) { return 8; } ); return true; } );
    const LookAssistRenderedPicture patchPicture = roomPicture( room, room.baseKelvin, room.baseTint );
    r.color = patchPicture.stats;
    if( colorP95 >= 0.0 ) r.color.p95 = colorP95;
    r.patch = findLookAssistAutoWhiteBalancePatch( patchPicture.rgb.data(), kRoomW, kRoomH, kRoomDownscale,
                                                   kRoomW * kRoomDownscale, kRoomH * kRoomDownscale );
    r.preset = presetForLookAssistScene( r.scene, r.stats, &r.color );
    LookAssistWhiteBalanceRequest request;
    request.stats = &r.stats;
    request.scene = r.scene;
    request.patch = r.patch;
    request.solvedOnProcessedPicture = processedSolve;
    request.baseTemperature = room.baseKelvin;
    request.baseTint = room.baseTint;
    request.rawWidth = kRoomW * kRoomDownscale;
    request.rawHeight = kRoomH * kRoomDownscale;
    WindowRoom castRoom = room;
    castRoom.baseBlueAmber = 28.0;
    switch( renderer )
    {
    case Renderer::Room:
        request.renderBalance = [room]( double, int k, int t, LookAssistRenderedPicture *out ) {
            *out = roomPicture( room, k, t ); return true; };
        break;
    case Renderer::CastAtBase:
        request.renderBalance = [castRoom]( double, int k, int t, LookAssistRenderedPicture *out ) {
            *out = roomPicture( castRoom, k, t ); return true; };
        break;
    case Renderer::OtherGeometry:
        request.renderBalance = [room]( double, int k, int t, LookAssistRenderedPicture *out ) {
            *out = roomPicture( room, k, t ); out->downscaleFactor = kRoomDownscale + 1; return true; };
        break;
    case Renderer::FailsAfterVerification:
    {
        // The check's own two renders (base, solution) succeed; every render after them (the search) fails.
        auto calls = std::make_shared<int>( 0 );
        request.renderBalance = [room, calls]( double, int k, int t, LookAssistRenderedPicture *out ) {
            if( ++*calls > 2 ) return false;
            *out = roomPicture( room, k, t ); return true; };
        break;
    }
    case Renderer::None:
        break;
    }
    request.renderDisplayBalance = displayRenderer;
    r.wb = resolveLookAssistWhiteBalance( request, [&]( int, int, int *t, int *s ) { *t = solvedKelvin; *s = solvedTint; },
                                          &r.preset );
    if( applyRule )
        r.check = resolveLookAssistWindowLitInterior( request, r.wb, 1.2, &r.stats, &r.scene, &r.preset, &r.color );
    return r;
}

WindowLitRun masterOf( const WindowRoom &room )
{
    return runWindowLit( fixtureRawStats(), room, 9930, -33, false );
}

bool samePreset( const LookAssistPreset &a, const LookAssistPreset &b )
{
    return a.exposure == b.exposure && a.contrast == b.contrast && a.pivot == b.pivot && a.shadows == b.shadows
        && a.highlights == b.highlights && a.vibrance == b.vibrance && a.temperatureDelta == b.temperatureDelta
        && a.tintDelta == b.tintDelta;
}

// The rule left this run exactly as master leaves it: the same verdict, stats flag, preset and balance.
bool untouched( const WindowLitRun &r, const WindowLitRun &master )
{
    return !r.check.evidence && r.scene == master.scene && !r.stats.windowLitInteriorEvidence
        && samePreset( r.preset, master.preset ) && r.wb.temperature == master.wb.temperature && r.wb.tint == master.wb.tint;
}

} // namespace

TEST(LookAssistScene, AWindowLitInteriorIsNotNightAndKeepsItsOwnNeutralSolve)
{
    const WindowRoom room;
    const WindowLitRun master = runWindowLit( fixtureRawStats(), room, 9930, -33, false );
    // Master up to the walk, as logged for the owner clip: night, a window-bright neutral patch, accepted undamped.
    ASSERT_TRUE( master.scene == LookAssistScene::Night );
    ASSERT_FALSE( master.stats.hasSceneEv100 );
    ASSERT_TRUE( lookAssistIsFloorLiftedNightThumbnail( master.scene, master.stats ) );
    ASSERT_TRUE( master.patch.valid );
    ASSERT_NEAR( 210.0, master.patch.luma, 2.0 );
    ASSERT_NEAR( 6.0, master.patch.chroma, 0.5 );
    ASSERT_TRUE( master.wb.autoValid );
    ASSERT_TRUE( master.wb.decision == QStringLiteral("accepted") );
    ASSERT_TRUE( master.wb.source == QStringLiteral("processed-neutral-patch") );
    ASSERT_EQ( 9930, master.wb.temperature );
    ASSERT_EQ( -33, master.wb.tint );
    ASSERT_FALSE( lookAssistIsDaylightScene( master.stats, master.scene ) );   // master then walks it (blue-magenta)

    const WindowLitRun r = runWindowLit( fixtureRawStats(), room, 9930, -33 );
    ASSERT_TRUE( r.check.candidate );
    ASSERT_TRUE( r.check.evidence );
    ASSERT_TRUE( r.check.reason == QStringLiteral("pass") );
    // Not night: the daylight class, by the window evidence (the exposure still cannot say daylight).
    ASSERT_TRUE( r.stats.windowLitInteriorEvidence );
    ASSERT_FALSE( r.stats.daylightPictureEvidence );
    ASSERT_TRUE( r.scene == LookAssistScene::Shade );
    ASSERT_TRUE( lookAssistSceneIsDaylight( r.stats ) );
    ASSERT_TRUE( lookAssistIsDaylightScene( r.stats, r.scene ) );
    ASSERT_FALSE( lookAssistIsFloorLiftedNightThumbnail( r.scene, r.stats ) );
    // ... so the GUI's night walk does not run (its gate, verbatim: !daylightScene && ...).
    const bool daylightScene = lookAssistIsDaylightScene( r.stats, r.scene );
    ASSERT_FALSE( !daylightScene && ( !r.wb.autoValid || true ) );
    // A neutral balance: the clip's own accepted solve, unchanged, inside the daylight window.
    ASSERT_EQ( 9930, room.baseKelvin + r.preset.temperatureDelta );
    ASSERT_EQ( -33, room.baseTint + r.preset.tintDelta );
    const LookAssistWhiteBalanceBounds bounds = lookAssistWhiteBalanceBounds( r.stats, r.scene );
    ASSERT_EQ( 4800, bounds.minTemperature );
    ASSERT_EQ( -35, bounds.minTint );
    ASSERT_EQ( 10, bounds.maxTint );
    ASSERT_TRUE( r.check.solutionSurfaceChroma <= 1.0 );                  // the window is neutral at the solution
    ASSERT_NEAR( 6.0, r.check.baseSurfaceChroma, 0.5 );
    // The tone is the daylight class's own preset on the same inputs (no night rescue), the balance the solve.
    LookAssistPreset shade = presetForLookAssistScene( LookAssistScene::Shade, r.stats, &r.color );
    shade.temperatureDelta = r.preset.temperatureDelta;
    shade.tintDelta = r.preset.tintDelta;
    ASSERT_TRUE( samePreset( shade, r.preset ) );
    ASSERT_TRUE( r.preset.shadows < master.preset.shadows );
    // The log names the evidence.
    ASSERT_TRUE( lookAssistDecisionLogFields( r.stats, LookAssistDecisionTrace() ).startsWith(
        QStringLiteral("has_ev100=0 ev100=NA daylight_gate=window post_walk_ran=0 ") ) );
    ASSERT_TRUE( lookAssistDaylightGateName( r.stats, true ) == QStringLiteral("window") );
}

TEST(LookAssistScene, ATrueNightClipKeepsItsVerdictPresetAndBalance)
{
    // The same dark room, its bright neutral surface lit by a night light source: the clip's own solve is warmer than
    // (or too close to) the 6000 K base, so it is not daylight and master's result stands bit for bit.
    struct Light { const char *name; int kelvin; int tint; double baseBlueAmber; };
    const Light lights[] = {
        { "sodium",    2100, 10, -14.0 }, { "tungsten", 3200,  4, -10.0 }, { "moonlight", 4100, 0, -6.0 },
        { "stage-led", 5600, -5,  -2.0 }, { "cool-led", 6500,  0,   2.0 }, { "just-under", 6999, -20, 3.0 } };
    for( const Light &l : lights )
    {
        WindowRoom room;
        room.neutralKelvin = l.kelvin;
        room.neutralTint = l.tint;
        room.baseBlueAmber = l.baseBlueAmber;
        const WindowLitRun master = runWindowLit( fixtureRawStats(), room, l.kelvin, l.tint, false );
        const WindowLitRun r = runWindowLit( fixtureRawStats(), room, l.kelvin, l.tint );
        std::fprintf( stderr, "WINDOW-LIT night=%s scene=%s reason=%s accepted=%d\n", l.name,
                      qPrintable( lookAssistSceneName( r.scene ) ), qPrintable( r.check.reason ), r.wb.autoValid ? 1 : 0 );
        ASSERT_TRUE( master.scene == LookAssistScene::Night );
        ASSERT_TRUE( r.check.candidate );
        ASSERT_TRUE( r.check.reason == QStringLiteral("not-daylight-locus") );
        ASSERT_TRUE( untouched( r, master ) );
        ASSERT_TRUE( lookAssistDecisionLogFields( r.stats, LookAssistDecisionTrace() ).contains(
            QStringLiteral("daylight_gate=exposure ") ) );
    }

    // A night clip WITH a recorded exposure is never a candidate, whatever its picture says: an ND-filtered day
    // (EV100 8.6, the existing pinned case) and a true night exposure (ISO 3200, 1/30 s, f/1.8).
    const WindowRoom daylightWindow;
    for( const LookAssistStats &raw : { withEv( fixtureRawStats(), 100, 20000, 280 ), withEv( fixtureRawStats(), 3200, 33333, 180 ) } )
    {
        const WindowLitRun master = runWindowLit( raw, daylightWindow, 9930, -33, false );
        const WindowLitRun r = runWindowLit( raw, daylightWindow, 9930, -33 );
        ASSERT_TRUE( master.scene == LookAssistScene::Night );
        ASSERT_FALSE( r.check.candidate );
        ASSERT_TRUE( r.check.reason == QStringLiteral("not-candidate") );
        ASSERT_TRUE( untouched( r, master ) );
    }
}

TEST(LookAssistScene, EveryWindowLitConjunctIsNeededOnItsOwn)
{
    // Each case breaks exactly ONE conjunct of the M16 run (which passes); the verdict must stay master's.
    const WindowRoom room;

    // Usable (non-flat) RAW thumbnail with a night verdict: the thumbnail speaks, so it is believed.
    const LookAssistStats usable = analyzeFrame( 64, 64, []( int x, int ) {
        return std::vector<int>{ 20 + x / 2, 20 + x / 2, 20 + x / 2 }; } );
    ASSERT_FALSE( lookAssistIsFlatFloorRawThumbnail( usable ) );
    ASSERT_TRUE( classifyLookAssistScene( usable ) == LookAssistScene::Night );
    {
        const WindowLitRun r = runWindowLit( usable, room, 9930, -33 );
        ASSERT_TRUE( r.check.reason == QStringLiteral("not-candidate") );
        ASSERT_TRUE( untouched( r, runWindowLit( usable, room, 9930, -33, false ) ) );
    }
    // A flat floor that the legacy classifier calls artificial lights (a lamp clipped in p99) is not night.
    LookAssistStats lamp = fixtureRawStats();
    lamp.p99 = 240;
    ASSERT_TRUE( lookAssistIsFlatFloorRawThumbnail( lamp ) );
    ASSERT_TRUE( classifyLookAssistScene( lamp ) == LookAssistScene::ArtificialLights );
    {
        const WindowLitRun r = runWindowLit( lamp, room, 9930, -33 );
        ASSERT_TRUE( r.check.reason == QStringLiteral("not-candidate") );
        ASSERT_TRUE( untouched( r, runWindowLit( lamp, room, 9930, -33, false ) ) );
    }
    // Solved on the RAW thumbnail, not the processed picture.
    {
        const WindowLitRun r = runWindowLit( fixtureRawStats(), room, 9930, -33, true, false );
        ASSERT_TRUE( r.check.reason == QStringLiteral("not-processed-solve") );
        ASSERT_TRUE( untouched( r, runWindowLit( fixtureRawStats(), room, 9930, -33, false, false ) ) );
    }
    // Accepted only damped (a chroma-12 patch 3930 K from base): master hedged it, so it is not believed undamped.
    {
        WindowRoom tinted = room;
        tinted.baseBlueAmber = 12.0;
        const WindowLitRun r = runWindowLit( fixtureRawStats(), tinted, 9930, -33 );
        ASSERT_TRUE( r.wb.decision == QStringLiteral("accepted-damped") );
        ASSERT_TRUE( r.check.reason == QStringLiteral("not-accepted-undamped") );
        ASSERT_TRUE( untouched( r, runWindowLit( fixtureRawStats(), tinted, 9930, -33, false ) ) );
    }
    // A patch below window brightness (a lamp-lit wall), from a 6500 K base so no damping hides it.
    {
        WindowRoom dim = room;
        dim.baseKelvin = 6500;
        dim.neutralKelvin = 7300;
        dim.neutralTint = -10;
        dim.windowLuma = 140;
        const WindowLitRun r = runWindowLit( fixtureRawStats(), dim, 7300, -10 );
        ASSERT_TRUE( r.wb.decision == QStringLiteral("accepted") );
        ASSERT_TRUE( r.check.reason == QStringLiteral("dim-patch") );
        ASSERT_TRUE( untouched( r, runWindowLit( fixtureRawStats(), dim, 7300, -10, false ) ) );
    }
    // A patch that is too coloured to be neutral under daylight (B-R +22), again with no damping to hide it.
    {
        WindowRoom blue = room;
        blue.baseKelvin = 6500;
        blue.neutralKelvin = 7300;
        blue.neutralTint = -10;
        blue.baseBlueAmber = 22.0;
        const WindowLitRun r = runWindowLit( fixtureRawStats(), blue, 7300, -10 );
        ASSERT_TRUE( r.wb.decision == QStringLiteral("accepted") );
        ASSERT_TRUE( r.check.reason == QStringLiteral("patch-not-neutral") );
        ASSERT_TRUE( untouched( r, runWindowLit( fixtureRawStats(), blue, 7300, -10, false ) ) );
    }
    // Bluer than the base but off the daylight locus on tint (+15 > +10: a green fluorescent correction).
    {
        WindowRoom green = room;
        green.neutralTint = 15;
        const WindowLitRun r = runWindowLit( fixtureRawStats(), green, 9930, 15 );
        ASSERT_TRUE( r.wb.decision == QStringLiteral("accepted") );
        ASSERT_TRUE( r.check.reason == QStringLiteral("not-daylight-locus") );
        ASSERT_TRUE( untouched( r, runWindowLit( fixtureRawStats(), green, 9930, 15, false ) ) );
    }
    // Nothing to verify the solve on.
    {
        const WindowLitRun r = runWindowLit( fixtureRawStats(), room, 9930, -33, true, true, Renderer::None );
        ASSERT_TRUE( r.check.reason == QStringLiteral("no-renderer") );
        ASSERT_TRUE( untouched( r, masterOf( room ) ) );
    }
    // The renderer's picture is not the patch picture's geometry: the surface cannot be found again.
    {
        const WindowLitRun r = runWindowLit( fixtureRawStats(), room, 9930, -33, true, true, Renderer::OtherGeometry );
        ASSERT_TRUE( r.check.reason == QStringLiteral("unverifiable") );
        ASSERT_TRUE( untouched( r, masterOf( room ) ) );
    }
    // The surface is not near-neutral at the base balance in the verification picture.
    {
        const WindowLitRun r = runWindowLit( fixtureRawStats(), room, 9930, -33, true, true, Renderer::CastAtBase );
        ASSERT_TRUE( r.check.reason == QStringLiteral("unverified-at-base") );
        ASSERT_TRUE( untouched( r, masterOf( room ) ) );
    }
    // The solver overshoots: the window is neutral at 6800 K, the solve says 9930 K and leaves it amber.
    {
        WindowRoom warmer = room;
        warmer.neutralKelvin = 6800;
        warmer.neutralTint = -33;
        const WindowLitRun r = runWindowLit( fixtureRawStats(), warmer, 9930, -33 );
        ASSERT_TRUE( r.wb.decision == QStringLiteral("accepted") );
        ASSERT_TRUE( r.check.reason == QStringLiteral("unverified-at-solution") );
        ASSERT_TRUE( r.check.solutionSurfaceChroma > r.check.baseSurfaceChroma + 0.75 );
        ASSERT_TRUE( untouched( r, runWindowLit( fixtureRawStats(), warmer, 9930, -33, false ) ) );
    }
}


TEST(LookAssistScene, BothConsumersApplyTheWindowLitCheckOnlyOnTheExposureBound)
{
    // Both consumers run the check on COPIES. They adopt its verdict, stats and preset only when it applies (the aperture
    // bound rules night out and a verified surface backs the balance) and never in master's pass; by colour alone it is
    // only logged (LOOK-ASSIST-WINDOW-LIT-INTERIOR-1).
    const QString applier = readRepoFile( QStringLiteral("src/batch/ReceiptApplier.cpp") );
    const QString window = readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") );
    ASSERT_FALSE( applier.isEmpty() );
    ASSERT_FALSE( window.isEmpty() );
    const QString copies = QStringLiteral(
        "windowLitRequest, wb, %1, &windowLitStats, &windowLitScene, &windowLitPreset," );
    const QString adopt = QStringLiteral(
        "stats = windowLitStats;\n        scene = windowLitScene;\n        preset = windowLitPreset;" );

    // GUI sync: once, after the one white-balance decision and its master-pass fallback, before the values are applied.
    ASSERT_EQ( 1, window.count( QStringLiteral("resolveLookAssistWindowLitInterior(") ) );
    ASSERT_EQ( 1, window.count( copies.arg( QStringLiteral("m_pMlvObject->processing->exposure_stops") ) ) );
    ASSERT_EQ( 1, window.count( QStringLiteral("windowLitRequest.stats = &windowLitStats;") ) );
    const int sync = window.indexOf( QStringLiteral("// --- synchronous fallback (MLVAPP_LOOK_ASSIST_SYNC=1) ---") );
    const int syncWb = window.indexOf( QStringLiteral("wb = resolveLookAssistWhiteBalance("), sync );
    const int masterPass = window.indexOf( QStringLiteral("applyLookAssistToReceipt( receipt, analysisFrame );"), syncWb );
    const int guiCheck = window.indexOf( QStringLiteral("resolveLookAssistWindowLitInterior("), sync );
    const int guiGate = window.indexOf( QStringLiteral("const bool windowLitApplied = windowLit.applies && !s_lookAssistMasterScenePass;"), guiCheck );
    const int guiAdopt = window.indexOf( adopt, guiGate );
    const int guiNight = window.indexOf( QStringLiteral("floorLiftedNightThumbnail = lookAssistIsFloorLiftedNightThumbnail( scene, stats );"), guiAdopt );
    const int guiTrace = window.indexOf( QStringLiteral("lookAssistTraceSurfaceSearch( &decisionTrace, windowLit );"), guiAdopt );
    const int applied = window.indexOf( QStringLiteral("applyLookAssistValues();"), syncWb );
    const int walkGate = window.indexOf( QStringLiteral("const bool daylightScene = lookAssistIsDaylightScene( stats, scene );"), syncWb );
    ASSERT_TRUE( sync > 0 && syncWb > sync && masterPass > syncWb && guiCheck > masterPass );
    ASSERT_TRUE( guiGate > guiCheck && guiAdopt > guiGate && guiNight > guiAdopt && guiTrace > guiAdopt );
    ASSERT_TRUE( applied > guiNight && walkGate > applied );   // adopted before the values and the night walk's gate
    ASSERT_EQ( 1, window.count( adopt ) );
    ASSERT_EQ( 1, window.count( QStringLiteral("windowLit.applies") ) );
    // The night walk's own gate is untouched: a daylight verdict skips it, exactly as before.
    ASSERT_TRUE( window.contains( QStringLiteral("!daylightScene && ( !autoWhiteBalanceValid || useProcessedColorStats )") ) );
    // Only a bound candidate is added to the synchronous routing (only that path runs the check, which renders the isolated
    // read-only picture); the rest is master's.
    ASSERT_TRUE( window.contains( QStringLiteral(
        "const bool daylightNeedsLivePicture = lookAssistIsDaylightScene( stats, scene ) || s_lookAssistMasterScenePass\n"
        "                                        || lookAssistNotNightByExposureBoundCandidate( stats, scene );") ) );
    ASSERT_FALSE( window.contains( QStringLiteral("lookAssistWindowLitInteriorCandidate(") ) );
    // The recovery ISO reaches the bound.
    ASSERT_TRUE( window.contains( QStringLiteral("m_pMlvObject->LENS.aperture,\n                             ReceiptApplier::lookAssistRecoveryIso( m_pMlvObject ) );") ) );

    // Headless: the same, after its decision and its master-pass fallback, before the receipt is written; the applied
    // balance is the check's verified one.
    ASSERT_EQ( 1, applier.count( QStringLiteral("resolveLookAssistWindowLitInterior(") ) );
    ASSERT_EQ( 1, applier.count( copies.arg( QStringLiteral("mlvObject->processing->exposure_stops") ) ) );
    ASSERT_EQ( 1, applier.count( QStringLiteral("windowLitRequest.stats = &windowLitStats;") ) );
    ASSERT_EQ( 1, applier.count( adopt ) );
    ASSERT_EQ( 1, applier.count( QStringLiteral("windowLit.applies") ) );
    const int hWb = applier.indexOf( QStringLiteral("const LookAssistWhiteBalanceResolution wb = resolveLookAssistWhiteBalance(") );
    const int hMaster = applier.indexOf( QStringLiteral("return applyHeadlessLookAssist( receipt, mlvObject, processingObject, analysisFrame, true, result, evidenceId, expired );"), hWb );
    const int hCheck = applier.indexOf( QStringLiteral("resolveLookAssistWindowLitInterior("), hWb );
    const int hGate = applier.indexOf( QStringLiteral("const bool windowLitApplied = windowLit.applies && !masterScenePass;"), hCheck );
    const int hAdopt = applier.indexOf( adopt, hGate );
    const int hTemp = applier.indexOf( QStringLiteral("const int temperature = windowLitApplied ? windowLit.appliedTemperature : wb.temperature;"), hAdopt );
    const int hTint = applier.indexOf( QStringLiteral("const int tint = windowLitApplied ? windowLit.appliedTint : wb.tint;"), hAdopt );
    const int hWrite = applier.indexOf( QStringLiteral("receipt->setExposure( preset.exposure );"), hWb );
    ASSERT_TRUE( hWb > 0 && hMaster > hWb && hCheck > hMaster && hGate > hCheck && hAdopt > hGate );
    ASSERT_TRUE( hTemp > hAdopt && hTint > hTemp && hWrite > hTint );
    ASSERT_TRUE( applier.contains( QStringLiteral("lookAssistTraceSurfaceSearch( &decisionTrace, windowLit );") ) );
    ASSERT_TRUE( applier.contains( QStringLiteral("mlvObject->LENS.aperture,\n                             lookAssistRecoveryIso( mlvObject ) );") ) );

    // sol r1: the check's two verification renders go through the isolated, read-only renderer in BOTH consumers (the
    // live one prepares and versions llrawproc's shared pixel maps), set after the copied request, before the check.
    const QString assignments[] = {
        QStringLiteral("windowLitRequest.renderBalance = renderOnAnalysisWorker( ReceiptApplier::lookAssistMeasureOnlyRenderer("),
        QStringLiteral("windowLitRequest.renderBalance = lookAssistMeasureOnlyRenderer(") };
    const QString consumers[] = { window, applier };
    for( int i = 0; i < 2; ++i )
    {
        const QString &consumer = consumers[i];
        ASSERT_EQ( 1, consumer.count( QStringLiteral("windowLitRequest.renderBalance =") ) );
        ASSERT_EQ( 1, consumer.count( assignments[i] ) );
        const int copied = consumer.indexOf( QStringLiteral("LookAssistWhiteBalanceRequest windowLitRequest = wbRequest;") );
        const int isolated = consumer.indexOf( assignments[i] );
        const int check = consumer.indexOf( QStringLiteral("resolveLookAssistWindowLitInterior(") );
        ASSERT_TRUE( copied > 0 && isolated > copied && check > isolated );
        // fable r1 (LOOK-ASSIST-WINDOW-LIT-MEASURE-ONLY-RENDER-PIN-1), as narrowed by LOOK-ASSIST-M16-NOT-NIGHT-1: each
        // copy is declared and handed to the check, and read again ONLY by the applied branch (the aperture-bounded,
        // surface-verified check, never master's pass). Exactly one `x = windowLitX;` per copy, all after that gate, so a
        // copy-back anywhere else (e.g. before the gate, where a measure-only check would move the verdict) fails here.
        ASSERT_EQ( 3, consumer.count( QStringLiteral("windowLitPreset") ) );
        ASSERT_EQ( 3, consumer.count( QStringLiteral("windowLitScene") ) );
        ASSERT_EQ( 4, consumer.count( QStringLiteral("windowLitStats") ) );
        const int gate = consumer.indexOf( QStringLiteral("const bool windowLitApplied = windowLit.applies && !") );
        ASSERT_TRUE( gate > check );
        int copiedBack = 0;
        QRegularExpressionMatchIterator it =
            QRegularExpression( QStringLiteral("=\\s*windowLit(Preset|Scene|Stats)\\b") ).globalMatch( consumer );
        while( it.hasNext() )
        {
            ASSERT_TRUE( it.next().capturedStart() > gate );
            ++copiedBack;
        }
        ASSERT_EQ( 3, copiedBack );
    }
    // The renderer itself: the isolated render with the llrawproc read-only switch around it, restored after.
    const int measureOnly = applier.indexOf( QStringLiteral("LookAssistRenderBalanceFn ReceiptApplier::lookAssistMeasureOnlyRenderer(") );
    ASSERT_TRUE( measureOnly > 0 );
    ASSERT_TRUE( applier.indexOf( QStringLiteral("cpuCores, true, false, expired );"), measureOnly ) > measureOnly );
    ASSERT_TRUE( applier.contains( QStringLiteral(
        "const int previousReadOnly = llrpSetIsolatedAnalysisSharedStateReadOnlyForCurrentThread( 1 );") ) );
    ASSERT_TRUE( applier.contains( QStringLiteral(
        "llrpSetIsolatedAnalysisSharedStateReadOnlyForCurrentThread( previousReadOnly );") ) );
}

TEST(LookAssistDisplayMeterWiring, HeadlessRunsTheSameMeterAndThereIsOnlyOneImplementation)
{
    const QString applier = readRepoFile( QStringLiteral("src/batch/ReceiptApplier.cpp") );
    const QString window = readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") );
    ASSERT_FALSE( applier.isEmpty() );
    ASSERT_FALSE( window.isEmpty() );
    const int headlessAt = applier.indexOf( QStringLiteral("bool ReceiptApplier::applyHeadlessLookAssist(") );
    ASSERT_TRUE( headlessAt > 0 );
    const QString headless = applier.mid( headlessAt );
    ASSERT_TRUE( headless.contains( QStringLiteral("lookAssistDisplayMeter(") ) );
    // the preset and the measure-only window-lit check both get the metered stats, as in the GUI
    ASSERT_EQ( 2, headless.count( QStringLiteral("displayStatsValid ? &displayStats : nullptr") ) );
    ASSERT_TRUE( headless.contains( QStringLiteral("wbRequest.analysisExposure = presetForLookAssistScene( scene, stats, nullptr, nullptr, flavor ).exposure;") ) );
    ASSERT_FALSE( headless.contains( QStringLiteral("playback_scale_factor_active") ) );
    // the meter's sample frames live in exactly one place, so GUI and batch cannot drift apart again
    ASSERT_EQ( 1, applier.count( QStringLiteral("{ 0.15, 0.5, 0.85 }") ) );
    ASSERT_EQ( 0, window.count( QStringLiteral("{ 0.15, 0.5, 0.85 }") ) );
    const int meterAt = applier.indexOf( QStringLiteral("bool ReceiptApplier::lookAssistDisplayMeter(") );
    const int meterEnd = applier.indexOf( QStringLiteral("bool ReceiptApplier::processedThumbnailAtBalance("), meterAt );
    ASSERT_TRUE( meterAt > 0 && meterEnd > meterAt );
    const QString meter = applier.mid( meterAt, meterEnd - meterAt );
    ASSERT_FALSE( meter.contains( QStringLiteral("playback_scale") ) );
    ASSERT_FALSE( meter.contains( QStringLiteral("PlaybackPreview") ) );
}

// ---------------------------------------------------------------------------------------------------------------
// LOOK-ASSIST-M16-NOT-NIGHT-1: aperture-bounded EV100 and a verified neutral surface.
// M16-1243 records ISO 100 and 1/1357 s (737 us) but LENS.aperture = 0 (a manual lens), so it had no EV100 at all. At
// f/1.0 that exposure is EV100 10.4, and any real aperture only raises it: provably not night (night ~0-5, lit night
// interiors ~5-7). Its processed-patch solve (9930 K / -33) overshoots: re-rendered there the patch turns amber (chroma
// 6 -> 20); the surface is neutral near 6600 K. Synthetic here, as above: the tracked RAW floor and a dark room whose
// window follows the balance under test.
// ---------------------------------------------------------------------------------------------------------------
namespace
{

LookAssistStats withBound( LookAssistStats s, double iso, double shutterUs, double recoveryIso = 0.0 )
{
    lookAssistSetSceneEv100( &s, iso, shutterUs, 0.0, recoveryIso );
    return s;
}

// The owner clip's recorded exposure: ISO 100, 737 us, no aperture.
LookAssistStats m16Raw()
{
    return withBound( fixtureRawStats(), 100, 737 );
}

// A window whose surface is neutral at (kelvin, tint) and responds like the app's picture: B-R rises 0.39 per mired
// (the M16 surface: +6 at 6000 K, -20 at 9930 K) and G-(R+B)/2 falls a third of a unit per tint unit.
WindowRoom roomNeutralAt( int kelvin, int tint )
{
    WindowRoom room;
    room.neutralKelvin = kelvin;
    room.neutralTint = tint;
    room.baseBlueAmber = 0.39 * ( 1.0e6 / room.baseKelvin - 1.0e6 / kelvin );
    room.baseGreen = ( tint - room.baseTint ) / 3.0;
    return room;
}

// M16-1243's window: neutral near 6600 K (the WINDOW-LIT lane's interpolation), a hair magenta at the 6000 K / 0 base.
WindowRoom m16Room()
{
    return roomNeutralAt( 6600, -3 );
}

// The picture at the run's final balance: what the receipt renders.
std::vector<unsigned char> finalPicture( const WindowLitRun &r, const WindowRoom &room )
{
    return roomPicture( room, room.baseKelvin + r.preset.temperatureDelta, room.baseTint + r.preset.tintDelta ).rgb;
}

// Verdict, stats flags, receipt (preset + balance) and picture are master's, bit for bit.
bool identicalToMaster( const WindowLitRun &r, const WindowLitRun &master, const WindowRoom &room )
{
    return untouched( r, master ) && !r.check.applies && r.stats.hasSceneEv100 == master.stats.hasSceneEv100
        && finalPicture( r, room ) == finalPicture( master, room );
}

LookAssistRenderBalanceFn roomRenderer( const WindowRoom &room )
{
    return [room]( double, int k, int t, LookAssistRenderedPicture *out ) { *out = roomPicture( room, k, t ); return true; };
}

// The window surface (the patch pixel of the M16 room's base picture; every room has the same geometry) in the picture
// rendered at (kelvin, tint).
LookAssistSurfaceProbe probeAt( const WindowRoom &room, int kelvin, int tint )
{
    LookAssistSurfaceProbe p;
    p.temperature = kelvin;
    p.tint = tint;
    const LookAssistAutoWhiteBalancePatch patch = findLookAssistAutoWhiteBalancePatch(
        roomPicture( m16Room(), 6000, 0 ).rgb.data(), kRoomW, kRoomH, kRoomDownscale,
        kRoomW * kRoomDownscale, kRoomH * kRoomDownscale );
    if( !patch.valid ) return p;
    const LookAssistRenderedPicture picture = roomPicture( room, kelvin, tint );
    const unsigned char *px = &picture.rgb[( (size_t)patch.thumbnailY * kRoomW + patch.thumbnailX ) * 3];
    p.surface.valid = true;
    p.surface.thumbnailX = patch.thumbnailX;
    p.surface.thumbnailY = patch.thumbnailY;
    p.surface.luma = ( 54.0 * px[0] + 183.0 * px[1] + 19.0 * px[2] ) / 256.0;
    p.surface.chroma = qMax( px[0], qMax( px[1], px[2] ) ) - qMin( px[0], qMin( px[1], px[2] ) );
    p.surface.greenAxis = px[1] - ( px[0] + px[2] ) * 0.5;
    p.surface.blueAmberAxis = (double)px[2] - (double)px[0];
    return p;
}

LookAssistWhiteBalanceBounds daylightWindow()
{
    LookAssistWhiteBalanceBounds w;
    w.minTemperature = 4800;
    w.maxTemperature = 10000;
    w.minTint = -35;
    w.maxTint = 10;
    return w;
}

int pixelChroma( const LookAssistRenderedPicture &picture, int x, int y )
{
    const unsigned char *p = &picture.rgb[( (size_t)y * picture.width + x ) * 3];
    return qMax( p[0], qMax( p[1], p[2] ) ) - qMin( p[0], qMin( p[1], p[2] ) );
}

} // namespace

TEST(LookAssistScene, TheApertureBoundIsEv100AtF1OnlyWhenTheApertureIsMissing)
{
    const LookAssistStats m16 = m16Raw();
    ASSERT_FALSE( m16.hasSceneEv100 );
    ASSERT_TRUE( m16.hasSceneEv100Bound );
    ASSERT_NEAR( 10.406, m16.sceneEv100Bound, 0.001 );
    ASSERT_NEAR( 0.0, m16.sceneRecoveryStops, 1e-12 );
    ASSERT_TRUE( lookAssistExposureBoundExcludesNight( m16 ) );
    // A bound is never a recorded exposure: it never opens the daylight gate, however high it is.
    ASSERT_FALSE( lookAssistExposureIsDaylightBright( m16 ) );
    ASSERT_FALSE( lookAssistExposureIsDaylightBright( withBound( fixtureRawStats(), 100, 100 ) ) );   // bound 13.3
    ASSERT_TRUE( lookAssistDaylightGate( m16, LookAssistScene::Night ) == LookAssistDaylightGate::Exposure );

    // It is the recorded formula at f/1.0, and every real aperture (f/1.0 and slower) gives at least the bound.
    double atF1 = 0.0;
    ASSERT_TRUE( lookAssistSceneEv100( 100, 737, 100, &atF1 ) );
    ASSERT_NEAR( atF1, m16.sceneEv100Bound, 1e-12 );
    for( double aperture : { 100.0, 120.0, 140.0, 200.0, 280.0, 560.0, 1600.0 } )
        ASSERT_TRUE( withEv( fixtureRawStats(), 100, 737, aperture ).sceneEv100 >= m16.sceneEv100Bound - 1e-12 );

    // Identity: with an aperture the recorded EV100 is exactly what it was and no bound is set, recovery ISO or not.
    for( double iso : { 100.0, 400.0, 3200.0 } )
        for( double shutter : { 465.0, 20000.0, 33333.0 } )
            for( double aperture : { 140.0, 560.0 } )
            {
                LookAssistStats s = fixtureRawStats();
                lookAssistSetSceneEv100( &s, iso, shutter, aperture, 1600.0 );
                double expected = 0.0;
                ASSERT_TRUE( lookAssistSceneEv100( iso, shutter, aperture, &expected ) );
                ASSERT_TRUE( s.hasSceneEv100 );
                ASSERT_TRUE( s.sceneEv100 == expected );
                ASSERT_FALSE( s.hasSceneEv100Bound );
                ASSERT_FALSE( lookAssistExposureBoundExcludesNight( s ) );
            }
    // Nothing recorded to bound: no ISO, or no shutter.
    ASSERT_FALSE( withBound( fixtureRawStats(), 0, 737 ).hasSceneEv100Bound );
    ASSERT_FALSE( withBound( fixtureRawStats(), 100, 0 ).hasSceneEv100Bound );
    ASSERT_FALSE( lookAssistExposureBoundExcludesNight( fixtureRawStats() ) );

    // The threshold: EV100 7 at f/1.0 is 1/128 s at ISO 100 (7812.5 us).
    ASSERT_TRUE( lookAssistExposureBoundExcludesNight( withBound( fixtureRawStats(), 100, 7812 ) ) );
    ASSERT_FALSE( lookAssistExposureBoundExcludesNight( withBound( fixtureRawStats(), 100, 7813 ) ) );
    // A night exposure without an aperture stays below it: ISO 3200 at 1/50 s is 0.6, ISO 6400 at 1/30 s is -1.1.
    ASSERT_FALSE( lookAssistExposureBoundExcludesNight( withBound( fixtureRawStats(), 3200, 20000 ) ) );
    ASSERT_FALSE( lookAssistExposureBoundExcludesNight( withBound( fixtureRawStats(), 6400, 33333 ) ) );

    // Dual ISO: the recovery rows could have been the ones exposed for, so the bound minus their stops must stay out of the
    // dark-night band (>= 5). M16 at a 4-stop recovery: 6.4 (still not night); at 6 stops: 4.4 (night not ruled out).
    const LookAssistStats m16Dual = withBound( fixtureRawStats(), 100, 737, 1600 );
    ASSERT_NEAR( 4.0, m16Dual.sceneRecoveryStops, 1e-9 );
    ASSERT_NEAR( 10.406, m16Dual.sceneEv100Bound, 0.001 );   // the bound itself is the recorded ISO's
    ASSERT_TRUE( lookAssistExposureBoundExcludesNight( m16Dual ) );
    ASSERT_FALSE( lookAssistExposureBoundExcludesNight( withBound( fixtureRawStats(), 100, 737, 6400 ) ) );
    // 1/256 s at ISO 100 is bound 8, over the 7: with a 4-stop recovery it is 4, inside the dark-night band.
    ASSERT_TRUE( lookAssistExposureBoundExcludesNight( withBound( fixtureRawStats(), 100, 3906 ) ) );
    ASSERT_FALSE( lookAssistExposureBoundExcludesNight( withBound( fixtureRawStats(), 100, 3906, 1600 ) ) );
    // A DISO ISO below the recorded one is no recovery (the recorded rows are already the more sensitive ones).
    ASSERT_NEAR( 0.0, withBound( fixtureRawStats(), 1600, 737, 100 ).sceneRecoveryStops, 1e-12 );

    // The log carries the bound and its source; a recorded EV100 says so and prints no bound.
    const QString fields = lookAssistDecisionLogFields( m16, LookAssistDecisionTrace() );
    ASSERT_TRUE( fields.startsWith( QStringLiteral("has_ev100=0 ev100=NA daylight_gate=exposure ") ) );
    ASSERT_TRUE( fields.endsWith( QStringLiteral(
        "ev100_bound=10.406 ev100_source=aperture_bound surface_search=not-run surface_search_balance=NA") ) );
    ASSERT_TRUE( lookAssistDecisionLogFields( daylightFixture(), LookAssistDecisionTrace() ).contains(
        QStringLiteral(" ev100_bound=NA ev100_source=recorded ") ) );
}

TEST(LookAssistScene, M16LeavesNightOnTheVerifiedNeutralSurfaceBalance)
{
    const WindowRoom room = m16Room();
    // Before (no bound): the colour-only check refuses exactly as the WINDOW-LIT lane logged it, the surface goes from
    // chroma 6 to 20 at the solve, and the verdict stays night.
    const WindowLitRun before = runWindowLit( fixtureRawStats(), room, 9930, -33 );
    ASSERT_TRUE( before.check.candidate );
    ASSERT_FALSE( before.check.exposureBound );
    ASSERT_TRUE( before.check.reason == QStringLiteral("unverified-at-solution") );
    ASSERT_NEAR( 6.0, before.check.baseSurfaceChroma, 1.0 );
    ASSERT_NEAR( 20.0, before.check.solutionSurfaceChroma, 2.0 );
    ASSERT_TRUE( before.check.search.result == QStringLiteral("not-run") );
    ASSERT_TRUE( before.scene == LookAssistScene::Night );

    // After: the same clip with its recorded ISO and shutter.
    const WindowLitRun master = runWindowLit( m16Raw(), room, 9930, -33, false );
    ASSERT_TRUE( master.scene == LookAssistScene::Night );   // the bound never touches the legacy verdict itself
    ASSERT_TRUE( master.wb.decision == QStringLiteral("accepted") );
    ASSERT_EQ( 9930, master.wb.temperature );
    const WindowLitRun r = runWindowLit( m16Raw(), room, 9930, -33 );
    std::fprintf( stderr, "M16-NOT-NIGHT scene=%s reason=%s search=%s renders=%d balance=%d/%d surface_chroma=%.1f\n",
                  qPrintable( lookAssistSceneName( r.scene ) ), qPrintable( r.check.reason ),
                  qPrintable( r.check.search.result ), r.check.search.renders, r.check.appliedTemperature,
                  r.check.appliedTint, r.check.search.surface.chroma );
    ASSERT_TRUE( r.check.candidate );
    ASSERT_TRUE( r.check.exposureBound );
    ASSERT_TRUE( r.check.evidence );
    ASSERT_TRUE( r.check.applies );
    ASSERT_TRUE( r.check.reason == QStringLiteral("pass") );
    // The solve did not verify; the search found the balance at which that same surface is neutral.
    ASSERT_NEAR( 20.0, r.check.solutionSurfaceChroma, 2.0 );
    ASSERT_TRUE( r.check.search.result == QStringLiteral("converged") );
    ASSERT_TRUE( r.check.search.converged );
    ASSERT_TRUE( r.check.search.renders >= 1 && r.check.search.renders <= kLookAssistSurfaceSearchMaxRenders );
    ASSERT_TRUE( std::fabs( 1.0e6 / r.check.search.temperature - 1.0e6 / 6600.0 ) <= 6.0 );   // within 6 mired
    ASSERT_TRUE( qAbs( r.check.search.tint + 3 ) <= 6 );
    ASSERT_TRUE( r.check.search.surface.chroma <= 3.0 );
    ASSERT_EQ( r.check.search.temperature, r.check.appliedTemperature );
    ASSERT_EQ( r.check.search.tint, r.check.appliedTint );
    // Not night: the daylight class, so the night walk does not run, and the applied balance is the verified one.
    ASSERT_TRUE( r.scene == LookAssistScene::Shade );
    ASSERT_TRUE( r.stats.windowLitInteriorEvidence );
    ASSERT_TRUE( lookAssistIsDaylightScene( r.stats, r.scene ) );
    ASSERT_FALSE( lookAssistIsFloorLiftedNightThumbnail( r.scene, r.stats ) );
    const bool daylightScene = lookAssistIsDaylightScene( r.stats, r.scene );
    ASSERT_FALSE( !daylightScene && ( !r.wb.autoValid || true ) );
    ASSERT_EQ( r.check.appliedTemperature, room.baseKelvin + r.preset.temperatureDelta );
    ASSERT_EQ( r.check.appliedTint, room.baseTint + r.preset.tintDelta );
    LookAssistPreset shade = presetForLookAssistScene( LookAssistScene::Shade, r.stats, &r.color );
    shade.temperatureDelta = r.preset.temperatureDelta;
    shade.tintDelta = r.preset.tintDelta;
    ASSERT_TRUE( samePreset( shade, r.preset ) );
    // The window renders neutral in the receipt's picture; master's solve left it amber.
    const int x = r.patch.thumbnailX, y = r.patch.thumbnailY;
    ASSERT_TRUE( pixelChroma( roomPicture( room, r.check.appliedTemperature, r.check.appliedTint ), x, y ) <= 3 );
    ASSERT_TRUE( pixelChroma( roomPicture( room, 9930, -33 ), x, y ) >= 15 );
    // The trace: the window gate, the bound and its source, and the search.
    LookAssistDecisionTrace trace;
    lookAssistTraceSurfaceSearch( &trace, r.check );
    const QString fields = lookAssistDecisionLogFields( r.stats, trace );
    ASSERT_TRUE( fields.startsWith( QStringLiteral("has_ev100=0 ev100=NA daylight_gate=window post_walk_ran=0 ") ) );
    ASSERT_TRUE( fields.endsWith( QStringLiteral("ev100_bound=10.406 ev100_source=aperture_bound surface_search=converged "
                                                 "surface_search_balance=%1/%2")
                                      .arg( r.check.appliedTemperature ).arg( r.check.appliedTint ) ) );

    // A solve that DOES verify on its surface is applied as it is: no search.
    const WindowLitRun direct = runWindowLit( m16Raw(), WindowRoom(), 9930, -33 );
    ASSERT_TRUE( direct.check.applies );
    ASSERT_TRUE( direct.check.search.result == QStringLiteral("not-run") );
    ASSERT_EQ( 9930, direct.check.appliedTemperature );
    ASSERT_EQ( -33, direct.check.appliedTint );
}

TEST(LookAssistScene, ANoApertureHighShutterClipLeavesNightAndASlowOneDoesNot)
{
    const WindowRoom room = m16Room();
    // ISO 400 at 1/2000 s, no aperture: bound 9.0 -> not night.
    const WindowLitRun fast = runWindowLit( withBound( fixtureRawStats(), 400, 500 ), room, 9930, -33 );
    ASSERT_TRUE( fast.check.applies );
    ASSERT_TRUE( fast.scene == LookAssistScene::Shade );
    // ISO 400 at 1/50 s (bound 3.6) and ISO 100 at 1/127.99 s (bound 6.9999, just under 7): nothing rules night out, so
    // the colour-only check only measures and the verdict, receipt and picture are master's, bit for bit.
    struct Exposure { double iso; double shutterUs; };
    for( const Exposure e : { Exposure{ 400, 20000 }, Exposure{ 100, 7813 } } )
    {
        const LookAssistStats raw = withBound( fixtureRawStats(), e.iso, e.shutterUs );
        const WindowLitRun master = runWindowLit( raw, room, 9930, -33, false );
        const WindowLitRun r = runWindowLit( raw, room, 9930, -33 );
        ASSERT_TRUE( raw.hasSceneEv100Bound );
        ASSERT_FALSE( lookAssistExposureBoundExcludesNight( raw ) );
        ASSERT_TRUE( r.scene == LookAssistScene::Night );
        ASSERT_TRUE( identicalToMaster( r, master, room ) );
    }
}

TEST(LookAssistScene, TrueNightClipsKeepVerdictReceiptAndPictureWithOrWithoutTheBound)
{
    // Night light sources lighting the room's bright neutral surface. Exposures: none recorded; no aperture at night
    // settings (ISO 3200 1/50 s, ISO 6400 1/30 s: bounds 0.6 and -1.1); a recorded night EV100 (ISO 3200, 1/30 s, f/1.8).
    // Every one keeps master's verdict, receipt and picture bit for bit.
    struct Light { const char *name; int kelvin; int tint; };
    const Light lights[] = { { "sodium", 2100, 10 }, { "tungsten", 3200, 4 }, { "moonlight", 4100, 0 },
                             { "warm-led", 3000, 2 }, { "stage-led", 5600, -5 }, { "stage-led-5800", 5800, -3 },
                             { "neutral-led-5900", 5900, 0 }, { "neutral-led-5999", 5999, -2 }, { "cool-led", 6500, 0 } };
    const LookAssistStats exposures[] = { fixtureRawStats(), withBound( fixtureRawStats(), 3200, 20000 ),
                                          withBound( fixtureRawStats(), 6400, 33333 ),
                                          withEv( fixtureRawStats(), 3200, 33333, 180 ) };
    for( const Light &l : lights )
        for( const LookAssistStats &raw : exposures )
        {
            const WindowRoom room = roomNeutralAt( l.kelvin, l.tint );
            const WindowLitRun master = runWindowLit( raw, room, l.kelvin, l.tint, false );
            const WindowLitRun r = runWindowLit( raw, room, l.kelvin, l.tint );
            ASSERT_TRUE( master.scene == LookAssistScene::Night );
            ASSERT_FALSE( r.check.exposureBound );
            ASSERT_TRUE( identicalToMaster( r, master, room ) );
        }

    // Even under the M16 bound (10.4, night ruled out by the exposure), a surface whose verified neutral balance is a
    // night light source's -- warmer than 6000 K, or outside the daylight window altogether -- is not made daylight.
    for( const Light &l : lights )
    {
        if( l.kelvin >= kLookAssistNotNightMinTemperature ) continue;
        const WindowRoom room = roomNeutralAt( l.kelvin, l.tint );
        // The solver answers the light's own neutral (verified as such), lands anywhere from 5600 K to just over the 6000 K
        // gate (a mild overshoot that leaves the surface only a little cast, or one inside the strict-neutral band of a
        // 5900-5999 K source), or overshoots it to the daylight rail.
        for( const int solved : { l.kelvin, 5600, 5800, 5900, 5999, 6000, 6050, 6100, 9930 } )
        {
            const WindowLitRun master = runWindowLit( m16Raw(), room, solved, l.tint, false );
            const WindowLitRun r = runWindowLit( m16Raw(), room, solved, l.tint );
            std::fprintf( stderr, "M16-NOT-NIGHT night=%s solved=%d reason=%s search=%s\n", l.name, solved,
                          qPrintable( r.check.reason ), qPrintable( r.check.search.result ) );
            ASSERT_TRUE( r.check.exposureBound );
            ASSERT_FALSE( r.check.evidence );
            ASSERT_TRUE( identicalToMaster( r, master, room ) );
        }
    }

    // The two boundary refusals, each by its own conjunct.
    // A 5600 K stage LED solved to 6000 K: the surface is still a little amber there (B-R -4, chroma 4), which the loose
    // daylight guard would accept. Only a strictly neutral surface is adopted directly; this one goes to the search,
    // which finds the light's own neutral (warmer than 6000 K), so it stays night.
    {
        const WindowRoom room = roomNeutralAt( 5600, -5 );
        const WindowLitRun r = runWindowLit( m16Raw(), room, 6000, -5 );
        ASSERT_TRUE( std::fabs( r.check.solutionSurfaceBlueAmber ) >= 2.0 );
        ASSERT_TRUE( r.check.search.result == QStringLiteral("converged") );
        ASSERT_TRUE( r.check.search.temperature < kLookAssistNotNightMinTemperature );
        ASSERT_TRUE( r.check.reason == QStringLiteral("not-daylight-locus") );
        ASSERT_TRUE( r.scene == LookAssistScene::Night );
        ASSERT_TRUE( identicalToMaster( r, runWindowLit( m16Raw(), room, 6000, -5, false ), room ) );
    }
    // A 5999 K LED solved to 6050 K: the surface IS strictly neutral there and the balance is not warmer than 6000 K, but
    // at the 6000 K gate itself the surface is not measurably blue, so its own neutral is not shown to be bluer than the
    // gate: it stays night.
    {
        const WindowRoom room = roomNeutralAt( 5999, -2 );
        const WindowLitRun r = runWindowLit( m16Raw(), room, 6050, -2 );
        ASSERT_TRUE( std::fabs( r.check.solutionSurfaceBlueAmber ) < 2.0 );
        ASSERT_TRUE( r.check.search.result == QStringLiteral("not-run") );
        ASSERT_TRUE( r.check.gateSurfaceBlueAmber < 2.0 );
        ASSERT_TRUE( r.check.reason == QStringLiteral("not-blue-at-gate") );
        ASSERT_TRUE( identicalToMaster( r, runWindowLit( m16Raw(), room, 6050, -2, false ), room ) );
    }
}

TEST(LookAssistScene, TheSurfaceSearchConvergesToTheNeutralBalance)
{
    // From the base (6000 K / 0) and the solver's overshoot (9930 K / -33), wherever the surface is actually neutral.
    struct Neutral { int kelvin; int tint; };
    for( const Neutral n : { Neutral{ 6600, -3 }, Neutral{ 8000, -12 }, Neutral{ 5200, 4 }, Neutral{ 9500, -30 } } )
    {
        const WindowRoom room = roomNeutralAt( n.kelvin, n.tint );
        const LookAssistSurfaceProbe base = probeAt( room, 6000, 0 );
        const LookAssistSurfaceProbe solve = probeAt( room, 9930, -33 );
        ASSERT_TRUE( base.surface.valid && solve.surface.valid );
        const LookAssistRenderedPicture geometry = roomPicture( room, 6000, 0 );
        const LookAssistSurfaceSearch s = searchLookAssistNeutralSurfaceBalance(
            roomRenderer( room ), 1.2, geometry, base.surface.thumbnailX, base.surface.thumbnailY, daylightWindow(), base, solve );
        std::fprintf( stderr, "SURFACE-SEARCH neutral=%d/%d result=%s found=%d/%d renders=%d\n", n.kelvin, n.tint,
                      qPrintable( s.result ), s.temperature, s.tint, s.renders );
        ASSERT_TRUE( s.result == QStringLiteral("converged") );
        ASSERT_TRUE( s.converged );
        ASSERT_TRUE( s.renders <= kLookAssistSurfaceSearchMaxRenders );
        ASSERT_TRUE( std::fabs( 1.0e6 / s.temperature - 1.0e6 / n.kelvin ) <= 6.0 );
        ASSERT_TRUE( qAbs( s.tint - n.tint ) <= 6 );
        ASSERT_TRUE( std::fabs( s.surface.blueAmberAxis ) < 2.0 && std::fabs( s.surface.greenAxis ) < 2.0 );
    }
    // Already neutral at a probe: that probe is the answer, with no render at all.
    const WindowRoom room = roomNeutralAt( 6000, 0 );
    const LookAssistSurfaceProbe base = probeAt( room, 6000, 0 );
    const LookAssistSurfaceSearch atBase = searchLookAssistNeutralSurfaceBalance(
        roomRenderer( room ), 1.2, roomPicture( room, 6000, 0 ), base.surface.thumbnailX, base.surface.thumbnailY,
        daylightWindow(), base, probeAt( room, 9930, -33 ) );
    ASSERT_TRUE( atBase.converged );
    ASSERT_EQ( 0, atBase.renders );
    ASSERT_EQ( 6000, atBase.temperature );
    ASSERT_EQ( 0, atBase.tint );
}

TEST(LookAssistScene, TheSurfaceSearchRefusesWhatItCannotVerify)
{
    const WindowRoom room = m16Room();
    const LookAssistSurfaceProbe base = probeAt( room, 6000, 0 );
    const LookAssistSurfaceProbe solve = probeAt( room, 9930, -33 );
    const LookAssistRenderedPicture geometry = roomPicture( room, 6000, 0 );
    const int x = base.surface.thumbnailX, y = base.surface.thumbnailY;
    // No renderer.
    ASSERT_TRUE( searchLookAssistNeutralSurfaceBalance( LookAssistRenderBalanceFn(), 1.2, geometry, x, y, daylightWindow(),
                                                        base, solve ).result == QStringLiteral("unverifiable") );
    // A render that fails.
    const LookAssistSurfaceSearch failed = searchLookAssistNeutralSurfaceBalance(
        []( double, int, int, LookAssistRenderedPicture * ) { return false; }, 1.2, geometry, x, y, daylightWindow(), base, solve );
    ASSERT_TRUE( failed.result == QStringLiteral("unverifiable") );
    ASSERT_FALSE( failed.converged );
    ASSERT_EQ( 1, failed.renders );
    // A render of another geometry: the pixel is not the same surface.
    const LookAssistSurfaceSearch other = searchLookAssistNeutralSurfaceBalance(
        [room]( double, int k, int t, LookAssistRenderedPicture *out ) {
            *out = roomPicture( room, k, t ); out->downscaleFactor = kRoomDownscale + 1; return true; },
        1.2, geometry, x, y, daylightWindow(), base, solve );
    ASSERT_TRUE( other.result == QStringLiteral("unverifiable") );
    ASSERT_FALSE( other.converged );
    // A surface that was never measured.
    LookAssistSurfaceProbe invalid = base;
    invalid.surface.valid = false;
    ASSERT_TRUE( searchLookAssistNeutralSurfaceBalance( roomRenderer( room ), 1.2, geometry, x, y, daylightWindow(),
                                                        invalid, solve ).result == QStringLiteral("unverifiable") );
    // A surface neutral only outside the window (tungsten, 3000 K): no neutral balance inside it, so no answer.
    const WindowRoom tungsten = roomNeutralAt( 3000, 0 );
    const LookAssistSurfaceSearch outside = searchLookAssistNeutralSurfaceBalance(
        roomRenderer( tungsten ), 1.2, roomPicture( tungsten, 6000, 0 ), x, y, daylightWindow(),
        probeAt( tungsten, 6000, 0 ), probeAt( tungsten, 9930, -33 ) );
    ASSERT_TRUE( outside.result == QStringLiteral("not-converged") );
    ASSERT_FALSE( outside.converged );
    ASSERT_TRUE( outside.renders <= kLookAssistSurfaceSearchMaxRenders );

    // Through the check: the search cannot verify (its renders fail), so no evidence and master's night, bit for bit.
    const WindowLitRun master = runWindowLit( m16Raw(), room, 9930, -33, false );
    const WindowLitRun r = runWindowLit( m16Raw(), room, 9930, -33, true, true, Renderer::FailsAfterVerification );
    ASSERT_TRUE( r.check.exposureBound );
    ASSERT_TRUE( r.check.search.result == QStringLiteral("unverifiable") );
    ASSERT_TRUE( r.check.reason == QStringLiteral("unverified-at-solution") );
    ASSERT_TRUE( identicalToMaster( r, master, room ) );
    LookAssistDecisionTrace trace;
    lookAssistTraceSurfaceSearch( &trace, r.check );
    ASSERT_TRUE( lookAssistDecisionLogFields( r.stats, trace ).endsWith(
        QStringLiteral("surface_search=unverifiable surface_search_balance=NA") ) );
}

TEST(LookAssistScene, EveryLiveNotNightConjunctIsNeededOnItsOwn)
{
    // Each case breaks exactly ONE conjunct of the M16 run (which applies); the verdict, receipt and picture stay master's.
    const WindowRoom room = m16Room();
    // The patch picture is not a lit picture (under 5 % of it at luma 100): a bright subject on a black field.
    {
        const WindowLitRun master = runWindowLit( m16Raw(), room, 9930, -33, false, true, Renderer::Room, 90.0 );
        const WindowLitRun r = runWindowLit( m16Raw(), room, 9930, -33, true, true, Renderer::Room, 90.0 );
        ASSERT_TRUE( r.check.reason == QStringLiteral("not-lit-picture") );
        ASSERT_TRUE( identicalToMaster( r, master, room ) );
        // ... and at the edge it holds.
        ASSERT_TRUE( runWindowLit( m16Raw(), room, 9930, -33, true, true, Renderer::Room, 100.0 ).check.applies );
    }
    // The exposure does not rule night out: a dual-ISO recovery of 4 stops over a bound of 8 leaves 4.
    {
        const LookAssistStats raw = withBound( fixtureRawStats(), 100, 3906, 1600 );
        const WindowLitRun r = runWindowLit( raw, room, 9930, -33 );
        ASSERT_FALSE( r.check.exposureBound );
        ASSERT_TRUE( r.check.reason == QStringLiteral("unverified-at-solution") );   // the colour-only check, measured
        ASSERT_TRUE( identicalToMaster( r, runWindowLit( raw, room, 9930, -33, false ), room ) );
    }
    // The verified balance is warmer than 6000 K (a neutral surface under 5800 K light): not daylight.
    {
        const WindowRoom warm = roomNeutralAt( 5800, -3 );
        const WindowLitRun r = runWindowLit( m16Raw(), warm, 9930, -33 );
        ASSERT_TRUE( r.check.search.converged );
        ASSERT_TRUE( r.check.search.temperature < kLookAssistNotNightMinTemperature );
        ASSERT_TRUE( r.check.reason == QStringLiteral("not-daylight-locus") );
        ASSERT_TRUE( identicalToMaster( r, runWindowLit( m16Raw(), warm, 9930, -33, false ), warm ) );
    }
    // The verified balance is off the daylight tint (+15: a green fluorescent correction), verified directly.
    {
        const WindowRoom green = roomNeutralAt( 7000, 15 );
        const WindowLitRun r = runWindowLit( m16Raw(), green, 7000, 15 );
        ASSERT_TRUE( r.check.reason == QStringLiteral("not-daylight-locus") );
        ASSERT_TRUE( identicalToMaster( r, runWindowLit( m16Raw(), green, 7000, 15, false ), green ) );
    }
    // The solve was found on the RAW thumbnail: the check never gets to the search.
    {
        const WindowLitRun raw = runWindowLit( m16Raw(), room, 9930, -33, true, false );
        ASSERT_TRUE( raw.check.reason == QStringLiteral("not-processed-solve") );
        ASSERT_TRUE( identicalToMaster( raw, runWindowLit( m16Raw(), room, 9930, -33, false, false ), room ) );
    }
    // A recorded aperture: never a candidate, whatever the bound would have said.
    {
        const LookAssistStats recorded = withEv( fixtureRawStats(), 100, 737, 140 );   // EV100 10.9: not daylight-bright
        const WindowLitRun r = runWindowLit( recorded, room, 9930, -33 );
        ASSERT_FALSE( r.check.candidate );
        ASSERT_TRUE( identicalToMaster( r, runWindowLit( recorded, room, 9930, -33, false ), room ) );
    }
}

// ---------------------------------------------------------------------------------------------------------------
// LOOK-ASSIST-M16-CAST-1 (round 2s, MEASURE-ONLY): the window-lit check MEASURES, at the DISPLAY's levels, whether the
// balance it applies is neutral where the display shows the surface, and logs what it would do; it applies nothing
// (the applying path is LOOK-ASSIST-M16-CAST-2).
// M16-1243 after #259: shade, 6686 K / 0, and the displayed room blue-magenta (B-R +6..+26 on every contact frame). The
// check's renders are at the clip levels, where the window -- the top of an HQ dual-ISO recon's range -- is clamped at
// the clip white: it answers the balance at half its slope (0.41 per mired, the M16 log) and reads neutral at the
// balance where the clamp looks white, tint 0 by the dead band (G +1 there). The solve, at the display's levels since
// #259, says 9930 / -33: warmer and greener. Synthetic here: the clip-level window is the M16 room above (neutral at
// 6600 / -3, slope 0.39); at the display's levels the same surface is unclamped (luma 150, full slope 0.8 per mired)
// and lit by a cool, magenta-shifted light, neutral at 8200 K / -18 -- between the clamped answer and the solve. Round 2:
// the display picture's floor (luma 80) answers the balance too, lit by the window's light: the room is as cast as the
// window at the clamped balance, which is what makes the window's light, not its colour, the thing being corrected.
// ---------------------------------------------------------------------------------------------------------------
namespace
{

WindowRoom m16DisplayRoom( int kelvin = 8200, int tint = -18 )
{
    WindowRoom room;
    room.neutralKelvin = kelvin;
    room.neutralTint = tint;
    room.baseBlueAmber = 0.8 * ( 1.0e6 / room.baseKelvin - 1.0e6 / kelvin );
    room.baseGreen = ( tint - room.baseTint ) / 3.0;
    room.windowLuma = 150;
    room.wallLuma = 80;
    return room;
}

// The floor as the display shows it at the run's final balance (B-R, G axis).
std::pair<double, double> shownFloor( const WindowLitRun &r, const WindowRoom &clipRoom, const WindowRoom &shown )
{
    const LookAssistRenderedPicture picture =
        roomPicture( shown, clipRoom.baseKelvin + r.preset.temperatureDelta, clipRoom.baseTint + r.preset.tintDelta );
    const unsigned char *px = &picture.rgb[( (size_t)50 * kRoomW + 10 ) * 3];
    return { (double)px[2] - (double)px[0], px[1] - ( px[0] + px[2] ) * 0.5 };
}

// The window surface (the patch pixel) as the display shows it at the run's final balance.
LookAssistAutoWhiteBalancePatch shownSurface( const WindowLitRun &r, const WindowRoom &clipRoom, const WindowRoom &shown )
{
    LookAssistAutoWhiteBalancePatch s;
    const LookAssistRenderedPicture picture =
        roomPicture( shown, clipRoom.baseKelvin + r.preset.temperatureDelta, clipRoom.baseTint + r.preset.tintDelta );
    const unsigned char *px = &picture.rgb[( (size_t)r.patch.thumbnailY * kRoomW + r.patch.thumbnailX ) * 3];
    s.valid = r.patch.valid;
    s.greenAxis = px[1] - ( px[0] + px[2] ) * 0.5;
    s.blueAmberAxis = (double)px[2] - (double)px[0];
    return s;
}

// Everything but the balance is master's: verdict, stats flags, tone sliders.
bool sameVerdictAndTone( const WindowLitRun &r, const WindowLitRun &master )
{
    return r.scene == master.scene && r.check.reason == master.check.reason && r.check.applies == master.check.applies
        && r.stats.windowLitInteriorEvidence == master.stats.windowLitInteriorEvidence
        && r.stats.hasSceneEv100 == master.stats.hasSceneEv100
        && r.preset.exposure == master.preset.exposure && r.preset.contrast == master.preset.contrast
        && r.preset.pivot == master.preset.pivot && r.preset.shadows == master.preset.shadows
        && r.preset.highlights == master.preset.highlights && r.preset.vibrance == master.preset.vibrance;
}

} // namespace

TEST(LookAssistScene, M16TheDisplaySearchIsMeasuredAndNeverApplied)
{
    const WindowRoom clipRoom = m16Room();
    const WindowRoom shown = m16DisplayRoom();
    const double deadBand = 2.0;   // the search's own strict-neutral bar (kRefineDeadBand)

    // RED, master: no display question. Shade on the clamped window's balance; the display shows the surface cast.
    const WindowLitRun master = runWindowLit( m16Raw(), clipRoom, 9930, -33 );
    ASSERT_TRUE( master.check.applies );
    ASSERT_TRUE( master.scene == LookAssistScene::Shade );
    ASSERT_TRUE( master.check.displaySearch.result == QStringLiteral("not-run") );
    const LookAssistAutoWhiteBalancePatch masterShown = shownSurface( master, clipRoom, shown );
    std::fprintf( stderr, "M16-CAST master balance=%d/%d shown B-R=%.1f G=%.1f\n", master.check.appliedTemperature,
                  master.check.appliedTint, masterShown.blueAmberAxis, masterShown.greenAxis );
    ASSERT_TRUE( std::fabs( masterShown.greenAxis ) >= deadBand );       // magenta on the display
    ASSERT_TRUE( masterShown.greenAxis < 0.0 );
    ASSERT_TRUE( std::fabs( masterShown.blueAmberAxis ) >= deadBand );   // and blue
    ASSERT_TRUE( masterShown.blueAmberAxis > 0.0 );

    // The same run, measured at the display's levels (the display's neutral is logged, never applied).
    const WindowLitRun r = runWindowLit( m16Raw(), clipRoom, 9930, -33, true, true, Renderer::Room, -1.0, roomRenderer( shown ) );
    const LookAssistAutoWhiteBalancePatch fixedShown = shownSurface( r, clipRoom, shown );
    std::fprintf( stderr, "M16-CAST fixed balance=%d/%d shown B-R=%.1f G=%.1f display_search=%s renders=%d\n",
                  r.check.appliedTemperature, r.check.appliedTint, fixedShown.blueAmberAxis, fixedShown.greenAxis,
                  qPrintable( r.check.displaySearch.result ), r.check.displaySearch.renders );
    ASSERT_TRUE( sameVerdictAndTone( r, master ) );   // no scene-classification change
    ASSERT_TRUE( r.check.displayRendered );
    ASSERT_NEAR( masterShown.blueAmberAxis, r.check.displaySurfaceBlueAmber, 0.5 );   // measured at master's balance
    ASSERT_NEAR( masterShown.greenAxis, r.check.displaySurfaceGreen, 0.5 );
    ASSERT_TRUE( r.check.displaySearch.converged );
    ASSERT_TRUE( r.check.displaySearch.renders >= 1 && r.check.displaySearch.renders <= kLookAssistSurfaceSearchMaxRenders );
    // MEASURE-ONLY (round 2s): the logged display search finds the display's neutral (~8200 K / -18) ...
    ASSERT_TRUE( std::fabs( 1.0e6 / r.check.displaySearch.temperature - 1.0e6 / 8200.0 ) <= 6.0 );
    ASSERT_TRUE( qAbs( r.check.displaySearch.tint + 18 ) <= 6 );
    // ... the guards' verdict is logged as would-apply (daylight-lit at the display's base, the room no more cast) ...
    ASSERT_TRUE( r.check.displayDecision == QStringLiteral("would-apply") );
    ASSERT_TRUE( r.check.displayBaseBlueAmber >= deadBand );
    ASSERT_TRUE( std::fabs( r.check.displayBaseGreen ) <= r.check.displayBaseBlueAmber );
    ASSERT_TRUE( r.check.displayRoomSamples >= kRoomW * kRoomH / 100 );
    ASSERT_TRUE( r.check.displayRoomCastAfter < r.check.displayRoomCastBefore );
    std::fprintf( stderr, "M16-CAST measured display_search=%d/%d decision=%s room_cast=%.1f->%.1f\n",
                  r.check.displaySearch.temperature, r.check.displaySearch.tint, qPrintable( r.check.displayDecision ),
                  r.check.displayRoomCastBefore, r.check.displayRoomCastAfter );
    // ... and NEVER applied: the balance, the preset deltas and the picture the display shows are master's, bit for bit.
    ASSERT_TRUE( r.check.displaySearch.temperature != r.check.appliedTemperature );
    ASSERT_EQ( master.check.appliedTemperature, r.check.appliedTemperature );
    ASSERT_EQ( master.check.appliedTint, r.check.appliedTint );
    ASSERT_EQ( master.preset.temperatureDelta, r.preset.temperatureDelta );
    ASSERT_EQ( master.preset.tintDelta, r.preset.tintDelta );
    ASSERT_EQ( r.check.appliedTemperature, clipRoom.baseKelvin + r.preset.temperatureDelta );
    ASSERT_EQ( r.check.appliedTint, clipRoom.baseTint + r.preset.tintDelta );
    ASSERT_NEAR( masterShown.blueAmberAxis, fixedShown.blueAmberAxis, 0.01 );
    ASSERT_NEAR( masterShown.greenAxis, fixedShown.greenAxis, 0.01 );
    const std::pair<double, double> masterFloor = shownFloor( master, clipRoom, shown );
    const std::pair<double, double> measuredFloor = shownFloor( r, clipRoom, shown );
    ASSERT_NEAR( masterFloor.first, measuredFloor.first, 0.01 );
    ASSERT_NEAR( masterFloor.second, measuredFloor.second, 0.01 );
    // The clip-level search is the one master ran, and the trace still names it.
    ASSERT_TRUE( r.check.search.result == master.check.search.result );
    ASSERT_EQ( master.check.search.temperature, r.check.search.temperature );
    ASSERT_EQ( master.check.search.tint, r.check.search.tint );
}

// Measure-only pin: whatever the display question answers -- every decision it can reach -- the applied balance is the
// clip-level balance master applies. Each scenario reaches a different decision (or none).
TEST(LookAssistScene, M16TheAppliedBalanceIsTheClipLevelBalanceForEveryDecision)
{
    const WindowRoom clipRoom = m16Room();
    const WindowLitRun master = runWindowLit( m16Raw(), clipRoom, 9930, -33 );
    ASSERT_TRUE( master.check.applies );

    WindowRoom curtain = m16DisplayRoom();
    curtain.wallLitByWindow = false;
    curtain.wallKelvin = master.check.appliedTemperature;
    curtain.wallTint = master.check.appliedTint;
    WindowRoom unlit = m16DisplayRoom();
    unlit.wallLuma = 0;
    const LookAssistRenderBalanceFn dark = [unlit]( double, int k, int t, LookAssistRenderedPicture *out ) {
        *out = roomPicture( unlit, k, t );
        for( int y = 0; y < kRoomH; ++y )
            for( int x = 0; x < kRoomW; ++x )
                if( !( x >= 70 && x < 90 && y >= 8 && y < 28 ) )
                {
                    unsigned char *px = &out->rgb[( (size_t)y * kRoomW + x ) * 3];
                    px[0] = px[1] = px[2] = 8;
                }
        return true; };
    const LookAssistRenderBalanceFn fails = []( double, int, int, LookAssistRenderedPicture * ) { return false; };

    struct Scenario { const char *name; LookAssistRenderBalanceFn render; const char *decision; };
    const Scenario scenarios[] = {
        { "would-apply",         roomRenderer( m16DisplayRoom() ),            "would-apply" },
        { "room-worsened",       roomRenderer( curtain ),                     "room-worsened" },
        { "unqualified-at-base", roomRenderer( m16DisplayRoom( 6300, -30 ) ), "unqualified-at-base" },
        { "no-room-evidence",    dark,                                        "no-room-evidence" },
        { "neutral",             roomRenderer( clipRoom ),                    "neutral" },
        { "render-fails",        fails,                                       "not-run" },
    };
    for( const Scenario &s : scenarios )
    {
        const WindowLitRun r = runWindowLit( m16Raw(), clipRoom, 9930, -33, true, true, Renderer::Room, -1.0, s.render );
        std::fprintf( stderr, "M16-CAST every-decision %s: decision=%s display_search=%s %d/%d applied=%d/%d\n", s.name,
                      qPrintable( r.check.displayDecision ), qPrintable( r.check.displaySearch.result ),
                      r.check.displaySearch.temperature, r.check.displaySearch.tint, r.check.appliedTemperature,
                      r.check.appliedTint );
        ASSERT_TRUE( r.check.displayDecision == QString::fromLatin1( s.decision ) );
        ASSERT_FALSE( r.check.displayDecision == QStringLiteral("applied") );   // the label is retired
        ASSERT_TRUE( sameVerdictAndTone( r, master ) );
        ASSERT_EQ( master.check.appliedTemperature, r.check.appliedTemperature );
        ASSERT_EQ( master.check.appliedTint, r.check.appliedTint );
        ASSERT_EQ( master.preset.temperatureDelta, r.preset.temperatureDelta );
        ASSERT_EQ( master.preset.tintDelta, r.preset.tintDelta );
        ASSERT_EQ( clipRoom.baseKelvin + master.preset.temperatureDelta, r.check.appliedTemperature );
        ASSERT_EQ( clipRoom.baseTint + master.preset.tintDelta, r.check.appliedTint );
    }
}

TEST(LookAssistScene, M16DisplayLevelCheckLeavesEverythingElseExactlyAsMaster)
{
    const WindowRoom clipRoom = m16Room();
    const WindowLitRun master = runWindowLit( m16Raw(), clipRoom, 9930, -33 );
    auto sameBalance = []( const WindowLitRun &a, const WindowLitRun &b ) {
        return a.check.appliedTemperature == b.check.appliedTemperature && a.check.appliedTint == b.check.appliedTint
            && a.preset.temperatureDelta == b.preset.temperatureDelta && a.preset.tintDelta == b.preset.tintDelta; };

    // Display and clip levels agree (every non-HQ clip; the helper is a no-op there): neutral already, nothing runs.
    {
        const WindowLitRun r = runWindowLit( m16Raw(), clipRoom, 9930, -33, true, true, Renderer::Room, -1.0,
                                             roomRenderer( clipRoom ) );
        ASSERT_TRUE( r.check.displayRendered );
        ASSERT_TRUE( r.check.displaySearch.result == QStringLiteral("not-run") );
        ASSERT_TRUE( sameVerdictAndTone( r, master ) && sameBalance( r, master ) );
    }
    // The display-level neutral is warmer than the not-night gate (5500 K) or off the daylight tint (+20): the search
    // pins on the window's edge, does not converge, and the clip-level balance stands.
    for( const WindowRoom &shown : { m16DisplayRoom( 5500, -3 ), m16DisplayRoom( 7600, 20 ) } )
    {
        const WindowLitRun r = runWindowLit( m16Raw(), clipRoom, 9930, -33, true, true, Renderer::Room, -1.0,
                                             roomRenderer( shown ) );
        ASSERT_TRUE( r.check.displayRendered );
        ASSERT_FALSE( r.check.displaySearch.converged );
        ASSERT_TRUE( sameVerdictAndTone( r, master ) && sameBalance( r, master ) );
    }
    // A display render that fails, or answers in another geometry: nothing to ask, master's balance.
    {
        const LookAssistRenderBalanceFn fails = []( double, int, int, LookAssistRenderedPicture * ) { return false; };
        const LookAssistRenderBalanceFn other = []( double, int k, int t, LookAssistRenderedPicture *out ) {
            *out = roomPicture( m16DisplayRoom(), k, t ); out->downscaleFactor = kRoomDownscale + 1; return true; };
        for( const LookAssistRenderBalanceFn &display : { fails, other } )
        {
            const WindowLitRun r = runWindowLit( m16Raw(), clipRoom, 9930, -33, true, true, Renderer::Room, -1.0, display );
            ASSERT_FALSE( r.check.displayRendered );
            ASSERT_TRUE( sameVerdictAndTone( r, master ) && sameBalance( r, master ) );
        }
    }
    // Without the live rule (colour only, no aperture bound) the display is never asked: the verdict stays night.
    {
        const WindowLitRun colourOnly = runWindowLit( fixtureRawStats(), clipRoom, 9930, -33, true, true, Renderer::Room,
                                                      -1.0, roomRenderer( m16DisplayRoom() ) );
        ASSERT_FALSE( colourOnly.check.displayRendered );
        ASSERT_TRUE( colourOnly.scene == LookAssistScene::Night );
        ASSERT_TRUE( untouched( colourOnly, runWindowLit( fixtureRawStats(), clipRoom, 9930, -33, false ) ) );
    }
    // A true night light never reaches the display question (its verdict is decided first, exactly as master).
    {
        const WindowRoom sodium = roomNeutralAt( 2100, 10 );
        const WindowLitRun r = runWindowLit( m16Raw(), sodium, 2100, 10, true, true, Renderer::Room, -1.0,
                                             roomRenderer( m16DisplayRoom() ) );
        ASSERT_FALSE( r.check.applies );
        ASSERT_FALSE( r.check.displayRendered );
        ASSERT_TRUE( r.scene == LookAssistScene::Night );
    }
}

// Round 2 (sol r1 blocker): the display search converges on ONE surface, and a coloured one converges as readily as a
// window. sol's counter-example: the M16 geometry, clip response and 9930 / -33 solve, but the bright surface is a pale
// lavender curtain with the display surface's response, in a room that is already neutral at master's balance. Round 1
// applied ~8214 / -21 there (sol's arithmetic) and cast the room amber-green. Master's balance must stand.
TEST(LookAssistScene, M16DisplaySearchKeepsMasterForALavenderCurtainInANeutralRoom)
{
    const WindowRoom clipRoom = m16Room();
    const WindowLitRun master = runWindowLit( m16Raw(), clipRoom, 9930, -33 );
    ASSERT_TRUE( master.check.applies );
    WindowRoom curtain = m16DisplayRoom();
    curtain.wallLitByWindow = false;
    curtain.wallKelvin = master.check.appliedTemperature;
    curtain.wallTint = master.check.appliedTint;
    const std::pair<double, double> masterFloor = shownFloor( master, clipRoom, curtain );
    ASSERT_TRUE( std::fabs( masterFloor.first ) < 1.0 && std::fabs( masterFloor.second ) < 1.0 );   // neutral room

    const WindowLitRun r = runWindowLit( m16Raw(), clipRoom, 9930, -33, true, true, Renderer::Room, -1.0,
                                         roomRenderer( curtain ) );
    const std::pair<double, double> floor = shownFloor( r, clipRoom, curtain );
    std::fprintf( stderr, "M16-CAST lavender decision=%s search=%s %d/%d room_cast=%.1f->%.1f applied=%d/%d floor B-R=%.1f G=%.1f\n",
                  qPrintable( r.check.displayDecision ), qPrintable( r.check.displaySearch.result ),
                  r.check.displaySearch.temperature, r.check.displaySearch.tint, r.check.displayRoomCastBefore,
                  r.check.displayRoomCastAfter, r.check.appliedTemperature, r.check.appliedTint, floor.first, floor.second );
    ASSERT_TRUE( r.check.displaySearch.converged );   // the curtain alone converges, exactly as in round 1
    ASSERT_TRUE( r.check.displayDecision == QStringLiteral("room-worsened") );
    ASSERT_TRUE( r.check.displayRoomCastAfter > r.check.displayRoomCastBefore + 1.0 );
    ASSERT_TRUE( sameVerdictAndTone( r, master ) );
    ASSERT_EQ( master.check.appliedTemperature, r.check.appliedTemperature );
    ASSERT_EQ( master.check.appliedTint, r.check.appliedTint );
    ASSERT_EQ( master.preset.temperatureDelta, r.preset.temperatureDelta );
    ASSERT_EQ( master.preset.tintDelta, r.preset.tintDelta );
    ASSERT_TRUE( std::fabs( floor.first ) < 1.0 && std::fabs( floor.second ) < 1.0 );   // and the room stays neutral
}

// sol r2 blocker (the reason the applying path is split to LOOK-ASSIST-M16-CAST-2): the room guard only looks at pixels
// darker than 0.75 x the surface's luma (kLookAssistRoomMaxLumaOfSurface), so a BRIGHT neutral wall (luma 130 against the
// window's 150: excluded) is invisible to it, and a DIM coloured rug that answers the balance as the window does (luma 80)
// is the only "room" it sees: the rug gets less cast at the display's neutral, the guard says would-apply, and the bright
// wall -- neutral at master's balance -- would be cast. Measure-only, so master's balance stands trivially; what this pins
// is that the guard's verdict is LOGGED HONESTLY. KNOWN CAST-2 BUG: "would-apply" here is wrong, and CAST-2 must flip it
// (the room guard has to see the bright wall); it is documented, not fixed, in this PR.
TEST(LookAssistScene, M16BrightNeutralWallAndDimRugKeepMastersBalanceAndLogTheKnownGuardGap)
{
    const WindowRoom clipRoom = m16Room();
    const WindowLitRun master = runWindowLit( m16Raw(), clipRoom, 9930, -33 );
    ASSERT_TRUE( master.check.applies );
    WindowRoom rug = m16DisplayRoom();   // floor luma 80, lit by the window's light: the dim coloured rug
    WindowRoom wall = m16DisplayRoom();
    wall.wallLuma = 130;                 // brighter than 0.75 x the window's 150 (112.5)
    wall.wallLitByWindow = false;        // a neutral wall: neutral at master's balance
    wall.wallKelvin = master.check.appliedTemperature;
    wall.wallTint = master.check.appliedTint;
    const LookAssistRenderBalanceFn brightWallDimRug = [rug, wall]( double, int k, int t, LookAssistRenderedPicture *out ) {
        *out = roomPicture( rug, k, t );
        const LookAssistRenderedPicture w = roomPicture( wall, k, t );
        for( int y = 36; y < kRoomH; ++y )
            for( int x = kRoomW / 2; x < kRoomW; ++x )
                for( int c = 0; c < 3; ++c )
                    out->rgb[( (size_t)y * kRoomW + x ) * 3 + c] = w.rgb[( (size_t)y * kRoomW + x ) * 3 + c];
        return true; };

    const WindowLitRun r = runWindowLit( m16Raw(), clipRoom, 9930, -33, true, true, Renderer::Room, -1.0, brightWallDimRug );
    std::fprintf( stderr, "M16-CAST bright-wall+dim-rug decision=%s display_search=%s %d/%d room_cast=%.1f->%.1f samples=%d applied=%d/%d\n",
                  qPrintable( r.check.displayDecision ), qPrintable( r.check.displaySearch.result ),
                  r.check.displaySearch.temperature, r.check.displaySearch.tint, r.check.displayRoomCastBefore,
                  r.check.displayRoomCastAfter, r.check.displayRoomSamples, r.check.appliedTemperature, r.check.appliedTint );
    ASSERT_TRUE( sameVerdictAndTone( r, master ) );
    ASSERT_EQ( master.check.appliedTemperature, r.check.appliedTemperature );
    ASSERT_EQ( master.check.appliedTint, r.check.appliedTint );
    ASSERT_EQ( master.preset.temperatureDelta, r.preset.temperatureDelta );
    ASSERT_EQ( master.preset.tintDelta, r.preset.tintDelta );
    // The honest verdict: the guard sees only the rug, whose cast falls, so it says would-apply (the CAST-2 bug).
    ASSERT_TRUE( r.check.displaySearch.converged );
    ASSERT_TRUE( r.check.displayDecision == QStringLiteral("would-apply") );
    ASSERT_TRUE( r.check.displayRoomCastAfter < r.check.displayRoomCastBefore );
    // ... and the harm that verdict would do is real: the bright wall, neutral at master's balance, is cast at the found one.
    const LookAssistRenderedPicture wallAtMaster = roomPicture( wall, master.check.appliedTemperature, master.check.appliedTint );
    const LookAssistRenderedPicture wallAtFound = roomPicture( wall, r.check.displaySearch.temperature, r.check.displaySearch.tint );
    const size_t probe = ( (size_t)50 * kRoomW + 80 ) * 3;
    const double castMaster = std::fabs( (double)wallAtMaster.rgb[probe + 2] - (double)wallAtMaster.rgb[probe] );
    const double castFound = std::fabs( (double)wallAtFound.rgb[probe + 2] - (double)wallAtFound.rgb[probe] );
    std::fprintf( stderr, "M16-CAST bright wall B-R at master=%.1f at found=%.1f\n", castMaster, castFound );
    ASSERT_TRUE( castMaster < 1.0 );
    ASSERT_TRUE( castFound >= 2.0 );
}

// Round 2 (fable r1): the surface is qualified at the DISPLAY's levels before it may drive the search: at the receipt's
// base its cast must be a daylight light's -- bluer than the base by more than the dead band, and no more green / magenta
// than blue. Each case here would otherwise converge AND pass the room guard (the floor shares the surface's light), so
// each conjunct is killed on its own: a magenta-dominant cast (6300 K / -30: B-R +6, G -10 at base) and a neutral within
// the dead band of the base (6030 K / 0: B-R 0 at base, its light no bluer than the not-night gate can tell).
TEST(LookAssistScene, M16DisplaySearchNeedsADaylightLitSurfaceAtTheDisplayBase)
{
    const WindowRoom clipRoom = m16Room();
    const WindowLitRun master = runWindowLit( m16Raw(), clipRoom, 9930, -33 );
    ASSERT_TRUE( master.check.applies );
    for( const WindowRoom &shown : { m16DisplayRoom( 6300, -30 ), m16DisplayRoom( 6030, 0 ) } )
    {
        const WindowLitRun r = runWindowLit( m16Raw(), clipRoom, 9930, -33, true, true, Renderer::Room, -1.0,
                                             roomRenderer( shown ) );
        std::fprintf( stderr, "M16-CAST unqualified %d/%d decision=%s base B-R=%.1f G=%.1f\n", shown.neutralKelvin,
                      shown.neutralTint, qPrintable( r.check.displayDecision ), r.check.displayBaseBlueAmber,
                      r.check.displayBaseGreen );
        ASSERT_TRUE( r.check.displayRendered );
        ASSERT_TRUE( r.check.displayDecision == QStringLiteral("unqualified-at-base") );
        ASSERT_TRUE( r.check.displaySearch.result == QStringLiteral("not-run") );
        ASSERT_TRUE( sameVerdictAndTone( r, master ) );
        ASSERT_EQ( master.check.appliedTemperature, r.check.appliedTemperature );
        ASSERT_EQ( master.check.appliedTint, r.check.appliedTint );
    }
}

// Round 2: a room with no near-neutral evidence darker than the surface cannot show the balance is harmless, so it would
// not applied: the M16 display surface with every pixel off the window held below the room's luma floor (20).
TEST(LookAssistScene, M16DisplaySearchNeedsRoomEvidence)
{
    const WindowRoom clipRoom = m16Room();
    const WindowLitRun master = runWindowLit( m16Raw(), clipRoom, 9930, -33 );
    WindowRoom unlit = m16DisplayRoom();
    unlit.wallLuma = 0;
    const LookAssistRenderBalanceFn dark = [unlit]( double, int k, int t, LookAssistRenderedPicture *out ) {
        *out = roomPicture( unlit, k, t );
        for( int y = 0; y < kRoomH; ++y )
            for( int x = 0; x < kRoomW; ++x )
                if( !( x >= 70 && x < 90 && y >= 8 && y < 28 ) )
                {
                    unsigned char *px = &out->rgb[( (size_t)y * kRoomW + x ) * 3];
                    px[0] = px[1] = px[2] = 8;
                }
        return true; };
    const WindowLitRun r = runWindowLit( m16Raw(), clipRoom, 9930, -33, true, true, Renderer::Room, -1.0, dark );
    ASSERT_TRUE( r.check.displaySearch.converged );
    ASSERT_TRUE( r.check.displayDecision == QStringLiteral("no-room-evidence") );
    ASSERT_TRUE( sameVerdictAndTone( r, master ) );
    ASSERT_EQ( master.check.appliedTemperature, r.check.appliedTemperature );
    ASSERT_EQ( master.check.appliedTint, r.check.appliedTint );
}

TEST(LookAssistScene, BothConsumersAskTheWindowLitCheckAtTheDisplayLevels)
{
    const QString applier = readRepoFile( QStringLiteral("src/batch/ReceiptApplier.cpp") );
    const QString window = readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") );
    ASSERT_FALSE( applier.isEmpty() );
    ASSERT_FALSE( window.isEmpty() );
    const QString assignments[] = {
        QStringLiteral("windowLitRequest.renderDisplayBalance = renderOnAnalysisWorker( ReceiptApplier::lookAssistMeasureOnlyDisplayRenderer("),
        QStringLiteral("windowLitRequest.renderDisplayBalance = lookAssistMeasureOnlyDisplayRenderer(") };
    const QString consumers[] = { window, applier };
    for( int i = 0; i < 2; ++i )
    {
        const QString &consumer = consumers[i];
        ASSERT_EQ( 1, consumer.count( QStringLiteral("renderDisplayBalance =") ) );
        ASSERT_EQ( 1, consumer.count( assignments[i] ) );
        const int copied = consumer.indexOf( QStringLiteral("LookAssistWhiteBalanceRequest windowLitRequest = wbRequest;") );
        const int assigned = consumer.indexOf( assignments[i] );
        const int check = consumer.indexOf( QStringLiteral("resolveLookAssistWindowLitInterior(") );
        ASSERT_TRUE( copied > 0 && assigned > copied && check > assigned );
    }
    // The display renderer is the measure-only (isolated, read-only) render with the display's levels, nothing else.
    const int displayRenderer = applier.indexOf( QStringLiteral("LookAssistRenderBalanceFn ReceiptApplier::lookAssistMeasureOnlyDisplayRenderer(") );
    ASSERT_TRUE( displayRenderer > 0 );
    ASSERT_TRUE( applier.indexOf( QStringLiteral("cpuCores, true, true, expired );"), displayRenderer ) > displayRenderer );
    ASSERT_TRUE( applier.contains( QStringLiteral("if( displayLevels ) settings.flags |= MLV_PROCESSED_THUMBNAIL_DISPLAY_LEVELS;") ) );
}

// LOOK-ASSIST-UNDEREXPOSED-DAYLIGHT-AUTO-EXPOSURE-1: a display meter whose median is one code value carries no
// mid-tone reading, so the exposure is the highlight (p99) cap, not the fallback 0. M16-1457 (median 1, p95 21,
// p99 27) got exposure 0 while M16-1243 (median 2, p99 20) got 380: one code value decided +3.8 stops vs none.
TEST(LookAssistScene, ADisplayMedianOfOneCodeValueLetsTheHighlightsGovernTheExposure)
{
    // RAW thumbnail statistics shaped like M16-1457.
    LookAssistStats raw;
    raw.median = 32; raw.p05 = 31; raw.p95 = 33; raw.p99 = 33;
    raw.dynamicRange = 2; raw.clipLow = 0.0; raw.clipHigh = 0.0;

    const auto meter = []( double median, double p95, double p99 ) {
        LookAssistStats d;
        d.median = median; d.p95 = p95; d.p99 = p99;
        return d;
    };

    // (a) Night, display {1, 21, 27} (M16-1457): the p99 cap, bounded to 380. Was 0.
    const LookAssistStats m1457 = meter( 1, 21, 27 );
    ASSERT_EQ( 380, presetForLookAssistScene( LookAssistScene::Night, raw, nullptr, &m1457 ).exposure );
    // (b) Shade, display {1, 19, 25}.
    const LookAssistStats shadeMeter = meter( 1, 19, 25 );
    ASSERT_EQ( 380, presetForLookAssistScene( LookAssistScene::Shade, raw, nullptr, &shadeMeter ).exposure );

    // (c) Unchanged: display {2, 16, 20} (M16-1243) -> 380 for Night and Shade.
    const LookAssistStats m1243 = meter( 2, 16, 20 );
    ASSERT_EQ( 380, presetForLookAssistScene( LookAssistScene::Night, raw, nullptr, &m1243 ).exposure );
    ASSERT_EQ( 380, presetForLookAssistScene( LookAssistScene::Shade, raw, nullptr, &m1243 ).exposure );

    // At the same applied exposure the median-1 frame gets exactly the median-2 frame's preset: nothing else moves.
    const LookAssistPreset viaCap = presetForLookAssistScene( LookAssistScene::Night, raw, nullptr, &m1457 );
    const LookAssistPreset viaMedian = presetForLookAssistScene( LookAssistScene::Night, raw, nullptr, &m1243 );
    ASSERT_EQ( viaMedian.contrast, viaCap.contrast );
    ASSERT_EQ( viaMedian.pivot, viaCap.pivot );
    ASSERT_EQ( viaMedian.shadows, viaCap.shadows );
    ASSERT_EQ( viaMedian.highlights, viaCap.highlights );
    ASSERT_EQ( viaMedian.vibrance, viaCap.vibrance );
    ASSERT_EQ( viaMedian.temperatureDelta, viaCap.temperatureDelta );
    ASSERT_EQ( viaMedian.tintDelta, viaCap.tintDelta );

    // (d) Unchanged: an unreadable black frame {1, 1, 1} keeps exposure 0.
    const LookAssistStats black = meter( 1, 1, 1 );
    ASSERT_EQ( 0, presetForLookAssistScene( LookAssistScene::Night, raw, nullptr, &black ).exposure );
    ASSERT_EQ( 0, presetForLookAssistScene( LookAssistScene::Shade, raw, nullptr, &black ).exposure );

    // (e) The display.median 50 / p99 120 case per scene target (64/82/96/110); P1-4 enforces
    // BrightSun <= 0 after the display meter so displayStats never lifts BrightSun positive.
    const LookAssistStats mid = meter( 50, 100, 120 );
    ASSERT_EQ( 36, presetForLookAssistScene( LookAssistScene::Night, raw, nullptr, &mid ).exposure );
    ASSERT_EQ( 71, presetForLookAssistScene( LookAssistScene::ArtificialLights, raw, nullptr, &mid ).exposure );
    ASSERT_EQ( 94, presetForLookAssistScene( LookAssistScene::Shade, raw, nullptr, &mid ).exposure );
    ASSERT_EQ( 0, presetForLookAssistScene( LookAssistScene::BrightSun, raw, nullptr, &mid ).exposure );
}

// LOOK-ASSIST-UNDEREXPOSED-DAYLIGHT-AUTO-EXPOSURE-1 r2 (PR #792, review ask 792-I1): the median-one branch away from
// the +380 clamp. The test above only reaches it with p99 25/27, where the cap (log2(440/p99)*100, about +410)
// is clamped to +380, so a wrong cap would still pass. These rows pin the UNSATURATED cap, the p99 > 1 boundary,
// the controls the branch must leave alone, and the shared override in the other two scenes.
// Expected values: displayCap = qRound( log2( 440 / p99 ) * 100 ), then qBound( -120, ., 380 ).
//   p99 128 -> log2(3.4375)   = 1.7814 -> 178
// r3 (Grok G3) narrows the branch to 16 < p99 <= 235 with at most 0.2% of the meter above 235; p99 255 (was +79)
// and p99 2 (was +778 -> 380) now keep 0. Their tests follow, each with its rationale.
namespace {
LookAssistStats lookAssistMedianOneRaw1457()
{
    // RAW thumbnail statistics shaped like M16-1457 (the same raw the test above uses).
    LookAssistStats raw;
    raw.median = 32; raw.p05 = 31; raw.p95 = 33; raw.p99 = 33;
    raw.dynamicRange = 2; raw.clipLow = 0.0; raw.clipHigh = 0.0;
    return raw;
}

LookAssistStats lookAssistMedianOneMeter( double median, double p95, double p99 )
{
    LookAssistStats d;
    d.median = median; d.p95 = p95; d.p99 = p99;
    return d;
}
}

// 792-I1 row 1: median one, p99 128: the cap is unsaturated (+178), and the meter's value replaces the raw path's.
TEST(LookAssistScene, ADisplayMedianOfOneWithP99Of128GetsTheUnsaturatedHighlightCap)
{
    const LookAssistStats raw = lookAssistMedianOneRaw1457();
    const LookAssistStats meter = lookAssistMedianOneMeter( 1, 96, 128 );
    ASSERT_EQ( 178, presetForLookAssistScene( LookAssistScene::Night, raw, nullptr, &meter ).exposure );
    ASSERT_EQ( 178, presetForLookAssistScene( LookAssistScene::Shade, raw, nullptr, &meter ).exposure );

    // A readable Shade raw whose own path gives +78 (median 56 -> target 112 is +100; the p95 100 ceiling 172 caps
    // at +78): the median-one display meter still governs, at its p99 cap.
    LookAssistStats readable;
    readable.median = 56; readable.p05 = 20; readable.p95 = 100; readable.p99 = 120;
    readable.dynamicRange = 100; readable.clipLow = 0.0; readable.clipHigh = 0.0;
    ASSERT_EQ( 78, presetForLookAssistScene( LookAssistScene::Shade, readable, nullptr, nullptr ).exposure );
    ASSERT_EQ( 178, presetForLookAssistScene( LookAssistScene::Shade, readable, nullptr, &meter ).exposure );
}

// r3 (Grok G3): median one, p99 255 (the top display code value). At least 1% of the frame is above video white
// (235), so the lift (the cap was +79 on 27ba24c1) would only push it further into clip: no lift.
TEST(LookAssistScene, ADisplayMedianOfOneWithP99Of255IsNotLiftedPastVideoWhite)
{
    const LookAssistStats raw = lookAssistMedianOneRaw1457();
    const LookAssistStats meter = lookAssistMedianOneMeter( 1, 200, 255 );
    ASSERT_EQ( 0, presetForLookAssistScene( LookAssistScene::Night, raw, nullptr, &meter ).exposure );
    ASSERT_EQ( 0, presetForLookAssistScene( LookAssistScene::Shade, raw, nullptr, &meter ).exposure );
}

// r3 (Grok G3): the video-white boundary. p99 235 is at video white, not above it, so it keeps the cap
// (log2(440/235) = 0.9049 -> +90); p99 236 is above it and gets no lift (it was +90 on 27ba24c1).
TEST(LookAssistScene, ADisplayMedianOfOneLiftStopsAtAP99AboveVideoWhite)
{
    const LookAssistStats raw = lookAssistMedianOneRaw1457();
    const LookAssistStats atWhite = lookAssistMedianOneMeter( 1, 200, 235 );
    const LookAssistStats aboveWhite = lookAssistMedianOneMeter( 1, 200, 236 );
    ASSERT_EQ( 90, presetForLookAssistScene( LookAssistScene::Night, raw, nullptr, &atWhite ).exposure );
    ASSERT_EQ( 0, presetForLookAssistScene( LookAssistScene::Night, raw, nullptr, &aboveWhite ).exposure );
    ASSERT_EQ( 0, presetForLookAssistScene( LookAssistScene::Shade, raw, nullptr, &aboveWhite ).exposure );
}

// r3 (Grok G3): the clipped-pixel check, measured. A frame whose p99 (120) is well below white can still hold a
// specular patch above video white; when that share is over 0.2% (the raw path's clip threshold) the lift would clip
// it, so there is no lift. The meter is the analyzer's own reading of a synthetic display thumbnail: 9000 px at luma
// 1, 950 at 120 and 50 (0.5%) at 250 -> median 1, p99 120, so 27ba24c1 lifted it by log2(440/120) -> +187.
// With 10 px (0.1%) at 250 the lift stays.
TEST(LookAssistScene, ADisplayMedianOfOneLiftIsWithheldWhenTheMeterSeesClippedPixels)
{
    const auto thumbnail = []( int whitePixels ) {
        std::vector<unsigned char> rgb( 10000 * 3, 1 );
        for( int i = 9000; i < 10000 - whitePixels; ++i )
            rgb[i * 3 + 0] = rgb[i * 3 + 1] = rgb[i * 3 + 2] = 120;
        for( int i = 10000 - whitePixels; i < 10000; ++i )
            rgb[i * 3 + 0] = rgb[i * 3 + 1] = rgb[i * 3 + 2] = 250;
        return analyzeLookAssistThumbnail( rgb.data(), 100, 100 );
    };
    const LookAssistStats raw = lookAssistMedianOneRaw1457();
    const LookAssistStats clipped = thumbnail( 50 );
    ASSERT_EQ( 1.0, clipped.median );
    ASSERT_EQ( 120.0, clipped.p99 );
    ASSERT_EQ( 0, presetForLookAssistScene( LookAssistScene::Night, raw, nullptr, &clipped ).exposure );
    ASSERT_EQ( 0, presetForLookAssistScene( LookAssistScene::Shade, raw, nullptr, &clipped ).exposure );

    const LookAssistStats specks = thumbnail( 10 );
    ASSERT_EQ( 1.0, specks.median );
    ASSERT_EQ( 120.0, specks.p99 );
    ASSERT_EQ( 187, presetForLookAssistScene( LookAssistScene::Night, raw, nullptr, &specks ).exposure );
}

// r3 adversary A1: a clipped pixel is any channel above 235, not luma above 235. A saturated red (255, 0, 0) is luma
// 53, green 182 and blue 18, so a luma count missed 0.5% of single-channel clip and lifted the frame +187.
TEST(LookAssistScene, ADisplayMedianOfOneLiftCountsASaturatedSingleChannelAsClipped)
{
    const LookAssistStats raw = lookAssistMedianOneRaw1457();
    for( int channel = 0; channel < 3; ++channel )
    {
        std::vector<unsigned char> rgb( 10000 * 3, 1 );
        for( int i = 9000; i < 9950; ++i )
            rgb[i * 3 + 0] = rgb[i * 3 + 1] = rgb[i * 3 + 2] = 120;
        for( int i = 9950; i < 10000; ++i )
        {
            rgb[i * 3 + 0] = rgb[i * 3 + 1] = rgb[i * 3 + 2] = 0;
            rgb[i * 3 + channel] = 255;
        }
        const LookAssistStats meter = analyzeLookAssistThumbnail( rgb.data(), 100, 100 );
        ASSERT_EQ( 1.0, meter.median );
        ASSERT_EQ( 120.0, meter.p99 );
        ASSERT_EQ( 0, presetForLookAssistScene( LookAssistScene::Night, raw, nullptr, &meter ).exposure );
        ASSERT_EQ( 0, presetForLookAssistScene( LookAssistScene::Shade, raw, nullptr, &meter ).exposure );
    }
}

// r3 (Grok G3): the p99 floor. A median-one frame whose p99 is at or below video black (16) has no highlight to
// meter: lifting it 3.8 stops lifts noise. p99 2 and 16 got +380 on 27ba24c1 and now get no lift; p99 17, the
// first value past the floor, keeps the cap (log2(440/17) -> +469, bounded to +380).
TEST(LookAssistScene, ADisplayMedianOfOneWithP99AtOrBelowVideoBlackIsNotLifted)
{
    const LookAssistStats raw = lookAssistMedianOneRaw1457();
    const LookAssistStats two = lookAssistMedianOneMeter( 1, 2, 2 );
    const LookAssistStats atBlack = lookAssistMedianOneMeter( 1, 12, 16 );
    const LookAssistStats pastBlack = lookAssistMedianOneMeter( 1, 12, 17 );
    ASSERT_EQ( 0, presetForLookAssistScene( LookAssistScene::Night, raw, nullptr, &two ).exposure );
    ASSERT_EQ( 0, presetForLookAssistScene( LookAssistScene::Shade, raw, nullptr, &two ).exposure );
    ASSERT_EQ( 0, presetForLookAssistScene( LookAssistScene::Night, raw, nullptr, &atBlack ).exposure );
    ASSERT_EQ( 380, presetForLookAssistScene( LookAssistScene::Night, raw, nullptr, &pastBlack ).exposure );
    ASSERT_EQ( 380, presetForLookAssistScene( LookAssistScene::Shade, raw, nullptr, &pastBlack ).exposure );
}

// 792-I1 row 4 (controls, unchanged by the fix): a median of 0 skips the display branch exactly as no meter does,
// and a black meter (median one, p99 one: below the p99 floor) keeps exposure 0 in every scene.
TEST(LookAssistScene, ADisplayMedianOfZeroNullOrBlackMeterKeepsItsFallback)
{
    LookAssistStats readable;
    readable.median = 56; readable.p05 = 20; readable.p95 = 100; readable.p99 = 120;
    readable.dynamicRange = 100; readable.clipLow = 0.0; readable.clipHigh = 0.0;
    const LookAssistStats zero = lookAssistMedianOneMeter( 0, 96, 128 );
    ASSERT_EQ( 78, presetForLookAssistScene( LookAssistScene::Shade, readable, nullptr, nullptr ).exposure );
    ASSERT_EQ( 78, presetForLookAssistScene( LookAssistScene::Shade, readable, nullptr, &zero ).exposure );

    const LookAssistStats raw = lookAssistMedianOneRaw1457();
    const LookAssistScene scenes[] = { LookAssistScene::Night, LookAssistScene::ArtificialLights,
                                       LookAssistScene::Shade, LookAssistScene::BrightSun };
    const LookAssistStats black = lookAssistMedianOneMeter( 1, 1, 1 );
    for( const LookAssistScene scene : scenes )
    {
        const LookAssistPreset none = presetForLookAssistScene( scene, raw, nullptr, nullptr );
        const LookAssistPreset viaZero = presetForLookAssistScene( scene, raw, nullptr, &zero );
        ASSERT_EQ( none.exposure, viaZero.exposure );
        ASSERT_EQ( none.highlights, viaZero.highlights );
        ASSERT_EQ( 0, presetForLookAssistScene( scene, raw, nullptr, &black ).exposure );
    }
}

// 792-I1 row 5 + P1-4: ArtificialLights still gets the median-one p99 highlight cap (+178),
// while BrightSun enforces its exposure <= 0 invariant after the display meter as well.
TEST(LookAssistScene, ADisplayMedianOfOneIgnoresTheSceneTargetInArtificialLightsAndBrightSun)
{
    const LookAssistStats raw = lookAssistMedianOneRaw1457();
    const LookAssistStats meter = lookAssistMedianOneMeter( 1, 96, 128 );
    ASSERT_TRUE( presetForLookAssistScene( LookAssistScene::BrightSun, raw, nullptr, nullptr ).exposure <= 0 );
    ASSERT_EQ( 178, presetForLookAssistScene( LookAssistScene::ArtificialLights, raw, nullptr, &meter ).exposure );
    ASSERT_EQ( 0, presetForLookAssistScene( LookAssistScene::BrightSun, raw, nullptr, &meter ).exposure );
}
// ---- LOOK-ASSIST-GREEN-ARTIFACT-FALLBACK-AT-LIFTED-EXPOSURE-1: the GUI's safety decision, moved into the shared TU. ----
// Every number below is a logged look_assist.apply.post_balance value (dual-venue evidence on Bachelor CUDA):
//   M16-1456 after  022e23bd:55  warning=localized-green-artifact balance 182/176/160 visible 15.936 ratio 0.264442 axis 45.833
//   M16-1456 before f26387ad     warning=none balance 38/38/30 visible 5.646 ratio 0.029882 axis 31.326 (exposure 0)
//   M16-1457 after  cef7b02c:56  warning=none balance 76/81/81 visible 2.847 ratio 0.090065 axis 40.170 (preset_exp 380)
//   M16-1243 cin.   792bf56c:58  warning=localized-green-artifact balance 130/142/127 visible 7.103 ratio 0.115235 axis 57.443
// postNeutralGreenAxis is balanceG - (balanceR + balanceB) / 2 of the same line.
namespace
{
int safetyAction( const char *warning, double ratio, double axis, double visible, bool post,
                  int applied, int baseline, double neutralGreenAxis )
{
    return static_cast<int>( lookAssistSafetyAction( QString::fromLatin1( warning ), ratio, axis, visible, post,
                                                     applied, baseline, neutralGreenAxis ) );
}
const int kKeep = static_cast<int>( LookAssistSafetyAction::Keep );
const int kRetreat = static_cast<int>( LookAssistSafetyAction::RetreatExposure );
const int kRevert = static_cast<int>( LookAssistSafetyAction::RevertBaseline );
}

// (a) M16-1456 at #792's lifted exposure: a green warning over a neutral that stays neutral (green_axis 5.0) and an
// exposure the analysis raised (0 -> 380). The exposure is retreated, not the whole look.
TEST(LookAssistScene, SafetyRetreatsTheExposureOfM16_1456LiftedGreenArtifact)
{
    ASSERT_EQ( kRetreat, safetyAction( "localized-green-artifact", 0.264442, 45.833, 15.936, true, 380, 0,
                                       176.0 - ( 182.0 + 160.0 ) * 0.5 ) );
}

// (a') The neutral gate's boundary (8.0 inclusive) and the global green cast, which takes the same retreat.
TEST(LookAssistScene, SafetyRetreatNeutralGateIsEightInclusive)
{
    ASSERT_EQ( kRetreat, safetyAction( "localized-green-artifact", 0.264442, 45.833, 15.936, true, 380, 0, 8.0 ) );
    ASSERT_EQ( kRevert, safetyAction( "localized-green-artifact", 0.264442, 45.833, 15.936, true, 380, 0, 8.001 ) );
    ASSERT_EQ( kRetreat, safetyAction( "global-green-cast", 0.05, 20.0, 9.0, true, 380, 0, 5.0 ) );
    ASSERT_EQ( kRevert, safetyAction( "global-green-cast", 0.05, 20.0, 9.0, true, 380, 0, 8.5 ) );
}

// (b) The rungs: half and a quarter of the excess over the baseline, descending, never the applied or the baseline
// exposure and never twice the same value.
TEST(LookAssistScene, SafetyRetreatRungsAreHalfThenQuarterOfTheExcess)
{
    const QVector<int> m1456 = lookAssistSafetyRetreatRungs( 380, 0 );
    ASSERT_EQ( 2, m1456.size() );
    ASSERT_EQ( 190, m1456.at( 0 ) );
    ASSERT_EQ( 95, m1456.at( 1 ) );

    const QVector<int> small = lookAssistSafetyRetreatRungs( 5, 0 );
    ASSERT_EQ( 2, small.size() );
    ASSERT_EQ( 2, small.at( 0 ) );
    ASSERT_EQ( 1, small.at( 1 ) );

    const QVector<int> two = lookAssistSafetyRetreatRungs( 2, 0 );   // 1 and 0: 0 is the baseline
    ASSERT_EQ( 1, two.size() );
    ASSERT_EQ( 1, two.at( 0 ) );

    const QVector<int> offset = lookAssistSafetyRetreatRungs( 300, 100 );
    ASSERT_EQ( 2, offset.size() );
    ASSERT_EQ( 200, offset.at( 0 ) );
    ASSERT_EQ( 150, offset.at( 1 ) );

    ASSERT_EQ( 0, lookAssistSafetyRetreatRungs( 1, 0 ).size() );
    ASSERT_EQ( 0, lookAssistSafetyRetreatRungs( 0, 0 ).size() );
    ASSERT_EQ( 0, lookAssistSafetyRetreatRungs( 0, 380 ).size() );
}

// (c) M16-1456 before the lift (exposure 0): the same frame reads no warning, so the bottom rung of the retreat is clean.
TEST(LookAssistScene, SafetyM16_1456AtBaselineExposureHasNoWarning)
{
    LookAssistStats s;
    s.greenArtifactRatio = 0.029882;
    s.greenArtifactMeanAxis = 31.326;
    s.balanceR = 38.0;
    s.balanceG = 38.0;
    s.balanceB = 30.0;
    ASSERT_TRUE( lookAssistColorCastWarning( true, s, 5.646, 5500, s.balanceB - s.balanceR ) == QStringLiteral("none") );
}

// (d) M16-1457 after #792: no warning, kept. (e) M16-1243 Cinematic: a localized green warning below the fail-closed
// line, kept. Neither is touched by the retreat.
TEST(LookAssistScene, SafetyKeepsM16_1457AndM16_1243Cinematic)
{
    ASSERT_EQ( kKeep, safetyAction( "none", 0.090065, 40.170, 2.847, true, 380, 0, 81.0 - ( 76.0 + 81.0 ) * 0.5 ) );
    ASSERT_EQ( kKeep, safetyAction( "localized-green-artifact", 0.115235, 57.443, 7.103, true, 380, 0,
                                    142.0 - ( 130.0 + 127.0 ) * 0.5 ) );
}

// (f) An M16-1243-shaped picture over the fail-closed line: its neutral leans green (13.5), so the green is not only
// content. The neutral gate holds and the look reverts exactly as before.
TEST(LookAssistScene, SafetyRevertsWhenTheNeutralItselfLeansGreen)
{
    ASSERT_EQ( kRevert, safetyAction( "localized-green-artifact", 0.115235, 57.443, 15.0, true, 380, 0, 13.5 ) );
}

// (g) Every other fail-closed warning reverts, whatever the exposure: the retreat is for green only.
TEST(LookAssistScene, SafetyRevertsEveryNonGreenFailClosedWarning)
{
    const char *warnings[] = { "rejected-unstable-floor-lifted", "processed-floor-lifted-awb-risk",
                               "processed-floor-lifted-post-invalid", "global-magenta-cast" };
    for( const char *warning : warnings )
    {
        ASSERT_EQ( kRevert, safetyAction( warning, 0.0, 0.0, -9.0, true, 380, 0, 0.0 ) );
    }
}

// (h) No retreat without a raised exposure or without post-applied stats.
TEST(LookAssistScene, SafetyNeverRetreatsWithoutARaisedExposureOrPostStats)
{
    const char *warnings[] = { "localized-green-artifact", "global-green-cast" };
    for( const char *warning : warnings )
    {
        ASSERT_EQ( kRevert, safetyAction( warning, 0.264442, 45.833, 15.936, true, 380, 380, 5.0 ) );
        ASSERT_EQ( kRevert, safetyAction( warning, 0.264442, 45.833, 15.936, true, 0, 380, 5.0 ) );
        ASSERT_NE( kRetreat, safetyAction( warning, 0.264442, 45.833, 15.936, false, 380, 0, 5.0 ) );
        ASSERT_EQ( kKeep, safetyAction( warning, 0.264442, 45.833, 15.936, false, 380, 0, 5.0 ) );
    }
}

// (i) The verbatim move: today's fail-closed truth table and warning ladder, pinned at their boundaries.
TEST(LookAssistScene, SafetyColorCastShouldFailClosedTruthTable)
{
    const QString localized = QStringLiteral("localized-green-artifact");
    ASSERT_TRUE( lookAssistColorCastShouldFailClosed( localized, 0.10, 25.0, 14.0, true ) );
    ASSERT_FALSE( lookAssistColorCastShouldFailClosed( localized, 0.10, 25.0, 13.999, true ) );
    ASSERT_TRUE( lookAssistColorCastShouldFailClosed( localized, 0.28, 42.0, 2.0, true ) );
    ASSERT_FALSE( lookAssistColorCastShouldFailClosed( localized, 0.2799, 42.0, 2.0, true ) );
    ASSERT_FALSE( lookAssistColorCastShouldFailClosed( localized, 0.28, 41.999, 2.0, true ) );
    ASSERT_FALSE( lookAssistColorCastShouldFailClosed( localized, 0.5, 60.0, 20.0, false ) );
    ASSERT_FALSE( lookAssistColorCastShouldFailClosed( localized, 0.264442, 45.833, 13.9, true ) );   // 0.264 < 0.28
    ASSERT_TRUE( lookAssistColorCastShouldFailClosed( QStringLiteral("global-green-cast"), 0.0, 0.0, 8.0, true ) );
    ASSERT_FALSE( lookAssistColorCastShouldFailClosed( QStringLiteral("global-green-cast"), 0.0, 0.0, 8.0, false ) );
    ASSERT_TRUE( lookAssistColorCastShouldFailClosed( QStringLiteral("global-magenta-cast"), 0.0, 0.0, -8.0, true ) );
    ASSERT_FALSE( lookAssistColorCastShouldFailClosed( QStringLiteral("global-magenta-cast"), 0.0, 0.0, -8.0, false ) );
    ASSERT_TRUE( lookAssistColorCastShouldFailClosed( QStringLiteral("rejected-unstable-floor-lifted"), 0.0, 0.0, 0.0, false ) );
    ASSERT_TRUE( lookAssistColorCastShouldFailClosed( QStringLiteral("processed-floor-lifted-awb-risk"), 0.0, 0.0, 0.0, false ) );
    ASSERT_TRUE( lookAssistColorCastShouldFailClosed( QStringLiteral("processed-floor-lifted-post-invalid"), 0.0, 0.0, 0.0, false ) );
    ASSERT_FALSE( lookAssistColorCastShouldFailClosed( QStringLiteral("cool-blue-cast"), 0.5, 60.0, 20.0, true ) );
    ASSERT_FALSE( lookAssistColorCastShouldFailClosed( QStringLiteral("warm-amber-cast"), 0.5, 60.0, 20.0, true ) );
    ASSERT_FALSE( lookAssistColorCastShouldFailClosed( QStringLiteral("none"), 0.5, 60.0, 20.0, true ) );
}

TEST(LookAssistScene, SafetyColorCastWarningLadder)
{
    LookAssistStats s;
    s.greenArtifactRatio = 0.10;
    s.greenArtifactMeanAxis = 25.0;
    ASSERT_TRUE( lookAssistColorCastWarning( true, s, 0.0, 5500, 0.0 ) == QStringLiteral("localized-green-artifact") );
    ASSERT_TRUE( lookAssistColorCastWarning( false, s, 20.0, 5500, 0.0 ) == QStringLiteral("none") );
    s.greenArtifactMeanAxis = 24.999;
    ASSERT_TRUE( lookAssistColorCastWarning( true, s, 0.0, 5500, 0.0 ) == QStringLiteral("none") );
    ASSERT_TRUE( lookAssistColorCastWarning( true, s, 8.0, 5500, 0.0 ) == QStringLiteral("global-green-cast") );
    ASSERT_TRUE( lookAssistColorCastWarning( true, s, 7.999, 5500, 0.0 ) == QStringLiteral("none") );
    ASSERT_TRUE( lookAssistColorCastWarning( true, s, -8.0, 5500, 0.0 ) == QStringLiteral("global-magenta-cast") );
    ASSERT_TRUE( lookAssistColorCastWarning( true, s, 0.0, 5200, 4.0 ) == QStringLiteral("cool-blue-cast") );
    ASSERT_TRUE( lookAssistColorCastWarning( true, s, 0.0, 5201, 4.0 ) == QStringLiteral("none") );
    ASSERT_TRUE( lookAssistColorCastWarning( true, s, 0.0, 6800, -4.0 ) == QStringLiteral("warm-amber-cast") );
    ASSERT_TRUE( lookAssistColorCastWarning( true, s, 0.0, 6799, -4.0 ) == QStringLiteral("none") );
}

// ---- 793-I1 / 793-F1 (Dot, bus 670beb8): the RetreatExposure ORCHESTRATION, through the seam the GUI calls
// (lookAssistRunSafetyRetreat; MainWindow.cpp is not linked into console_tests, so the GUI's use of it is pinned as
// text below). The rig is the live look: applyExposure moves the exposure only, measure returns the scripted
// measurement of the exposure on screen, tagged (balanceSamples = 1000 + exposure) so the test can tell them apart.
namespace
{
struct RetreatRigLook
{
    int exposure = 380;
    int contrast = 14;
    int pivot = 46;
    int shadows = 32;
    int highlights = -26;
    int vibrance = 3;
    int temperatureDelta = -150;
    int tintDelta = 7;
    QString grade = QStringLiteral("film-grade-cinematic");
    bool sameExceptExposure( const RetreatRigLook &o ) const
    {
        return contrast == o.contrast && pivot == o.pivot && shadows == o.shadows && highlights == o.highlights
            && vibrance == o.vibrance && temperatureDelta == o.temperatureDelta && tintDelta == o.tintDelta
            && grade == o.grade;
    }
};
LookAssistRetreatMeasurement retreatMeasured( int exposure, bool valid, const char *warning, double visible,
                                              double ratio, double axis )
{
    LookAssistRetreatMeasurement m;
    m.valid = valid;
    m.warning = QString::fromLatin1( warning );
    m.visibleGreenAxis = visible;
    m.stats.greenArtifactRatio = ratio;
    m.stats.greenArtifactMeanAxis = axis;
    m.stats.balanceSamples = 1000 + exposure;
    return m;
}
// M16-1456-shaped: clean (the logged before-lift line) and green over the fail-closed line (the logged after-lift line).
LookAssistRetreatMeasurement retreatClean( int exposure )
{
    return retreatMeasured( exposure, true, "none", 5.646, 0.029882, 31.326 );
}
LookAssistRetreatMeasurement retreatGreen( int exposure )
{
    return retreatMeasured( exposure, true, "localized-green-artifact", 15.936, 0.264442, 45.833 );
}
struct RetreatRig
{
    RetreatRigLook look;
    std::map<int, LookAssistRetreatMeasurement> byExposure;
    QVector<int> applied;
    QVector<int> measured;
    int sliderMin = -100000;   // the GUI clamps to the exposure slider's range and reports the clamped value
    int sliderMax = 100000;
    LookAssistRetreatOutcome run( int appliedExposure, int baselineExposure )
    {
        look.exposure = appliedExposure;
        return lookAssistRunSafetyRetreat(
            appliedExposure, baselineExposure,
            [this]( int exposure ) -> int
            {
                look.exposure = qBound( sliderMin, exposure, sliderMax );
                applied.append( look.exposure );
                return look.exposure;
            },
            [this]() -> LookAssistRetreatMeasurement
            {
                measured.append( look.exposure );
                const auto it = byExposure.find( look.exposure );
                return it == byExposure.end() ? LookAssistRetreatMeasurement() : it->second;
            } );
    }
};
}

// I1 (1) An invalid bottom and a warned bottom: one measurement, no rung, RevertBaseline (the caller reverts the whole
// look), and the log says kept_exposure=none ... kept_warning=reverted.
TEST(LookAssistScene, SafetyRetreatOrchestrationRevertsOnAnInvalidOrWarnedBottom)
{
    const LookAssistRetreatMeasurement bottoms[] = {
        retreatMeasured( 0, false, "none", 0.0, 0.0, 0.0 ),                       // invalid
        retreatMeasured( 0, true, "global-magenta-cast", -9.0, 0.0, 0.0 ),        // warned (not green)
        retreatGreen( 0 ),                                                        // warned (green: not the lift's)
    };
    for( const LookAssistRetreatMeasurement &bottom : bottoms )
    {
        RetreatRig rig;
        rig.byExposure[0] = bottom;
        rig.byExposure[190] = retreatClean( 190 );
        const LookAssistRetreatOutcome out = rig.run( 380, 0 );
        ASSERT_TRUE( out.action == LookAssistSafetyAction::RevertBaseline );
        ASSERT_FALSE( out.rungKept );
        ASSERT_EQ( 1, out.measurements );
        ASSERT_EQ( 1, rig.applied.size() );
        ASSERT_EQ( 0, rig.applied.at( 0 ) );
        ASSERT_EQ( 0, out.triedRungs.size() );
        const QString log = lookAssistSafetyRetreatLogFields( QStringLiteral("localized-green-artifact"), 380, 0, out, 7 );
        ASSERT_TRUE( log.contains( QStringLiteral(" kept_exposure=none rungs_tried=0 rungs=none kept_warning=reverted frame=7") ) );
        ASSERT_TRUE( log.contains( QStringLiteral(" bottom_warning=") + bottom.warning + QStringLiteral(" ") ) );
    }
}

// I1 (2) The first rung (190, half the excess) is clean: it is kept, two measurements, and it is what is on screen.
TEST(LookAssistScene, SafetyRetreatOrchestrationKeepsTheFirstCleanRung)
{
    RetreatRig rig;
    rig.byExposure[0] = retreatClean( 0 );
    rig.byExposure[190] = retreatClean( 190 );
    rig.byExposure[95] = retreatClean( 95 );
    const LookAssistRetreatOutcome out = rig.run( 380, 0 );
    ASSERT_TRUE( out.action == LookAssistSafetyAction::Keep );
    ASSERT_TRUE( out.rungKept );
    ASSERT_EQ( 190, out.shownExposure );
    ASSERT_EQ( 190, rig.look.exposure );
    ASSERT_EQ( 1190, out.shown.stats.balanceSamples );
    ASSERT_EQ( 2, out.measurements );
    ASSERT_TRUE( rig.applied == ( QVector<int>{ 0, 190 } ) );
    ASSERT_TRUE( rig.measured == ( QVector<int>{ 0, 190 } ) );
}

// I1 (3) The first rung is still over the fail-closed line, the second (95) is clean: the second is kept.
TEST(LookAssistScene, SafetyRetreatOrchestrationKeepsTheSecondRungWhenTheFirstFails)
{
    RetreatRig rig;
    rig.byExposure[0] = retreatClean( 0 );
    rig.byExposure[190] = retreatGreen( 190 );
    rig.byExposure[95] = retreatClean( 95 );
    const LookAssistRetreatOutcome out = rig.run( 380, 0 );
    ASSERT_TRUE( out.action == LookAssistSafetyAction::Keep );
    ASSERT_TRUE( out.rungKept );
    ASSERT_EQ( 95, out.shownExposure );
    ASSERT_EQ( 95, rig.look.exposure );
    ASSERT_EQ( 1095, out.shown.stats.balanceSamples );
    ASSERT_EQ( 3, out.measurements );
    ASSERT_TRUE( rig.applied == ( QVector<int>{ 0, 190, 95 } ) );
    ASSERT_EQ( 2, out.triedRungs.size() );
    ASSERT_TRUE( out.triedRungs.at( 0 ) == QStringLiteral("190:15.936:0.264442") );
    ASSERT_TRUE( out.triedRungs.at( 1 ) == QStringLiteral("95:5.646:0.029882") );
}

// I1 (4) Both rungs fail: the baseline exposure is applied again WITHOUT a fourth measurement, and the outcome reports
// the measured bottom (its tag), not the last failing rung's stats.
TEST(LookAssistScene, SafetyRetreatOrchestrationRestoresTheMeasuredBottomWhenBothRungsFail)
{
    RetreatRig rig;
    rig.byExposure[0] = retreatClean( 0 );
    rig.byExposure[190] = retreatGreen( 190 );
    rig.byExposure[95] = retreatGreen( 95 );
    const LookAssistRetreatOutcome out = rig.run( 380, 0 );
    ASSERT_TRUE( out.action == LookAssistSafetyAction::Keep );
    ASSERT_FALSE( out.rungKept );
    ASSERT_EQ( 0, out.shownExposure );
    ASSERT_EQ( 0, rig.look.exposure );
    ASSERT_TRUE( rig.applied == ( QVector<int>{ 0, 190, 95, 0 } ) );
    ASSERT_TRUE( rig.measured == ( QVector<int>{ 0, 190, 95 } ) );
    ASSERT_EQ( 3, out.measurements );
    ASSERT_EQ( 1000, out.shown.stats.balanceSamples );
    ASSERT_TRUE( out.shown.warning == QStringLiteral("none") );
    const QString log = lookAssistSafetyRetreatLogFields( QStringLiteral("localized-green-artifact"), 380, 0, out, 0 );
    ASSERT_TRUE( log.contains( QStringLiteral(" kept_exposure=0 rungs_tried=2 ") ) );
    ASSERT_TRUE( log.contains( QStringLiteral(" kept_warning=none frame=0") ) );
}

// I1 (5) Only the exposure moves, on every path: the rig's other sliders and the film grade are untouched, and the GUI's
// applyExposure callback sets preset.exposure and re-applies, nothing else (pinned as text: MainWindow.cpp is not linked).
TEST(LookAssistScene, SafetyRetreatOrchestrationChangesNothingButTheExposure)
{
    const LookAssistRetreatMeasurement rung190[] = { retreatClean( 190 ), retreatGreen( 190 ) };
    const LookAssistRetreatMeasurement bottoms[] = { retreatClean( 0 ), retreatGreen( 0 ) };
    for( const LookAssistRetreatMeasurement &bottom : bottoms )
    {
        for( const LookAssistRetreatMeasurement &first : rung190 )
        {
            RetreatRig rig;
            const RetreatRigLook before = rig.look;
            rig.byExposure[0] = bottom;
            rig.byExposure[190] = first;
            rig.byExposure[95] = retreatGreen( 95 );
            rig.run( 380, 0 );
            ASSERT_TRUE( rig.look.sameExceptExposure( before ) );
        }
    }
    const QString window = readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") );
    ASSERT_FALSE( window.isEmpty() );
    ASSERT_EQ( 2, window.count( QStringLiteral("lookAssistRunSafetyRetreat(") ) );
    ASSERT_EQ( 2, window.count( QStringLiteral("preset.exposure = qBound( ui->horizontalSliderExposure->minimum(), exposure,") ) );
    ASSERT_EQ( 1, window.count( QStringLiteral("return preset.exposure;\r\n            },") )
                + window.count( QStringLiteral("return preset.exposure;\n            },") ) );
    // The GUI no longer runs a retreat loop of its own.
    ASSERT_EQ( 0, window.count( QStringLiteral("lookAssistSafetyRetreatRungs(") ) );
}

// I1 (6) + F1: receipt, diagnostics, the safety_retreat line and the FINAL picture all describe the same rung. The
// 380 -> 190 path: kept_exposure=190, and the picture dump binds look-assist-final-frameN.png to 190 while the
// pre-safety file keeps 380 under its own name. In the GUI the final picture is taken AFTER the retreat (and after the
// revert), and the diagnostics are copied from the outcome the seam returned.
TEST(LookAssistScene, SafetyRetreatOrchestrationFinalPictureReceiptAndDiagnosticsAgree)
{
    RetreatRig rig;
    rig.byExposure[0] = retreatClean( 0 );
    rig.byExposure[190] = retreatClean( 190 );
    const LookAssistRetreatOutcome out = rig.run( 380, 0 );
    ASSERT_EQ( 190, out.shownExposure );
    const QString log = lookAssistSafetyRetreatLogFields( QStringLiteral("localized-green-artifact"), 380, 0, out, 3 );
    ASSERT_TRUE( log == QStringLiteral("first_warning=localized-green-artifact applied_exposure=380 baseline_exposure=0 bottom_warning=none bottom_visible_green_axis=5.646 bottom_green_ratio=0.029882 kept_exposure=190 rungs_tried=1 rungs=190:5.646:0.029882 kept_warning=none frame=3") );
    const QString dump = lookAssistPictureDumpFields( 3, 380, QStringLiteral("aa11"), rig.look.exposure, QStringLiteral("bb22"),
                                                      QStringLiteral("retreat") );
    ASSERT_TRUE( dump == QStringLiteral("pre_safety=look-assist-pre-safety-frame3.png pre_safety_sha256=aa11 pre_safety_exposure=380 final=look-assist-final-frame3.png final_sha256=bb22 final_exposure=190 safety=retreat frame=3") );
    ASSERT_TRUE( lookAssistPictureDumpFileName( true, 0 ) == QStringLiteral("look-assist-final-frame0.png") );   // check_look_assist_profile_states.py
    ASSERT_TRUE( lookAssistPictureDumpFileName( false, 0 ) == QStringLiteral("look-assist-pre-safety-frame0.png") );

    const QString window = readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") );
    ASSERT_FALSE( window.isEmpty() );
    // The final name is only ever written through dumpFinalPicture, after the seam, on both landings.
    ASSERT_EQ( 0, window.count( QStringLiteral("\"look-assist-final-frame") ) );   // no literal of its own (88d33de0 had one)
    ASSERT_EQ( 1, window.count( QStringLiteral("dumpLivePicture( lookAssistPictureDumpFileName( true, analysisFrame ) );") ) );
    ASSERT_EQ( 1, window.count( QStringLiteral("dumpLivePicture( lookAssistPictureDumpFileName( false, analysisFrame ) );") ) );
    const int seamAt = window.indexOf( QStringLiteral("lookAssistRunSafetyRetreat(") );
    const int revertAt = window.indexOf( QStringLiteral("restoreLookAssistSafetyBaseline( receipt, safeChromaSmooth, safeChromaSmoothAuto );") );
    const int finalRevertAt = window.indexOf( QStringLiteral("dumpFinalPicture( receipt->exposure(), QStringLiteral(\"revert\") );") );
    const int finalKeepAt = window.indexOf( QStringLiteral("dumpFinalPicture( receipt->exposure(), retreatKept ? QStringLiteral(\"retreat\") : QStringLiteral(\"keep\") );") );
    const int preAt = window.indexOf( QStringLiteral("dumpLivePicture( lookAssistPictureDumpFileName( false, analysisFrame ) );") );
    ASSERT_TRUE( preAt > 0 );
    ASSERT_TRUE( seamAt > preAt );
    ASSERT_TRUE( revertAt > seamAt );
    ASSERT_TRUE( finalRevertAt > revertAt );
    ASSERT_TRUE( finalKeepAt > finalRevertAt );
    // The diagnostics and the log line are the outcome's.
    ASSERT_EQ( 1, window.count( QStringLiteral("m_lastLookAssistExposure = retreat.shownExposure;") ) );
    ASSERT_EQ( 1, window.count( QStringLiteral("postColorStats = retreat.shown.stats;") ) );
    ASSERT_EQ( 1, window.count( QStringLiteral("m_lastLookAssistColorCastWarning = retreat.shown.warning;") ) );
    ASSERT_EQ( 1, window.count( QStringLiteral("lookAssistSafetyRetreatLogFields( firstWarning, appliedExposure, baselineExposure, retreat, analysisFrame )") ) );
}

// r2 adversary A1 (introduced, major; review-adversary-...-r2-c6812c0d): a dump whose write failed is never bound to an
// exposure. Its input: a look-assist-final-frame0.png left by an earlier run (exposure 380) and held open without write
// sharing, so this run's save of the retreated look (190) fails; the line must not say that file shows 190.
TEST(LookAssistScene, SafetyPictureDumpNeverBindsAFileItFailedToWrite)
{
    ASSERT_TRUE( lookAssistPictureDumpFields( 0, 380, QStringLiteral("aa11"), 190, QString(), QStringLiteral("retreat") )
                 == QStringLiteral("pre_safety=look-assist-pre-safety-frame0.png pre_safety_sha256=aa11 pre_safety_exposure=380 final=none final_sha256=none final_exposure=190 safety=retreat frame=0") );
    ASSERT_TRUE( lookAssistPictureDumpFields( 0, 380, QString(), 380, QStringLiteral("bb22"), QStringLiteral("keep") )
                 == QStringLiteral("pre_safety=none pre_safety_sha256=none pre_safety_exposure=380 final=look-assist-final-frame0.png final_sha256=bb22 final_exposure=380 safety=keep frame=0") );

    // The GUI: every dump file (pre-safety, final, and the optional state-<label>.png renders) goes through ONE fresh save
    // that removes the old file first, writes the encoded PNG bytes itself and returns their SHA-256 (empty on any
    // failure), and the binding takes both digests.
    const QString window = readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") );
    ASSERT_FALSE( window.isEmpty() );
    ASSERT_EQ( 0, window.count( QStringLiteral(".save( QDir( dumpDir )") ) );
    ASSERT_EQ( 2, window.count( QStringLiteral("savePictureFresh(") ) );
    ASSERT_EQ( 1, window.count( QStringLiteral("if( QFile::exists( path ) ) return QString();") ) );
    ASSERT_EQ( 1, window.count( QStringLiteral("const bool complete = out.write( png ) == png.size();") ) );
    ASSERT_EQ( 1, window.count( QStringLiteral("QFile::remove( path );   // r2 adversary pass 4 A2: no partial file is left under the name") ) );
    ASSERT_EQ( 1, window.count( QStringLiteral("return QString::fromLatin1( QCryptographicHash::hash( png, QCryptographicHash::Sha256 ).toHex() );") ) );
    ASSERT_EQ( 1, window.count( QStringLiteral("const QString finalSha256 = dumpLivePicture( lookAssistPictureDumpFileName( true, analysisFrame ) );") ) );
    ASSERT_EQ( 1, window.count( QStringLiteral("preSafetySha256 = dumpLivePicture( lookAssistPictureDumpFileName( false, analysisFrame ) );") ) );
    ASSERT_EQ( 1, window.count( QStringLiteral("lookAssistPictureDumpFields( analysisFrame, preSafetyExposure, preSafetySha256,") ) );
}

// r2 adversary pass 3 A1 (introduced, major): a state label "x/../look-assist-pre-safety-frame0" resolved to the
// pre-safety PNG and overwrote it at exposure 0. A label is 1-64 of [A-Za-z0-9_-] now, so state-<label>.png stays in the
// dump directory and can never name another dump file. A2 (another process replacing the final file between save and
// binding) is answered by the digest above: the line binds content, so a replaced file no longer matches its sha256.
TEST(LookAssistScene, SafetyPictureDumpStateLabelsCannotNameAnotherFile)
{
    ASSERT_TRUE( lookAssistPictureDumpStateLabelValid( QStringLiteral("master") ) );
    ASSERT_TRUE( lookAssistPictureDumpStateLabelValid( QStringLiteral("pr-222_r2") ) );
    ASSERT_TRUE( lookAssistPictureDumpStateLabelValid( QString( 64, QLatin1Char('a') ) ) );
    ASSERT_FALSE( lookAssistPictureDumpStateLabelValid( QString( 65, QLatin1Char('a') ) ) );
    ASSERT_FALSE( lookAssistPictureDumpStateLabelValid( QString() ) );
    ASSERT_FALSE( lookAssistPictureDumpStateLabelValid( QStringLiteral("x/../look-assist-pre-safety-frame0") ) );
    ASSERT_FALSE( lookAssistPictureDumpStateLabelValid( QStringLiteral("..") ) );
    ASSERT_FALSE( lookAssistPictureDumpStateLabelValid( QStringLiteral("a\\b") ) );
    ASSERT_FALSE( lookAssistPictureDumpStateLabelValid( QStringLiteral("C:x") ) );
    ASSERT_FALSE( lookAssistPictureDumpStateLabelValid( QStringLiteral("a b") ) );
    ASSERT_FALSE( lookAssistPictureDumpStateLabelValid( QStringLiteral("a.png") ) );
    const QString window = readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") );
    ASSERT_FALSE( window.isEmpty() );
    ASSERT_EQ( 1, window.count( QStringLiteral("if( !lookAssistPictureDumpStateLabelValid( label ) || v.size() != 8 ) continue;") ) );
}

// r2 adversary pass 4 A1 (introduced, major; review-adversary-...-r2-05304cef): an imported receipt's baseline exposure
// -802 puts the first rung at -401, which the exposure slider shows as -400. The outcome, the safety_retreat line and the
// final binding must say -400 (what is on screen), never the unclamped rung.
TEST(LookAssistScene, SafetyRetreatOrchestrationReportsTheClampedExposureOnScreen)
{
    RetreatRig rig;
    rig.sliderMin = -400;
    rig.sliderMax = 400;
    rig.byExposure[-400] = retreatClean( -400 );
    const LookAssistRetreatOutcome out = rig.run( 0, -802 );
    ASSERT_TRUE( out.action == LookAssistSafetyAction::Keep );
    ASSERT_TRUE( out.rungKept );
    ASSERT_EQ( -400, out.shownExposure );
    ASSERT_EQ( -400, rig.look.exposure );
    ASSERT_TRUE( out.triedRungs.at( 0 ).startsWith( QStringLiteral("-400:") ) );
    const QString log = lookAssistSafetyRetreatLogFields( QStringLiteral("localized-green-artifact"), 0, -802, out, 0 );
    ASSERT_TRUE( log.contains( QStringLiteral(" kept_exposure=-400 ") ) );
    ASSERT_FALSE( log.contains( QStringLiteral("-401") ) );
}

// r3 adversary pass 5 A1 (introduced, major; review-adversary-...-r3-df27d7af): applied 380, clean bottom 0, and the
// rung-190 render fails (the full-resolution malloc in get_area_average_downscale_thumnail_with_processing returns NULL).
// The void renderer discarded that, the rung's QByteArray still held the bottom's clean pixels, and the GUI measured them
// as rung 190: unsafe 190 was kept with clean diagnostics. The renderer now returns whether it rendered; a rung whose
// render failed measures invalid, so the seam never keeps it (here: rung 95 is clean and kept), and no dump binds it.
TEST(LookAssistScene, SafetyRetreatOrchestrationNeverKeepsARungWhoseRenderFailed)
{
    RetreatRig rig;
    rig.byExposure[0] = retreatClean( 0 );
    rig.byExposure[190] = retreatMeasured( 190, false, "none", 0.0, 0.0, 0.0 );   // what a failed render now measures
    rig.byExposure[95] = retreatClean( 95 );
    const LookAssistRetreatOutcome out = rig.run( 380, 0 );
    ASSERT_TRUE( out.action == LookAssistSafetyAction::Keep );
    ASSERT_NE( 190, out.shownExposure );
    ASSERT_EQ( rig.look.exposure, out.shownExposure );

    // The renderer reports its result (header and C body), and every GUI/headless measurement or dump of its buffer gates
    // on it (MainWindow.cpp and ReceiptApplier.cpp are not linked into console_tests, so this reads the source as text).
    const QString header = readRepoFile( QStringLiteral("src/mlv/video_mlv.h") );
    ASSERT_FALSE( header.isEmpty() );
    ASSERT_EQ( 1, header.count( QStringLiteral("int get_area_average_downscale_thumnail(mlvObject_t *video,") ) );
    ASSERT_EQ( 0, header.count( QStringLiteral("void get_area_average_downscale_thumnail(") ) );
    const QString misc = readRepoFile( QStringLiteral("src/mlv/video_mlv_misc.c") );
    ASSERT_FALSE( misc.isEmpty() );
    ASSERT_EQ( 1, misc.count( QStringLiteral("const int rendered = get_area_average_downscale_thumnail_with_processing(video,") ) );
    ASSERT_EQ( 1, misc.count( QStringLiteral("    return rendered;") ) );
    const QString window = readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") );
    ASSERT_FALSE( window.isEmpty() );
    ASSERT_EQ( 1, window.count( QStringLiteral("postRendered = get_area_average_downscale_thumnail_with_processing_cachefree(") ) );
    ASSERT_EQ( 1, window.count( QStringLiteral("if( !postRendered )") ) );
    ASSERT_EQ( 1, window.count( QStringLiteral("dumpRendered = get_area_average_downscale_thumnail( m_pMlvObject,") ) );
    ASSERT_EQ( 1, window.count( QStringLiteral("if( !dumpRendered ) return QString();") ) );
    ASSERT_EQ( 1, window.count( QStringLiteral("processedRendered = get_area_average_downscale_thumnail( m_pMlvObject,") ) );
    ASSERT_EQ( 1, window.count( QStringLiteral("asyncPostRendered = get_area_average_downscale_thumnail_with_processing_cachefree(") ) );
    ASSERT_EQ( 1, window.count( QStringLiteral("asyncPostRendered != 0") ) );
    const QString applier = readRepoFile( QStringLiteral("src/batch/ReceiptApplier.cpp") );
    ASSERT_FALSE( applier.isEmpty() );
    ASSERT_EQ( 1, applier.count( QStringLiteral("processedRendered = get_area_average_downscale_thumnail(") ) );
    // Every measurement site gates on its render: the processed colour measure (GUI and headless) and the async post check.
    ASSERT_EQ( 2, window.count( QStringLiteral("processedRendered &&") ) + applier.count( QStringLiteral("processedRendered &&") ) );
}

// I1 (7) Never more than three measurements (the bottom plus at most two rungs), whatever the exposures and however
// every rung measures; exactly 1 + rungs tried.
TEST(LookAssistScene, SafetyRetreatOrchestrationMeasuresAtMostThreeTimes)
{
    const int pairs[][2] = { { 380, 0 }, { 5, 0 }, { 2, 0 }, { 1, 0 }, { 300, 100 }, { 2000, -500 }, { 0, 0 } };
    for( const auto &pair : pairs )
    {
        for( int rungsClean = 0; rungsClean < 2; ++rungsClean )
        {
            RetreatRig rig;
            rig.byExposure[pair[1]] = retreatClean( pair[1] );
            for( const int rung : lookAssistSafetyRetreatRungs( pair[0], pair[1] ) )
            {
                rig.byExposure[rung] = rungsClean ? retreatClean( rung ) : retreatGreen( rung );
            }
            const LookAssistRetreatOutcome out = rig.run( pair[0], pair[1] );
            ASSERT_TRUE( out.measurements <= 3 );
            ASSERT_EQ( out.measurements, rig.measured.size() );
            ASSERT_EQ( 1 + out.triedRungs.size(), out.measurements );
            if( out.rungKept )
                ASSERT_TRUE( lookAssistSafetyRetreatRungs( pair[0], pair[1] ).contains( out.shownExposure ) );
            else
                ASSERT_EQ( pair[1], out.shownExposure );
            ASSERT_EQ( rig.look.exposure, out.shownExposure );
        }
    }
}

// r4 (Dot 2761667): the clip-share gate is inclusive. The lift is allowed at exactly 0.002 and refused at the
// smallest double above it, at a p99 (120, the +187 cap) inside (16, 235], so only the share decides. The measured
// rows go through the analyzer: 20 of 10000 px is 0.002 and lifts; 21 is 0.0021 and does not.
TEST(LookAssistScene, ADisplayMedianOfOneLiftAllowsAClipShareOfExactlyTwoTenthsOfAPercent)
{
    const LookAssistStats raw = lookAssistMedianOneRaw1457();
    LookAssistStats atGate = lookAssistMedianOneMeter( 1, 96, 120 );
    atGate.aboveVideoWhite = 0.002;
    LookAssistStats pastGate = atGate;
    pastGate.aboveVideoWhite = std::nextafter( 0.002, 1.0 );
    ASSERT_TRUE( pastGate.aboveVideoWhite > 0.002 );
    ASSERT_EQ( 187, presetForLookAssistScene( LookAssistScene::Night, raw, nullptr, &atGate ).exposure );
    ASSERT_EQ( 0, presetForLookAssistScene( LookAssistScene::Night, raw, nullptr, &pastGate ).exposure );
    ASSERT_EQ( 0, presetForLookAssistScene( LookAssistScene::Shade, raw, nullptr, &pastGate ).exposure );

    const auto thumbnail = []( int whitePixels ) {
        std::vector<unsigned char> rgb( 10000 * 3, 1 );
        for( int i = 9000; i < 10000 - whitePixels; ++i )
            rgb[i * 3 + 0] = rgb[i * 3 + 1] = rgb[i * 3 + 2] = 120;
        for( int i = 10000 - whitePixels; i < 10000; ++i )
            rgb[i * 3 + 0] = rgb[i * 3 + 1] = rgb[i * 3 + 2] = 250;
        return analyzeLookAssistThumbnail( rgb.data(), 100, 100 );
    };
    const LookAssistStats twenty = thumbnail( 20 );
    const LookAssistStats twentyOne = thumbnail( 21 );
    ASSERT_EQ( 0.002, twenty.aboveVideoWhite );
    ASSERT_EQ( 120.0, twenty.p99 );
    ASSERT_EQ( 120.0, twentyOne.p99 );
    ASSERT_EQ( 187, presetForLookAssistScene( LookAssistScene::Night, raw, nullptr, &twenty ).exposure );
    ASSERT_EQ( 0, presetForLookAssistScene( LookAssistScene::Night, raw, nullptr, &twentyOne ).exposure );
}

// r4 (Dot 2761667): the clipped-pixel count is the MAX channel above 235, per channel. 50 px (0.5%) with one channel
// at 235 and the others 0 are not counted (235 is video white, not above it) and the frame lifts +187; the same pixels
// at 236 are counted and the lift is refused. Luma would count none of them: (236, 0, 0) is luma 49.
TEST(LookAssistScene, ADisplayMedianOfOneClipCountIsTheMaxChannelAbove235)
{
    const LookAssistStats raw = lookAssistMedianOneRaw1457();
    for( int channel = 0; channel < 3; ++channel )
    {
        for( const int level : { 235, 236 } )
        {
            std::vector<unsigned char> rgb( 10000 * 3, 1 );
            for( int i = 9000; i < 9950; ++i )
                rgb[i * 3 + 0] = rgb[i * 3 + 1] = rgb[i * 3 + 2] = 120;
            for( int i = 9950; i < 10000; ++i )
            {
                rgb[i * 3 + 0] = rgb[i * 3 + 1] = rgb[i * 3 + 2] = 0;
                rgb[i * 3 + channel] = (unsigned char)level;
            }
            const LookAssistStats meter = analyzeLookAssistThumbnail( rgb.data(), 100, 100 );
            ASSERT_EQ( 1.0, meter.median );
            ASSERT_EQ( 120.0, meter.p99 );
            ASSERT_EQ( level == 235 ? 0.0 : 0.005, meter.aboveVideoWhite );
            ASSERT_EQ( level == 235 ? 187 : 0,
                       presetForLookAssistScene( LookAssistScene::Night, raw, nullptr, &meter ).exposure );
        }
    }
}

// r4 (Dot 2761667): heterogeneous frames. The display meter renders up to three frames (15/50/85% of the clip) and
// lookAssistDisplayMeterAggregate takes each field's own median: index count/2 after a sort, the middle of three and
// the upper of two. Disclosed policy, pinned and NOT changed in r4: one clipped frame of three does not withhold the
// lift; two of three do; of two samples, one does. Fields are independent: the p99 and the clip share can come from
// different frames.
TEST(LookAssistScene, TheDisplayMeterTakesTheMedianOfItsPerFrameClipShares)
{
    const LookAssistStats raw = lookAssistMedianOneRaw1457();
    LookAssistStats clean = lookAssistMedianOneMeter( 1, 96, 120 );
    LookAssistStats clipped = clean;
    clipped.aboveVideoWhite = 0.01;
    const auto exposureOf = [&]( std::vector<LookAssistStats> frames ) {
        const LookAssistStats meter = lookAssistDisplayMeterAggregate( frames.data(), (int)frames.size() );
        return presetForLookAssistScene( LookAssistScene::Night, raw, nullptr, &meter ).exposure;
    };
    ASSERT_EQ( 187, exposureOf( { clean, clean, clean } ) );
    ASSERT_EQ( 187, exposureOf( { clipped, clean, clean } ) );
    ASSERT_EQ( 187, exposureOf( { clean, clean, clipped } ) );
    ASSERT_EQ( 0, exposureOf( { clipped, clipped, clean } ) );
    ASSERT_EQ( 0, exposureOf( { clean, clipped, clipped } ) );
    ASSERT_EQ( 0, exposureOf( { clean, clipped } ) );
    ASSERT_EQ( 187, exposureOf( { clean } ) );
    ASSERT_EQ( 0, exposureOf( { clipped } ) );

    // Independent fields: frame A has the clip, frames B and C do not; the p99s 120/200/130 give a median of 130
    // (log2(440/130) = 1.759 -> +176) and the clip shares 0.01/0/0 give 0.
    LookAssistStats a = lookAssistMedianOneMeter( 1, 96, 120 );
    a.aboveVideoWhite = 0.01;
    const LookAssistStats b = lookAssistMedianOneMeter( 1, 150, 200 );
    const LookAssistStats c = lookAssistMedianOneMeter( 1, 100, 130 );
    const LookAssistStats frames[3] = { a, b, c };
    const LookAssistStats meter = lookAssistDisplayMeterAggregate( frames, 3 );
    ASSERT_EQ( 1.0, meter.median );
    ASSERT_EQ( 1.0, meter.p05 );
    ASSERT_EQ( 100.0, meter.p95 );
    ASSERT_EQ( 130.0, meter.p99 );
    ASSERT_EQ( 0.0, meter.aboveVideoWhite );
    ASSERT_EQ( 176, presetForLookAssistScene( LookAssistScene::Night, raw, nullptr, &meter ).exposure );
    ASSERT_EQ( 0.0, lookAssistDisplayMeterAggregate( frames, 0 ).median );
    ASSERT_EQ( 0.0, lookAssistDisplayMeterAggregate( nullptr, 3 ).median );
}

// r4 adversary A1 (d411d205, major): the meter does not READ a black frame (display median 0), but it rendered it, and its
// clipped pixels must still count. Frames 15% and 85% are 9000 px black, 950 at 120 and 50 (0.5%) saturated red: median 0,
// so d411d205 dropped them with their 0.005 clip share and lifted the clean 50% frame by +187. The clip share is now the
// larger of the median over read frames and the median over rendered frames: two clipped frames of three withhold the
// lift whether or not the meter reads them, and two clean black frames do not dilute a read frame's clip.
TEST(LookAssistScene, TheDisplayMeterCountsTheClipOfAFrameItRenderedButDidNotRead)
{
    const LookAssistStats raw = lookAssistMedianOneRaw1457();
    std::vector<unsigned char> blackClipped( 10000 * 3, 0 );
    for( int i = 9000; i < 9950; ++i )
        blackClipped[i * 3 + 0] = blackClipped[i * 3 + 1] = blackClipped[i * 3 + 2] = 120;
    for( int i = 9950; i < 10000; ++i )
        blackClipped[i * 3 + 0] = 255;
    std::vector<unsigned char> clean( 10000 * 3, 1 );
    for( int i = 9000; i < 10000; ++i )
        clean[i * 3 + 0] = clean[i * 3 + 1] = clean[i * 3 + 2] = 120;
    const LookAssistStats skipped = analyzeLookAssistThumbnail( blackClipped.data(), 100, 100 );
    const LookAssistStats read = analyzeLookAssistThumbnail( clean.data(), 100, 100 );
    ASSERT_EQ( 0.0, skipped.median );
    ASSERT_EQ( 0.005, skipped.aboveVideoWhite );
    ASSERT_EQ( 1.0, read.median );
    ASSERT_EQ( 120.0, read.p99 );
    ASSERT_EQ( 0.0, read.aboveVideoWhite );

    // The adversary's clip: clipped black, clean, clipped black. The exposure statistics are the read frame's; the clip
    // share is the rendered frames' median, 0.005; no lift (d411d205: median 0 here, then +187 through the meter).
    const LookAssistStats adversary[3] = { skipped, read, skipped };
    const LookAssistStats meter = lookAssistDisplayMeterAggregate( adversary, 3 );
    ASSERT_EQ( 1.0, meter.median );
    ASSERT_EQ( 120.0, meter.p99 );
    ASSERT_EQ( 0.005, meter.aboveVideoWhite );
    ASSERT_EQ( 0, presetForLookAssistScene( LookAssistScene::Night, raw, nullptr, &meter ).exposure );
    ASSERT_EQ( 0, presetForLookAssistScene( LookAssistScene::Shade, raw, nullptr, &meter ).exposure );

    // One clipped black frame of three does not withhold the lift (the same one-of-three tolerance as read frames).
    const LookAssistStats oneOfThree[3] = { skipped, read, read };
    const LookAssistStats tolerated = lookAssistDisplayMeterAggregate( oneOfThree, 3 );
    ASSERT_EQ( 0.0, tolerated.aboveVideoWhite );
    ASSERT_EQ( 187, presetForLookAssistScene( LookAssistScene::Night, raw, nullptr, &tolerated ).exposure );

    // Dilution: a clipped READ frame between two clean black frames keeps its own clip share (0.01), not the rendered
    // median 0.
    LookAssistStats readClipped = read;
    readClipped.aboveVideoWhite = 0.01;
    LookAssistStats blackClean;
    blackClean.median = 0.0;
    blackClean.aboveVideoWhite = 0.0;
    const LookAssistStats diluted[3] = { blackClean, readClipped, blackClean };
    const LookAssistStats undiluted = lookAssistDisplayMeterAggregate( diluted, 3 );
    ASSERT_EQ( 1.0, undiluted.median );
    ASSERT_EQ( 0.01, undiluted.aboveVideoWhite );
    ASSERT_EQ( 0, presetForLookAssistScene( LookAssistScene::Night, raw, nullptr, &undiluted ).exposure );

    // Nothing read: default stats (median 0), and the caller reports no meter.
    const LookAssistStats allBlack[2] = { skipped, blackClean };
    ASSERT_EQ( 0.0, lookAssistDisplayMeterAggregate( allBlack, 2 ).median );
}

// r4 (Grok G4a): the lift gate is visible. Both display_meter lines (GUI look_assist.display_meter, batch
// [BATCH] LOOK_ASSIST display_meter) print above_video_white with 10 decimals, so a venue receipt shows why a clip did
// or did not get the median-one lift: 0.0020000000 (lifts) and 0.0021000000 (does not) read apart.
// r4 adversary A2 (d411d205, minor): at 6 decimals a 279x181 thumbnail with 101 clipped px (101/50499 = 0.0020000396,
// over the gate, exposure 0) printed 0.002000, the lifting boundary. At 10 decimals it prints above 0.0020000000.
TEST(LookAssistScene, BothDisplayMeterLinesPrintTheClipShareTheLiftGateReads)
{
    LookAssistStats meter = lookAssistMedianOneMeter( 1, 21, 27 );
    meter.aboveVideoWhite = 0.0021;
    ASSERT_EQ( std::string( "samples=3 robust_median=1.0 robust_p95=21.0 robust_p99=27.0 above_video_white=0.0021000000 frame=42" ),
               lookAssistDisplayMeterLogFields( 3, meter, 42 ).toStdString() );
    meter.aboveVideoWhite = 0.002;
    ASSERT_TRUE( lookAssistDisplayMeterLogFields( 3, meter, 42 ).contains( QStringLiteral(" above_video_white=0.0020000000 ") ) );

    // A2's thumbnail, measured: 45000 px at 1, 5398 at 120 and 101 at 250 in 279x181.
    std::vector<unsigned char> rgb( 279 * 181 * 3, 1 );
    for( int i = 45000; i < 45000 + 5398; ++i )
        rgb[i * 3 + 0] = rgb[i * 3 + 1] = rgb[i * 3 + 2] = 120;
    for( int i = 45000 + 5398; i < 279 * 181; ++i )
        rgb[i * 3 + 0] = rgb[i * 3 + 1] = rgb[i * 3 + 2] = 250;
    const LookAssistStats a2 = analyzeLookAssistThumbnail( rgb.data(), 279, 181 );
    ASSERT_EQ( 101.0 / 50499.0, a2.aboveVideoWhite );
    ASSERT_TRUE( a2.aboveVideoWhite > 0.002 );
    ASSERT_EQ( 0, presetForLookAssistScene( LookAssistScene::Night, lookAssistMedianOneRaw1457(), nullptr, &a2 ).exposure );
    ASSERT_TRUE( lookAssistDisplayMeterLogFields( 3, a2, 0 ).contains( QStringLiteral(" above_video_white=0.0020000396 ") ) );
    meter.aboveVideoWhite = 0.0;
    const QString zero = lookAssistDisplayMeterLogFields( 1, meter, 0 );
    ASSERT_TRUE( QRegularExpression( QStringLiteral(" above_video_white=\\d+\\.\\d{4,} ") ).match( zero ).hasMatch() );

    // Both producers print the shared fields, once, and no longer build their own field list.
    const QString applier = readRepoFile( QStringLiteral("src/batch/ReceiptApplier.cpp") );
    const QString window = readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") );
    ASSERT_FALSE( applier.isEmpty() );
    ASSERT_FALSE( window.isEmpty() );
    ASSERT_EQ( 1, applier.count( QStringLiteral("\"[BATCH] LOOK_ASSIST display_meter %1\\n\"") ) );
    ASSERT_EQ( 1, applier.count( QStringLiteral("lookAssistDisplayMeterLogFields( displayMeterSamples, displayStats, frameIndex )") ) );
    ASSERT_EQ( 1, window.count( QStringLiteral("lookAssistDisplayMeterLogFields( displayMeterSamples, displayStatsUi, analysisFrame )") ) );
    ASSERT_FALSE( applier.contains( QStringLiteral("robust_p99=%") ) );
    ASSERT_FALSE( window.contains( QStringLiteral("robust_p99=%") ) );
    // And the meter itself aggregates through the pinned policy above.
    // Every rendered frame reaches the aggregate (r4 adversary A1), not only the read ones.
    ASSERT_EQ( 1, applier.count( QStringLiteral("*out = lookAssistDisplayMeterAggregate( rendered, renderedCount );") ) );
    ASSERT_EQ( 1, applier.count( QStringLiteral("if( rendered[renderedCount].median > 0.0 ) ++valid;") ) );
    ASSERT_EQ( 1, applier.count( QStringLiteral("++renderedCount;") ) );
}

// ---------------------------------------------------------------------------------------------------------------
// Dual-ISO + manual-lens colour analysis lift, backlit/indoor exposure recovery, manual-lens daylight
// corroboration, and verified-neutral post-applied WB guard.
// ---------------------------------------------------------------------------------------------------------------

TEST(LookAssistScene, FlatFloorDualIsoColorAnalysisLiftsDarkUnliftedProcessedThumbnail)
{
    const int minSamples = 200;
    LookAssistStats dualIsoRaw = fixtureRawStats();
    dualIsoRaw.median = 32.0; dualIsoRaw.p05 = 32.0; dualIsoRaw.p95 = 33.0; dualIsoRaw.p99 = 47.0; dualIsoRaw.dynamicRange = 1.0;
    lookAssistSetSceneEv100( &dualIsoRaw, 100.0, 15608.0, 0.0, 1600.0 );

    // Live Dual-ISO 100/1600 audit telemetry: unlifted processed thumbnail sits at median=13, p95=33, p99=54
    // with fewer than 1% balance samples above luma 20 -> lift brings it into readable midtones.
    LookAssistStats darkDualIso;
    darkDualIso.median = 13.0;
    darkDualIso.p95 = 33.0;
    darkDualIso.p99 = 54.0;
    darkDualIso.balanceSamples = 12;
    const double liftDark = lookAssistFlatFloorColorAnalysisLiftStops( dualIsoRaw, darkDualIso, minSamples );
    ASSERT_NEAR( 2.447, liftDark, 0.02 );

    // Backlit indoor Dual-ISO with a bright 1% window/lamp (p99=220) over a dark body (median=10, p95=25)
    // and insufficient balance samples: the 1% spike must not block lifting the body into luma >= 20.
    LookAssistStats backlitDark;
    backlitDark.median = 10.0;
    backlitDark.p95 = 25.0;
    backlitDark.p99 = 220.0;
    backlitDark.balanceSamples = 20;
    const double liftBacklit = lookAssistFlatFloorColorAnalysisLiftStops( dualIsoRaw, backlitDark, minSamples );
    ASSERT_NEAR( 2.848, liftBacklit, 0.02 );

    // Dim frame with enough balance samples but p95 < 70 (too dark for luma 70..220 neutral patch search):
    // lifted gently while respecting p99.
    LookAssistStats dimNoPatch;
    dimNoPatch.median = 24.0;
    dimNoPatch.p95 = 55.0;
    dimNoPatch.p99 = 65.0;
    dimNoPatch.balanceSamples = 500;
    const double liftDim = lookAssistFlatFloorColorAnalysisLiftStops( dualIsoRaw, dimNoPatch, minSamples );
    ASSERT_NEAR( 1.710, liftDim, 0.02 );

    // Already readable processed thumbnail (M16-1243 / well-lit Night): zero lift (zero extra renders).
    LookAssistStats readable;
    readable.median = 45.0;
    readable.p95 = 110.0;
    readable.p99 = 160.0;
    readable.balanceSamples = 500;
    ASSERT_NEAR( 0.0, lookAssistFlatFloorColorAnalysisLiftStops( dualIsoRaw, readable, minSamples ), 1e-9 );

    // K6 #5: non-Dual-ISO raw (sceneRecoveryStops = 0) and non-flat-floor raw never request the Dual-ISO lift.
    LookAssistStats nonDualRaw = dualIsoRaw;
    nonDualRaw.sceneRecoveryStops = 0.0;
    ASSERT_NEAR( 0.0, lookAssistFlatFloorColorAnalysisLiftStops( nonDualRaw, darkDualIso, minSamples ), 1e-9 );
    LookAssistStats nonFlatRaw = dualIsoRaw;
    nonFlatRaw.median = 90.0; nonFlatRaw.p05 = 20.0; nonFlatRaw.p95 = 180.0; nonFlatRaw.dynamicRange = 160.0;
    ASSERT_NEAR( 0.0, lookAssistFlatFloorColorAnalysisLiftStops( nonFlatRaw, darkDualIso, minSamples ), 1e-9 );

    // K6 #5: exact black AND near-black lens-cap/sensor noise (median=1,p95=2; median=2,p95=8; median=2,p95=9,p99=17)
    // must NEVER be lifted without real scene detail.
    LookAssistStats allBlack;
    allBlack.median = 0.0; allBlack.p95 = 1.0; allBlack.p99 = 1.0; allBlack.balanceSamples = 0;
    ASSERT_NEAR( 0.0, lookAssistFlatFloorColorAnalysisLiftStops( dualIsoRaw, allBlack, minSamples ), 1e-9 );
    LookAssistStats lensCapNoise;
    lensCapNoise.median = 1.0; lensCapNoise.p95 = 2.0; lensCapNoise.p99 = 3.0; lensCapNoise.balanceSamples = 0;
    ASSERT_NEAR( 0.0, lookAssistFlatFloorColorAnalysisLiftStops( dualIsoRaw, lensCapNoise, minSamples ), 1e-9 );
    LookAssistStats darkSensorNoise;
    darkSensorNoise.median = 2.0; darkSensorNoise.p95 = 8.0; darkSensorNoise.p99 = 12.0; darkSensorNoise.balanceSamples = 0;
    ASSERT_NEAR( 0.0, lookAssistFlatFloorColorAnalysisLiftStops( dualIsoRaw, darkSensorNoise, minSamples ), 1e-9 );
    LookAssistStats flatDualIsoNoise;
    flatDualIsoNoise.median = 2.0; flatDualIsoNoise.p95 = 9.0; flatDualIsoNoise.p99 = 17.0;
    flatDualIsoNoise.visibleSamples = 0; flatDualIsoNoise.balanceSamples = 0;
    ASSERT_NEAR( 0.0, lookAssistFlatFloorColorAnalysisLiftStops( dualIsoRaw, flatDualIsoNoise, minSamples ), 1e-9 );

    // K6 #5: adoption requires lifted balanceSamples >= minSamples (never adopt on p95 improvement alone).
    LookAssistStats stillInsufficient;
    stillInsufficient.median = 4.0; stillInsufficient.p95 = 18.0; stillInsufficient.balanceSamples = 50;
    ASSERT_FALSE( lookAssistShouldAdoptLiftedColorAnalysis( darkDualIso, stillInsufficient, minSamples ) );
    LookAssistStats sufficient;
    sufficient.median = 64.0; sufficient.p95 = 140.0; sufficient.balanceSamples = 600;
    ASSERT_TRUE( lookAssistShouldAdoptLiftedColorAnalysis( darkDualIso, sufficient, minSamples ) );
    LookAssistStats insufficientPatchP95;
    insufficientPatchP95.median = 30.0; insufficientPatchP95.p95 = 65.0; insufficientPatchP95.balanceSamples = 600;
    ASSERT_FALSE( lookAssistShouldAdoptLiftedColorAnalysis( dimNoPatch, insufficientPatchP95, minSamples ) );
    ASSERT_TRUE( lookAssistShouldAdoptLiftedColorAnalysis( dimNoPatch, sufficient, minSamples ) );
}

TEST(LookAssistScene, FlatFloorDualIsoColorBalanceUsesProcessedStatsNotDead32Floor)
{
    LookAssistStats raw = fixtureRawStats();
    raw.median = 32.0; raw.p05 = 32.0; raw.p95 = 33.0; raw.p99 = 47.0; raw.dynamicRange = 1.0;
    raw.balanceR = 32.0; raw.balanceG = 32.0; raw.balanceB = 32.0; raw.balanceSamples = 5000;
    lookAssistSetSceneEv100( &raw, 100.0, 15608.0, 0.0, 1600.0 );

    // Without processed colour stats, the dead 32/32/32 floor yields zero white-balance correction.
    const LookAssistPreset deadFloor = presetForLookAssistScene( LookAssistScene::Night, raw, nullptr, nullptr );
    ASSERT_EQ( 0, deadFloor.temperatureDelta );
    ASSERT_EQ( 0, deadFloor.tintDelta );

    // With lifted processed colour stats (warm indoor tungsten cast + mild green cast), Night statistical WB
    // corrects non-zero while staying within the moody night cap (|tempDelta| <= 420) so night neon stays faithful.
    LookAssistStats warmProcessed;
    warmProcessed.median = 78.0;
    warmProcessed.p95 = 160.0;
    warmProcessed.p99 = 195.0;
    warmProcessed.balanceR = 110.0;
    warmProcessed.balanceG = 104.0;
    warmProcessed.balanceB = 80.0;
    warmProcessed.balanceSamples = 3000;
    const LookAssistPreset warmNight = presetForLookAssistScene( LookAssistScene::Night, raw, &warmProcessed, nullptr );
    ASSERT_TRUE( warmNight.temperatureDelta < 0 );
    ASSERT_TRUE( warmNight.temperatureDelta >= -420 );
    ASSERT_TRUE( warmNight.tintDelta > 0 );

    // Promoted Shade flat-floor Dual-ISO clip with moderate cool open-shade cast (B-R = +10, between 6 and 14):
    // processedFlatFloorBalance sensitivity picks it up instead of leaving tempDelta = 0.
    LookAssistStats coolProcessed;
    coolProcessed.median = 90.0;
    coolProcessed.p95 = 175.0;
    coolProcessed.p99 = 205.0;
    coolProcessed.balanceR = 92.0;
    coolProcessed.balanceG = 95.0;
    coolProcessed.balanceB = 102.0;
    coolProcessed.balanceSamples = 4000;
    const LookAssistPreset coolShade = presetForLookAssistScene( LookAssistScene::Shade, raw, &coolProcessed, nullptr );
    ASSERT_TRUE( coolShade.temperatureDelta > 0 );
}

TEST(LookAssistScene, ManualLensCinemaShutterDualIsoDaylightReclassifiesWithoutHurtingNight)
{
    auto makeManualDualIsoRaw = []( double iso, double shutterUs, double recoveryIso ) {
        LookAssistStats raw = fixtureRawStats();
        raw.median = 32.0; raw.p05 = 32.0; raw.p95 = 33.0; raw.p99 = 47.0; raw.dynamicRange = 1.0;
        lookAssistSetSceneEv100( &raw, iso, shutterUs, 0.0, recoveryIso );
        return raw;
    };

    LookAssistStats displayMeter;
    displayMeter.median = 2.0; displayMeter.p95 = 12.0; displayMeter.p99 = 54.0;

    // 1. Blazing Texas daylight at cinema shutter (ISO 100, 1/64 s = 15608 us, manual lens aperture=0, Dual-ISO 100/1600):
    // ev100_bound = 6.001. Lifted processed picture is a lit daylight picture with neutral/cool daylight balance.
    {
        LookAssistStats stats = makeManualDualIsoRaw( 100.0, 15608.0, 1600.0 );
        lookAssistSetAsShotWhiteBalance( &stats, true, 5600, -4 );
        LookAssistScene scene = LookAssistScene::Night;
        LookAssistStats liftedDaylight;
        liftedDaylight.median = 95.0; liftedDaylight.p05 = 42.0; liftedDaylight.p95 = 178.0; liftedDaylight.p99 = 205.0;
        liftedDaylight.midtoneFraction = 0.82; liftedDaylight.clipLow = 0.02;
        liftedDaylight.balanceR = 94.0; liftedDaylight.balanceG = 96.0; liftedDaylight.balanceB = 100.0;
        liftedDaylight.balanceSamples = 4000;

        LookAssistPreset preset = presetForLookAssistScene( scene, stats, &liftedDaylight, &displayMeter );
        LookAssistWhiteBalanceRequest req;
        req.stats = &stats; req.scene = scene; req.baseTemperature = 6000; req.baseTint = 0;
        LookAssistWhiteBalanceResolution wb;
        wb.autoValid = true; wb.candidateTemperature = 6400; wb.candidateTint = -8;
        wb.temperature = 6400; wb.tint = -8;
        preset.temperatureDelta = 400; preset.tintDelta = -8;

        const LookAssistManualLensDaylightCheck check = resolveLookAssistManualLensDaylight(
            req, wb, &stats, &scene, &preset, &liftedDaylight, &displayMeter );
        ASSERT_TRUE( check.candidate );
        ASSERT_TRUE( check.applies );
        ASSERT_EQ( std::string( "pass" ), check.reason.toStdString() );
        ASSERT_TRUE( scene == LookAssistScene::Shade );
        ASSERT_TRUE( stats.manualLensDaylightEvidence );
        ASSERT_TRUE( lookAssistIsDaylightScene( stats, scene ) );
        ASSERT_FALSE( lookAssistIsFloorLiftedNightThumbnail( scene, stats ) );
        ASSERT_EQ( 6400, check.appliedTemperature );
        ASSERT_EQ( -8, check.appliedTint );
        ASSERT_EQ( 303, preset.exposure );
        ASSERT_TRUE( preset.shadows >= 28 );
        ASSERT_TRUE( lookAssistDecisionLogFields( stats, LookAssistDecisionTrace() ).contains(
            QStringLiteral(" daylight_gate=manual_daylight ") ) );
    }

    // 2. Genuine warm night street / River Walk (same ISO 100, 1/64 s manual lens, warm golden streetlights B-R = -18):
    // MUST stay Night to preserve moody dark ambiance.
    {
        LookAssistStats stats = makeManualDualIsoRaw( 100.0, 15608.0, 1600.0 );
        LookAssistScene scene = LookAssistScene::Night;
        LookAssistStats warmStreet;
        warmStreet.median = 75.0; warmStreet.p95 = 170.0; warmStreet.midtoneFraction = 0.70; warmStreet.clipLow = 0.08;
        warmStreet.balanceR = 96.0; warmStreet.balanceG = 85.0; warmStreet.balanceB = 78.0; warmStreet.balanceSamples = 2000;

        LookAssistPreset preset = presetForLookAssistScene( scene, stats, &warmStreet, &displayMeter );
        LookAssistWhiteBalanceRequest req;
        req.stats = &stats; req.scene = scene; req.baseTemperature = 6000; req.baseTint = 0;
        LookAssistWhiteBalanceResolution wb;
        const LookAssistManualLensDaylightCheck check = resolveLookAssistManualLensDaylight(
            req, wb, &stats, &scene, &preset, &warmStreet, &displayMeter );
        ASSERT_TRUE( check.candidate );
        ASSERT_FALSE( check.applies );
        ASSERT_EQ( std::string( "warm-light-source" ), check.reason.toStdString() );
        ASSERT_TRUE( scene == LookAssistScene::Night );
        ASSERT_FALSE( stats.manualLensDaylightEvidence );
    }

    // 3. Dark night sky / dark window-lit room (low midtoneFraction or high clipLow): MUST stay Night.
    {
        LookAssistStats stats = makeManualDualIsoRaw( 100.0, 15608.0, 1600.0 );
        LookAssistScene scene = LookAssistScene::Night;
        LookAssistStats darkNight;
        darkNight.median = 40.0; darkNight.p95 = 160.0; darkNight.midtoneFraction = 0.35; darkNight.clipLow = 0.25;
        darkNight.balanceR = 80.0; darkNight.balanceG = 80.0; darkNight.balanceB = 82.0; darkNight.balanceSamples = 1500;

        LookAssistPreset preset = presetForLookAssistScene( scene, stats, &darkNight, &displayMeter );
        LookAssistWhiteBalanceRequest req;
        req.stats = &stats; req.scene = scene; req.baseTemperature = 6000; req.baseTint = 0;
        LookAssistWhiteBalanceResolution wb;
        const LookAssistManualLensDaylightCheck check = resolveLookAssistManualLensDaylight(
            req, wb, &stats, &scene, &preset, &darkNight, &displayMeter );
        ASSERT_TRUE( check.candidate );
        ASSERT_FALSE( check.applies );
        ASSERT_EQ( std::string( "not-lit-daylight-picture" ), check.reason.toStdString() );
        ASSERT_TRUE( scene == LookAssistScene::Night );
    }

    // 4. K6 #4 & #5: Pre-damped tungsten solver result (4400 K raw candidate damped to 5300 K in preset —
    // applied temp 5300 K passes >= 4900 K on its own!) MUST STILL BE REJECTED by the pre-damped candidate check.
    {
        LookAssistStats stats = makeManualDualIsoRaw( 100.0, 15608.0, 1600.0 );
        LookAssistScene scene = LookAssistScene::Night;
        LookAssistStats indoorRoom;
        indoorRoom.median = 85.0; indoorRoom.p95 = 165.0; indoorRoom.midtoneFraction = 0.78; indoorRoom.clipLow = 0.04;
        indoorRoom.balanceR = 88.0; indoorRoom.balanceG = 86.0; indoorRoom.balanceB = 84.0; indoorRoom.balanceSamples = 3000;

        LookAssistPreset preset = presetForLookAssistScene( scene, stats, &indoorRoom, &displayMeter );
        preset.temperatureDelta = -700; // damped to 5300 K (passes applied >= 4900 K; pre-damped 4400 K catches it!)
        LookAssistWhiteBalanceRequest req;
        req.stats = &stats; req.scene = scene; req.baseTemperature = 6000; req.baseTint = 0;
        LookAssistWhiteBalanceResolution wb;
        wb.autoValid = true; wb.candidateTemperature = 4400; wb.candidateTint = 2;
        wb.temperature = 5300; wb.tint = 1;
        const LookAssistManualLensDaylightCheck check = resolveLookAssistManualLensDaylight(
            req, wb, &stats, &scene, &preset, &indoorRoom, &displayMeter );
        ASSERT_TRUE( check.candidate );
        ASSERT_FALSE( check.applies );
        ASSERT_EQ( std::string( "not-daylight-wb" ), check.reason.toStdString() );
        ASSERT_TRUE( scene == LookAssistScene::Night );
    }

    // 4b. Direct sun (M15-1215: 5018 K daylight solve) and bright blue pool (M13-1502: 6084 K) MUST promote to Shade.
    {
        LookAssistStats stats = makeManualDualIsoRaw( 100.0, 15608.0, 1600.0 );
        lookAssistSetAsShotWhiteBalance( &stats, true, 5200, -4 );
        LookAssistScene scene = LookAssistScene::Night;
        LookAssistStats sunnyStreet;
        sunnyStreet.median = 88.0; sunnyStreet.p95 = 185.0; sunnyStreet.midtoneFraction = 0.74; sunnyStreet.clipLow = 0.05;
        sunnyStreet.balanceR = 92.0; sunnyStreet.balanceG = 91.0; sunnyStreet.balanceB = 90.0; sunnyStreet.balanceSamples = 3000;

        LookAssistPreset preset = presetForLookAssistScene( scene, stats, &sunnyStreet, &displayMeter );
        preset.temperatureDelta = -982; // 5018 K direct sun
        LookAssistWhiteBalanceRequest req;
        req.stats = &stats; req.scene = scene; req.baseTemperature = 6000; req.baseTint = 0;
        LookAssistWhiteBalanceResolution wb;
        wb.autoValid = true; wb.candidateTemperature = 5018; wb.candidateTint = -4;
        wb.temperature = 5018; wb.tint = -4;
        const LookAssistManualLensDaylightCheck check = resolveLookAssistManualLensDaylight(
            req, wb, &stats, &scene, &preset, &sunnyStreet, &displayMeter );
        ASSERT_TRUE( check.applies );
        ASSERT_TRUE( scene == LookAssistScene::Shade );
    }

    // 5. K6 #4: Cool indoor LED room with bare 6000 K fallback (no accepted patch, no as-shot WB) MUST NOT pass.
    {
        LookAssistStats stats = makeManualDualIsoRaw( 100.0, 15608.0, 1600.0 );
        LookAssistScene scene = LookAssistScene::Night;
        LookAssistStats coolLedRoom;
        coolLedRoom.median = 85.0; coolLedRoom.p95 = 165.0; coolLedRoom.midtoneFraction = 0.78; coolLedRoom.clipLow = 0.04;
        coolLedRoom.balanceR = 85.0; coolLedRoom.balanceG = 85.0; coolLedRoom.balanceB = 85.0; coolLedRoom.balanceSamples = 3000;

        LookAssistPreset preset = presetForLookAssistScene( scene, stats, &coolLedRoom, &displayMeter );
        LookAssistWhiteBalanceRequest req;
        req.stats = &stats; req.scene = scene; req.baseTemperature = 6000; req.baseTint = 0;
        LookAssistWhiteBalanceResolution wb; // autoValid = false
        const LookAssistManualLensDaylightCheck check = resolveLookAssistManualLensDaylight(
            req, wb, &stats, &scene, &preset, &coolLedRoom, &displayMeter );
        ASSERT_TRUE( check.candidate );
        ASSERT_FALSE( check.applies );
        ASSERT_EQ( std::string( "not-daylight-wb" ), check.reason.toStdString() );
        ASSERT_TRUE( scene == LookAssistScene::Night );
    }

    // 6. K6 #4 + M12-1845: Night neon scene with green/magenta chroma spikes MUST NOT be promoted to daylight.
    {
        LookAssistStats stats = makeManualDualIsoRaw( 100.0, 15608.0, 1600.0 );
        lookAssistSetAsShotWhiteBalance( &stats, true, 5600, 0 );
        LookAssistScene scene = LookAssistScene::Night;
        LookAssistStats neonBridge;
        neonBridge.median = 85.0; neonBridge.p95 = 175.0; neonBridge.midtoneFraction = 0.75; neonBridge.clipLow = 0.05;
        neonBridge.balanceR = 85.0; neonBridge.balanceG = 85.0; neonBridge.balanceB = 88.0; neonBridge.balanceSamples = 3000;
        neonBridge.magentaArtifactRatio = 0.06;

        LookAssistPreset preset = presetForLookAssistScene( scene, stats, &neonBridge, &displayMeter );
        LookAssistWhiteBalanceRequest req;
        req.stats = &stats; req.scene = scene; req.baseTemperature = 6000; req.baseTint = 0;
        LookAssistWhiteBalanceResolution wb;
        wb.autoValid = true; wb.candidateTemperature = 6200; wb.candidateTint = 0;
        const LookAssistManualLensDaylightCheck check = resolveLookAssistManualLensDaylight(
            req, wb, &stats, &scene, &preset, &neonBridge, &displayMeter );
        ASSERT_TRUE( check.candidate );
        ASSERT_FALSE( check.applies );
        ASSERT_EQ( std::string( "artificial-chroma-spike" ), check.reason.toStdString() );
        ASSERT_TRUE( scene == LookAssistScene::Night );
    }

    // 7. K6 #4 & #5: Dark indoor display meter (median=1 OR median=0, p95 <= 12) rejects daylight promotion.
    for( const double darkMedian : { 1.0, 0.0 } )
    {
        LookAssistStats stats = makeManualDualIsoRaw( 100.0, 15608.0, 1600.0 );
        lookAssistSetAsShotWhiteBalance( &stats, true, 5600, 0 );
        LookAssistScene scene = LookAssistScene::Night;
        LookAssistStats lifted;
        lifted.median = 85.0; lifted.p95 = 165.0; lifted.midtoneFraction = 0.78; lifted.clipLow = 0.04;
        lifted.balanceR = 85.0; lifted.balanceG = 85.0; lifted.balanceB = 88.0; lifted.balanceSamples = 3000;
        LookAssistStats darkDisplay;
        darkDisplay.median = darkMedian; darkDisplay.p95 = 10.0; darkDisplay.p99 = 14.0;

        LookAssistPreset preset = presetForLookAssistScene( scene, stats, &lifted, &darkDisplay );
        LookAssistWhiteBalanceRequest req;
        req.stats = &stats; req.scene = scene; req.baseTemperature = 6000; req.baseTint = 0;
        LookAssistWhiteBalanceResolution wb;
        wb.autoValid = true; wb.candidateTemperature = 5800; wb.candidateTint = 0;
        const LookAssistManualLensDaylightCheck check = resolveLookAssistManualLensDaylight(
            req, wb, &stats, &scene, &preset, &lifted, &darkDisplay );
        ASSERT_TRUE( check.candidate );
        ASSERT_FALSE( check.applies );
        ASSERT_EQ( std::string( "too-dark-for-daylight" ), check.reason.toStdString() );
        ASSERT_TRUE( scene == LookAssistScene::Night );
    }

    // 8. High-ISO night clip (ISO 400, 1/50 s -> ev100_bound = 3.64 < 5.0): not even a candidate.
    {
        LookAssistStats stats = makeManualDualIsoRaw( 400.0, 20000.0, 1600.0 );
        LookAssistScene scene = LookAssistScene::Night;
        LookAssistStats lifted;
        lifted.median = 95.0; lifted.midtoneFraction = 0.85; lifted.balanceR = 95.0; lifted.balanceG = 95.0;
        lifted.balanceB = 98.0; lifted.balanceSamples = 4000;
        LookAssistPreset preset = presetForLookAssistScene( scene, stats, &lifted, &displayMeter );
        LookAssistWhiteBalanceRequest req;
        req.stats = &stats; req.scene = scene;
        LookAssistWhiteBalanceResolution wb;
        const LookAssistManualLensDaylightCheck check = resolveLookAssistManualLensDaylight(
            req, wb, &stats, &scene, &preset, &lifted, &displayMeter );
        ASSERT_FALSE( check.candidate );
        ASSERT_FALSE( check.applies );
        ASSERT_TRUE( scene == LookAssistScene::Night );
    }
}

TEST(LookAssistScene, DualIsoDisplayMeterRescuesDarkIndoorAndBacklitWithoutBreakingBrightOrNight)
{
    LookAssistStats dualIsoRaw = lookAssistMedianOneRaw1457();
    lookAssistSetSceneEv100( &dualIsoRaw, 100.0, 15608.0, 0.0, 1600.0 );
    ASSERT_NEAR( 4.0, dualIsoRaw.sceneRecoveryStops, 1e-6 );

    // 1. Unclipped dark indoor Dual-ISO (median=1, p95=10, p99=14, aboveVideoWhite=0): gentle +220 lift (not +320).
    {
        const LookAssistStats darkIndoor = lookAssistMedianOneMeter( 1, 10, 14 );
        const LookAssistPreset rescued = presetForLookAssistScene( LookAssistScene::Night, dualIsoRaw, nullptr, &darkIndoor );
        ASSERT_EQ( 220, rescued.exposure );
        ASSERT_TRUE( rescued.shadows >= 44 );
        ASSERT_TRUE( rescued.highlights <= -40 );

        // Non-Dual-ISO clip (sceneRecoveryStops = 0) keeps the existing EXP=0 video-black floor guard.
        const LookAssistPreset nonDual = presetForLookAssistScene(
            LookAssistScene::Night, lookAssistMedianOneRaw1457(), nullptr, &darkIndoor );
        ASSERT_EQ( 0, nonDual.exposure );
    }

    // 2. K6 #3: median=1 frame ALREADY over video white (p99=250, 1% above white) MUST NOT be lifted.
    {
        LookAssistStats overWhite = lookAssistMedianOneMeter( 1, 10, 250 );
        overWhite.aboveVideoWhite = 0.01;
        ASSERT_EQ( 0, presetForLookAssistScene( LookAssistScene::Night, dualIsoRaw, nullptr, &overWhite ).exposure );
        ASSERT_EQ( 0, presetForLookAssistScene( LookAssistScene::Shade, dualIsoRaw, nullptr, &overWhite ).exposure );
    }

    // 3. Backlit Shade (M12-1253 / M15-1215: unclipped median=2, p95=10, p99=96) relaxes up to +300;
    // Night stays tightly bounded (+60 max over strict cap, <= +240).
    {
        const LookAssistStats backlitRoom = lookAssistMedianOneMeter( 2, 10, 96 );
        const LookAssistPreset pBacklitShade = presetForLookAssistScene( LookAssistScene::Shade, dualIsoRaw, nullptr, &backlitRoom );
        ASSERT_EQ( 300, pBacklitShade.exposure );
        ASSERT_TRUE( pBacklitShade.shadows >= 44 );
        ASSERT_TRUE( pBacklitShade.highlights <= -40 );

        const LookAssistPreset pBacklitNight = presetForLookAssistScene( LookAssistScene::Night, dualIsoRaw, nullptr, &backlitRoom );
        ASSERT_EQ( 240, pBacklitNight.exposure );

        // K6 #3: if ANY channel is already over video white (> 0.2%), BOTH relaxedCap AND ordinary upward lift
        // MUST be capped at 0 (no +2.20 / +2.59 EV lift past already-clipping highlights).
        LookAssistStats backlitClipped = backlitRoom;
        backlitClipped.aboveVideoWhite = 0.005;
        ASSERT_EQ( 0, presetForLookAssistScene( LookAssistScene::Shade, dualIsoRaw, nullptr, &backlitClipped ).exposure );
        LookAssistStats ordinaryClipped = lookAssistMedianOneMeter( 2, 10, 73 );
        ordinaryClipped.aboveVideoWhite = 0.005;
        ASSERT_EQ( 0, presetForLookAssistScene( LookAssistScene::Shade, dualIsoRaw, nullptr, &ordinaryClipped ).exposure );
        ASSERT_EQ( 0, presetForLookAssistScene( LookAssistScene::Night, dualIsoRaw, nullptr, &ordinaryClipped ).exposure );
    }

    // 4. Live M12-1845 Night Neon protection (including sparse-neutral neon scenes via processed* chroma stats):
    // Dual-ISO Night with neon green/magenta walls (display p99=49 would normally yield +317) MUST be capped <= +160.
    {
        const LookAssistStats neonDisplay = lookAssistMedianOneMeter( 2, 12, 49 );
        LookAssistStats neonColor;
        neonColor.median = 64.0; neonColor.visibleSamples = 4000;
        neonColor.greenArtifactRatio = 0.06; neonColor.magentaArtifactRatio = 0.08;
        const LookAssistPreset pNeon = presetForLookAssistScene( LookAssistScene::Night, dualIsoRaw, &neonColor, &neonDisplay );
        ASSERT_EQ( 160, pNeon.exposure );

        // Even when neutral balanceSamples are sparse (colorStats == nullptr), lookAssistSetProcessedChromaStats
        // carries the neon artifact ratios onto rawStats so the Night neon cap still holds!
        LookAssistStats sparseNeutralDualRaw = dualIsoRaw;
        lookAssistSetProcessedChromaStats( &sparseNeutralDualRaw, true, neonColor, 100 );
        const LookAssistPreset pNeonSparse =
            presetForLookAssistScene( LookAssistScene::Night, sparseNeutralDualRaw, nullptr, &neonDisplay );
        ASSERT_EQ( 160, pNeonSparse.exposure );

        // Daytime Shade backlit recovery is NOT suppressed by saturated daytime colours (M13-1502 blue pool).
        const LookAssistStats backlitDay = lookAssistMedianOneMeter( 2, 10, 96 );
        const LookAssistPreset pDayBacklit =
            presetForLookAssistScene( LookAssistScene::Shade, sparseNeutralDualRaw, &neonColor, &backlitDay );
        ASSERT_EQ( 300, pDayBacklit.exposure );
    }

    // 5. Bright sunny SeaWorld (M14-1445: median=2, p95=12, p99=54): p99 < 75 -> untouched at EXP=+303.
    {
        const LookAssistStats brightSun = lookAssistMedianOneMeter( 2, 12, 54 );
        const LookAssistPreset pSun = presetForLookAssistScene( LookAssistScene::Night, dualIsoRaw, nullptr, &brightSun );
        ASSERT_EQ( 303, pSun.exposure );
    }
}

TEST(LookAssistScene, VerifiedNeutralPostAppliedBalancePreventsFalseFloorLiftedAwbFallback)
{
    LookAssistStats cleanNeutral;
    cleanNeutral.median = 72.0;
    cleanNeutral.balanceR = 96.0;
    cleanNeutral.balanceG = 98.0;
    cleanNeutral.balanceB = 100.0;
    cleanNeutral.balanceSamples = 2500;
    cleanNeutral.greenArtifactRatio = 0.005;
    cleanNeutral.magentaArtifactRatio = 0.005;
    cleanNeutral.aboveVideoWhite = 0.001;
    ASSERT_TRUE( lookAssistPostAppliedBalanceIsVerifiedNeutral( true, cleanNeutral, 1.5 ) );
    // K6 #1: Shared sync/async decision drops processed-floor-lifted-awb-risk on verified-neutral look.
    ASSERT_FALSE( lookAssistProcessedFloorLiftedAwbRisk(
        true, true, true, 6000, 0, 4200, 2, true, cleanNeutral, 1.5 ) );

    // K6 #1: A dark median=25 frame with sufficient samples and risky AWB STILL triggers processed-floor-lifted-awb-risk
    // identically in sync and async.
    LookAssistStats darkToe = cleanNeutral;
    darkToe.median = 25.0;
    ASSERT_FALSE( lookAssistPostAppliedBalanceIsVerifiedNeutral( true, darkToe, 1.5 ) );
    ASSERT_TRUE( lookAssistProcessedFloorLiftedAwbRisk(
        true, true, true, 6000, 0, 4200, 2, true, darkToe, 1.5 ) );

    // Invalid stats, cast neutral, green visible axis, green/magenta neon artifacts, or over-white clip all fail closed.
    ASSERT_FALSE( lookAssistPostAppliedBalanceIsVerifiedNeutral( false, cleanNeutral, 1.5 ) );

    LookAssistStats warmCast = cleanNeutral;
    warmCast.balanceR = 112.0; warmCast.balanceB = 95.0; // B-R = -17
    ASSERT_FALSE( lookAssistPostAppliedBalanceIsVerifiedNeutral( true, warmCast, 1.0 ) );

    LookAssistStats greenNeutral = cleanNeutral;
    greenNeutral.balanceG = 108.0; // greenAxis = +10
    ASSERT_FALSE( lookAssistPostAppliedBalanceIsVerifiedNeutral( true, greenNeutral, 1.0 ) );

    ASSERT_FALSE( lookAssistPostAppliedBalanceIsVerifiedNeutral( true, cleanNeutral, 6.5 ) );

    LookAssistStats greenArtifact = cleanNeutral;
    greenArtifact.greenArtifactRatio = 0.05;
    ASSERT_FALSE( lookAssistPostAppliedBalanceIsVerifiedNeutral( true, greenArtifact, 1.0 ) );

    // K6 #4 + M13-1502: Pure blue pool water (15,45,190) / (0,0,255) and pure red (255,0,0) MUST NOT count as
    // magenta artifacts, while true purple/magenta solarization (220,40,210) MUST be caught and fail closed.
    {
        std::vector<unsigned char> bluePoolRgb( 100 * 100 * 3, 96 );
        for( int i = 0; i < 4000; ++i )
        {
            bluePoolRgb[i * 3 + 0] = 15;
            bluePoolRgb[i * 3 + 1] = 45;
            bluePoolRgb[i * 3 + 2] = 190;
        }
        const LookAssistStats bluePoolStats = analyzeLookAssistThumbnail( bluePoolRgb.data(), 100, 100 );
        ASSERT_NEAR( 0.0, bluePoolStats.magentaArtifactRatio, 1e-9 );
        ASSERT_TRUE( lookAssistPostAppliedBalanceIsVerifiedNeutral( true, bluePoolStats, 0.0 ) );

        std::vector<unsigned char> pureRedRgb( 100 * 100 * 3, 96 );
        for( int i = 0; i < 2000; ++i )
        {
            pureRedRgb[i * 3 + 0] = 255;
            pureRedRgb[i * 3 + 1] = 0;
            pureRedRgb[i * 3 + 2] = 0;
        }
        const LookAssistStats pureRedStats = analyzeLookAssistThumbnail( pureRedRgb.data(), 100, 100 );
        ASSERT_NEAR( 0.0, pureRedStats.magentaArtifactRatio, 1e-9 );
    }

    // Live M12-1845 true magenta solarization / neon halos (both R and B well above G) detected and rejected.
    std::vector<unsigned char> magentaRgb( 100 * 100 * 3, 96 );
    for( int i = 0; i < 600; ++i )
    {
        magentaRgb[i * 3 + 0] = 220;
        magentaRgb[i * 3 + 1] = 40;
        magentaRgb[i * 3 + 2] = 210;
    }
    const LookAssistStats measuredMagenta = analyzeLookAssistThumbnail( magentaRgb.data(), 100, 100 );
    ASSERT_TRUE( measuredMagenta.magentaArtifactRatio >= 0.05 );
    ASSERT_FALSE( lookAssistPostAppliedBalanceIsVerifiedNeutral( true, measuredMagenta, 0.0 ) );
    ASSERT_TRUE( lookAssistProcessedFloorLiftedAwbRisk(
        true, true, true, 6000, 0, 5200, -28, true, measuredMagenta, 0.0 ) );

    LookAssistStats blownHighlights = cleanNeutral;
    blownHighlights.aboveVideoWhite = 0.10;
    ASSERT_FALSE( lookAssistPostAppliedBalanceIsVerifiedNeutral( true, blownHighlights, 0.0 ) );
}

TEST(LookAssistScene, UnifiedPostSafetyRetreatAndDarkGreenRungRejection)
{
    // K6 #2: Thumbnail filled with RGB (0, 15, 0) has median luma 10 > 0, visibleSamples == 0,
    // balanceSamples == 0, and defaulted 0 green axes: MUST NOT pass retreat visible coverage.
    std::vector<unsigned char> darkGreen( 100 * 100 * 3, 0 );
    for( int i = 0; i < 100 * 100; ++i )
        darkGreen[i * 3 + 1] = 15;
    const LookAssistStats darkGreenStats = analyzeLookAssistThumbnail( darkGreen.data(), 100, 100 );
    ASSERT_EQ( 10.0, darkGreenStats.median );
    ASSERT_EQ( 0, darkGreenStats.visibleSamples );
    ASSERT_EQ( 0, darkGreenStats.balanceSamples );
    ASSERT_FALSE( lookAssistRetreatMeasurementHasVisibleCoverage( true, darkGreenStats, 100 ) );

    // A frame with sufficient visible pixels (>= luma 12) passes visible coverage only when actually rendered.
    std::vector<unsigned char> dimVisible( 100 * 100 * 3, 14 );
    const LookAssistStats dimVisibleStats = analyzeLookAssistThumbnail( dimVisible.data(), 100, 100 );
    ASSERT_TRUE( dimVisibleStats.visibleSamples == 10000 );
    ASSERT_TRUE( lookAssistRetreatMeasurementHasVisibleCoverage( true, dimVisibleStats, 100 ) );
    ASSERT_FALSE( lookAssistRetreatMeasurementHasVisibleCoverage( false, dimVisibleStats, 100 ) );

    // K6 #1: Behavioral test of unified evaluateLookAssistPostSafety & lookAssistResolvePostSafety (shared by
    // GUI sync, GUI async, and headless):
    // (a) Green foliage warning over neutral balance -> RetreatExposure -> keeps clean +190 rung!
    {
        LookAssistPostSafetyInput in;
        in.floorLiftedNight = true;
        in.canAnalyzeProcessedColor = true;
        in.useProcessedColorStats = true;
        in.postStatsValid = true;
        in.postStats.median = 90.0;
        in.postStats.balanceR = 120.0; in.postStats.balanceG = 124.0; in.postStats.balanceB = 120.0;
        in.postStats.balanceSamples = 2000;
        in.postStats.visibleMeanR = 90.0; in.postStats.visibleMeanG = 108.0; in.postStats.visibleMeanB = 90.0;
        in.postStats.greenArtifactRatio = 0.25;
        in.postStats.greenArtifactMeanAxis = 45.0;

        int currentExp = 380;
        const LookAssistPostSafetyOutcome out = lookAssistResolvePostSafety(
            in, 380, 0,
            [&]( int exp ) { currentExp = exp; return exp; },
            [&]() {
                LookAssistRetreatMeasurement m;
                m.valid = true;
                m.stats = in.postStats;
                if( currentExp <= 190 )
                {
                    m.stats.greenArtifactRatio = 0.02;
                    m.visibleGreenAxis = 3.0;
                    m.warning = QStringLiteral("none");
                }
                else
                {
                    m.visibleGreenAxis = 18.0;
                    m.warning = QStringLiteral("localized-green-artifact");
                }
                return m;
            } );
        ASSERT_TRUE( out.initial.action == LookAssistSafetyAction::RetreatExposure );
        ASSERT_TRUE( out.finalAction == LookAssistSafetyAction::Keep );
        ASSERT_TRUE( out.retreated );
        ASSERT_EQ( 190, out.finalExposure );
    }

    // (b) K6 #1 & #2: Risky AWB with median=25 OR invalid post-flavor render (postStatsValid=false) reverts cleanly.
    {
        LookAssistPostSafetyInput riskyDark;
        riskyDark.floorLiftedNight = true;
        riskyDark.canAnalyzeProcessedColor = true;
        riskyDark.useProcessedColorStats = true;
        riskyDark.autoWhiteBalanceValid = true;
        riskyDark.baseTemperature = 6000;
        riskyDark.finalTemperature = 4200;
        riskyDark.postStatsValid = true;
        riskyDark.postStats.median = 25.0;
        riskyDark.postStats.balanceR = 25.0; riskyDark.postStats.balanceG = 25.0; riskyDark.postStats.balanceB = 25.0;
        riskyDark.postStats.balanceSamples = 2000;
        const LookAssistPostSafetyDecision dDark = evaluateLookAssistPostSafety( riskyDark, 240, 0 );
        ASSERT_EQ( std::string( "processed-floor-lifted-awb-risk" ), dDark.warning.toStdString() );
        ASSERT_TRUE( dDark.action == LookAssistSafetyAction::RevertBaseline );

        // Post-flavor render failure (postStatsValid=false) with unraised rawWhite -> processed-floor-lifted-post-invalid!
        LookAssistPostSafetyInput failedFlavor;
        failedFlavor.floorLiftedNight = true;
        failedFlavor.canAnalyzeProcessedColor = true;
        failedFlavor.chromaSmoothAutoApplied = true;
        failedFlavor.rawWhite = 6000;
        failedFlavor.originalRawWhite = 6000;
        failedFlavor.postStatsValid = false;
        const LookAssistPostSafetyDecision dFail = evaluateLookAssistPostSafety( failedFlavor, 240, 0 );
        ASSERT_EQ( std::string( "processed-floor-lifted-post-invalid" ), dFail.warning.toStdString() );
        ASSERT_TRUE( dFail.action == LookAssistSafetyAction::RevertBaseline );
    }
}

TEST(LookAssistScene, WindowLitInteriorAppliesColorAnalysisExposureLiftStops)
{
    const WindowRoom room = m16Room();
    LookAssistStats raw = m16Raw();
    LookAssistScene scene = LookAssistScene::Night;
    LookAssistPreset preset = presetForLookAssistScene( scene, raw );
    const LookAssistRenderedPicture basePic = roomPicture( room, room.baseKelvin, room.baseTint );
    const LookAssistAutoWhiteBalancePatch patch = findLookAssistAutoWhiteBalancePatch(
        basePic.rgb.data(), kRoomW, kRoomH, kRoomDownscale, kRoomW * kRoomDownscale, kRoomH * kRoomDownscale );
    ASSERT_TRUE( patch.valid );

    LookAssistWhiteBalanceRequest req;
    req.stats = &raw;
    req.scene = scene;
    req.patch = patch;
    req.solvedOnProcessedPicture = true;
    req.baseTemperature = room.baseKelvin;
    req.baseTint = room.baseTint;
    req.rawWidth = kRoomW * kRoomDownscale;
    req.rawHeight = kRoomH * kRoomDownscale;
    req.colorAnalysisExposureLiftStops = 2.25;
    double seenStops = -1.0;
    req.renderBalance = [&]( double stops, int k, int t, LookAssistRenderedPicture *out ) {
        seenStops = stops;
        *out = roomPicture( room, k, t );
        return true;
    };

    const LookAssistWhiteBalanceResolution wb = resolveLookAssistWhiteBalance(
        req, []( int, int, int *k, int *t ) { *k = 9930; *t = -33; }, &preset );
    const LookAssistWindowLitCheck check = resolveLookAssistWindowLitInterior(
        req, wb, 1.2, &raw, &scene, &preset, &basePic.stats );
    ASSERT_TRUE( check.applies );
    ASSERT_NEAR( 3.45, seenStops, 1e-6 );
}

TEST(LookAssistScene, AllBlackDisplayMeterPreservesZeroMedianAndVetoesManualLensDaylight)
{
    // r4 Fix #5: all-black (median == 0) rendered display frames keep median=0.0 (so preset exposure lift stays off),
    // preserve rendered p95/p99/clip, and reach resolveLookAssistManualLensDaylight to trigger the dark-display veto.
    LookAssistStats blackA;
    blackA.median = 0.0; blackA.p95 = 2.0; blackA.p99 = 6.0; blackA.aboveVideoWhite = 0.0;
    LookAssistStats blackB;
    blackB.median = 0.0; blackB.p95 = 4.0; blackB.p99 = 11.0; blackB.aboveVideoWhite = 0.005;
    LookAssistStats blackC;
    blackC.median = 0.0; blackC.p95 = 3.0; blackC.p99 = 9.0; blackC.aboveVideoWhite = 0.001;
    const LookAssistStats allBlack[3] = { blackA, blackB, blackC };

    const LookAssistStats agg = lookAssistDisplayMeterAggregate( allBlack, 3 );
    ASSERT_EQ( 0.0, agg.median );
    ASSERT_EQ( 3.0, agg.p95 );
    ASSERT_EQ( 9.0, agg.p99 );
    ASSERT_NEAR( 0.001, agg.aboveVideoWhite, 1e-9 );

    // Exposure preset ignores median==0 display meter (no spurious lift).
    LookAssistStats raw = fixtureRawStats();
    raw.median = 32.0; raw.p05 = 32.0; raw.p95 = 33.0; raw.p99 = 47.0; raw.dynamicRange = 1.0;
    lookAssistSetSceneEv100( &raw, 100.0, 15608.0, 0.0, 1600.0 );
    ASSERT_EQ( presetForLookAssistScene( LookAssistScene::Night, raw, nullptr, nullptr ).exposure,
               presetForLookAssistScene( LookAssistScene::Night, raw, nullptr, &agg ).exposure );

    // Manual-lens daylight corroboration receives the all-black meter and vetoes promotion
    // (whereas with displayStats == nullptr the same lit processed stats would promote to Shade).
    LookAssistStats proc;
    proc.median = 88.0; proc.p05 = 14.0; proc.p95 = 185.0; proc.p99 = 215.0; proc.dynamicRange = 171.0; proc.midtoneFraction = 0.74; proc.clipLow = 0.05;
    proc.balanceSamples = 3000; proc.balanceR = 90.0; proc.balanceG = 90.0; proc.balanceB = 90.0;
    LookAssistWhiteBalanceRequest req;
    req.stats = &raw;
    req.scene = LookAssistScene::Night;
    req.solvedOnProcessedPicture = true;
    req.baseTemperature = 6000;
    req.baseTint = 0;
    LookAssistWhiteBalanceResolution wb;
    wb.autoValid = true;
    wb.candidateTemperature = 5600;
    wb.solvedTemperature = 5600;
    wb.temperature = 5600;
    wb.tint = 0;
    {
        LookAssistStats rawNoDisplay = raw;
        LookAssistScene sceneNoDisplay = LookAssistScene::Night;
        LookAssistPreset presetNoDisplay = presetForLookAssistScene( sceneNoDisplay, rawNoDisplay, &proc, nullptr );
        const LookAssistManualLensDaylightCheck withoutMeter =
            resolveLookAssistManualLensDaylight( req, wb, &rawNoDisplay, &sceneNoDisplay, &presetNoDisplay, &proc, nullptr );
        ASSERT_TRUE( withoutMeter.applies );
        ASSERT_TRUE( sceneNoDisplay == LookAssistScene::Shade );
    }
    LookAssistScene scene = LookAssistScene::Night;
    LookAssistPreset preset = presetForLookAssistScene( scene, raw, &proc, &agg );
    const LookAssistManualLensDaylightCheck check =
        resolveLookAssistManualLensDaylight( req, wb, &raw, &scene, &preset, &proc, &agg );
    ASSERT_FALSE( check.applies );
    ASSERT_EQ( std::string( "too-dark-for-daylight" ), check.reason.toStdString() );
    ASSERT_TRUE( scene == LookAssistScene::Night );
}

TEST(LookAssistScene, RejectedUnstableFloorLiftedUnifiesAllThreePostSafetyCallers)
{
    // r4 Fix #4: evaluateLookAssistPostSafety / lookAssistResolvePostSafety unconditionally map
    // (floorLiftedNight && !autoWhiteBalanceValid && autoWhiteBalanceDecision == "rejected-unstable")
    // to rejected-unstable-floor-lifted + RevertBaseline across sync, async, and headless.
    LookAssistPostSafetyInput in;
    in.floorLiftedNight = true;
    in.canAnalyzeProcessedColor = true;
    in.useProcessedColorStats = true;
    in.autoWhiteBalanceValid = false;
    in.autoWhiteBalanceDecision = QStringLiteral("rejected-unstable");
    in.postStatsValid = true;
    in.postStats.median = 60.0;
    in.postStats.balanceR = 60.0; in.postStats.balanceG = 60.0; in.postStats.balanceB = 60.0;
    in.postStats.balanceSamples = 2000;

    const LookAssistPostSafetyDecision d = evaluateLookAssistPostSafety( in, 220, 0 );
    ASSERT_EQ( std::string( "rejected-unstable-floor-lifted" ), d.warning.toStdString() );
    ASSERT_TRUE( d.action == LookAssistSafetyAction::RevertBaseline );

    int retreatCalls = 0;
    const LookAssistPostSafetyOutcome out = lookAssistResolvePostSafety(
        in, 220, 0,
        [&]( int exp ) { ++retreatCalls; return exp; },
        [&]() { ++retreatCalls; return LookAssistRetreatMeasurement(); } );
    ASSERT_TRUE( out.finalAction == LookAssistSafetyAction::RevertBaseline );
    ASSERT_EQ( std::string( "rejected-unstable-floor-lifted" ), out.finalWarning.toStdString() );
    ASSERT_EQ( 0, retreatCalls );

    // Promoted Shade (floorLiftedNight == false) does NOT fire rejected-unstable-floor-lifted.
    in.floorLiftedNight = false;
    const LookAssistPostSafetyDecision promoted = evaluateLookAssistPostSafety( in, 220, 0 );
    ASSERT_EQ( std::string( "none" ), promoted.warning.toStdString() );
    ASSERT_TRUE( promoted.action == LookAssistSafetyAction::Keep );
}

TEST(LookAssistScene, AsyncAndHeadlessPostSafetyCallerWiringParity)
{
    // r4 Fixes #1-#5 caller wiring checks: headless RevertBaseline restores raw levels + preserves safe chromaSmooth +
    // logs classic; async measures & evaluates using r.canAnalyzeProcessedColor; display meter accepts renderedCount > 0.
    const QString applier = readRepoFile( QStringLiteral("src/batch/ReceiptApplier.cpp") );
    const QString window = readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") );
    ASSERT_FALSE( applier.isEmpty() );
    ASSERT_FALSE( window.isEmpty() );

    // Fix #1 (r4/r5/r6): headless RevertBaseline pushes receipt's restored baseline raw levels to mlvObject/processingObject
    // via the canonical applyRawLevelsToRuntime(..., true) helper (16-bit bit-depth scaling, -1 -> original defaults,
    // native-range + pair clamps), preserves safe chromaSmooth, and logs classic.
    const int revertAt = applier.indexOf( QStringLiteral("else if( safetyOutcome.finalAction == LookAssistSafetyAction::RevertBaseline )") );
    ASSERT_TRUE( revertAt > 0 );
    const int revertEnd = applier.indexOf( QStringLiteral("\n        }"), revertAt );
    ASSERT_TRUE( revertEnd > revertAt );
    const QString revertBlock = applier.mid( revertAt, revertEnd - revertAt );
    ASSERT_TRUE( revertBlock.contains( QStringLiteral("applyRawLevelsToRuntime( receipt, mlvObject, processingObject, true );") ) );
    ASSERT_TRUE( revertBlock.contains( QStringLiteral("chromaSmoothAutoApplied ? 1 : receipt->lookAssistBaselineChromaSmooth()") ) );
    ASSERT_TRUE( revertBlock.contains( QStringLiteral("flavor = LookAssistFlavor::Classic;") ) );

    // Fix #2 & #3 (r4/r5 + non-blocking async worker verification): async runs ALL post-balance and
    // exposure-retreat renders on the worker thread using an isolated processing clone (with flavor
    // gradation curve applied via ReceiptApplier::applyLookAssistGradeToProcessing and read-only
    // llrawproc isolation), leaving ZERO synchronous thumbnail renders in landAsyncResult on the GUI thread.
    const int landAt = window.indexOf( QStringLiteral("std::function<void()> landAsyncResult =") );
    ASSERT_TRUE( landAt > 0 );
    const int landEnd = window.indexOf( QStringLiteral("QMetaObject::invokeMethod( this, [this, landAsyncResult]()"), landAt );
    ASSERT_TRUE( landEnd > landAt );
    const QString landBody = window.mid( landAt, landEnd - landAt );
    ASSERT_FALSE( landBody.contains( QStringLiteral("get_area_average_downscale_thumnail") ) );
    ASSERT_FALSE( landBody.contains( QStringLiteral("ForceSyncLookAssistScope") ) );
    ASSERT_FALSE( landBody.contains( QStringLiteral("applyLookAssistFromFrameReady") ) );
    ASSERT_TRUE( landBody.contains( QStringLiteral("ui->labelCurves->configuration() != r.dispatchedGradationCurve") ) );
    ASSERT_TRUE( landBody.contains( QStringLiteral("llrpGetChromaSmoothMode( m_pMlvObject ) != r.dispatchedChromaSmooth") ) );
    ASSERT_TRUE( landBody.contains( QStringLiteral("m_pMlvObject->ca_red != r.dispatchedCaRed") ) );
    ASSERT_TRUE( landBody.contains( QStringLiteral("m_pMlvObject->ca_blue != r.dispatchedCaBlue") ) );
    ASSERT_TRUE( landBody.contains( QStringLiteral("!lookAssistLiveProcessingMatchesSnapshot( m_pProcessingObject, workerProcessingSnapshot.get() )") ) );
    ASSERT_TRUE( window.contains( QStringLiteral("live->gamma_power != snapshot->gamma_power") ) );
    ASSERT_TRUE( window.contains( QStringLiteral("live->saturation != snapshot->saturation") ) );
    ASSERT_TRUE( window.contains( QStringLiteral("live->lut->intensity != snapshot->lut->intensity") ) );
    ASSERT_TRUE( window.contains( QStringLiteral("dim == 0u || ( live->lut->is3d && dim > 709u )") ) );
    ASSERT_TRUE( window.contains( QStringLiteral("live->filter->strength != snapshot->filter->strength") ) );
    ASSERT_TRUE( window.contains( QStringLiteral("live->filter->filter_option != snapshot->filter->filter_option") ) );
    ASSERT_TRUE( window.contains( QStringLiteral("memcmp( live->hue_vs_hue, snapshot->hue_vs_hue, sizeof( live->hue_vs_hue ) ) != 0") ) );
    ASSERT_TRUE( window.contains( QStringLiteral("memcmp( live->hue_vs_saturation, snapshot->hue_vs_saturation, sizeof( live->hue_vs_saturation ) ) != 0") ) );
    ASSERT_TRUE( window.contains( QStringLiteral("memcmp( live->hue_vs_luma, snapshot->hue_vs_luma, sizeof( live->hue_vs_luma ) ) != 0") ) );
    ASSERT_TRUE( window.contains( QStringLiteral("memcmp( live->luma_vs_saturation, snapshot->luma_vs_saturation, sizeof( live->luma_vs_saturation ) ) != 0") ) );
    ASSERT_TRUE( window.contains( QStringLiteral("mlvSetAnalysisProcessingDisplayLevels( m_pMlvObject, workerProcessingSnapshot.get() );") ) );
    ASSERT_TRUE( window.contains( QStringLiteral("MLV_PROCESSED_THUMBNAIL_KEEP_CLONE_LEVELS") ) );
    ASSERT_TRUE( window.contains( QStringLiteral("drainLookAssistWorkers( \"raw_white_edit\" );") ) );
    ASSERT_TRUE( window.contains( QStringLiteral("drainLookAssistWorkers( \"raw_black_edit\" );") ) );
    ASSERT_TRUE( window.contains( QStringLiteral("drainLookAssistWorkers( \"chroma_smooth_edit\" );") ) );
    ASSERT_TRUE( window.contains( QStringLiteral("drainLookAssistWorkers( \"dual_iso_ev_correction_edit\" );") ) );
    ASSERT_TRUE( window.contains( QStringLiteral("drainLookAssistWorkers( \"dual_iso_black_delta_edit\" );") ) );
    ASSERT_TRUE( window.contains( QStringLiteral("drainLookAssistWorkers( \"dual_iso_playback_settings\" );") ) );
    ASSERT_TRUE( window.contains( QStringLiteral("drainLookAssistWorkers( \"dual_iso_pattern_edit\" );") ) );
    ASSERT_TRUE( window.contains( QStringLiteral("drainLookAssistWorkers( \"dual_iso_match_exposures_edit\" );") ) );
    ASSERT_TRUE( window.contains( QStringLiteral("drainLookAssistWorkers( \"debayer_edit\" );") ) );
    // Verify drain happens BEFORE the first core write in each Dual ISO / debayer handler, and that
    // drainLookAssistWorkers clears any unlanded pre-marked m_lookAssistApplied entry.
    auto assertDrainBeforeWrite = [&]( const QString &fnSignature,
                                       const QString &drainStmt,
                                       const QString &firstWriteStmt ) {
        const int fnStart = window.indexOf( fnSignature );
        ASSERT_TRUE( fnStart > 0 );
        const int fnEnd = window.indexOf( QStringLiteral("\nvoid MainWindow::"), fnStart + fnSignature.size() );
        ASSERT_TRUE( fnEnd > fnStart );
        const QString body = window.mid( fnStart, fnEnd - fnStart );
        const int drainPos = body.indexOf( drainStmt );
        const int writePos = body.indexOf( firstWriteStmt );
        ASSERT_TRUE( drainPos > 0 );
        ASSERT_TRUE( writePos > drainPos );
    };
    assertDrainBeforeWrite(
        QStringLiteral("void MainWindow::on_DualIsoPatternComboBox_currentIndexChanged("),
        QStringLiteral("drainLookAssistWorkers( \"dual_iso_pattern_edit\" );"),
        QStringLiteral("m_pMlvObject->llrawproc->diso_pattern =") );
    assertDrainBeforeWrite(
        QStringLiteral("void MainWindow::on_toolButtonDualIsoMatchExposures1_clicked()"),
        QStringLiteral("drainLookAssistWorkers( \"dual_iso_match_exposures_edit\" );"),
        QStringLiteral("m_pMlvObject->llrawproc->diso_auto_correction = -1;") );
    assertDrainBeforeWrite(
        QStringLiteral("void MainWindow::on_toolButtonDualIsoMatchExposures2_clicked()"),
        QStringLiteral("drainLookAssistWorkers( \"dual_iso_match_exposures_edit\" );"),
        QStringLiteral("m_pMlvObject->llrawproc->diso_auto_correction = -2;") );
    assertDrainBeforeWrite(
        QStringLiteral("void MainWindow::selectDebayerAlgorithm()"),
        QStringLiteral("drainLookAssistWorkers( \"debayer_edit\" );"),
        QStringLiteral("setMlvUseNoneDebayer( m_pMlvObject );") );
    assertDrainBeforeWrite(
        QStringLiteral("void MainWindow::startExportPipe("),
        QStringLiteral("drainLookAssistWorkers( \"export_debayer\" );"),
        QStringLiteral("setMlvDontAlwaysUseAmaze( m_pMlvObject );") );
    assertDrainBeforeWrite(
        QStringLiteral("void MainWindow::startExportAVFoundation("),
        QStringLiteral("drainLookAssistWorkers( \"export_debayer\" );"),
        QStringLiteral("setMlvDontAlwaysUseAmaze( m_pMlvObject );") );
    assertDrainBeforeWrite(
        QStringLiteral("void MainWindow::on_lineEditDarkFrameFile_textChanged("),
        QStringLiteral("drainLookAssistWorkers( \"dark_frame_file_edit\" );"),
        QStringLiteral("llrpValidateExtDarkFrame(m_pMlvObject,") );
    ASSERT_TRUE( window.contains( QStringLiteral("++m_lookAssistResumeSuppressDepth;") ) );
    ASSERT_TRUE( window.contains( QStringLiteral("if( m_lookAssistResumeSuppressDepth > 0 )") ) );
    ASSERT_TRUE( window.contains( QStringLiteral("recordSuppressedLookAssistResume(") ) );
    ASSERT_TRUE( window.contains( QStringLiteral("lastPostRendered = bestPostRendered;") ) );
    assertDrainBeforeWrite(
        QStringLiteral("void MainWindow::on_horizontalSliderCaRed_valueChanged("),
        QStringLiteral("drainLookAssistWorkers( \"ca_shift_edit\" );"),
        QStringLiteral("setMlvCaCorrectionRed( m_pMlvObject,") );
    assertDrainBeforeWrite(
        QStringLiteral("void MainWindow::on_horizontalSliderCaBlue_valueChanged("),
        QStringLiteral("drainLookAssistWorkers( \"ca_shift_edit\" );"),
        QStringLiteral("setMlvCaCorrectionBlue( m_pMlvObject,") );
    {
        const QString cubeLut = readRepoFile( QStringLiteral("src/processing/cube_lut.c") );
        const QString rawProc = readRepoFile( QStringLiteral("src/processing/raw_processing.c") );
        const QString videoMlv = readRepoFile( QStringLiteral("src/mlv/video_mlv.c") );
        const QString filterC = readRepoFile( QStringLiteral("src/processing/filter/filter.c") );
        const QString genannC = readRepoFile( QStringLiteral("src/processing/filter/genann/genann.c") );
        ASSERT_TRUE( cubeLut.contains( QStringLiteral("parse_lut_dimension( line, fp, \"LUT_3D_SIZE\", 709ul, &parsed_dim )") ) );
        ASSERT_TRUE( cubeLut.contains( QStringLiteral("parse_lut_dimension( line, fp, \"LUT_1D_SIZE\", 65535ul, &parsed_dim )") ) );
        ASSERT_TRUE( cubeLut.contains( QStringLiteral("ti + 1 < sizeof( lut->title )") ) );
        ASSERT_TRUE( cubeLut.contains( QStringLiteral("!( lut->domain_min[ch] < lut->domain_max[ch] )") ) );
        ASSERT_TRUE( rawProc.contains( QStringLiteral("(uint64_t)src->dimension > 709u") ) );
        ASSERT_TRUE( rawProc.contains( QStringLiteral("(uint64_t)lut->dimension > 709u") ) );
        ASSERT_TRUE( rawProc.contains( QStringLiteral("int processingFindWhiteBalanceForAutoPatch(") ) );
        ASSERT_EQ( 2, videoMlv.count( QStringLiteral("processingFindWhiteBalanceForAutoPatch(") ) );
        const int freeFilterPos = filterC.indexOf( QStringLiteral("void freeFilterObject(") );
        ASSERT_TRUE( freeFilterPos >= 0 );
        const QString freeFilterBody = filterC.mid( freeFilterPos, 500 );
        ASSERT_EQ( 9, freeFilterBody.count( QStringLiteral("genann_free(") ) );
        ASSERT_FALSE( genannC.contains( QStringLiteral("strtok(") ) );
        ASSERT_FALSE( genannC.contains( QStringLiteral("setlocale(") ) );
        ASSERT_TRUE( window.contains( QStringLiteral("drainLookAssistWorkers( \"raw_fix_mode_sync\" );") ) );
        ASSERT_TRUE( window.contains( QStringLiteral("drainLookAssistWorkers( \"preview_picture_raw_fix\" );") ) );
    }
    {
        const int drainStart = window.indexOf( QStringLiteral("void MainWindow::drainLookAssistWorkers(") );
        ASSERT_TRUE( drainStart > 0 );
        const int drainEnd = window.indexOf( QStringLiteral("\nvoid MainWindow::"), drainStart + 32 );
        ASSERT_TRUE( drainEnd > drainStart );
        const QString drainBody = window.mid( drainStart, drainEnd - drainStart );
        ASSERT_TRUE( drainBody.contains( QStringLiteral("m_lookAssistApplied.clearIf( canceledTarget );") ) );
        ASSERT_TRUE( drainBody.contains( QStringLiteral("m_lookAssistAsyncTarget = nullptr;") ) );
        ASSERT_TRUE( drainBody.contains( QStringLiteral("scheduleLookAssistAfterPlay( activeReceipt, expectedManualEditSerial, allowed );") ) );
        ASSERT_TRUE( drainBody.contains( QStringLiteral("executePendingLookAssistResume( activeReceipt, resumeGen, expectedManualEditSerial, allowed );") ) );
    }
    ASSERT_TRUE( window.contains( QStringLiteral("if( !hardPreApplyStop\n             && ( r.canAnalyzeProcessedColor || asyncNeedsPostBalanceVerification ) )") ) );
    ASSERT_TRUE( window.contains( QStringLiteral("if( !ReceiptApplier::applyLookAssistGradeToProcessing( &probeReceipt, postClone ) )") ) );
    const auto thumbnailWorker = readRepoFile( QStringLiteral("platform/qt/SessionThumbnailLookAssistWorker.h") );
    ASSERT_TRUE( thumbnailWorker.contains( QStringLiteral("if (!ReceiptApplier::applyLookAssistGradeToProcessing(&result.gradedReceipt, proc))") ) );
    ASSERT_TRUE( window.contains( QStringLiteral("if( asyncPostRendered != 0 )\n                {\n                    *outStats = analyzeLookAssistThumbnail(") ) );
    ASSERT_TRUE( window.contains( QStringLiteral("findMlvWhiteBalanceIsolatedWithProcessing( mlvObj,\n                                                                   workerProcessingSnapshot.get(),") ) );
    ASSERT_TRUE( window.contains( QStringLiteral("const bool asyncCanAnalyzeProcessedColor =\n                    r.canAnalyzeProcessedColor;") ) );

    // Fix #4: all three paths feed autoWhiteBalanceDecision into LookAssistPostSafetyInput
    ASSERT_TRUE( applier.contains( QStringLiteral("safetyInput.autoWhiteBalanceDecision = autoWhiteBalanceDecision;") ) );
    ASSERT_TRUE( window.contains( QStringLiteral("asyncSafetyInput.autoWhiteBalanceDecision = r.autoWhiteBalanceDecision;") ) );
    ASSERT_TRUE( window.contains( QStringLiteral("safetyInput.autoWhiteBalanceDecision = autoWhiteBalanceDecision;") ) );

    // Fix #5: display meter returns rendered all-black readings whenever renderedCount > 0
    ASSERT_TRUE( applier.contains( QStringLiteral("if( renderedCount <= 0 ) return false;") ) );
}

TEST(LookAssistScene, HeadlessPostSafetyGreenEscalationPolicyAndDisplayLevelsParity)
{
    // 1. Non-lifted accepted turquoise/foliage scene (allowGreenCastEscalation == false):
    //    global-green-cast and localized-green-artifact do NOT revert or retreat the grade.
    {
        LookAssistPostSafetyInput in;
        in.canAnalyzeProcessedColor = true;
        in.autoWhiteBalanceValid = true;
        in.autoWhiteBalanceDecision = QStringLiteral("accepted");
        in.baseTemperature = 6000;
        in.finalTemperature = 5840;
        in.finalTint = 6;
        in.postStatsValid = true;
        in.postStats.median = 130.0;
        in.postStats.balanceSamples = 20000;
        in.postStats.balanceR = 132.0;
        in.postStats.balanceG = 140.0;
        in.postStats.balanceB = 124.0;
        in.postStats.visibleMeanR = 106.5;
        in.postStats.visibleMeanG = 133.8;
        in.postStats.visibleMeanB = 126.9;
        in.postStats.greenArtifactRatio = 0.13;
        in.postStats.greenArtifactMeanAxis = 26.3;
        in.allowGreenCastEscalation = false;

        const LookAssistPostSafetyDecision d = evaluateLookAssistPostSafety( in, 173, 0 );
        ASSERT_EQ( std::string( "none" ), d.warning.toStdString() );
        ASSERT_TRUE( d.action == LookAssistSafetyAction::Keep );

        // With allowGreenCastEscalation == true (GUI or lifted/unstable headless), the same stats fail closed.
        in.allowGreenCastEscalation = true;
        const LookAssistPostSafetyDecision lifted = evaluateLookAssistPostSafety( in, 173, 0 );
        ASSERT_EQ( std::string( "localized-green-artifact" ), lifted.warning.toStdString() );
        ASSERT_TRUE( lifted.action == LookAssistSafetyAction::RevertBaseline );
    }

    // 2. High-risk guards (global-magenta-cast, processed-floor-lifted-awb-risk, processed-floor-lifted-post-invalid,
    //    rejected-unstable-floor-lifted) ALWAYS revert even when allowGreenCastEscalation == false, and suppressed
    //    green warnings never mask processed-floor-lifted-awb-risk.
    {
        LookAssistPostSafetyInput magenta;
        magenta.canAnalyzeProcessedColor = true;
        magenta.postStatsValid = true;
        magenta.postStats.median = 95.0;
        magenta.postStats.balanceSamples = 5000;
        magenta.postStats.visibleMeanR = 120.0;
        magenta.postStats.visibleMeanG = 95.0;
        magenta.postStats.visibleMeanB = 120.0;
        magenta.allowGreenCastEscalation = false;
        const LookAssistPostSafetyDecision md = evaluateLookAssistPostSafety( magenta, 150, 0 );
        ASSERT_EQ( std::string( "global-magenta-cast" ), md.warning.toStdString() );
        ASSERT_TRUE( md.action == LookAssistSafetyAction::RevertBaseline );

        LookAssistPostSafetyInput riskySwing;
        riskySwing.floorLiftedNight = true;
        riskySwing.canAnalyzeProcessedColor = true;
        riskySwing.useProcessedColorStats = true;
        riskySwing.autoWhiteBalanceValid = true;
        riskySwing.autoWhiteBalanceDecision = QStringLiteral("accepted");
        riskySwing.baseTemperature = 6000;
        riskySwing.finalTemperature = 4800; // -1200 K risky swing
        riskySwing.postStatsValid = true;
        riskySwing.postStats.median = 90.0;
        riskySwing.postStats.balanceSamples = 5000;
        riskySwing.postStats.balanceR = 90.0;
        riskySwing.postStats.balanceG = 104.0; // would trigger global-green-cast if not suppressed
        riskySwing.postStats.balanceB = 90.0;
        riskySwing.postStats.visibleMeanR = 90.0;
        riskySwing.postStats.visibleMeanG = 104.0;
        riskySwing.postStats.visibleMeanB = 90.0;
        riskySwing.allowGreenCastEscalation = false;
        const LookAssistPostSafetyDecision rd = evaluateLookAssistPostSafety( riskySwing, 180, 0 );
        ASSERT_EQ( std::string( "processed-floor-lifted-awb-risk" ), rd.warning.toStdString() );
        ASSERT_TRUE( rd.action == LookAssistSafetyAction::RevertBaseline );

        LookAssistPostSafetyInput unstable;
        unstable.floorLiftedNight = true;
        unstable.canAnalyzeProcessedColor = true;
        unstable.autoWhiteBalanceValid = false;
        unstable.autoWhiteBalanceDecision = QStringLiteral("rejected-unstable");
        unstable.allowGreenCastEscalation = false;
        const LookAssistPostSafetyDecision ud = evaluateLookAssistPostSafety( unstable, 180, 0 );
        ASSERT_EQ( std::string( "rejected-unstable-floor-lifted" ), ud.warning.toStdString() );
        ASSERT_TRUE( ud.action == LookAssistSafetyAction::RevertBaseline );

        // Mixed localized-green (gArt=0.13, gAxis=26.3) + severe global-magenta (visG=-25) with
        // allowGreenCastEscalation == false MUST still return global-magenta-cast (never masked by green),
        // including on a visible-only retreat rung (balanceSamples == 0) driven through lookAssistResolvePostSafety.
        LookAssistPostSafetyInput mixedGreenMagenta;
        mixedGreenMagenta.canAnalyzeProcessedColor = true;
        mixedGreenMagenta.postStatsValid = true;
        mixedGreenMagenta.postStats.median = 95.0;
        mixedGreenMagenta.postStats.balanceSamples = 5000;
        mixedGreenMagenta.postStats.visibleMeanR = 120.0;
        mixedGreenMagenta.postStats.visibleMeanG = 95.0;
        mixedGreenMagenta.postStats.visibleMeanB = 120.0;
        mixedGreenMagenta.postStats.greenArtifactRatio = 0.13;
        mixedGreenMagenta.postStats.greenArtifactMeanAxis = 26.3;
        mixedGreenMagenta.allowGreenCastEscalation = false;
        const LookAssistPostSafetyDecision mmd = evaluateLookAssistPostSafety( mixedGreenMagenta, 150, 0 );
        ASSERT_EQ( std::string( "global-magenta-cast" ), mmd.warning.toStdString() );
        ASSERT_TRUE( mmd.action == LookAssistSafetyAction::RevertBaseline );
        ASSERT_EQ( std::string( "global-magenta-cast" ),
                   lookAssistColorCastWarning( true, mixedGreenMagenta.postStats, -25.0, 5800, 0.0, false ).toStdString() );

        // Behavioral visible-only retreat rung parity (GUI sync, GUI async, and headless):
        // propagate a single policy value from lookAssistAllowGreenCastEscalation(...) consistently to BOTH
        // initial evaluation and retreat callbacks.
        {
            LookAssistStats visibleOnlyMixedRung;
            visibleOnlyMixedRung.median = 55.0;
            visibleOnlyMixedRung.balanceSamples = 0; // visible-only rung!
            visibleOnlyMixedRung.visibleSamples = 4000;
            visibleOnlyMixedRung.visibleMeanR = 115.0;
            visibleOnlyMixedRung.visibleMeanG = 97.0;  // visG = -18.0 -> global-magenta-cast
            visibleOnlyMixedRung.visibleMeanB = 115.0;
            visibleOnlyMixedRung.greenArtifactRatio = 0.13;
            visibleOnlyMixedRung.greenArtifactMeanAxis = 26.3;

            // (a) Single policy == false (unlifted outdoor turquoise/foliage clip):
            //     passing allowGreenPolicy directly into lookAssistColorCastWarning detects global-magenta-cast
            //     (NOT masked by suppressed localized-green-artifact), while passing hardcoded true would mask it.
            const bool allowGreenFalse = lookAssistAllowGreenCastEscalation( true, false, 0, 7 );
            ASSERT_FALSE( allowGreenFalse );
            ASSERT_EQ( std::string( "global-magenta-cast" ),
                       lookAssistColorCastWarning(
                           true, visibleOnlyMixedRung, -18.0, 5800, 0.0, allowGreenFalse, LookAssistFlavor::Classic ).toStdString() );
            ASSERT_EQ( std::string( "localized-green-artifact" ),
                       lookAssistColorCastWarning(
                           true, visibleOnlyMixedRung, -18.0, 5800, 0.0, true, LookAssistFlavor::Classic ).toStdString() );
            LookAssistPostSafetyInput unliftedMixed;
            unliftedMixed.canAnalyzeProcessedColor = true;
            unliftedMixed.postStatsValid = true;
            unliftedMixed.postStatsRendered = true;
            unliftedMixed.allowGreenCastEscalation = allowGreenFalse;
            unliftedMixed.postStats = visibleOnlyMixedRung;
            int probeExpA = 180;
            const LookAssistPostSafetyOutcome unliftedOutcome = lookAssistResolvePostSafety(
                unliftedMixed,
                180,
                0,
                [&]( int exp ) -> int { probeExpA = exp; return probeExpA; },
                [&]() -> LookAssistRetreatMeasurement {
                    LookAssistRetreatMeasurement m;
                    m.valid = true;
                    m.stats = visibleOnlyMixedRung;
                    m.visibleGreenAxis = -18.0;
                    m.warning = lookAssistColorCastWarning(
                        true, m.stats, m.visibleGreenAxis, 5800, 0.0, allowGreenFalse, LookAssistFlavor::Classic );
                    return m;
                } );
            ASSERT_TRUE( unliftedOutcome.finalAction == LookAssistSafetyAction::RevertBaseline );
            ASSERT_EQ( std::string( "global-magenta-cast" ), unliftedOutcome.finalWarning.toStdString() );

            // (b) Single policy == true (analysis-lifted Dual-ISO clip):
            //     same allowGreenTrue propagated to BOTH initial RetreatExposure decision AND visible-only retreat rung.
            const bool allowGreenTrue = lookAssistAllowGreenCastEscalation( true, true, 0, 0 );
            ASSERT_TRUE( allowGreenTrue );
            LookAssistPostSafetyInput retreatTrigger;
            retreatTrigger.canAnalyzeProcessedColor = true;
            retreatTrigger.postStatsValid = true;
            retreatTrigger.postStatsRendered = true;
            retreatTrigger.allowGreenCastEscalation = allowGreenTrue;
            retreatTrigger.postStats.median = 95.0;
            retreatTrigger.postStats.balanceSamples = 5000;
            retreatTrigger.postStats.balanceR = 120.0;
            retreatTrigger.postStats.balanceG = 126.0; // neutralG = +6.0 <= 8 -> RetreatExposure
            retreatTrigger.postStats.balanceB = 120.0;
            retreatTrigger.postStats.visibleMeanR = 100.0;
            retreatTrigger.postStats.visibleMeanG = 116.0; // visG = +16.0
            retreatTrigger.postStats.visibleMeanB = 100.0;
            retreatTrigger.postStats.greenArtifactRatio = 0.26;
            retreatTrigger.postStats.greenArtifactMeanAxis = 45.0;
            LookAssistStats visibleOnlyMagentaRung = visibleOnlyMixedRung;
            visibleOnlyMagentaRung.greenArtifactRatio = 0.0;
            visibleOnlyMagentaRung.greenArtifactMeanAxis = 0.0;
            int probeExpB = 240;
            const LookAssistPostSafetyOutcome retreatOutcome = lookAssistResolvePostSafety(
                retreatTrigger,
                240,
                0,
                [&]( int exp ) -> int { probeExpB = exp; return probeExpB; },
                [&]() -> LookAssistRetreatMeasurement {
                    LookAssistRetreatMeasurement m;
                    m.valid = true;
                    m.stats = visibleOnlyMagentaRung;
                    m.visibleGreenAxis = -18.0;
                    m.warning = lookAssistColorCastWarning(
                        true, m.stats, m.visibleGreenAxis, 5800, 0.0, allowGreenTrue, LookAssistFlavor::Classic );
                    return m;
                } );
            ASSERT_TRUE( retreatOutcome.finalAction == LookAssistSafetyAction::RevertBaseline );
            ASSERT_EQ( std::string( "global-magenta-cast" ), retreatOutcome.retreat.bottom.warning.toStdString() );
        }

        // Invalid post-render on floor-lifted night with allowGreenCastEscalation == false still reverts.
        LookAssistPostSafetyInput postInvalid;
        postInvalid.floorLiftedNight = true;
        postInvalid.canAnalyzeProcessedColor = true;
        postInvalid.chromaSmoothAutoApplied = true;
        postInvalid.rawWhite = 6000;
        postInvalid.originalRawWhite = 6000;
        postInvalid.postStatsValid = false;
        postInvalid.allowGreenCastEscalation = false;
        const LookAssistPostSafetyDecision pid = evaluateLookAssistPostSafety( postInvalid, 180, 0 );
        ASSERT_EQ( std::string( "processed-floor-lifted-post-invalid" ), pid.warning.toStdString() );
        ASSERT_TRUE( pid.action == LookAssistSafetyAction::RevertBaseline );
    }

    // 3. Headless renderHeadlessPost passes explicit MLV_PROCESSED_THUMBNAIL_DISPLAY_LEVELS, uses the exact
    //    same lookAssistAllowGreenCastEscalation predicate as GUI sync & GUI async (1:1 green-artifact parity
    //    outside masterScenePass: analysisLift || rejected-unstable || strong negative tint), and
    //    forwards safetyInput.allowGreenCastEscalation into the dark-visible retreat rung's warning call.
    const QString applier = readRepoFile( QStringLiteral("src/batch/ReceiptApplier.cpp") );
    ASSERT_FALSE( applier.isEmpty() );
    const int headlessAt = applier.indexOf( QStringLiteral("auto renderHeadlessPost =") );
    ASSERT_TRUE( headlessAt > 0 );
    const int headlessEnd = applier.indexOf( QStringLiteral("\n        };"), headlessAt );
    ASSERT_TRUE( headlessEnd > headlessAt );
    const QString headlessBody = applier.mid( headlessAt, headlessEnd - headlessAt );
    ASSERT_TRUE( headlessBody.contains( QStringLiteral("postSettings.flags = MLV_PROCESSED_THUMBNAIL_DISPLAY_LEVELS;") ) );
    ASSERT_TRUE( headlessBody.contains( QStringLiteral("clone, &postSettings,") ) );
    ASSERT_TRUE( applier.contains( QStringLiteral("const bool canRunHeadlessPostSafety =\n        ( canAnalyzeProcessedColor && !masterScenePass ) || needsPostBalanceVerification;") ) );
    ASSERT_TRUE( applier.contains( QStringLiteral("if( canRunHeadlessPostSafety )") ) );
    ASSERT_TRUE( applier.contains( QStringLiteral("safetyInput.allowGreenCastEscalation = masterScenePass\n            ? false\n            : lookAssistAllowGreenCastEscalation(\n                  canAnalyzeProcessedColor,\n                  ( colorAnalysisExposureLiftStops > 0.0\n                    || autoWhiteBalanceDecision == QStringLiteral(\"rejected-unstable\") ),\n                  baseTint,\n                  finalTint );") ) );
    const int rungWarnAt = applier.indexOf( QStringLiteral("m.warning = lookAssistColorCastWarning(") );
    ASSERT_TRUE( rungWarnAt > 0 );
    const int rungWarnEnd = applier.indexOf( QStringLiteral(");"), rungWarnAt );
    ASSERT_TRUE( rungWarnEnd > rungWarnAt );
    const QString rungWarnCall = applier.mid( rungWarnAt, rungWarnEnd - rungWarnAt );
    ASSERT_TRUE( rungWarnCall.contains( QStringLiteral("safetyInput.allowGreenCastEscalation") ) );
}

TEST(LookAssistScene, Vision50dVibranceContentDoesNotFalseFallbackWhileRealCastsStillFailClosed)
{
    // LOOK-ASSIST-VISION50D-FALLBACK-1: warm sunlit scenes with Vision50d's +43..+65 vibrance amplify
    // visibleMeanG - (R+B)/2 from ~-3.9 (Classic) to -8.4..-11.2 while neutral balanceG stays cleanly
    // around -4.5..-5.0. Vision50d must apply cleanly without false global-magenta-cast fallback.
    LookAssistStats warmSunlitVision50d;
    warmSunlitVision50d.median = 110.0;
    warmSunlitVision50d.balanceSamples = 1200;
    warmSunlitVision50d.balanceR = 112.0;
    warmSunlitVision50d.balanceG = 104.5;
    warmSunlitVision50d.balanceB = 107.0; // neutral green axis = 104.5 - 109.5 = -5.0 (clean neutral)

    ASSERT_EQ( std::string("none"),
               lookAssistColorCastWarning( true, warmSunlitVision50d, -8.37, 5500, -5.0, true, LookAssistFlavor::Vision50d ).toStdString() );
    ASSERT_EQ( std::string("none"),
               lookAssistColorCastWarning( true, warmSunlitVision50d, -11.18, 5500, -5.0, true, LookAssistFlavor::Vision50d ).toStdString() );
    ASSERT_EQ( std::string("none"),
               lookAssistColorCastWarning( true, warmSunlitVision50d, -15.99, 5500, -5.0, true, LookAssistFlavor::Vision50d ).toStdString() );

    // Lush sunlit foliage with Vision50d (+10.5 visible green, clean neutrals +2.5) also stays clean.
    LookAssistStats parkVision50d;
    parkVision50d.median = 110.0;
    parkVision50d.balanceSamples = 1500;
    parkVision50d.balanceR = 100.0;
    parkVision50d.balanceG = 102.5;
    parkVision50d.balanceB = 100.0; // neutral green axis = +2.5
    ASSERT_EQ( std::string("none"),
               lookAssistColorCastWarning( true, parkVision50d, 10.5, 5600, 0.0, true, LookAssistFlavor::Vision50d ).toStdString() );

    // Real magenta/green cast shifting neutrals (|neutralGreenAxis| >= 6.5) STILL fails closed on Vision50d.
    LookAssistStats realMagentaCast;
    realMagentaCast.median = 100.0;
    realMagentaCast.balanceSamples = 1200;
    realMagentaCast.balanceR = 110.0;
    realMagentaCast.balanceG = 103.5;
    realMagentaCast.balanceB = 110.0; // neutral green axis = -6.5
    ASSERT_EQ( std::string("global-magenta-cast"),
               lookAssistColorCastWarning( true, realMagentaCast, -8.5, 5500, 0.0, true, LookAssistFlavor::Vision50d ).toStdString() );

    LookAssistStats realGreenCast;
    realGreenCast.median = 100.0;
    realGreenCast.balanceSamples = 1200;
    realGreenCast.balanceR = 100.0;
    realGreenCast.balanceG = 106.5;
    realGreenCast.balanceB = 100.0; // neutral green axis = +6.5
    ASSERT_EQ( std::string("global-green-cast"),
               lookAssistColorCastWarning( true, realGreenCast, 8.5, 5500, 0.0, true, LookAssistFlavor::Vision50d ).toStdString() );

    // Catastrophic visible cast / solarization (|visibleGreenAxis| >= 16.0) ALWAYS fails closed even with clean neutrals.
    ASSERT_EQ( std::string("global-magenta-cast"),
               lookAssistColorCastWarning( true, warmSunlitVision50d, -16.0, 5500, 0.0, true, LookAssistFlavor::Vision50d ).toStdString() );
    ASSERT_EQ( std::string("global-green-cast"),
               lookAssistColorCastWarning( true, parkVision50d, 16.0, 5500, 0.0, true, LookAssistFlavor::Vision50d ).toStdString() );

    // Missing neutral samples (< 32) falls back to strict +-8.0 fail-closed even on Vision50d.
    // Pin exact 31 / 32 balanceSamples boundary.
    LookAssistStats noNeutrals;
    noNeutrals.balanceSamples = 0;
    ASSERT_EQ( std::string("global-magenta-cast"),
               lookAssistColorCastWarning( true, noNeutrals, -8.0, 5500, 0.0, true, LookAssistFlavor::Vision50d ).toStdString() );
    ASSERT_EQ( std::string("global-green-cast"),
               lookAssistColorCastWarning( true, noNeutrals, 8.0, 5500, 0.0, true, LookAssistFlavor::Vision50d ).toStdString() );

    LookAssistStats boundarySamples = warmSunlitVision50d;
    boundarySamples.balanceR = 110.0;
    boundarySamples.balanceG = 105.5;
    boundarySamples.balanceB = 110.0; // neutralG = -4.5 (clean neutral)
    boundarySamples.balanceSamples = 31;
    ASSERT_EQ( std::string("global-magenta-cast"),
               lookAssistColorCastWarning( true, boundarySamples, -10.0, 5500, 0.0, true, LookAssistFlavor::Vision50d ).toStdString() );
    boundarySamples.balanceSamples = 32;
    ASSERT_EQ( std::string("none"),
               lookAssistColorCastWarning( true, boundarySamples, -10.0, 5500, 0.0, true, LookAssistFlavor::Vision50d ).toStdString() );

    // Opposite-sign neutral evidence does not cross-trigger the opposite global cast warning.
    LookAssistStats oppositeMagentaNeutral;
    oppositeMagentaNeutral.balanceSamples = 1200;
    oppositeMagentaNeutral.balanceR = 110.0;
    oppositeMagentaNeutral.balanceG = 103.0;
    oppositeMagentaNeutral.balanceB = 110.0; // neutralG = -7.0
    ASSERT_EQ( std::string("none"),
               lookAssistColorCastWarning( true, oppositeMagentaNeutral, 10.0, 5500, 0.0, true, LookAssistFlavor::Vision50d ).toStdString() );

    LookAssistStats oppositeGreenNeutral;
    oppositeGreenNeutral.balanceSamples = 1200;
    oppositeGreenNeutral.balanceR = 100.0;
    oppositeGreenNeutral.balanceG = 107.0;
    oppositeGreenNeutral.balanceB = 100.0; // neutralG = +7.0
    ASSERT_EQ( std::string("none"),
               lookAssistColorCastWarning( true, oppositeGreenNeutral, -10.0, 5500, 0.0, true, LookAssistFlavor::Vision50d ).toStdString() );

    // Non-Vision50d flavors keep the exact +-8.0 rule unchanged.
    for( LookAssistFlavor f : { LookAssistFlavor::Classic, LookAssistFlavor::Cinematic,
                                LookAssistFlavor::Film, LookAssistFlavor::Alexa } )
    {
        ASSERT_EQ( std::string("global-magenta-cast"),
                   lookAssistColorCastWarning( true, warmSunlitVision50d, -8.0, 5500, 0.0, true, f ).toStdString() );
        ASSERT_EQ( std::string("global-green-cast"),
                   lookAssistColorCastWarning( true, parkVision50d, 8.0, 5500, 0.0, true, f ).toStdString() );
    }

    // Unified LookAssistPostSafetyInput::flavor propagation through evaluateLookAssistPostSafety &
    // lookAssistResolvePostSafety (GUI sync, GUI async, and Headless ReceiptApplier parity).
    {
        LookAssistPostSafetyInput safetyIn;
        safetyIn.canAnalyzeProcessedColor = true;
        safetyIn.postStatsValid = true;
        safetyIn.finalTemperature = 5500;
        safetyIn.postStats = warmSunlitVision50d;
        safetyIn.postStats.visibleMeanR = 120.0;
        safetyIn.postStats.visibleMeanG = 109.0; // visG = 109 - 120 = -11.0 (clean neutralG = -5.0)
        safetyIn.postStats.visibleMeanB = 120.0;

        safetyIn.flavor = LookAssistFlavor::Classic;
        const LookAssistPostSafetyDecision classicDec = evaluateLookAssistPostSafety( safetyIn, 120, 0 );
        ASSERT_EQ( std::string("global-magenta-cast"), classicDec.warning.toStdString() );
        ASSERT_TRUE( classicDec.action == LookAssistSafetyAction::RevertBaseline );

        safetyIn.flavor = LookAssistFlavor::Vision50d;
        const LookAssistPostSafetyDecision visionDec = evaluateLookAssistPostSafety( safetyIn, 120, 0 );
        ASSERT_EQ( std::string("none"), visionDec.warning.toStdString() );
        ASSERT_TRUE( visionDec.action == LookAssistSafetyAction::Keep );

        // With green warnings suppressed (headless non-lifted) + mixed localized green + real Vision50d magenta cast,
        // global-magenta-cast still fires and reverts.
        safetyIn.allowGreenCastEscalation = false;
        safetyIn.postStats = realMagentaCast;
        safetyIn.postStats.visibleMeanR = 120.0;
        safetyIn.postStats.visibleMeanG = 109.0; // visG = -11.0, neutralG = -6.5
        safetyIn.postStats.visibleMeanB = 120.0;
        safetyIn.postStats.greenArtifactRatio = 0.13;
        safetyIn.postStats.greenArtifactMeanAxis = 26.3;
        const LookAssistPostSafetyDecision realVisionMagenta = evaluateLookAssistPostSafety( safetyIn, 120, 0 );
        ASSERT_EQ( std::string("global-magenta-cast"), realVisionMagenta.warning.toStdString() );
        ASSERT_TRUE( realVisionMagenta.action == LookAssistSafetyAction::RevertBaseline );
    }

    // 3-way caller wiring parity: GUI sync, GUI async, and Headless ReceiptApplier all propagate flavor into
    // LookAssistPostSafetyInput and dark-visible retreat rung lookAssistColorCastWarning calls.
    const QString window = readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") );
    const QString applier = readRepoFile( QStringLiteral("src/batch/ReceiptApplier.cpp") );
    ASSERT_FALSE( window.isEmpty() );
    ASSERT_FALSE( applier.isEmpty() );
    ASSERT_TRUE( window.contains( QStringLiteral("asyncPostBlueAmberAxis,\n                                asyncAllowGreenCastEscalation,\n                                r.flavor );") ) );
    ASSERT_TRUE( window.contains( QStringLiteral("asyncSafetyInput.flavor = r.flavor;") ) );
    ASSERT_TRUE( window.contains( QStringLiteral("true, rungStats, m.visibleGreenAxis, r.temperature, 0.0,\n                            asyncAllowGreenCastEscalation, r.flavor );") ) );
    ASSERT_TRUE( window.contains( QStringLiteral("safetyInput.flavor = flavor;") ) );
    ASSERT_TRUE( window.contains( QStringLiteral("m.valid, m.stats, m.visibleGreenAxis, temperature, 0.0,\n                        allowGreenCastEscalation, flavor );") ) );
    ASSERT_TRUE( applier.contains( QStringLiteral("safetyInput.flavor = flavor;") ) );
    ASSERT_TRUE( applier.contains( QStringLiteral("safetyInput.allowGreenCastEscalation, flavor );") ) );
}

TEST(LookAssistScene, P0ExportSnapshotPreservesLookAssistOffAndPreventsDoubleApply)
{
    // P0-1a: Look Assist OFF clip with manual sliders + raw-levels provenance exports exact manual sliders
    // without re-enabling Look Assist or restoring any stale baseline.
    {
        ReceiptSettings src;
        src.setExposure( 45 );
        src.setContrast( 12 );
        src.setTemperature( 5200 );
        src.setTint( -4 );
        src.setRawBlack( 2048 );
        src.setRawWhite( 15200 );
        src.setRawLevelsSource( 2 );
        src.setRawLevelsHeaderBlack( 2048 );
        src.setRawLevelsHeaderWhite( 16383 );
        src.setRawLevelsMeasuredBlack( 2048 );
        src.setRawLevelsMeasuredWhite( 15200 );
        src.setRawLevelsVerdict( QStringLiteral("user-override") );
        src.setRawLevelsValidatorVersion( 3 );
        src.setRawLevelsClipKey( QStringLiteral("clip-key-off") );
        src.setLookAssistEnabled( false );
        src.setLookAssistFlavor( QStringLiteral("classic") );
        src.setLookAssistBaselineValid( true ); // even if a stale baseline were marked valid
        src.setLookAssistBaselineExposure( 0 );

        ReceiptSettings exportClone;
        exportClone.setExposure( src.exposure() );
        exportClone.setContrast( src.contrast() );
        exportClone.setTemperature( src.temperature() );
        exportClone.setTint( src.tint() );
        exportClone.setRawBlack( src.rawBlack() );
        exportClone.setRawWhite( src.rawWhite() );
        export_receipt::copyLookAssistAndRawLevelsForExport( &exportClone, &src );

        ASSERT_TRUE( exportClone.isExportSnapshot() );
        ASSERT_FALSE( exportClone.lookAssistEnabled() );
        ASSERT_EQ( 2, exportClone.rawLevelsSource() );
        ASSERT_EQ( 2048, exportClone.rawLevelsHeaderBlack() );
        ASSERT_EQ( 16383, exportClone.rawLevelsHeaderWhite() );
        ASSERT_EQ( 2048, exportClone.rawLevelsMeasuredBlack() );
        ASSERT_EQ( 15200, exportClone.rawLevelsMeasuredWhite() );
        ASSERT_EQ( std::string("user-override"), exportClone.rawLevelsVerdict().toStdString() );
        ASSERT_EQ( 3, exportClone.rawLevelsValidatorVersion() );
        ASSERT_EQ( std::string("clip-key-off"), exportClone.rawLevelsClipKey().toStdString() );
        ASSERT_FALSE( export_receipt::shouldRunLookAssistInSetSliders( true, &exportClone ) );
        ASSERT_FALSE( export_receipt::shouldRestoreLookAssistBaselineInSetSliders( &exportClone ) );
    }

    // P0-1b: Look Assist ON clip (already graded with non-Classic flavor + user tweaks) copies all
    // Look Assist & baseline provenance and does NOT re-run Look Assist or restore baseline in setSliders().
    {
        ReceiptSettings src;
        src.setExposure( 115 );
        src.setContrast( 18 );
        src.setTemperature( 6400 );
        src.setTint( 3 );
        src.setLookAssistEnabled( true );
        src.setLookAssistFlavor( QStringLiteral("alexa") );
        src.setLookAssistBaselineValid( true );
        src.setLookAssistBaselineExposure( 0 );
        src.setLookAssistBaselineContrast( 0 );
        src.setLookAssistBaselinePivot( 75 );
        src.setLookAssistBaselineTemperature( 6000 );
        src.setLookAssistBaselineTint( 0 );
        src.setLookAssistBaselineVibrance( 0 );
        src.setLookAssistBaselineShadows( 0 );
        src.setLookAssistBaselineHighlights( 0 );
        src.setLookAssistBaselineRawBlack( 2048 );
        src.setLookAssistBaselineRawWhite( 15000 );
        src.setLookAssistBaselineChromaSmooth( 2 );
        src.setLookAssistBaselineStretchX( 1.33 );
        src.setLookAssistBaselineStretchY( 1.0 );
        src.setLookAssistBaselineGradationCurve( QStringLiteral("0;0;1;1;") );

        ReceiptSettings exportClone;
        export_receipt::copyLookAssistAndRawLevelsForExport( &exportClone, &src );

        ASSERT_TRUE( exportClone.isExportSnapshot() );
        ASSERT_TRUE( exportClone.lookAssistEnabled() );
        ASSERT_EQ( std::string("alexa"), exportClone.lookAssistFlavor().toStdString() );
        ASSERT_TRUE( exportClone.lookAssistBaselineValid() );
        ASSERT_EQ( 2, exportClone.lookAssistBaselineChromaSmooth() );
        ASSERT_EQ( 2048, exportClone.lookAssistBaselineRawBlack() );
        ASSERT_EQ( 15000, exportClone.lookAssistBaselineRawWhite() );
        ASSERT_NEAR( 1.33, exportClone.lookAssistBaselineStretchX(), 1e-9 );
        ASSERT_EQ( std::string("0;0;1;1;"), exportClone.lookAssistBaselineGradationCurve().toStdString() );
        ASSERT_FALSE( export_receipt::shouldRunLookAssistInSetSliders( true, &exportClone ) );
        ASSERT_FALSE( export_receipt::shouldRestoreLookAssistBaselineInSetSliders( &exportClone ) );

        // Normal (non-export) live receipt still runs Look Assist / restores baseline normally.
        ASSERT_FALSE( src.isExportSnapshot() );
        ASSERT_TRUE( export_receipt::shouldRunLookAssistInSetSliders( true, &src ) );
        ASSERT_TRUE( export_receipt::shouldRestoreLookAssistBaselineInSetSliders( &src ) );
    }

    // P0-1c: Multi-clip & unsettled Look Assist freeze policy via lookAssistGradeLanded() + rowWasNeverLoaded:
    // Default ReceiptSettings starts with lookAssistGradeLanded == false.
    {
        ReceiptSettings fresh;
        ASSERT_FALSE( fresh.lookAssistGradeLanded() );
    }
    // Case 1: Visited Look Assist ON where grade landed (normal grade OR safety-fallback landing, active OR non-active) -> frozen.
    ASSERT_TRUE( export_receipt::shouldFreezeLookAssistForExport( true, true, false ) );
    // Case 2: Look Assist OFF (visited OR unvisited, whether or not grade ever landed) -> ALWAYS frozen.
    ASSERT_TRUE( export_receipt::shouldFreezeLookAssistForExport( false, false, false ) );
    ASSERT_TRUE( export_receipt::shouldFreezeLookAssistForExport( false, true, false ) );
    ASSERT_TRUE( export_receipt::shouldFreezeLookAssistForExport( false, false, true ) );
    ASSERT_TRUE( export_receipt::shouldFreezeLookAssistForExport( false, true, true ) );
    // Case 3: Never-opened (rowWasNeverLoaded) Look Assist ON clip -> NEVER frozen (even if a modal nested event
    // loop during showFileInEditor ran), so exportHandler always runs synchronous Look Assist cleanly on the clone.
    ASSERT_FALSE( export_receipt::shouldFreezeLookAssistForExport( true, false, true ) );
    ASSERT_FALSE( export_receipt::shouldFreezeLookAssistForExport( true, true, true ) );
    // Case 4: Visited Look Assist ON where grade has NOT landed -> NOT frozen so exportHandler runs Look Assist
    // synchronously ONCE (never exports ungraded baseline):
    //   - active row before deferred/async Look Assist lands
    //   - visited clip A opened (captureLookAssistBaseline sets lookAssistBaselineValid=true, lookAssistGradeLanded=false),
    //     user switches to clip B before A's 50ms deferred Look Assist lands, then exports A while B is active!
    ASSERT_FALSE( export_receipt::shouldFreezeLookAssistForExport( true, false, false ) );
    {
        ReceiptSettings clipASwitchedEarly;
        clipASwitchedEarly.setLoaded();
        clipASwitchedEarly.setLookAssistEnabled( true );
        clipASwitchedEarly.setLookAssistBaselineValid( true ); // baseline captured on open before deferred apply landed
        clipASwitchedEarly.setLookAssistGradeLanded( false );  // switched to clip B before 50ms deferred Look Assist ran
        const bool freezeA = export_receipt::shouldFreezeLookAssistForExport(
            clipASwitchedEarly.lookAssistEnabled(),
            clipASwitchedEarly.lookAssistGradeLanded(),
            false );
        ASSERT_FALSE( freezeA );

        ReceiptSettings exportClone;
        export_receipt::copyLookAssistAndRawLevelsForExport( &exportClone, &clipASwitchedEarly, freezeA );
        ASSERT_FALSE( exportClone.isExportSnapshot() );
        ASSERT_TRUE( exportClone.lookAssistEnabled() );
        ASSERT_TRUE( export_receipt::shouldRunLookAssistInSetSliders( true, &exportClone ) );

        // Once Look Assist actually lands on clip A (even after switching away to clip B), exporting A freezes its landed sliders.
        clipASwitchedEarly.setLookAssistGradeLanded( true );
        const bool freezeALanded = export_receipt::shouldFreezeLookAssistForExport(
            clipASwitchedEarly.lookAssistEnabled(),
            clipASwitchedEarly.lookAssistGradeLanded(),
            false );
        ASSERT_TRUE( freezeALanded );
        ReceiptSettings exportCloneLanded;
        export_receipt::copyLookAssistAndRawLevelsForExport( &exportCloneLanded, &clipASwitchedEarly, freezeALanded );
        ASSERT_TRUE( exportCloneLanded.isExportSnapshot() );
        ASSERT_FALSE( export_receipt::shouldRunLookAssistInSetSliders( true, &exportCloneLanded ) );
    }

    // Case 5: Receipt paste landed-state policy:
    //   - Non-Look-Assist paste (e.g. only Vignette/Debayer/Toning) leaves target's landed state untouched.
    //   - Full Look Assist paste (all 12 groups checked) preserves source's landed state.
    //   - Selective paste touching ANY subset of Look Assist-owned groups (including Exposure/WB with
    //     rawCorrectEnable == false!) clears destination's landed state to false.
    {
        export_receipt::LookAssistPasteMask emptyMask;
        ASSERT_FALSE( emptyMask.touchesAnyLookAssistField() );
        ASSERT_FALSE( emptyMask.isFullLookAssistPaste() );
        ASSERT_TRUE( export_receipt::lookAssistGradeLandedAfterPaste( true, false, false, true, emptyMask ) );
        ASSERT_FALSE( export_receipt::lookAssistGradeLandedAfterPaste( false, true, false, true, emptyMask ) );

        export_receipt::LookAssistPasteMask fullMask{ true, true, true, true, true, true, true, true, true, true, true, true };
        ASSERT_TRUE( fullMask.touchesAnyLookAssistField() );
        ASSERT_TRUE( fullMask.isFullLookAssistPaste() );
        ASSERT_TRUE( export_receipt::lookAssistGradeLandedAfterPaste( false, true, false, true, fullMask ) );
        ASSERT_FALSE( export_receipt::lookAssistGradeLandedAfterPaste( true, false, false, true, fullMask ) );
        // Non-paste (paste == false) leaves target untouched regardless of mask.
        ASSERT_TRUE( export_receipt::lookAssistGradeLandedAfterPaste( true, false, false, false, fullMask ) );

        // Pasting ONLY Exposure (with rawCorrectEnable == false) clears target's landed state!
        export_receipt::LookAssistPasteMask exposureOnlyMask;
        exposureOnlyMask.exposure = true;
        ASSERT_TRUE( exposureOnlyMask.touchesAnyLookAssistField() );
        ASSERT_FALSE( exposureOnlyMask.isFullLookAssistPaste() );
        ASSERT_FALSE( export_receipt::lookAssistGradeLandedAfterPaste( true, true, false, true, exposureOnlyMask ) );

        // Unchecking ANY single Look Assist-owned field group turns it into a selective paste -> clears landed state!
        bool export_receipt::LookAssistPasteMask::* const fields[] = {
            &export_receipt::LookAssistPasteMask::exposure,
            &export_receipt::LookAssistPasteMask::contrast,
            &export_receipt::LookAssistPasteMask::pivot,
            &export_receipt::LookAssistPasteMask::wb,
            &export_receipt::LookAssistPasteMask::vibrance,
            &export_receipt::LookAssistPasteMask::gradationCurve,
            &export_receipt::LookAssistPasteMask::shadows,
            &export_receipt::LookAssistPasteMask::highlights,
            &export_receipt::LookAssistPasteMask::chromaSmooth,
            &export_receipt::LookAssistPasteMask::rawBlackLevel,
            &export_receipt::LookAssistPasteMask::rawWhiteLevel,
            &export_receipt::LookAssistPasteMask::rawCorrectEnable,
        };
        for( auto field : fields )
        {
            export_receipt::LookAssistPasteMask partialMask = fullMask;
            partialMask.*field = false;
            ASSERT_TRUE( partialMask.touchesAnyLookAssistField() );
            ASSERT_FALSE( partialMask.isFullLookAssistPaste() );
            ASSERT_FALSE( export_receipt::lookAssistGradeLandedAfterPaste( true, true, false, true, partialMask ) );
            // Pasting onto the same receipt still preserves its own landed state.
            ASSERT_TRUE( export_receipt::lookAssistGradeLandedAfterPaste( true, true, true, true, partialMask ) );
        }
    }

    // Wiring pins in MainWindow.cpp (pre-open rowWasNeverLoaded, lookAssistGradeLanded freeze & outside-rawCorrectEnable
    // selective-paste gate, all 5 landing sites, forced sync during export, eyedropper WB init & bounds)
    const QString window = readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") );
    ASSERT_TRUE( window.contains( QStringLiteral("const bool rowWasNeverLoaded = GET_RECEIPT( row )->wasNeverLoaded();") ) );
    ASSERT_TRUE( window.contains( QStringLiteral("export_receipt::shouldFreezeLookAssistForExport(\n            rowReceipt->lookAssistEnabled(),\n            rowReceipt->lookAssistGradeLanded(),\n            rowWasNeverLoaded );") ) );
    const int pasteRawCorrectClose = window.indexOf( QStringLiteral("receiptTarget->setLookAssistBaselineStretchY( receiptSource->lookAssistBaselineStretchY() );\n        }\n    }") );
    const int pasteLandedUpdate = window.indexOf( QStringLiteral("receiptTarget->setLookAssistGradeLanded( export_receipt::lookAssistGradeLandedAfterPaste(") );
    ASSERT_TRUE( pasteRawCorrectClose > 0 && pasteLandedUpdate > pasteRawCorrectClose );
    ASSERT_EQ( 5, window.count( QStringLiteral("setLookAssistGradeLanded( true );") ) );
    ASSERT_TRUE( window.count( QStringLiteral("setLookAssistGradeLanded( false );") ) >= 7 );
    ASSERT_TRUE( window.contains( QStringLiteral("export_receipt::copyLookAssistAndRawLevelsForExport( receipt, rowReceipt, freezeLookAssist );") ) );
    ASSERT_TRUE( window.contains( QStringLiteral("if( export_receipt::shouldRunLookAssistInSetSliders( m_fileLoaded, receipt ) )") ) );
    ASSERT_TRUE( window.contains( QStringLiteral("else if( export_receipt::shouldRestoreLookAssistBaselineInSetSliders( receipt ) )") ) );
    ASSERT_TRUE( window.contains( QStringLiteral("const bool s_syncMode = s_syncEnvMode || m_exportInProgress;") ) );
    ASSERT_TRUE( window.contains( QStringLiteral("if( x < 0 || y < 0 || x >= (int)getMlvWidth( m_pMlvObject ) || y >= (int)getMlvHeight( m_pMlvObject ) ) return;") ) );
    ASSERT_TRUE( window.contains( QStringLiteral("int temp = ui->horizontalSliderTemperature->value();\n    int tint = ui->horizontalSliderTint->value();") ) );
}

TEST(LookAssistScene, P0RawLevelPairReplayOrderPreventsIntermediateClamping)
{
    // Simulate coupled rawBlack / rawWhite Qt slider slots from MainWindow.cpp:24503 and :24536:
    // rawBlack slider is in tenths (rawBlack = slider / 10.0), rawWhite slider is in integer ADU.
    struct CoupledRawSliders {
        int rawBlack10 = 10000; // 1000.0
        int rawWhite = 2000;
        void setRawBlack10( int pos )
        {
            double rb = pos / 10.0;
            if( rb >= rawWhite - 1 ) rb = rawWhite - 1;
            rawBlack10 = static_cast<int>( rb * 10.0 );
        }
        void setRawWhite( int pos )
        {
            if( pos <= rawBlack10 / 10.0 + 1 ) pos = static_cast<int>( rawBlack10 / 10.0 + 1 );
            rawWhite = pos;
        }
        void replayOrdered( int targetBlack10, int targetWhite )
        {
            if( export_receipt::shouldSetRawWhiteBeforeRawBlack( targetWhite, rawWhite ) )
            {
                setRawWhite( targetWhite );
                setRawBlack10( targetBlack10 );
            }
            else
            {
                setRawBlack10( targetBlack10 );
                setRawWhite( targetWhite );
            }
        }
    };

    // Case 1: Saved rawBlack (2500.0) > old header white (2000), but < saved rawWhite (15000).
    // Naive black-first order clamps rawBlack to 1999.0; ordered replay preserves exact (25000, 15000).
    CoupledRawSliders s;
    s.rawBlack10 = 10000;
    s.rawWhite = 2000;
    s.replayOrdered( 25000, 15000 );
    ASSERT_EQ( 25000, s.rawBlack10 );
    ASSERT_EQ( 15000, s.rawWhite );

    // Case 2: Saved rawWhite (2000) < old rawBlack (2500.0), with saved rawBlack (500.0) < 2000.
    // Naive white-first order clamps rawWhite to 2501; ordered replay preserves exact (5000, 2000).
    s.replayOrdered( 5000, 2000 );
    ASSERT_EQ( 5000, s.rawBlack10 );
    ASSERT_EQ( 2000, s.rawWhite );

    // Wiring pin in MainWindow.cpp (setSliders + restoreLookAssistBaseline + restoreLookAssistSafetyBaseline
    // all route through #1036's clamp-safe MainWindow::setRawLevelSliders helper).
    const QString window = readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") );
    ASSERT_TRUE( window.contains( QStringLiteral("void MainWindow::setRawLevelSliders( int blackX10, int white )") ) );
    ASSERT_TRUE( window.count( QStringLiteral("setRawLevelSliders(") ) >= 3 );
    ASSERT_TRUE( window.contains( QStringLiteral("rawlevels::copyRawLevels( receipt, GET_RECEIPT( row ) );") ) );
}

TEST(LookAssistScene, P0PostSafetyUpgradesNonFailClosedCastWarningsOnFloorLiftedAwbRisk)
{
    auto makeBaseInput = []() {
        LookAssistPostSafetyInput in;
        in.floorLiftedNight = true;
        in.canAnalyzeProcessedColor = true;
        in.useProcessedColorStats = true;
        in.autoWhiteBalanceValid = true;
        in.baseTemperature = 6000;
        in.baseTint = 0;
        in.postStatsValid = true;
        in.postStats.median = 75.0;
        in.postStats.balanceSamples = 2000;
        in.postStats.visibleSamples = 4000;
        in.postStats.greenArtifactRatio = 0.0;
        in.postStats.greenArtifactMeanAxis = 0.0;
        in.postStats.magentaArtifactRatio = 0.0;
        in.postStats.aboveVideoWhite = 0.0;
        return in;
    };

    // P0-2a: cool-blue-cast (non-fail-closed warning) with risky floor-lifted AWB swing MUST upgrade
    // to processed-floor-lifted-awb-risk and RevertBaseline instead of returning Keep.
    {
        LookAssistPostSafetyInput in = makeBaseInput();
        in.finalTemperature = 4800; // delta = -1200 <= -900 (risky) & <= 5200
        in.finalTint = -28;
        in.postStats.balanceR = 90.0;
        in.postStats.balanceG = 96.0;
        in.postStats.balanceB = 104.0; // B - R = +14.0 >= 4.0 -> cool-blue-cast
        in.postStats.visibleMeanR = 80.0;
        in.postStats.visibleMeanG = 81.0;
        in.postStats.visibleMeanB = 82.0;

        const LookAssistPostSafetyDecision d = evaluateLookAssistPostSafety( in, 200, 0 );
        ASSERT_EQ( std::string("processed-floor-lifted-awb-risk"), d.warning.toStdString() );
        ASSERT_TRUE( d.action == LookAssistSafetyAction::RevertBaseline );
    }

    // P0-2b: warm-amber-cast (non-fail-closed warning) with risky tint swing MUST upgrade
    // to processed-floor-lifted-awb-risk and RevertBaseline instead of returning Keep.
    {
        LookAssistPostSafetyInput in = makeBaseInput();
        in.finalTemperature = 7000; // >= 6800
        in.finalTint = -28;         // <= -24 (risky)
        in.postStats.balanceR = 112.0;
        in.postStats.balanceG = 104.0;
        in.postStats.balanceB = 96.0; // B - R = -16.0 <= -4.0 -> warm-amber-cast
        in.postStats.visibleMeanR = 82.0;
        in.postStats.visibleMeanG = 81.0;
        in.postStats.visibleMeanB = 80.0;

        const LookAssistPostSafetyDecision d = evaluateLookAssistPostSafety( in, 200, 0 );
        ASSERT_EQ( std::string("processed-floor-lifted-awb-risk"), d.warning.toStdString() );
        ASSERT_TRUE( d.action == LookAssistSafetyAction::RevertBaseline );
    }

    // P0-2c: Already fail-closed global-green-cast stays global-green-cast (not overwritten).
    {
        LookAssistPostSafetyInput in = makeBaseInput();
        in.finalTemperature = 4800;
        in.finalTint = -28;
        in.postStats.balanceR = 90.0;
        in.postStats.balanceG = 102.0;
        in.postStats.balanceB = 90.0;
        in.postStats.visibleMeanR = 80.0;
        in.postStats.visibleMeanG = 95.0; // visibleGreenAxis = +15 >= 8 -> global-green-cast
        in.postStats.visibleMeanB = 80.0;

        const LookAssistPostSafetyDecision d = evaluateLookAssistPostSafety( in, 200, 0 );
        ASSERT_EQ( std::string("global-green-cast"), d.warning.toStdString() );
        ASSERT_TRUE( d.action == LookAssistSafetyAction::RevertBaseline || d.action == LookAssistSafetyAction::RetreatExposure );
    }

    // Wiring parity across LookAssistAnalysis.cpp, ReceiptApplier.cpp, and MainWindow.cpp (sync + async):
    // no remaining warning == "none" gate before lookAssistProcessedFloorLiftedAwbRisk.
    const QRegularExpression oldNoneGate(
        QStringLiteral(R"(warning\s*==\s*QStringLiteral\(\s*"none"\s*\)\s*&&\s*lookAssistProcessedFloorLiftedAwbRisk)") );
    for( const char *relPath : { "src/batch/LookAssistAnalysis.cpp", "src/batch/ReceiptApplier.cpp", "platform/qt/MainWindow.cpp" } )
    {
        const QString src = readRepoFile( QString::fromLatin1( relPath ) );
        ASSERT_FALSE( oldNoneGate.match( src ).hasMatch() );
    }
}

TEST(LookAssistScene, P0HeadlessWindowLitAppliesNonClassicFlavorDeltas)
{
    // P0-5: Headless ReceiptApplier must re-apply non-Classic flavor slider deltas when windowLitApplied
    // overwrites preset with windowLitPreset (matching manualDaylight.applies and GUI sync).
    const QString applier = readRepoFile( QStringLiteral("src/batch/ReceiptApplier.cpp") );
    const QString expectedBlock = QStringLiteral(
        "    if( windowLitApplied )\n"
        "    {\n"
        "        stats = windowLitStats;\n"
        "        scene = windowLitScene;\n"
        "        preset = windowLitPreset;\n"
        "        lookAssistApplyFlavorDeltas( &preset, scene, flavor );\n"
        "    }" );
    ASSERT_TRUE( applier.contains( expectedBlock ) );

    // Verify non-Classic flavors actually produce distinct slider deltas on reclassified Shade scene.
    LookAssistStats shadeStats;
    shadeStats.median = 95.0;
    shadeStats.p05 = 20.0;
    shadeStats.p95 = 160.0;
    shadeStats.p99 = 195.0;
    const LookAssistPreset baseClassic = presetForLookAssistScene(
        LookAssistScene::Shade, shadeStats, nullptr, nullptr, LookAssistFlavor::Classic );
    for( LookAssistFlavor fl : { LookAssistFlavor::Cinematic, LookAssistFlavor::Film, LookAssistFlavor::Vision50d, LookAssistFlavor::Alexa } )
    {
        LookAssistPreset withFlavor = baseClassic;
        lookAssistApplyFlavorDeltas( &withFlavor, LookAssistScene::Shade, fl );
        const bool anyDiff = ( withFlavor.exposure != baseClassic.exposure )
                          || ( withFlavor.contrast != baseClassic.contrast )
                          || ( withFlavor.pivot != baseClassic.pivot )
                          || ( withFlavor.shadows != baseClassic.shadows )
                          || ( withFlavor.highlights != baseClassic.highlights )
                          || ( withFlavor.vibrance != baseClassic.vibrance );
        ASSERT_TRUE( anyDiff );
    }
}

TEST(LookAssistScene, AutoNextDeadlineIncludesDeferredDeliveryAndFinalAdmission)
{
    using Admission = look_assist_lifecycle::NextClipAdmission;
    using Clock = Admission::Clock;
    using Ms = std::chrono::milliseconds;
    look_assist_pump::AnalysisWorker worker;
    look_assist_pump::AnalysisPump pump;
    Clock::time_point now{};
    Admission admission( [&]() { return now; } );
    auto run = [&]( int deliveryMs, int finalDelayMs, bool expectPlay )
    {
        int plays = 0, refusals = 0;
        const auto origin = now;
        const auto ticket = admission.begin();
        pump.beginSession( &worker );
        now = origin + Ms( 179990 );
        ASSERT_TRUE( admission.remainingMs() == 10 );
        admission.complete( pump, ticket,
            [&]() { now += Ms( finalDelayMs ); return true; },
            [&]() { ++plays; }, [&]() { ++refusals; } );
        ASSERT_TRUE( plays == 0 && refusals == 0 );
        auto held = pump.endSession();
        ASSERT_TRUE( held.size() == 1 );
        now = origin + Ms( deliveryMs );
        held.front()();
        held.front()(); // a simultaneous timeout and delivery cannot admit twice
        ASSERT_TRUE( plays == ( expectPlay ? 1 : 0 ) );
        ASSERT_TRUE( refusals == ( expectPlay ? 0 : 1 ) );
        ASSERT_TRUE( admission.refused() == !expectPlay );
    };
    run( 179999, 0, true );
    run( 180000, 0, false );
    run( 180001, 0, false );
    run( 179999, 2, false );

    int calls = 0;
    const auto old = admission.begin();
    pump.beginSession( &worker );
    admission.complete( pump, old, [&]() { ++calls; return true; },
                        [&]() { ++calls; }, [&]() { ++calls; } );
    auto held = pump.endSession();
    const auto replacement = admission.begin();
    held.front()();
    ASSERT_TRUE( calls == 0 && admission.current( replacement ) );
}

TEST(LookAssistScene, NewVisitDuringAutoNextKeepsItsOwnBaselineAndIgnoresHeldPlay)
{
    using look_assist_lifecycle::NextClipAdmission;
    NextClipAdmission next;
    look_assist_pump::AnalysisWorker worker;
    look_assist_pump::AnalysisPump pump;
    ASSERT_FALSE( next.rejectOnUnexpectedOpen() );
    const auto ticket = next.begin();
    ASSERT_FALSE( next.rejectOnUnexpectedOpen( ticket ) ); // scheduled A -> B
    ASSERT_TRUE( next.canContinue( ticket ) );

    int callbacks = 0;
    pump.beginSession( &worker );
    next.complete( pump, ticket, [&]() { ++callbacks; return true; },
                   [&]() { ++callbacks; }, [&]() { ++callbacks; } );
    ASSERT_TRUE( next.rejectOnUnexpectedOpen() ); // C, or a new visit to B
    ASSERT_TRUE( next.refused() );
    ASSERT_FALSE( next.pending() );
    const auto baselineAllowed = [&next, bound = next.pending(), id = next.ticket()] {
        return !bound || next.canContinue( id );
    };
    auto held = pump.endSession();
    ASSERT_EQ( 1, int( held.size() ) );
    held.front()();
    ASSERT_EQ( 0, callbacks );
    ASSERT_FALSE( next.canContinue( ticket ) );
    // B's overdue timer runs after C has captured its baseline, but
    // before C's first frame. It cannot reject twice or stop C grading.
    ASSERT_FALSE( next.reject( ticket ) );
    int grades = 0;
    if( baselineAllowed() ) ++grades;
    ASSERT_EQ( 1, grades );
    ASSERT_FALSE( next.rejectOnUnexpectedOpen() );

    // A manual open can also beat the scheduled action. An older ticket
    // must never be able to authorize that replacement visit.
    const auto again = next.begin();
    ASSERT_TRUE( next.rejectOnUnexpectedOpen( ticket ) );
    ASSERT_FALSE( next.current( again ) );
    const auto fresh = next.begin();
    ASSERT_FALSE( next.rejectOnUnexpectedOpen( fresh ) );
    ASSERT_TRUE( next.current( fresh ) );
}

TEST(LookAssistScene, FailedAutoNextCannotOwnRecoveryOrNestedOpens)
{
    using Admission = look_assist_lifecycle::NextClipAdmission;
    const Admission::Clock::time_point now{};
    Admission next( [&] { return now; } );
    const auto baseline = [&next] {
        return [&next, bound = next.pending(), id = next.ticket()] {
            return !bound || next.canContinue( id );
        };
    };

    // A -> missing B. The recovery A is the first successful open.
    for( const bool deferred : {false, true} )
    {
        const auto missing = next.begin();
        int refusals = 0, grades = 0;
        if( next.reject( missing ) ) ++refusals;
        // A deferred reopen runs after the scheduler returns. Neither path
        // can consume another refusal or inherit the failed ticket.
        if( deferred && next.reject( missing ) ) ++refusals;
        if( next.rejectOnUnexpectedOpen() ) ++refusals;
        const auto recovery = baseline();
        if( !deferred && next.reject( missing ) ) ++refusals;
        if( recovery() ) ++grades;
        ASSERT_EQ( 1, refusals );
        ASSERT_EQ( 1, grades );
        ASSERT_FALSE( next.canContinue( missing ) );
    }

    // A manual open from B's error dialog can succeed even before B returns.
    // Neither the old completion nor a second rejection can stop its grade.
    const auto nested = next.begin();
    ASSERT_TRUE( next.rejectOnUnexpectedOpen() );
    const auto manual = baseline();
    ASSERT_FALSE( next.reject( nested ) );
    ASSERT_FALSE( next.canContinue( nested ) );
    ASSERT_TRUE( manual() );

    // The scheduled invocation alone may keep its ticket. A second success,
    // including an accidental duplicate callback, cannot borrow it.
    const auto intended = next.begin();
    ASSERT_FALSE( next.rejectOnUnexpectedOpen( intended ) );
    ASSERT_TRUE( next.canContinue( intended ) );
    ASSERT_TRUE( next.rejectOnUnexpectedOpen( intended ) );
    ASSERT_FALSE( next.canContinue( intended ) );
    ASSERT_TRUE( manual() );
}


TEST(LookAssistScene, AutoNextDefersWorkerTailAndBlocksSessionRetry)
{
    using Admission = look_assist_lifecycle::NextClipAdmission;
    Admission::Clock::time_point now{};
    Admission admission( [&]() { return now; } );
    const auto first = admission.begin();
    ASSERT_TRUE( admission.pending() && !admission.refused() );
    ASSERT_TRUE( admission.deferWhileBusy( true, true, false ) );
    ASSERT_FALSE( admission.deferWhileBusy( true, true, true ) );
    ASSERT_TRUE( admission.current( first ) );
    ASSERT_FALSE( admission.deferWhileBusy( false, true, false ) );
    ASSERT_FALSE( admission.deferWhileBusy( true, false, false ) );
    now += std::chrono::milliseconds( 180000 );
    ASSERT_FALSE( admission.deferWhileBusy( true, true, false ) );
    ASSERT_TRUE( admission.reject( first ) );
    ASSERT_FALSE( admission.pending() );
    ASSERT_TRUE( admission.refused() );
    const auto next = admission.begin();
    ASSERT_FALSE( admission.reject( first ) );
    ASSERT_TRUE( admission.current( next ) && !admission.refused() );
}

// PR 1168 + PR 1089: a Dual ISO calibration wait (5 s bound) runs inside the 180 s preparation. For every combination of
// settle time, preview interval, bound, sampling time and time left, Play starts only on a delivered curve, and both kinds
// of automated wait end at the first of: delivery, refusal, deadline. Never earlier and never later. Fake clock only.
TEST(LookAssistScene, CalibrationWaitSweepNeverPlaysEarlyAndNeverOutlivesItsEnd)
{
    using namespace look_assist_lifecycle;
    using Ms = std::chrono::milliseconds;
    constexpr int stepMs = 50, never = 1000000;
    std::vector<int> settles{ never };
    for( int ms = 0; ms <= 6000; ms += 500 ) settles.push_back( ms );
    int played = 0, failed = 0, timedOut = 0;

    const auto run = [&]( int settleMs, int previewMs, int boundMs, int sampleMs, int leftMs, bool oldCurve )
    {
        NextClipAdmission::Clock::time_point now{};
        NextClipAdmission admission( [&]() { return now; } );
        look_assist_pump::AnalysisPump pump;
        const auto ticket = admission.begin();
        now += Ms( automatedLookTimeoutMs - leftMs );
        const auto begun = now;

        bool waiting = true, sampling = false, applied = false, finished = false;
        quint64 generation = 7, refused = 0;
        int sampledAt = never, plays = 0, refusals = 0, nextEnd = -1, smokeEnd = -1;
        const char *smokeReason = nullptr;
        const auto state = [&]()
        {
            AutomatedLook look;
            look.enabled = look.gradeLanded = look.needsCurve = true;
            look.curveApplied = applied || ( oldCurve && ( waiting || sampling ) );
            look.setDynamicWork( sampling, waiting, refused, generation );
            return look;
        };
        for( int t = 0; t <= leftMs && ( nextEnd < 0 || smokeEnd < 0 ); t += stepMs )
        {
            now = begun + Ms( t );
            const bool inTime = t < leftMs;
            if( waiting && t % previewMs == 0 && t >= settleMs && takeCalibrationPreview( finished, t, boundMs ) )
            {
                waiting = false;      // the restart: a new sampler generation
                ++generation;
                sampling = true;
                sampledAt = t + sampleMs;
            }
            else if( waiting && t >= boundMs )
            {
                waiting = false;      // noteDynamicLookSampleRefused()
                refused = generation;
            }
            if( sampling && t >= sampledAt )
            {
                sampling = false;
                applied = inTime;
                if( !inTime ) refused = generation;
            }
            // Any worker tail may ask Auto Next to resume at any moment.
            const auto look = state();
            if( nextEnd < 0 && !admission.deferWhileBusy( true, look.busy, look.failed ) )
            {
                nextEnd = t;
                admission.complete( pump, ticket, [&]() { return state().ready(); },
                                    [&]() { ++plays; }, [&]() { ++refusals; } );
            }
            if( smokeEnd < 0 )
            {
                smokeReason = look.refusal( true, automatedLookTimeoutMs - leftMs + t, false );
                if( smokeReason || look.ready() ) smokeEnd = t;
            }
        }

        const int seen = settleMs == never ? never : ( ( settleMs + previewMs - 1 ) / previewMs ) * previewMs;
        const bool settled = seen < boundMs;   // a preview at the bound itself is late
        const int workEnd = settled ? seen + sampleMs : boundMs;
        const bool delivered = settled && workEnd < leftMs;
        // Work that ends on the deadline tick itself is refused, never applied.
        const bool refusedFirst = !delivered && workEnd <= leftMs;
        const int end = std::min( workEnd, leftMs );
        ASSERT_EQ( delivered ? 1 : 0, plays );
        ASSERT_EQ( delivered ? 0 : 1, refusals );
        ASSERT_EQ( end, nextEnd );
        ASSERT_EQ( end, smokeEnd );
        ASSERT_EQ( std::string( delivered ? "" : refusedFirst ? "LOOK_ASSIST_FAILED" : "LOOK_ASSIST_TIMEOUT" ),
                   std::string( smokeReason ? smokeReason : "" ) );
        ++( delivered ? played : refusedFirst ? failed : timedOut );
    };

    for( int settleMs : settles )
        for( int previewMs : { 50, 250, 1000 } )
            for( int boundMs : { 4000, 5000, 6000 } )
                for( int sampleMs : { 0, 500, 2000 } )
                    for( int leftMs = 250; leftMs <= 9000; leftMs += 250 )
                        for( bool oldCurve : { false, true } )
                            run( settleMs, previewMs, boundMs, sampleMs, leftMs, oldCurve );
    ASSERT_TRUE( played > 1000 && failed > 1000 && timedOut > 1000 );   // the sweep crosses every bound on both sides
}

// The limit of the Dual ISO calibration wait: a settled preview, the timeout and a cancel, each one step before, at and one
// step after it, in every order that events of the same moment can be handled. Whatever comes first ends the wait, once. A
// preview at the limit or later never restarts sampling and never ends the wait either. Fake clock only.
TEST(LookAssistScene, ACalibrationPreviewAtOrAfterTheLimitIsLeftToTheTimeout)
{
    using namespace look_assist_lifecycle;
    constexpr qint64 bound = 5000;
    enum { Preview, Timeout, Cancel };
    int restarted = 0, timedOut = 0, cancelled = 0;
    std::vector<int> order{ Preview, Timeout, Cancel };
    do
    {
        for( qint64 preview : { bound - 1, bound, bound + 1 } )
            for( qint64 timeout : { bound - 200, bound - 1, bound, bound + 1 } )   // a timer can be early or late
                for( qint64 cancel : { bound - 1, bound, bound + 1 } )
                {
                    // An early timeout ends nothing: it starts again for the time that is left.
                    ASSERT_EQ( timeout >= bound, dualIsoAutoCalibrationWaitExpired( timeout, bound ) );
                    const qint64 at[] = { preview, dualIsoAutoCalibrationWaitExpired( timeout, bound ) ? timeout : bound, cancel };
                    std::vector<int> events = order;
                    std::stable_sort( events.begin(), events.end(), [&]( int a, int b ) { return at[a] < at[b]; } );
                    bool finished = false;
                    std::vector<int> ends;
                    for( int event : events )
                    {
                        if( event == Preview )
                        {
                            if( takeCalibrationPreview( finished, at[event], bound ) ) ends.push_back( event );
                        }
                        else if( !finished )
                        {
                            finished = true;
                            ends.push_back( event );
                        }
                    }
                    const int first = events[0] == Preview && preview >= bound ? events[1] : events[0];
                    ASSERT_EQ( size_t( 1 ), ends.size() );
                    ASSERT_EQ( first, ends.front() );
                    ASSERT_TRUE( finished );
                    ++( first == Preview ? restarted : first == Timeout ? timedOut : cancelled );
                }
    } while( std::next_permutation( order.begin(), order.end() ) );
    ASSERT_EQ( 216, restarted + timedOut + cancelled );
    ASSERT_TRUE( restarted > 0 && timedOut > 0 && cancelled > 0 );
    bool open = false;
    ASSERT_TRUE( takeCalibrationPreview( open, 0, bound ) && open );
    ASSERT_FALSE( takeCalibrationPreview( open, 0, bound ) );   // only once

    // The handler decides on that one reading, before it closes the wait, and logs the same reading.
    const QString src = readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") ).simplified();
    const int from = src.indexOf( QStringLiteral("auto onFrameReady = [this, receipt, anchorFrame, wbBounds, isCalibrationSettled,") );
    const int to = src.indexOf( QStringLiteral("m_dynamicAutoCalibrationReadyConnection = connect("), from );
    ASSERT_TRUE( from > 0 && to > from );
    const QString handler = src.mid( from, to - from );
    ASSERT_EQ( 1, handler.count( QStringLiteral("waited()") ) );
    ASSERT_TRUE( handler.contains( QStringLiteral(
        "const qint64 waitedMs = waited(); "
        "if( !look_assist_lifecycle::takeCalibrationPreview( *finished, waitedMs, waitBoundMs ) ) return; "
        "clearDynamicAutoCalibrationWait();") ) );
    ASSERT_TRUE( handler.contains( QStringLiteral(".arg( static_cast<qulonglong>( waitedMs ) )") ) );
}

// The same wait inside a preparation that ends sooner. Auto Next is refused at its deadline and its ticket is gone, so a preview
// that restarted sampling after that would run with no deadline. For every time left at the start of the wait, and a preview one
// step before, at and after each end, sampling restarts only when both the wait and the preparation still have time.
TEST(LookAssistScene, ACalibrationPreviewAfterThePreparationEndedRestartsNothing)
{
    using namespace look_assist_lifecycle;
    using Clock = std::chrono::steady_clock;
    using Ms = std::chrono::milliseconds;
    constexpr int bound = 5000;
    const Clock::time_point start = Clock::time_point( std::chrono::hours( 5 ) );
    int points = 0, restarted = 0;
    for( int left : { -1000, 0, 1, 2000, bound - 1, bound, bound + 1, 180000 } )
    {
        const int waitBound = calibrationWaitBoundMs( bound, start + Ms( left ), start );
        const int expected = qBound( 0, left, bound );   // a value: qBound returns a reference to its arguments
        ASSERT_EQ( expected, waitBound );
        for( int preview : { 0, left - 1, left, left + 1, 3000, bound - 1, bound, bound + 1 } )
        {
            if( preview < 0 || preview > 2 * bound ) continue;
            bool finished = false;
            const bool taken = takeCalibrationPreview( finished, preview, waitBound );
            ASSERT_EQ( preview < left && preview < bound, taken );
            ASSERT_EQ( taken, finished );
            ++points;
            restarted += taken;
        }
    }
    ASSERT_TRUE( points > 40 && restarted > 10 && restarted < points );
    // The finding: 178 s into the 180 s of Auto Next, and a preview 3 s later.
    bool finished = false;
    ASSERT_FALSE( takeCalibrationPreview( finished, 3000, calibrationWaitBoundMs( bound, start + Ms( 2000 ), start ) ) );
    // Ordinary editing has no deadline, and a part of a millisecond is no time to start in.
    ASSERT_EQ( bound, calibrationWaitBoundMs( bound, Clock::time_point::max(), start ) );
    ASSERT_EQ( 0, calibrationWaitBoundMs( bound, start + std::chrono::microseconds( 900 ), start ) );

    const QString src = readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") ).simplified();
    const int from = src.indexOf( QStringLiteral("constexpr int kAutoCalibrationWaitBoundMs = 5000;") );
    const int to = src.indexOf( QStringLiteral("requestFrameRefresh( calibrationPending, \"look-assist-dynamic-auto-calibration\", "), from );
    ASSERT_TRUE( from > 0 && to > from );
    const QString wait = src.mid( from, to - from );
    ASSERT_TRUE( wait.contains( QStringLiteral(
        "const auto waitStart = std::chrono::steady_clock::now(); "
        "const auto waitDeadline = automatedLookWorkDeadline(); "
        "const int waitBoundMs = look_assist_lifecycle::calibrationWaitBoundMs( "
        "kAutoCalibrationWaitBoundMs, waitDeadline, waitStart ); "
        "const auto waited = [waitStart]() -> qint64 { "
        "return look_assist_lifecycle::calibrationWaitedMs( waitStart, std::chrono::steady_clock::now() ); };") ) );
    ASSERT_EQ( 2, wait.count( QStringLiteral("kAutoCalibrationWaitBoundMs") ) );   // its definition and that one use
    ASSERT_EQ( 4, wait.count( QStringLiteral("waited()") ) );   // the preview, the timeout, the start of its timer, the render
    ASSERT_FALSE( wait.contains( QStringLiteral("QElapsedTimer") ) );
    // A4 of the review of dcf2bd72: no time left starts neither the timer nor the render. It used to become one millisecond.
    ASSERT_TRUE( wait.simplified().endsWith( QStringLiteral(
        "const int leftMs = look_assist_lifecycle::calibrationWaitLeftMs( waited(), waitBoundMs ); "
        "if( leftMs <= 0 ) { *finished = true; clearDynamicAutoCalibrationWait(); logInteractionEvent( "
        "QStringLiteral(\"look_assist.dynamic.auto_calibration_wait_cancelled\"), QStringLiteral(\"reason=no_time_left\") ); "
        "noteDynamicLookSampleRefused(); clearLookAssistProgress(); return; } "
        "waitTimeoutTimer->start( leftMs ); "
        "// Read again directly before the render. With nothing left none is asked for, and the timeout refuses the request. The queued "
        "// refresh asks for the time and for this wait: one that Dynamic off, another clip or its own result has ended draws nothing. "
        "if( look_assist_lifecycle::calibrationWaitLeftMs( waited(), waitBoundMs ) > 0 )") ) );
    ASSERT_EQ( 1, wait.count( QStringLiteral(
        "if( !look_assist_lifecycle::dualIsoAutoCalibrationWaitExpired( waitedMs, waitBoundMs ) ) { "
        "const int remainingMs = static_cast<int>( waitBoundMs - qMax<qint64>( 0, waitedMs ) ); "
        "waitTimeoutTimer->start( qMax( 1, remainingMs ) ); return; } *finished = true;") ) );
    ASSERT_EQ( 2, wait.count( QStringLiteral("waitTimeoutTimer->start(") ) );
    // A preparation that was refused leaves this observer behind. It gives up before it reads the clock or takes the preview.
    const int orphaned = wait.indexOf( QStringLiteral(
        "if( look_assist_lifecycle::calibrationWaitOrphaned( waitDeadline, automatedLookWorkDeadline() ) ) "
        "{ cancelWait( \"preparation_ended\" ); return; }") );
    ASSERT_TRUE( orphaned > 0 && orphaned < wait.indexOf( QStringLiteral("takeCalibrationPreview(") ) );
}

// A4 of the review of dcf2bd72. The wait asks for its render, and starts its timer, some time after it read the deadline. For every
// deadline and every such delay around it: something is started only before the deadline. The timer starts no work, it refuses the
// request, so it ends at the limit of the wait or less than one millisecond later: sooner, and it would have to be started again.
TEST(LookAssistScene, ACalibrationWaitStartsNothingAtOrAfterTheDeadline)
{
    using namespace look_assist_lifecycle;
    using Clock = std::chrono::steady_clock;
    using Us = std::chrono::microseconds;
    constexpr int bound = 5000;
    const Clock::time_point begin = Clock::time_point( std::chrono::hours( 5 ) ) + Us( 317 );
    int started = 0, refused = 0;
    for( const qint64 leftUs : { qint64( -1000 ), qint64( 0 ), qint64( 1 ), qint64( 999 ), qint64( 1000 ), qint64( 1001 ), qint64( 1999 ),
                                 qint64( 2000 ), qint64( 100999 ), qint64( 4999999 ), qint64( 5000000 ), qint64( 180000000 ) } )
    {
        const Clock::time_point end = begin + Us( qMin( leftUs, qint64( bound ) * 1000 ) );
        const int waitBound = calibrationWaitBoundMs( bound, begin + Us( leftUs ), begin );
        for( const qint64 offsetUs : { qint64( -4000000 ), qint64( -2001 ), qint64( -2000 ), qint64( -1999 ), qint64( -1001 ), qint64( -1000 ),
                                       qint64( -999 ), qint64( -1 ), qint64( 0 ), qint64( 1 ), qint64( 999 ), qint64( 1000 ), qint64( 60000000 ) } )
        {
            const Clock::time_point now = end + Us( offsetUs );
            if( now < begin ) continue;
            const int left = calibrationWaitLeftMs( calibrationWaitedMs( begin, now ), waitBound );
            ASSERT_TRUE( left >= 0 && left <= waitBound );
            if( left > 0 )
            {
                const Clock::time_point limit = begin + std::chrono::milliseconds( waitBound );
                const Clock::time_point fires = now + std::chrono::milliseconds( left );
                ASSERT_TRUE( now < end && limit <= end );
                ASSERT_TRUE( fires >= limit && fires < limit + std::chrono::milliseconds( 1 ) );
                ++started;
            }
            else refused += now >= end;
            if( end - now >= std::chrono::milliseconds( 2 ) ) ASSERT_TRUE( left > 0 );   // and time that is there is used
        }
    }
    ASSERT_TRUE( started > 20 && refused > 50 );
}

// The refresh that the wait asks for runs later: from an event, and every 5 ms while another frame is drawing. On a fake clock, for each
// moment of the request, delay of the callback, end of that other frame, and refresh that someone else asked for: none that the wait
// asked for starts at the deadline or after it, one whose time comes sooner does start, and the foreign one is always drawn.
TEST(LookAssistScene, ACalibrationRefreshStartsNothingAtOrAfterTheDeadline)
{
    using namespace look_assist_lifecycle;
    constexpr int D = 5000;
    int points = 0, drawn = 0, droppedAtOnce = 0, droppedLater = 0, foreignDrawn = 0;
    for( int asked : { 0, D - 100, D - 11, D - 6, D - 5, D - 2, D - 1 } )
        for( int delay : { 0, 1, 2, 3, 10, 200 } )
            for( int busyUntil : { 0, D - 7, D - 1, D, D + 1, D + 30 } )
                for( int foreign : { -1, asked, asked + 1, D - 1, D, D + 2 } )
                {
                    if( foreign >= 0 && foreign < asked ) continue;
                    bool frameChanged = false;   // the window's: whoever finds it set and nothing drawing may draw
                    int own = -1, any = -1, looks = 0;
                    int ownLook = asked + delay, foreignLook = foreign < 0 ? -1 : foreign + delay;
                    for( int now = asked; now <= D + 400; ++now )
                    {
                        if( now == foreign ) frameChanged = true;
                        if( now == ownLook )
                        {
                            const RefreshStep step = boundedRefreshStep( true, calibrationWaitLeftMs( now, D ) > 0, now < busyUntil );
                            if( step == RefreshStep::Drop ) ( looks ? droppedLater : droppedAtOnce )++;
                            if( step == RefreshStep::Draw ) { own = any = now; frameChanged = false; }
                            if( step == RefreshStep::Wait ) ownLook += 5;
                            ++looks;
                        }
                        if( now == foreignLook && frameChanged )
                        {
                            if( now < busyUntil ) foreignLook += 5;
                            else { any = now; frameChanged = false; }
                        }
                    }
                    int first = asked + delay;   // the first look that finds nothing drawing
                    while( first < busyUntil ) first += 5;
                    ASSERT_EQ( first < D ? first : -1, own );
                    ASSERT_TRUE( foreign < 0 || any >= foreign );
                    ++points;
                    drawn += own >= 0;
                    foreignDrawn += foreign >= 0 && own < 0;
                }
    ASSERT_TRUE( points > 1000 && drawn > 200 && droppedAtOnce > 100 && droppedLater > 100 && foreignDrawn > 100 );
    // Asked for one millisecond before the end with the callback two after it; the 5 ms retry past the end; no clip any more.
    ASSERT_TRUE( RefreshStep::Drop == boundedRefreshStep( true, calibrationWaitLeftMs( D + 2, D ) > 0, false ) );
    ASSERT_TRUE( RefreshStep::Drop == boundedRefreshStep( true, calibrationWaitLeftMs( D - 1 + 5, D ) > 0, true ) );
    ASSERT_TRUE( RefreshStep::Drop == boundedRefreshStep( false, true, false ) );

    // The window is read only: it marks nothing for such a refresh before the draw, and asks in the callback and in each retry.
    const QString src = readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") ).simplified();
    const int from = src.indexOf( QStringLiteral("void MainWindow::requestFrameRefresh(") );
    const int to = src.indexOf( QStringLiteral("bool MainWindow::shouldUseGpu16PreviewPath("), from );
    ASSERT_TRUE( from > 0 && to > from );
    const QString body = src.mid( from, to - from );
    ASSERT_TRUE( body.contains( QStringLiteral("requestFrameRefresh( resetCurrentFrameCache, heldReason.constData(), mayStart );") ) );
    ASSERT_TRUE( body.contains( QStringLiteral("if( !mayStart ) markChanged(); if( !m_fileLoaded ) return;") ) );
    ASSERT_EQ( 1, body.count( QStringLiteral("m_frameChanged = true;") ) );
    ASSERT_EQ( 2, body.count( QStringLiteral("markChanged();") ) );
    ASSERT_TRUE( body.contains( QStringLiteral(
        "const auto step = look_assist_lifecycle::boundedRefreshStep( m_fileLoaded, mayStart(), busy ); "
        "if( step == look_assist_lifecycle::RefreshStep::Drop ) return; "
        "if( step == look_assist_lifecycle::RefreshStep::Draw ) { markChanged(); timerFrameEvent(); return; }") ) );
    ASSERT_EQ( 1, src.count( QStringLiteral("look_assist_lifecycle::boundedRefreshStep( m_fileLoaded, mayStart(), busy );") ) );
    ASSERT_EQ( 1, body.count( QStringLiteral("const bool busy = m_frameStillDrawing || m_lookAssistPump.sessionOpen() || m_dontDraw || m_inOpeningProcess || !m_exportQueue.empty();") ) );
    // Every other refresh is decided as before, and only the calibration wait gives a last moment.
    ASSERT_TRUE( body.contains( QStringLiteral(
        "else if( !m_fileLoaded || !m_frameChanged || m_lookAssistPump.sessionOpen() ) { return; } "
        "else if( !m_frameStillDrawing ) { timerFrameEvent(); return; }") ) );
    ASSERT_EQ( 1, src.count( QStringLiteral(
        "if( look_assist_lifecycle::calibrationWaitLeftMs( waited(), waitBoundMs ) > 0 ) "
        "requestFrameRefresh( calibrationPending, \"look-assist-dynamic-auto-calibration\", [this, waitGen, waited, waitBoundMs]() {") ) );
}

// A wait that is over before its deadline asks for nothing any more either: Dynamic was switched off, the clip changed, or the
// calibration was there. On a fake clock, for each moment of the request, delay of the callback, end of another frame, moment at which
// the wait is over, and foreign refresh: the refresh of the wait is dropped from that moment on, and the foreign one is always drawn.
TEST(LookAssistScene, ACalibrationRefreshOfAWaitThatIsOverDrawsNothing)
{
    using namespace look_assist_lifecycle;
    constexpr int D = 5000;
    int points = 0, drawn = 0, dropped = 0, foreignDrawn = 0;
    for( int asked : { 0, D - 100, D - 40, D - 20, D - 1 } )
        for( int delay : { 0, 1, 5, 25 } )
            for( int busyUntil : { 0, D - 50, D - 15, D - 1, D + 30 } )
                for( int over : { asked, asked + 1, asked + 5, D - 50, D - 20, D - 15, D - 1, D, D + 500 } )
                    for( int foreign : { -1, asked, asked + 3, D - 18, D + 2 } )
                    {
                        if( over < asked || ( foreign >= 0 && foreign < asked ) ) continue;
                        const quint64 wait = 7;
                        quint64 current = wait;   // the window's number of the wait, which every way out of a wait raises
                        bool frameChanged = false;
                        int own = -1, any = -1, ownLook = asked + delay, foreignLook = foreign < 0 ? -1 : foreign + delay;
                        for( int now = asked; now <= D + 100; ++now )
                        {
                            if( now == over ) ++current;
                            if( now == foreign ) frameChanged = true;
                            if( now == ownLook )
                            {
                                const RefreshStep step = boundedRefreshStep(
                                    true, calibrationRefreshMayStart( wait, current, now, D ), now < busyUntil );
                                if( step == RefreshStep::Draw ) { own = any = now; frameChanged = false; }
                                if( step == RefreshStep::Wait ) ownLook += 5;
                            }
                            if( now == foreignLook && frameChanged )
                            {
                                if( now < busyUntil ) foreignLook += 5;
                                else { any = now; frameChanged = false; }
                            }
                        }
                        int first = asked + delay;   // the first look that finds nothing drawing
                        while( first < busyUntil ) first += 5;
                        ASSERT_EQ( first < D && first < over ? first : -1, own );
                        ASSERT_TRUE( foreign < 0 || any >= foreign );
                        ++points;
                        drawn += own >= 0;
                        dropped += own < 0 && first < D;
                        foreignDrawn += foreign >= 0 && own < 0;
                    }
    ASSERT_TRUE( points > 1000 && drawn > 100 && dropped > 100 && foreignDrawn > 100 );
    // The finding: cancelled 20 ms before the end, with the next try 5 ms later. And one that ended before its callback came.
    ASSERT_TRUE( RefreshStep::Drop == boundedRefreshStep( true, calibrationRefreshMayStart( 7, 8, D - 15, D ), false ) );
    ASSERT_TRUE( RefreshStep::Drop == boundedRefreshStep( true, calibrationRefreshMayStart( 7, 8, 1, D ), true ) );

    // The window hands its own number of the wait to that question, none when the wait is not active or its sampler has moved on.
    const QString src = readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") ).simplified();
    ASSERT_EQ( 1, src.count( QStringLiteral(
        "requestFrameRefresh( calibrationPending, \"look-assist-dynamic-auto-calibration\", [this, waitGen, waited, waitBoundMs]() { "
        "return look_assist_lifecycle::calibrationRefreshMayStart( waitGen, "
        "isDynamicAutoCalibrationWaitActive() ? m_dynamicAutoCalibrationWaitGeneration : 0, waited(), waitBoundMs ); } ); return;") ) );
}

// A click on Dynamic whose grade has to be made again, or that switches Dynamic off, while a render runs for each of these times: at
// 2000 ms and later the click is taken back and nothing has changed; before that the mode and the grade change together. A click to on
// that keeps the grade and samples the clip has the same way back. One that does neither waits for nothing.
TEST(LookAssistScene, ADynamicClickChangesTheModeAndTheGradeTogetherOrNeither)
{
    struct Window
    {
        bool box = false, flag = false, marker = true;
        QString curve = QStringLiteral("0:20:5400:0");
        int slider = 40, processing = 90, refreshes = 0;
        bool gradeOf = false;   // the mode that the grade on the sliders was made for
    };
    int refused = 0, regraded = 0;
    for( const bool checked : { false, true } )
        for( const int kind : { 0, 1, 2 } )   // the grade stays, is made again, or stays and the clip is sampled for it
            for( int busyMs : { 0, 1, 100, 1999, 2000, 2001, 60000 } )
            {
                const bool dependsOnMode = kind == 1, samples = kind == 2;
                if( samples && !checked ) continue;
                Window w;
                w.flag = w.gradeOf = !checked;
                w.box = checked;   // the click has already moved it
                int waits = 0, unbounded = 0;
                const bool applied = look_assist_lifecycle::applyDynamicClick( dependsOnMode, checked, samples,
                    [&] { ++waits; return busyMs < 2000; },
                    [&] { w.box = w.flag; },
                    [&] {
                        w.flag = checked;
                        w.curve.clear();
                        // The window takes the render lock here, for as long as the render runs.
                        if( !checked ) { unbounded += busyMs >= 2000; w.processing = w.slider; ++w.refreshes; }
                    },
                    [&] { w.marker = false; w.slider = checked ? 60 : 50; w.gradeOf = checked; ++w.refreshes; } );
                const bool mayRefuse = ( dependsOnMode || !checked || samples ) && busyMs >= 2000;
                ASSERT_EQ( 0, unbounded );
                ASSERT_EQ( !mayRefuse, applied );
                ASSERT_EQ( dependsOnMode || !checked || samples ? 1 : 0, waits );
                ASSERT_EQ( w.flag, w.box );
                ASSERT_EQ( mayRefuse ? !checked : checked, w.flag );
                if( dependsOnMode ) ASSERT_EQ( w.flag, w.gradeOf );   // no session can hold one mode with the grade of the other
                ASSERT_EQ( mayRefuse, !w.curve.isEmpty() );
                ASSERT_EQ( !dependsOnMode || mayRefuse, w.marker );
                if( mayRefuse ) ASSERT_TRUE( w.slider == 40 && w.processing == 90 && w.refreshes == 0 );
                else if( !checked ) ASSERT_TRUE( w.processing == 40 && w.refreshes == 1 + int( dependsOnMode ) );
                refused += mayRefuse;
                regraded += dependsOnMode && applied;
            }
    ASSERT_TRUE( refused == 12 && regraded == 8 );

    // Read only, because the window cannot be run here: what it puts into those four steps.
    const QString src = readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") ).simplified();
    const int from = src.indexOf( QStringLiteral("void MainWindow::on_checkBoxLookAssistDynamic_clicked( bool checked )") );
    const int to = src.indexOf( QStringLiteral("void MainWindow::on_checkBoxLutEnable_clicked("), from );
    ASSERT_TRUE( from > 0 && to > from );
    const QString click = src.mid( from, to - from );
    ASSERT_TRUE( click.contains( QStringLiteral(
        "return ( !dependsOnMode || automatedLookBudgetAvailable( kToggleDrainBoundMs ) ) "
        "&& look_assist_lifecycle::waitForDynamicClick( kToggleDrainBoundMs, dependsOnMode, "
        "[&clock]() { return clock.elapsed(); }, []( int ms ) { QThread::msleep( ms ); }, work, lastWait, &waitedMs ) "
        "&& ( !dependsOnMode || automatedLookBudgetAvailable() ); };") ) );
    ASSERT_EQ( 1, src.count( QStringLiteral("look_assist_lifecycle::waitForDynamicClick( kToggleDrainBoundMs, dependsOnMode,") ) );
    const int takeBack = click.indexOf( QStringLiteral(
        "const QSignalBlocker blocker( ui->checkBoxLookAssistDynamic ); "
        "ui->checkBoxLookAssistDynamic->setChecked( ACTIVE_RECEIPT->lookAssistDynamic() );") );
    const int change = click.indexOf( QStringLiteral("const auto change = [this, checked]() { m_dynamicLookAssistSampler.cancel();") );
    const int regrade = click.indexOf( QStringLiteral("const auto regrade = [this]() {") );
    const int decided = click.indexOf( QStringLiteral(
        "if( !look_assist_lifecycle::applyDynamicClick( dependsOnMode, checked, samples, renderIdle, takeBack, change, regrade ) "
        "|| !samples ) return;") );
    ASSERT_EQ( 1, src.count( QStringLiteral("look_assist_lifecycle::applyDynamicClick( dependsOnMode, checked, samples, renderIdle, takeBack, change, regrade )") ) );
    ASSERT_TRUE( takeBack > 0 && change > takeBack && regrade > change && decided > regrade );
    const QString before = click.left( change ), changes = click.mid( change, regrade - change );
    for( const char *step : { "setLookAssistDynamic(", "keyframes.clear()", ".cancel();", "flavorChanged(", "setLookAssistKeyframes(" } )
        ASSERT_FALSE( before.contains( QString::fromLatin1( step ) ) );
    // The reset to the sliders and the refresh belong to every click to off, as on the merge base.
    ASSERT_TRUE( changes.contains( QStringLiteral("if( checked ) return; if( m_pProcessingObject ) { processingSetExposureStops( m_pProcessingObject,") ) );
    ASSERT_TRUE( changes.contains( QStringLiteral("requestFrameRefresh( true, \"look-assist-dynamic-off\" ); };") ) );
}

// What can be outstanding when a click on Dynamic comes, on a clock. A warm-up run and a preparation are queued first and taken by their
// thread later. The window's own last wait lets go of the prefetch, which takes a while too.
struct DynamicClickWorld
{
    int now = 0;
    int renderEnd = 0, warmTaken = 0, warmRun = 0, prepTaken = 0, prepRun = 0, analysisEnd = 0, prefetch = 0;
    int lateAt = -1, lateRun = 0;   // a warm-up run that comes while the click waits: queued for 2 ms, then running
    bool letGo = false;
    int emptySleeps = 0, longestSleep = 0;

    void sleep( int step )
    {
        emptySleeps += step < 1;
        longestSleep = qMax( longestSleep, step );
        now += qMax( step, 1 );
    }
    look_assist_lifecycle::DynamicClickWork work() const
    {
        look_assist_lifecycle::DynamicClickWork w;
        const bool late = lateAt >= 0 && now >= lateAt;
        w.warmQueued = ( warmRun && now < warmTaken ) || ( late && now < lateAt + 2 );
        w.render = now < renderEnd || ( warmRun && now >= warmTaken && now < warmTaken + warmRun )
            || ( late && now >= lateAt + 2 && now < lateAt + 2 + lateRun );
        w.prepQueued = prepRun && now < prepTaken;
        w.prep = prepRun && now >= prepTaken && now < prepTaken + prepRun;
        w.analysis = now < analysisEnd;
        return w;
    }
    int workEnd( bool regrade ) const
    {
        int end = qMax( renderEnd, regrade ? analysisEnd : 0 );
        if( warmRun ) end = qMax( end, warmTaken + warmRun );
        if( prepRun ) end = qMax( end, prepTaken + prepRun );
        if( lateAt >= 0 && now >= lateAt ) end = qMax( end, lateAt + 2 + lateRun );
        return end;
    }
    // What the window would still have to wait for without a limit, if it took the locks at this moment.
    int left( bool regrade ) const { return qMax( 0, workEnd( regrade ) - now ) + ( letGo ? 0 : prefetch ); }
};

// The findings of the Off click: the wait looks at the render, finds none, and the change starts. A warm-up run that was queued then runs
// by the time the change takes the render lock, and nothing limits that wait any more; the same for an analysis of the look on its own
// thread, and for the prefetch. So the click is played against each kind of work, on both sides of the limit: when the first change is made
// there is nothing left to wait for, and a click that cannot have that within 2000 ms has changed nothing.
TEST(LookAssistScene, ADynamicClickHasNothingLeftToWaitForWhenItChangesTheFirstThing)
{
    struct Window
    {
        bool box = false, flag = false;
        QString curve = QStringLiteral("0:20:5400:0");
        int slider = 40, thumbnail = 7, processing = 90;
    };
    int points = 0, refused = 0, changed = 0, latest = 0;
    const auto play = [&]( DynamicClickWorld world, bool checked, bool regrade ) {
        Window w;
        w.flag = !checked;
        w.box = checked;   // the click has already moved it
        int waitedMs = -1, unlimited = 0, changedAt = -1;
        const bool waits = regrade || !checked;
        const bool applied = look_assist_lifecycle::applyDynamicClick( regrade, checked, false,
            [&] {
                return look_assist_lifecycle::waitForDynamicClick( 2000, regrade, [&] { return qint64( world.now ); },
                    [&]( int step ) { world.sleep( step ); },
                    [&] { return world.work(); },
                    [&] { world.now += world.prefetch; world.letGo = true; }, &waitedMs );
            },
            [&] { w.box = w.flag; },
            [&] {
                changedAt = world.now;
                if( waits ) unlimited = world.left( regrade );
                w.flag = checked;
                w.curve.clear();
                if( !checked ) w.processing = w.slider;
            },
            [&] { w.slider = 50; w.thumbnail = 8; } );
        ASSERT_EQ( 0, unlimited );
        if( waits ) ASSERT_EQ( world.now, waitedMs );
        else ASSERT_TRUE( waitedMs == -1 && world.now == 0 );
        ASSERT_TRUE( world.longestSleep <= 4 && world.emptySleeps == 0 );
        if( applied )
        {
            ASSERT_TRUE( changedAt < 2000 && w.flag == checked && w.box == checked && w.curve.isEmpty() );
            latest = qMax( latest, changedAt );
        }
        else
        {
            ASSERT_TRUE( waits && changedAt == -1 && waitedMs >= 2000 && waitedMs <= 2000 + world.prefetch );
            ASSERT_TRUE( w.flag == !checked && w.box == w.flag && !w.curve.isEmpty() && w.slider == 40 && w.thumbnail == 7 && w.processing == 90 );
            // Refused for a reason: with a last look in time and one more step, the work would not have been over either.
            ASSERT_TRUE( world.workEnd( regrade ) + 2 * world.prefetch + 8 >= 2000 );
        }
        ++points;
        refused += !applied;
        changed += applied;
        return applied;
    };

    const QVector<int> ends{ 0, 1, 3, 4, 5, 100, 1500, 1980, 1990, 1995, 1996, 1997, 1998, 1999, 2000, 2001, 2004, 2010, 60000 };
    for( const bool checked : { false, true } )
        for( const bool regrade : { false, true } )
            for( const int prefetch : { 0, 1, 30, 1999, 2000, 3000 } )
                for( const int end : ends )
                {
                    DynamicClickWorld idle;
                    idle.prefetch = prefetch;
                    DynamicClickWorld render = idle;
                    render.renderEnd = end;
                    play( render, checked, regrade );
                    DynamicClickWorld analysis = idle;
                    analysis.analysisEnd = end;
                    play( analysis, checked, regrade );
                    for( const int taken : { 0, 1, 2, 5, 40, 1990, 1998, 2000, 2500 } )
                    {
                        DynamicClickWorld warm = idle;
                        warm.warmTaken = taken;
                        warm.warmRun = end;
                        play( warm, checked, regrade );
                        DynamicClickWorld prep = idle;
                        prep.prepTaken = taken;
                        prep.prepRun = end;
                        play( prep, checked, regrade );
                        // One that comes during the wait for a render, or during the last wait.
                        DynamicClickWorld late = idle;
                        late.renderEnd = 20;
                        late.lateAt = taken;
                        late.lateRun = end;
                        play( late, checked, regrade );
                    }
                }
    ASSERT_TRUE( points == 2 * 2 * 6 * 19 * 29 && refused > 1000 && changed > 1000 );
    ASSERT_EQ( 1999, latest );

    // The finding itself, a click to off: queued at the first look, running at the second, 3000 ms long. And one of 100 ms.
    for( const int run : { 3000, 100 } )
    {
        DynamicClickWorld world;
        world.warmTaken = 1;
        world.warmRun = run;
        ASSERT_TRUE( world.work().warmQueued && !world.work().render );
        ASSERT_EQ( run == 100, play( world, false, false ) );
        ASSERT_EQ( run == 100, play( world, false, true ) );
    }
    // One that comes between the first look that finds nothing and the change.
    DynamicClickWorld between;
    between.prefetch = 30;
    between.lateAt = 10;
    between.lateRun = 3000;
    ASSERT_FALSE( play( between, false, false ) );
    between.lateRun = 100;
    ASSERT_TRUE( play( between, false, false ) );
    // An analysis of the look on its own thread: only a grade that is made again waits for it.
    DynamicClickWorld analysis;
    analysis.analysisEnd = 3000;
    ASSERT_FALSE( play( analysis, false, true ) );
    ASSERT_FALSE( play( analysis, true, true ) );
    ASSERT_TRUE( play( analysis, false, false ) );
    // Nothing outstanding: no wait at all.
    ASSERT_TRUE( play( DynamicClickWorld(), false, false ) && play( DynamicClickWorld(), true, true ) );

    // Read only, because the window cannot be run here. The order of its calls: every wait is before the first change, none is in or after
    // it, and between the last look and the change the thread runs nothing else.
    const QString src = readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") ).simplified();
    const int from = src.indexOf( QStringLiteral("void MainWindow::on_checkBoxLookAssistDynamic_clicked( bool checked )") );
    const int to = src.indexOf( QStringLiteral("void MainWindow::on_checkBoxLutEnable_clicked("), from );
    ASSERT_TRUE( from > 0 && to > from );
    const QString click = src.mid( from, to - from );
    const QString lastWait = QStringLiteral(
        "const auto lastWait = [this, checked, samples]() { if( samples ) return; "
        "waitForRenderThreadIdleBeforeCoreMutation( checked ? \"look-assist-dynamic-on\" : \"look-assist-dynamic-off\" ); };");
    const int firstChange = click.indexOf( QStringLiteral("const auto change =") );
    ASSERT_TRUE( click.indexOf( lastWait ) > 0 && click.indexOf( lastWait ) < firstChange );
    ASSERT_EQ( 1, click.count( QStringLiteral("waitForRenderThreadIdleBeforeCoreMutation(") ) );
    for( const char *wait : { "waitForRenderThreadIdle", "drainRenderAndPrep", "drainPlaybackPrep", "drainLookAssistWorkers", "msleep", "isIdle", "->lock()" } )
        ASSERT_EQ( -1, click.indexOf( QString::fromLatin1( wait ), firstChange ) );
    ASSERT_FALSE( click.contains( QStringLiteral("processEvents") ) || click.contains( QStringLiteral("drainUntil") ) );
    // What it looks at. The preparation first: one that ends can still hand the render thread something.
    ASSERT_TRUE( click.contains( QStringLiteral(
        "std::unique_lock<std::mutex> lk( m_playbackPrepMutex, std::try_to_lock ); "
        "now.prep = !lk.owns_lock() || m_playbackPrepInFlight.inFlightLocked(); "
        "now.prepQueued = !lk.owns_lock() || m_playbackPrepPendingValid; } "
        "now.render = m_pRenderThread && !m_pRenderThread->isIdleNoWaitWithWarms( &now.warmQueued ); "
        "now.analysis = m_lookAssistWorkersInFlight.load( std::memory_order_acquire ) > 0; return now; };") ) );
    // The two looks of the render thread are one, and only the window's thread asks it for a warm-up run, in one place.
    const QString thread = readRepoFile( QStringLiteral("platform/qt/RenderFrameThread.cpp") ).simplified();
    ASSERT_TRUE( thread.contains( QStringLiteral(
        "bool RenderFrameThread::isIdleNoWaitWithWarms( bool *warmQueued ) { "
        "return resize_still_drawing_wait::probeIdleWithoutWaiting( m_mutex, [&]() { "
        "*warmQueued = !m_reconRequests.empty(); return isIdleLocked(); } ); }") ) );
    ASSERT_EQ( 1, src.count( QStringLiteral("requestPlaybackReconWarm(") ) );
}

// The same steps on a clock, for each millisecond that a render still runs, 1500 to 2500, and each kind of click. The wait looks at the
// render until 2000 ms are over. The change to off then takes the render lock without a limit, so it must find the render over.
TEST(LookAssistScene, AClickToOffNeverWaitsPastTheLimit)
{
    int refused = 0, changed = 0, longest = 0;
    for( const bool checked : { false, true } )
        for( const bool dependsOnMode : { false, true } )
            for( int busyMs = 1500; busyMs <= 2500; ++busyMs )
            {
                int now = 0, takenBack = 0, changes = 0, regrades = 0;
                const bool applied = look_assist_lifecycle::applyDynamicClick( dependsOnMode, checked, false,
                    [&] { now = qMin( busyMs, 2000 ); return busyMs < 2000; },
                    [&] { ++takenBack; },
                    [&] { ++changes; if( !checked ) now = qMax( now, busyMs ); },
                    [&] { ++regrades; } );
                const bool waits = dependsOnMode || !checked;
                const bool atLimit = waits && busyMs >= 2000;
                ASSERT_TRUE( now <= 2000 );
                ASSERT_EQ( waits ? qMin( busyMs, 2000 ) : 0, now );
                ASSERT_EQ( !atLimit, applied );
                ASSERT_EQ( atLimit ? 1 : 0, takenBack );
                ASSERT_EQ( atLimit ? 0 : 1, changes );
                ASSERT_EQ( dependsOnMode && !atLimit ? 1 : 0, regrades );
                refused += atLimit;
                changed += changes;
                longest = qMax( longest, now );
            }
    ASSERT_TRUE( refused == 3 * 501 && changed == 4 * 1001 - 3 * 501 && longest == 2000 );
    // The rows of the finding: to off, the grade does not depend on the mode; a render that never ends in time, and one of 100 ms.
    for( const int busyMs : { 60000, 100 } )
    {
        int unbounded = 0, changes = 0, regrades = 0;
        look_assist_lifecycle::applyDynamicClick( false, false, false, [&] { return busyMs < 2000; }, [] {},
                                                  [&] { ++changes; unbounded += busyMs >= 2000; }, [&] { ++regrades; } );
        ASSERT_EQ( busyMs == 100 ? 1 : 0, changes );
        ASSERT_EQ( 0, unbounded );
        ASSERT_EQ( 0, regrades );
    }
}

// A click to on that keeps the grade samples the clip for it, with the RAW state of the clip. Another thread can hold the lock of that
// state: the load of a dark frame, or a cache worker, which nothing keeps from taking it at any moment. The click changed the receipt and
// then waited for the lock without a limit. On a clock, for each start and length of such a hold and each delay of the thread: the state is
// read before the first change or the click is taken back within its limit, and no sampler starts without that state.
TEST(LookAssistScene, AClickToOnThatKeepsTheGradeNeverWaitsForTheRawStateAfterTheFirstChange)
{
    using namespace look_assist_lifecycle;
    int points = 0, refused = 0, sampled = 0, latest = 0;
    const auto click = [&]( int from, int held, int delay ) {
        int now = 0, waitedMs = -1, changedAt = -1, lockWait = 0, sleeps = 0;
        bool known = false, box = true, flag = false, sampler = false;   // the click has already moved the box
        QString curve = QStringLiteral("0:20:5400:0");
        const auto locked = [&] { return now >= from && now < from + held; };
        const bool applied = applyDynamicClick( false, true, true,
            [&] {
                return waitForDynamicClick( 2000, false, [&] { return qint64( now ); }, [&]( int ms ) { ++sleeps; now += qMax( 1, ms ) + delay; },
                    [&] {
                        DynamicClickWork work;
                        known = !locked();
                        work.rawState = !known;
                        return work;
                    },
                    [&] { now += delay; }, &waitedMs );
            },
            [&] { box = flag; },
            [&] { changedAt = now; flag = true; curve.clear(); },
            [] {} );
        if( applied )
        {
            now += delay;   // a cache worker can have the lock by now
            if( !known && locked() ) { lockWait = from + held - now; now = from + held; }
            sampler = true;
        }
        ASSERT_EQ( 0, lockWait );
        ASSERT_EQ( applied, sampler );
        if( applied )
        {
            ASSERT_TRUE( changedAt < 2000 && flag && box && curve.isEmpty() );
            latest = qMax( latest, changedAt );
        }
        else
        {
            ASSERT_TRUE( changedAt == -1 && !flag && !box && !curve.isEmpty() && waitedMs >= 2000 && waitedMs <= 2000 + 4 + 2 * delay );
            ASSERT_TRUE( held > 0 && from + held + 2 * ( 4 + 2 * delay ) >= 2000 );   // the lock was not free in time
        }
        if( held == 0 || from > 2 * delay ) ASSERT_TRUE( applied && sleeps == 0 );   // free when the click comes: as before
        ++points;
        refused += !applied;
        sampled += sampler;
        return applied;
    };
    // The finding: a dark frame is being loaded for 3000 ms. And one of 100 ms, and a free lock.
    ASSERT_FALSE( click( 0, 3000, 0 ) );
    ASSERT_TRUE( click( 0, 100, 0 ) && click( 0, 0, 0 ) );
    const QVector<int> moments{ 0, 1, 2, 3, 5, 40, 1500, 1990, 1995, 1996, 1997, 1998, 1999, 2000, 2001, 2004, 2500 };
    for( const int from : moments )
        for( const int held : moments + QVector<int>{ 3000, 60000 } )
            for( const int delay : { 0, 1, 3, 15 } )
                click( from, held, delay );
    ASSERT_TRUE( points == 3 + 17 * 19 * 4 && refused > 50 && sampled > 500 && latest >= 1990 );

    // Read only, because the window cannot be run here. The read stands before the first change, and between that change and the start of
    // the sampler the handler takes only what was read.
    const QString src = readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") ).simplified();
    const auto between = [&]( const char *from, const char *to ) {
        const int begin = src.indexOf( QString::fromLatin1( from ) );
        const int end = src.indexOf( QString::fromLatin1( to ), begin );
        ASSERT_TRUE( begin > 0 && end > begin );
        return src.mid( begin, end - begin );
    };
    const QString handler = between( "void MainWindow::on_checkBoxLookAssistDynamic_clicked( bool checked )", "void MainWindow::on_checkBoxLutEnable_clicked(" );
    const QString start = between( "void MainWindow::startDynamicLookAssistSamplingForReceipt(", "DynamicLookAssistSampler::IsolatedSampler childSampler;" );
    const int read = handler.indexOf( QStringLiteral("now.rawState = !raw.take( m_pMlvObject ); return now; }") );
    const int change = handler.indexOf( QStringLiteral("const auto change =") );
    const int decided = handler.indexOf( QStringLiteral("look_assist_lifecycle::applyDynamicClick( dependsOnMode, checked, samples,") );
    const int used = handler.indexOf( QStringLiteral("RawRead::Use use( raw );") );
    const int shown = handler.indexOf( QStringLiteral("toolButtonDualIsoCurrentIndex() > 0 && live.diso_pattern < 0 )") );
    const int started = handler.indexOf( QStringLiteral("startDynamicLookAssistSamplingForReceipt(") );
    ASSERT_TRUE( read > 0 && change > read && decided > change && used > decided && shown > used && started > shown );
    ASSERT_TRUE( handler.contains( QStringLiteral("const llrawproc_runtime_state_t &live = raw.state();") ) );
    ASSERT_TRUE( handler.contains( QStringLiteral(
        "const bool samples = !dependsOnMode && export_receipt::shouldStartDynamicLookAssistOnToggle( checked, ACTIVE_RECEIPT->lookAssistEnabled(), "
        "ACTIVE_RECEIPT->lookAssistFellBack(), export_receipt::isLookAssistDisabledByEnv() );") ) );
    for( const QString &text : { handler, start } )
        ASSERT_FALSE( text.contains( QStringLiteral("llrpGetSharedRuntimeState(") ) || text.contains( QStringLiteral("llrawproc_mutex") ) );
    // The two readers that the start of the sampler uses take what the click has read, before they would take the lock.
    const QString sampler = readRepoFile( QStringLiteral("platform/qt/DynamicLookAssistSampler.h") ).simplified();
    ASSERT_EQ( 2, sampler.count( QStringLiteral("llrpGetSharedRuntimeState(") ) );
    ASSERT_EQ( 2, sampler.count( QStringLiteral("( read || llrpGetSharedRuntimeState( clip, &live ) )") ) );
    ASSERT_EQ( 1, sampler.count( QStringLiteral("pthread_mutex_lock(") ) );
    ASSERT_EQ( 1, sampler.count( QStringLiteral(
        "if( const RawRead *read = RawRead::inUse( clip ) ) return read->m_darkFrame; pthread_mutex_lock( &clip->llrawproc_mutex );") ) );
    // The digest of the dark frame comes from a try-lock. One that is refused after the change left the click without a curve and without
    // a second try, so the start and the controls it copies take the digest that the click has read.
    const QString controls = between( "void MainWindow::captureReceiptControls( ReceiptSettings *receipt )", "receipt->setDarkFrameEnabled(" );
    for( const QString &text : { handler, start, controls } )
        ASSERT_FALSE( text.contains( QStringLiteral("ReceiptApplier::loadedDarkFrameDigest(") ) );
    for( const QString &text : { start, controls } )
        ASSERT_EQ( 1, text.count( QStringLiteral("DynamicLookAssistSampler::darkFrameDigest( m_pMlvObject )") ) );
    ASSERT_EQ( 1, sampler.count( QStringLiteral(
        "if( const RawRead *read = RawRead::inUse( clip ) ) return read->m_darkFrameDigest; return ReceiptApplier::loadedDarkFrameDigest( clip );") ) );
}

// Read only, because the window cannot be run here. The restart after the wait for the HQ match takes one read that never waits, ends the
// wait when its dark frame is not the one of the request, and gives that same read to the start of the sampler.
TEST(LookAssistScene, TheRestartAfterTheWaitForTheMatchKeepsTheDarkFrameOfItsRequest)
{
    const QString src = readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") ).simplified();
    const int setUp = src.indexOf( QStringLiteral("constexpr int kAutoCalibrationWaitBoundMs = 5000;") );
    const int from = src.indexOf( QStringLiteral("auto onFrameReady = [this, receipt, anchorFrame, wbBounds, isCalibrationSettled,"), setUp );
    const int to = src.indexOf( QStringLiteral("m_dynamicAutoCalibrationReadyConnection = connect("), from );
    ASSERT_TRUE( setUp > 0 && from > setUp && to > from );
    ASSERT_TRUE( src.mid( setUp, from - setUp ).contains( QStringLiteral(
        "const auto *clickRead = DynamicLookAssistSampler::RawRead::inUse( m_pMlvObject ); "
        "const QByteArray darkFrameAtDefer = DynamicLookAssistSampler::darkFrameId( m_pMlvObject ); "
        "const QByteArray darkDigestAtDefer = clickRead ? clickRead->darkFrameDigest() : QByteArray();") ) );
    const QString handler = src.mid( from, to - from );
    int last = 0;
    for( const char *step : {
             "cancelWait( \"preparation_ended\" ); return; }",
             "DynamicLookAssistSampler::RawRead raw; const bool known = raw.take( m_pMlvObject ); "
             "if( look_assist_lifecycle::calibrationReadTooLate( waited, waitBoundMs, *previewsSeen ) ) return; "
             "if( known && !raw.sameDarkFrame( darkFrameAtDefer, darkDigestAtDefer ) ) { cancelWait( \"dark_frame_changed\" ); return; }",
             "const auto captured = [&]() { const DynamicLookAssistSampler::RawRead::Use use( raw ); "
             "return DynamicLookAssistSampler::captureCalibration( m_pMlvObject, liveCheck, cal ); }; "
             "if( !known || !captured() ) { ++(*previewsSeen); return; }",
             "if( !isCalibrationSettled( liveCheck, cal, &pendingNow ) )",
             "look_assist_lifecycle::takeCalibrationPreview(",
             "{ const DynamicLookAssistSampler::RawRead::Use use( raw ); "
             "startDynamicLookAssistSamplingForReceipt( receipt, anchorFrame, wbBounds ); }" } )
    {
        const int at = handler.indexOf( QString::fromLatin1( step ) );
        ASSERT_TRUE( at > last );
        ASSERT_EQ( 1, handler.count( QString::fromLatin1( step ) ) );
        last = at;
    }
    ASSERT_EQ( 1, handler.count( QStringLiteral("captureCalibration(") ) );
    ASSERT_EQ( 1, handler.count( QStringLiteral("startDynamicLookAssistSamplingForReceipt(") ) );
    ASSERT_FALSE( handler.contains( QStringLiteral("darkFrameId(") ) );   // it takes the lock when no read is in use
}

// Read only, because the window cannot be run here. The steps that the sweep in the pipeline tests runs on a fake clock stand in the window
// in the same order: the clock of the wait starts before its first read, it is asked before each read, a read that finds the lock taken
// starts the timer of the wait for another look, and that timer looks again before it waits for the rest of the time or refuses.
TEST(LookAssistScene, TheWaitForTheMatchAsksItsClockBeforeEachReadAndLooksAgainAtAHeldLock)
{
    // Without the comments, so that they can change.
    QString src;
    for( const QString &line : readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") ).split( QLatin1Char('\n') ) )
    {
        const QString code = line.trimmed();
        if( !code.startsWith( QStringLiteral("//") ) ) src += code.section( QStringLiteral("   // "), 0, 0 ) + QLatin1Char(' ');
    }
    src = src.simplified();
    const int setUp = src.indexOf( QStringLiteral("constexpr int kAutoCalibrationWaitBoundMs = 5000;") );
    const int from = src.indexOf( QStringLiteral("auto onFrameReady = [this, receipt, anchorFrame, wbBounds, isCalibrationSettled,"), setUp );
    const int to = src.indexOf( QStringLiteral("m_dynamicAutoCalibrationReadyConnection = connect("), from );
    const int end = src.indexOf( QStringLiteral("const QByteArray launchGrade = dynamicSamplingGrade( &job.calibration );"), to );
    ASSERT_TRUE( setUp > 0 && from > setUp && to > from && end > to );
    const QString before = src.mid( setUp, from - setUp ), handler = src.mid( from, to - from ), timer = src.mid( to, end - to );

    // The set-up: no read before the clock runs, and no read outside the one that never waits.
    const int clock = before.indexOf( QStringLiteral("const auto waited = [waitStart]() -> qint64 {") );
    const int own = before.indexOf( QStringLiteral(
        "if( !DynamicLookAssistSampler::RawRead::inUse( m_pMlvObject ) ) ownUse.emplace( ownRead.takeOrUnknown( "
        "m_pMlvObject, look_assist_lifecycle::calibrationReadDelayMs( waited, waitBoundMs, false ) == 0 ) ); "
        "const auto *clickRead = DynamicLookAssistSampler::RawRead::inUse( m_pMlvObject ); "
        "const QByteArray darkFrameAtDefer = DynamicLookAssistSampler::darkFrameId( m_pMlvObject ); "
        "const QByteArray darkDigestAtDefer = clickRead ? clickRead->darkFrameDigest() : QByteArray(); "
        "ownUse.reset(); "
        "const QString darkSelectionAtDefer = QString::number( job.receipt.darkFrameEnabled() ) + job.receipt.darkFrameFileName();") );
    ASSERT_TRUE( clock > 0 && own > clock );
    ASSERT_FALSE( before.left( clock ).contains( QStringLiteral("RawRead") ) || before.left( clock ).contains( QStringLiteral("darkFrameId(") ) );
    ASSERT_EQ( 1, before.count( QStringLiteral("darkFrameId(") ) );

    // The handler: the clock, one read, and nothing else read when the lock was taken. The controls come from the same read.
    const int asked = handler.indexOf( QStringLiteral(
        "if( look_assist_lifecycle::calibrationReadDelayMs( waited, waitBoundMs, false ) < 0 ) return; *previewsSeen -= *lookAgain; "
        "DynamicLookAssistSampler::RawRead raw; const bool known = raw.take( m_pMlvObject );") );
    const int missed = handler.indexOf( QStringLiteral(
        "*lookAgain = !known; if( !known ) { ++(*previewsSeen); m_dynamicAutoCalibrationTimeoutTimer->start( "
        "qMax( 1, look_assist_lifecycle::calibrationReadDelayMs( waited, waitBoundMs, true ) ) ); return; } "
        "ReceiptSettings liveCheck = *ACTIVE_RECEIPT; "
        "{ const DynamicLookAssistSampler::RawRead::Use use( raw ); captureReceiptControls( &liveCheck ); } "
        "if( look_assist_lifecycle::calibrationReadTooLate( waited, waitBoundMs, *previewsSeen ) ) return; "
        "if( darkFrameAtDefer == DynamicLookAssistSampler::RawRead::unknownDarkFrame() "
        "&& QString::number( liveCheck.darkFrameEnabled() ) + liveCheck.darkFrameFileName() != darkSelectionAtDefer ) "
        "{ cancelWait( \"dark_frame_changed\" ); return; } llrawproc_runtime_state_t cal{};") );
    ASSERT_TRUE( asked > 0 && missed > asked );
    ASSERT_EQ( 1, handler.count( QStringLiteral("captureReceiptControls(") ) );
    ASSERT_EQ( 1, handler.count( QStringLiteral(".take(") ) );
    ASSERT_EQ( 2, handler.count( QStringLiteral("calibrationReadDelayMs(") ) );
    ASSERT_FALSE( handler.left( asked ).contains( QStringLiteral("RawRead") ) || handler.contains( QStringLiteral("darkFrameDigest(") ) );

    // The timer: the same handler again, after the questions whether the wait is still wanted.
    ASSERT_EQ( 1, timer.count( QStringLiteral(
        "if( m_lookAssistManualEditSerial != manualEditSerialAtDefer ) { cancelWait( \"manual_edit\" ); return; } "
        "if( *lookAgain ) onFrameReady(); if( *finished || waitTimeoutTimer->isActive() ) return; "
        "const qint64 waitedMs = waited(); "
        "if( !look_assist_lifecycle::dualIsoAutoCalibrationWaitExpired( waitedMs, waitBoundMs ) ) {") ) );
    ASSERT_EQ( 1, timer.count( QStringLiteral("onFrameReady();") ) );
    ASSERT_EQ( 1, timer.count( QStringLiteral("waitTimeoutTimer->setSingleShot( true );") ) );
    // Whatever ends the wait stops that timer.
    const QString header = readRepoFile( QStringLiteral("platform/qt/MainWindow.h") ).simplified();
    ASSERT_EQ( 1, header.count( QStringLiteral(
        "if( QTimer *timer = m_dynamicAutoCalibrationTimeoutTimer ) { m_dynamicAutoCalibrationTimeoutTimer = nullptr; timer->stop(); timer->deleteLater(); }") ) );
}

// Read only, because the window cannot be run here. The sweeps in the pipeline tests move the clock while a read is on its way. The handler of
// the window asks that clock at the same places: directly after the read, after the copy of the controls and after the capture of the match,
// each time before the reason that could end the wait there.
TEST(LookAssistScene, TheWaitForTheMatchAsksItsClockAgainWhenAReadIsBack)
{
    const QString src = readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") ).simplified();
    const int from = src.indexOf( QStringLiteral("auto onFrameReady = [this, receipt, anchorFrame, wbBounds, isCalibrationSettled,") );
    const int to = src.indexOf( QStringLiteral("m_dynamicAutoCalibrationReadyConnection = connect("), from );
    ASSERT_TRUE( from > 0 && to > from );
    const QString handler = src.mid( from, to - from );
    const QString asked = QStringLiteral("if( look_assist_lifecycle::calibrationReadTooLate( waited, waitBoundMs, *previewsSeen ) ) return; ");
    ASSERT_EQ( 3, handler.count( asked ) );
    ASSERT_EQ( 3, src.count( QStringLiteral("calibrationReadTooLate(") ) );
    const int read = handler.indexOf( QStringLiteral("const bool known = raw.take( m_pMlvObject ); ") + asked
                                      + QStringLiteral("if( known && !raw.sameDarkFrame(") );
    const int controls = handler.indexOf( asked + QStringLiteral("if( darkFrameAtDefer == DynamicLookAssistSampler::RawRead::unknownDarkFrame()") );
    const int captured = handler.indexOf( QStringLiteral("if( !known || !captured() ) { ++(*previewsSeen); return; } ") + asked
                                          + QStringLiteral("if( cal.diso_auto_correction != expectedAutoCorrection ) { cancelWait( \"calibration_mode_changed\" );") );
    ASSERT_TRUE( read > 0 && controls > read && captured > controls );
    // Those are all the reasons that the handler takes from what it has read.
    ASSERT_EQ( 3, handler.mid( read ).count( QStringLiteral("cancelWait(") ) );
}

// Read only too. The answer for the private solve is worked out under the lock of the RAW state, with the match it is for, and the bind
// that follows takes one read that has to show that same match.
TEST(LookAssistScene, TheCreditOfThePrivateSolveIsReadUnderTheLockAndBoundToThatMatch)
{
    const QString src = readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") ).simplified();
    ASSERT_EQ( 1, src.count( QStringLiteral("DynamicLookAssistSampler::measuredAsOnScreen(") ) );
    ASSERT_EQ( 1, src.count( QStringLiteral(
        "m_privateLookMeasuredAsOnScreen = false; "
        "DynamicLookAssistSampler::RawRead::whileStill( m_pMlvObject, [&]( const llrawproc_runtime_state_t &state ) { "
        "m_privateLookRawState = state; m_privateLookMeasuredAsOnScreen = m_pMlvObject->llrawproc "
        "&& DynamicLookAssistSampler::measuredAsOnScreen( measuredRaw, *m_pMlvObject->llrawproc ); } );") ) );
    const int bind = src.indexOf( QStringLiteral("void MainWindow::bindPrivateLookToGradeOnScreen() {") );
    ASSERT_TRUE( bind > 0 );
    const QString body = src.mid( bind, src.indexOf( QStringLiteral("void MainWindow::applyLookAssistEntry("), bind ) - bind );
    const int read = body.indexOf( QStringLiteral(
        "DynamicLookAssistSampler::RawRead raw; if( !raw.takeUnchanged( m_pMlvObject, m_privateLookRawState ) ) return; "
        "const DynamicLookAssistSampler::RawRead::Use use( raw );") );
    const int controls = body.indexOf( QStringLiteral("captureReceiptControls( &shown );") );
    const int grade = body.indexOf( QStringLiteral("const QByteArray grade = dynamicSamplingGrade( &cal );") );
    ASSERT_TRUE( read > 0 && controls > read && grade > controls );
}

// A grade that depends on the mode has landed, from a measurement or from the cache. One control is then set to another value. That is an
// edit whatever the control is, so a click on Dynamic makes no new grade and the value stays. With nothing edited the grade is made again.
TEST(LookAssistScene, EveryControlThatTheBaselinePutsBackCountsAsAnEditOfTheGrade)
{
    using namespace look_assist_lifecycle;
    using Controls = QVector<int>;   // exposure, contrast, pivot, temperature, tint, vibrance, shadows, highlights, chroma smoothing
    const Controls baseline{ 0, 0, 50, 6000, 0, 0, 0, 0, 0 };
    const auto state = []( const Controls &c ) { return gradeControls( c[0], c[1], c[2], c[3], c[4], c[5], c[6], c[7], c[8] ); };
    for( const Controls &grade : { Controls{ 40, 12, 55, 5400, -3, 10, 15, -20, 0 }, Controls{ 40, 12, 55, 5400, -3, 10, 15, -20, 1 } } )
        for( const bool cached : { false, true } )
            for( int edited = -1; edited < baseline.size(); ++edited )
            {
                Controls window = baseline;
                const Controls entry = grade;   // the cache holds the values that landed the first time
                for( int k = 0; k < window.size(); ++k ) window[k] = cached ? entry[k] : grade[k];
                const QString landed = state( window );
                if( edited == 8 ) window[8] = 3;   // 5x5
                else if( edited >= 0 ) window[edited] += 7;
                const Controls chosen = window;
                const bool regrades = dynamicClickRegrades( true, false, landed, state( window ) );
                if( regrades ) window = baseline;   // what the handler does first
                ASSERT_EQ( edited < 0, regrades );
                if( edited >= 0 ) ASSERT_TRUE( window == chosen );
                ASSERT_TRUE( dynamicClickRegrades( true, true, landed, state( window ) ) );        // one that is still being made
                ASSERT_FALSE( dynamicClickRegrades( false, true, landed, state( window ) ) );      // Look Assist is off
                ASSERT_FALSE( dynamicClickRegrades( true, false, QString(), state( window ) ) );   // the grade does not depend on the mode
            }
    ASSERT_TRUE( state( { 1, 11, 0, 0, 0, 0, 0, 0, 0 } ) != state( { 11, 1, 0, 0, 0, 0, 0, 0, 0 } ) );

    // Read only, because the window cannot be run here. Each control that the restore writes is in that state. The two RAW levels go back
    // only while no user owns them, and the curve has its own rule.
    const QString src = readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") ).simplified();
    const auto between = [&]( const char *from, const char *to ) {
        const int begin = src.indexOf( QString::fromLatin1( from ) );
        const int end = src.indexOf( QString::fromLatin1( to ), begin + 1 );
        ASSERT_TRUE( begin > 0 && end > begin );
        return src.mid( begin, end - begin );
    };
    const QString restore = between( "void MainWindow::restoreLookAssistBaseline( ReceiptSettings *receipt )", "void MainWindow::restoreLookAssistBaselineGradationCurve(" );
    const QString compared = between( "QString MainWindow::lookAssistSliderState() const", "void MainWindow::storeLookAssistAnalysisCache(" );
    int written = 0;
    QRegularExpressionMatchIterator writes = QRegularExpression( QStringLiteral(
        "(if\\( !owned\\.(?:black|white) \\) )?receipt->set(\\w+)\\( (?:qBound\\( 0, )?receipt->lookAssistBaseline(\\w+)\\(\\)") ).globalMatch( restore );
    while( writes.hasNext() )
    {
        const QRegularExpressionMatch write = writes.next();
        const QString name = write.captured( 2 );
        ++written;
        ASSERT_TRUE( name == write.captured( 3 ) );
        if( name == QStringLiteral("RawBlack") || name == QStringLiteral("RawWhite") ) ASSERT_FALSE( write.captured( 1 ).isEmpty() );
        else if( name == QStringLiteral("ChromaSmooth") ) ASSERT_TRUE( compared.contains( QStringLiteral("toolButtonChromaSmoothCurrentIndex()") ) );
        else ASSERT_TRUE( compared.contains( QStringLiteral("ui->horizontalSlider%1->value()").arg( name ) ) );
    }
    ASSERT_EQ( 11, written );
    ASSERT_EQ( restore.count( QStringLiteral("receipt->set") ), written + restore.count( QStringLiteral("receipt->setLookAssist") ) );
    ASSERT_TRUE( compared.contains( QStringLiteral(
        "return look_assist_lifecycle::gradeControls( ui->horizontalSliderExposure->value(), ui->horizontalSliderContrast->value(), "
        "ui->horizontalSliderPivot->value(), ui->horizontalSliderTemperature->value(), ui->horizontalSliderTint->value(), "
        "ui->horizontalSliderVibrance->value(), ui->horizontalSliderShadows->value(), ui->horizontalSliderHighlights->value(), "
        "toolButtonChromaSmoothCurrentIndex() ); }") ) );
    // Both ways in which a grade lands keep that state, and the click compares it.
    for( const char *use : { "m_lookAssistDependsOnDynamic.insert( receipt, m_lastLookAssistDependsOnDynamic ? lookAssistSliderState() : QString() );",
                             "m_lookAssistDependsOnDynamic.insert( receipt, cached.dependsOnDynamic ? lookAssistSliderState() : QString() );",
                             "look_assist_lifecycle::dynamicClickRegrades( ACTIVE_RECEIPT->lookAssistEnabled(), m_lookAssistAsyncTarget == ACTIVE_RECEIPT, "
                             "m_lookAssistDependsOnDynamic.value( ACTIVE_RECEIPT ), lookAssistSliderState() );" } )
        ASSERT_EQ( 1, src.count( QString::fromLatin1( use ) ) );
    // Chroma smoothing that is chosen after such a click, before its new grade is there, ends that grade as a slider does. Only such a grade.
    ASSERT_EQ( 1, src.count( QStringLiteral(
        "&& ACTIVE_RECEIPT == m_dynamicRegradeReceipt && ACTIVE_RECEIPT->lookAssistRegradePending() ) "
        "invalidateLookAssistAsyncOnManualEdit( \"chroma_smooth\" ); drainLookAssistWorkers( \"chroma_smooth_edit\" );") ) );
    ASSERT_EQ( 1, src.count( QStringLiteral( "m_dynamicRegradeReceipt = m_lookToggleRenderIdle ? ACTIVE_RECEIPT : nullptr;" ) ) );
}

// The time of an automated start ends between two measurements after the look. The merge base left the first one and its flag in place,
// and the safety step reads them. With Dynamic off that is what happens; a render that ran and failed clears them in both modes.
TEST(LookAssistScene, AMeasurementRefusedAtTheDeadlineKeepsTheEarlierOneWithDynamicOff)
{
    using namespace look_assist_lifecycle;
    LookAssistStats first, second;
    first.median = 61.0;
    first.visibleSamples = 200;
    second.median = 72.0;
    second.visibleSamples = 150;
    for( const bool dynamicLook : { false, true } )
        for( const PostRender next : { PostRender::Refused, PostRender::Failed, PostRender::Done } )
        {
            LookAssistStats stats;
            bool rendered = false;
            ASSERT_TRUE( takePostMeasurement( PostRender::Done, dynamicLook, first, &stats, &rendered ) );
            ASSERT_TRUE( rendered && stats.median == 61.0 && stats.visibleSamples == 200 );
            ASSERT_EQ( next == PostRender::Done,
                       takePostMeasurement( next, dynamicLook, next == PostRender::Done ? second : LookAssistStats(), &stats, &rendered ) );
            const bool kept = next == PostRender::Refused && !dynamicLook;
            ASSERT_EQ( kept || next == PostRender::Done, rendered );
            ASSERT_EQ( kept ? 200 : next == PostRender::Done ? 150 : LookAssistStats().visibleSamples, stats.visibleSamples );
            ASSERT_EQ( kept ? 61 : next == PostRender::Done ? 72 : int( LookAssistStats().median ), int( stats.median ) );
        }
    const QString src = readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") ).simplified();
    ASSERT_EQ( 1, src.count( QStringLiteral(
        "LookAssistStats fresh; measurePostLook( 0, 0, &fresh ); "
        "return look_assist_lifecycle::takePostMeasurement( postRender, preset.dynamicLook, fresh, &postColorStats, &lastPostRendered ) "
        "&& postColorStats.median > 0.0") ) );
    ASSERT_EQ( 1, src.count( QStringLiteral("look_assist_lifecycle::takePostMeasurement( postRender, preset.dynamicLook, fresh, &postColorStats, &lastPostRendered )") ) );
    ASSERT_EQ( 1, src.count( QStringLiteral("} ) ) return false; postRender = PostRender::Failed; if( !postRendered ) return false;") ) );
}

// A click that makes a grade again puts the baseline on the sliders first. A session saved before the new grade lands reads as not
// graded, with those sliders as its baseline. At any other moment the file holds the receipt as it is.
TEST(LookAssistScene, ASessionSavedDuringARegradeOpensAsNotGradedYet)
{
    // The elements of a session file that this can touch, by the rules of the window's writer, and the reader of batch.
    const auto written = []( ReceiptSettings r ) {
        QString xml = QStringLiteral("<receipt version=\"4\">\n");
        const auto add = [&]( const char *name, const QString &value ) {
            xml += QStringLiteral("<%1>%2</%1>\n").arg( QString::fromLatin1( name ), value );
        };
        add( "exposure", QString::number( r.exposure() ) );
        add( "contrast", QString::number( r.contrast() ) );
        add( "pivot", QString::number( r.pivot() ) );
        add( "temperature", QString::number( r.temperature() ) );
        add( "tint", QString::number( r.tint() ) );
        add( "vibrance", QString::number( r.vibrance() ) );
        add( "shadows", QString::number( r.shadows() ) );
        add( "highlights", QString::number( r.highlights() ) );
        add( "lookAssistEnabled", QString::number( r.lookAssistEnabled() ) );
        if( look_assist_lifecycle::shouldWriteLookAssistFlavorElement( r.lookAssistFlavor(), r.lookAssistBaselineValid() ) )
            add( "lookAssistFlavor", r.lookAssistFlavor() );
        if( r.lookAssistDynamic() ) add( "lookAssistDynamic", QStringLiteral("1") );
        add( "lookAssistBaselineValid", QString::number( r.lookAssistBaselineValid() ) );
        add( "lookAssistBaselineExposure", QString::number( r.lookAssistBaselineExposure() ) );
        add( "lookAssistBaselineTemperature", QString::number( r.lookAssistBaselineTemperature() ) );
        if( !r.lookAssistBaselineGradationCurve().isEmpty() )
            add( "lookAssistBaselineGradationCurve", r.lookAssistBaselineGradationCurve() );
        add( "chromaSmooth", QString::number( r.chromaSmooth() ) );
        add( "rawBlack", QString::number( r.rawBlack() ) );
        add( "rawWhite", QString::number( r.rawWhite() ) );
        return xml + QStringLiteral("</receipt>\n");
    };
    const auto saved = [&]( ReceiptSettings r ) {
        return written( look_assist_lifecycle::sessionReceipt( r, rawlevels::levelsOwnership( &r ) ) );
    };
    // The moment after the click: the baseline is on the sliders and the new grade has not landed.
    const auto clicked = []( const QString &flavor, bool dynamic ) {
        ReceiptSettings r;
        r.setExposure( 31 );          r.setLookAssistBaselineExposure( 31 );
        r.setContrast( 5 );           r.setLookAssistBaselineContrast( 5 );
        r.setPivot( 61 );             r.setLookAssistBaselinePivot( 61 );
        r.setTemperature( 5400 );     r.setLookAssistBaselineTemperature( 5400 );
        r.setTint( 3 );               r.setLookAssistBaselineTint( 3 );
        r.setVibrance( 7 );           r.setLookAssistBaselineVibrance( 7 );
        r.setShadows( 11 );           r.setLookAssistBaselineShadows( 11 );
        r.setHighlights( -9 );        r.setLookAssistBaselineHighlights( -9 );
        r.setRawBlack( 20480 );       r.setLookAssistBaselineRawBlack( 20480 );
        r.setRawWhite( 15000 );       r.setLookAssistBaselineRawWhite( 15000 );
        r.setChromaSmooth( 1 );       r.setLookAssistBaselineChromaSmooth( 1 );
        r.setLookAssistEnabled( true );
        r.setLookAssistFlavor( flavor );
        r.setLookAssistDynamic( dynamic );
        r.setLookAssistBaselineValid( true );
        r.setLookAssistGradeLanded( false );
        r.setLookAssistRegradePending( true );
        return r;
    };
    QTemporaryDir dir;
    ASSERT_TRUE( dir.isValid() );
    int files = 0;
    for( const QString &flavor : { QStringLiteral("classic"), QStringLiteral("cinematic") } )
        for( const bool dynamic : { false, true } )
        {
            const QString path = dir.filePath( QStringLiteral("saved-%1.marxml").arg( ++files ) );
            QFile file( path );
            ASSERT_TRUE( file.open( QIODevice::WriteOnly ) );
            file.write( saved( clicked( flavor, dynamic ) ).toUtf8() );
            file.close();
            ReceiptSettings read;
            QString error;
            ASSERT_TRUE( ReceiptLoader::loadFromFile( path, &read, &error ) );
            ASSERT_TRUE( read.lookAssistEnabled() );
            // The window's reader calls a grade landed when both are true (pinned below).
            ASSERT_FALSE( read.lookAssistEnabled() && read.lookAssistBaselineValid() );
            // What the open path makes the baseline of such a file: the sliders, which are the baseline of before the click.
            ASSERT_TRUE( read.exposure() == 31 && read.contrast() == 5 && read.pivot() == 61 && read.temperature() == 5400
                         && read.tint() == 3 && read.vibrance() == 7 && read.shadows() == 11 && read.highlights() == -9
                         && read.rawBlack() == 20480 && read.rawWhite() == 15000 && read.chromaSmooth() == 1 );
            ASSERT_EQ( flavor.toStdString(), read.lookAssistFlavor().toStdString() );
            ASSERT_EQ( dynamic, read.lookAssistDynamic() );

            // Opened and saved again and again before a grade lands: the open makes the sliders the baseline, and every file still
            // says that there is no grade.
            const auto opened = []( ReceiptSettings r ) {   // what the window does with it: the reader, then the baseline
                r.setLookAssistGradeLanded( r.lookAssistEnabled() && r.lookAssistBaselineValid() );
                if( !r.lookAssistBaselineValid() )
                {
                    r.setLookAssistBaselineExposure( r.exposure() );
                    r.setLookAssistBaselineContrast( r.contrast() );
                    r.setLookAssistBaselinePivot( r.pivot() );
                    r.setLookAssistBaselineTemperature( r.temperature() );
                    r.setLookAssistBaselineTint( r.tint() );
                    r.setLookAssistBaselineVibrance( r.vibrance() );
                    r.setLookAssistBaselineShadows( r.shadows() );
                    r.setLookAssistBaselineHighlights( r.highlights() );
                    r.setLookAssistBaselineRawBlack( r.rawBlack() );
                    r.setLookAssistBaselineRawWhite( r.rawWhite() );
                    r.setLookAssistBaselineChromaSmooth( r.chromaSmooth() );
                    look_assist_lifecycle::baselineCaptured( r );
                }
                return r;
            };
            const auto savedAndRead = [&]( const ReceiptSettings &r ) {
                const QString next = dir.filePath( QStringLiteral("saved-%1.marxml").arg( ++files ) );
                QFile out( next );
                ASSERT_TRUE( out.open( QIODevice::WriteOnly ) );
                out.write( saved( r ).toUtf8() );
                out.close();
                ReceiptSettings back;
                QString why;
                ASSERT_TRUE( ReceiptLoader::loadFromFile( next, &back, &why ) );
                return back;
            };
            ReceiptSettings session = opened( read );
            for( int cycle = 0; cycle < 3; ++cycle )
            {
                ASSERT_TRUE( session.lookAssistBaselineValid() && !session.lookAssistGradeLanded() && session.lookAssistRegradePending() );
                ASSERT_FALSE( savedAndRead( session ).lookAssistBaselineValid() );   // and a second save of the same session
                ReceiptSettings again = savedAndRead( session );
                ASSERT_FALSE( again.lookAssistBaselineValid() );
                ASSERT_TRUE( again.exposure() == 31 && again.temperature() == 5400 );
                session = opened( again );
            }
            // The user takes it over: the file holds the sliders and their baseline, as they are.
            ReceiptSettings edited = session;
            edited.setExposure( 44 );
            ASSERT_TRUE( saved( edited ) == written( edited ) );
            ASSERT_TRUE( savedAndRead( edited ).lookAssistBaselineValid() );
            // The grade lands, here one that equals its baseline: the mark is gone, and so it is in the next session.
            session.setLookAssistGradeLanded( true );
            ASSERT_FALSE( session.lookAssistRegradePending() );
            ASSERT_TRUE( savedAndRead( session ).lookAssistBaselineValid() );
            session = opened( savedAndRead( session ) );
            ASSERT_TRUE( session.lookAssistGradeLanded() && !session.lookAssistRegradePending() );
            ASSERT_TRUE( savedAndRead( session ).lookAssistBaselineValid() );
        }

    // Every other moment: the same bytes as the receipt itself.
    const auto same = [&]( const std::function<void( ReceiptSettings & )> &then ) {
        ReceiptSettings r = clicked( QStringLiteral("classic"), true );
        then( r );
        return saved( r ) == written( r );
    };
    ASSERT_FALSE( same( []( ReceiptSettings & ) {} ) );
    ASSERT_TRUE( same( []( ReceiptSettings &r ) { r.setExposure( 60 ); r.setLookAssistGradeLanded( true ); } ) );
    ASSERT_TRUE( same( []( ReceiptSettings &r ) { r.setLookAssistGradeLanded( true ); } ) );   // a grade that is the baseline
    ASSERT_TRUE( same( []( ReceiptSettings &r ) { r.setExposure( 60 ); r.setLookAssistGradeLanded( true ); r.setTint( 9 ); } ) );
    ASSERT_TRUE( same( []( ReceiptSettings &r ) { r.setLookAssistEnabled( false ); } ) );
    ASSERT_TRUE( same( []( ReceiptSettings &r ) { r.setLookAssistRegradePending( false ); } ) );   // a graded clip, just opened
    ASSERT_TRUE( same( []( ReceiptSettings &r ) { r.setLookAssistBaselineValid( false ); } ) );
    ASSERT_TRUE( same( []( ReceiptSettings &r ) { r.setLookAssistBaselineGradationCurve( QStringLiteral("0;0;1;1;") ); } ) );
    // A slider moved while the grade is being made: the user's, whichever it is.
    ASSERT_TRUE( same( []( ReceiptSettings &r ) { r.setExposure( 32 ); } ) );
    ASSERT_TRUE( same( []( ReceiptSettings &r ) { r.setContrast( 6 ); } ) );
    ASSERT_TRUE( same( []( ReceiptSettings &r ) { r.setPivot( 62 ); } ) );
    ASSERT_TRUE( same( []( ReceiptSettings &r ) { r.setTemperature( 5401 ); } ) );
    ASSERT_TRUE( same( []( ReceiptSettings &r ) { r.setTint( 4 ); } ) );
    ASSERT_TRUE( same( []( ReceiptSettings &r ) { r.setVibrance( 8 ); } ) );
    ASSERT_TRUE( same( []( ReceiptSettings &r ) { r.setShadows( 12 ); } ) );
    ASSERT_TRUE( same( []( ReceiptSettings &r ) { r.setHighlights( -8 ); } ) );
    ASSERT_TRUE( same( []( ReceiptSettings &r ) { r.setChromaSmooth( 2 ); } ) );
    ASSERT_TRUE( same( []( ReceiptSettings &r ) { r.setRawBlack( 20490 ); } ) );
    ASSERT_TRUE( same( []( ReceiptSettings &r ) { r.setRawWhite( 15001 ); } ) );
    // Levels that the user decided are not put back by the click, so they say nothing about it.
    ASSERT_FALSE( same( []( ReceiptSettings &r ) { r.setRawLevelsSource( 2 ); r.setRawBlack( 20490 ); r.setRawWhite( 15001 ); } ) );

    // Read only, because the window cannot be run here: only the session writer asks, and every such click passes the one line that marks.
    const QString src = readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") ).simplified();
    const int from = src.indexOf( QStringLiteral("void MainWindow::saveSession(QString fileName)") );
    const int to = src.indexOf( QStringLiteral("void MainWindow::resetReceiptWithDefault("), from );
    ASSERT_TRUE( from > 0 && to > from );
    const QString save = src.mid( from, to - from );
    ASSERT_TRUE( save.contains( QStringLiteral(
        "ReceiptSettings saved = look_assist_lifecycle::sessionReceipt( *GET_RECEIPT(i), rawlevels::levelsOwnership( GET_RECEIPT(i) ) ); "
        "writeXmlElementsToFile( &xmlWriter, &saved );") ) );
    ASSERT_EQ( 1, src.count( QStringLiteral("look_assist_lifecycle::sessionReceipt(") ) );
    ASSERT_EQ( 1, src.count( QStringLiteral("setLookAssistRegradePending(") ) );
    ASSERT_EQ( 1, src.count( QStringLiteral(
        "if( !checked ) ACTIVE_RECEIPT->setLookAssistGradeLanded( false ); ACTIVE_RECEIPT->setLookAssistRegradePending( checked );") ) );
    ASSERT_EQ( 1, src.count( QStringLiteral(
        "receipt->setLookAssistGradeLanded( receipt->lookAssistEnabled() && receipt->lookAssistBaselineValid() );") ) );
    // Every baseline that the window takes from the sliders is marked, also the one of a file that holds none.
    ASSERT_EQ( 1, src.count( QStringLiteral("look_assist_lifecycle::baselineCaptured( *receipt ); } void MainWindow::restoreLookAssistBaseline(") ) );
    ASSERT_EQ( 0, src.count( QStringLiteral("setLookAssistBaselineValid( true )") ) );
    ASSERT_EQ( 1, src.count( QStringLiteral(
        "if( receipt->lookAssistBaselineValid() ) { restoreLookAssistBaseline( receipt ); } else {") ) );
}

// The Dual ISO calibration resets, with Dynamic off, against the rules of the merge base written out here. A negative method is the
// normal state after an automatic matching, and also after a hand-set EV or black delta: the values next to it are the user's.
TEST(LookAssistScene, DualIsoResetsWithDynamicOffAreThoseOfTheMergeBase)
{
    struct Raw
    {
        int diso_auto_correction;
        double diso_ev_correction;
        int diso_black_delta;
        bool operator==( const Raw &o ) const
        {
            return diso_auto_correction == o.diso_auto_correction && diso_ev_correction == o.diso_ev_correction
                && diso_black_delta == o.diso_black_delta;
        }
    };
    int points = 0, unchanged = 0, dynamicDiffers = 0;
    for( int method = -3; method <= 3; ++method )
        for( const double ev : { 1.0, 0.0, -2.0, -3.0 } )
            for( const int delta : { -1, 0, 7, 40, 64 } )
                for( const bool forced : { false, true } )
                {
                    const Raw start{ method, ev, delta };
                    Raw dark = start, darkBefore = start, pattern = start, patternBefore = start, dynamicDark = start;
                    if( darkBefore.diso_auto_correction > 0 )
                    {
                        darkBefore.diso_auto_correction = -darkBefore.diso_auto_correction;
                        darkBefore.diso_black_delta = -1;
                    }
                    if( forced || patternBefore.diso_auto_correction == 2 ) patternBefore = { -2, 1.0, -1 };
                    dualIsoResetForDarkFrame( dark, false );
                    dualIsoResetForPattern( pattern, forced, false );
                    ASSERT_TRUE( dark == darkBefore );
                    ASSERT_TRUE( pattern == patternBefore );
                    ASSERT_EQ( -method, dualIsoMethodForReset( method, false ) );   // the two sliders
                    dualIsoResetForDarkFrame( dynamicDark, true );
                    dynamicDiffers += !( dynamicDark == dark );
                    unchanged += dark == start && pattern == start;
                    ++points;
                }
    ASSERT_TRUE( points == 280 && unchanged > 50 && dynamicDiffers > 50 );
    // The findings: a measured and a hand-set black delta over a dark frame switched on, and a hand-set pair over another row pattern.
    Raw measured{ -1, -3.0, 7 }, byHand{ -1, -3.0, 40 }, pair{ -2, -2.0, 64 };
    dualIsoResetForDarkFrame( measured, false );
    dualIsoResetForDarkFrame( byHand, false );
    dualIsoResetForPattern( pair, false, false );
    ASSERT_TRUE( measured == ( Raw{ -1, -3.0, 7 } ) && byHand == ( Raw{ -1, -3.0, 40 } ) && pair == ( Raw{ -2, -2.0, 64 } ) );

    // Read only: the four callers and the pattern control hand over the mode of the active receipt, and so does the async target.
    const QString src = readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") ).simplified();
    ASSERT_EQ( 2, src.count( QStringLiteral(
        "dualIsoMethodForReset( m_pMlvObject->llrawproc->diso_auto_correction, activeLookIsDynamic() );") ) );
    ASSERT_EQ( 1, src.count( QStringLiteral("dualIsoResetForDarkFrame( *m_pMlvObject->llrawproc, activeLookIsDynamic() );") ) );
    ASSERT_EQ( 1, src.count( QStringLiteral(
        "m_pMlvObject->llrawproc->diso_validity == DISO_FORCED, activeLookIsDynamic() );") ) );
    ASSERT_EQ( 1, src.count( QStringLiteral(
        "return receipt && receipt->lookAssistEnabled() && receipt->lookAssistDynamic() && !export_receipt::isLookAssistDisabledByEnv();") ) );
    ASSERT_EQ( 1, src.count( QStringLiteral("if( activeLookIsDynamic() ) m_lookAssistAsyncTarget = nullptr;") ) );
}

// A4 again, for the steps that these programs cannot run up to their deadline: the question stands directly before each of them.
TEST(LookAssistScene, EachPreparationStepAsksForItsTimeDirectlyBeforeItStarts)
{
    const QString sampler = readRepoFile( QStringLiteral("platform/qt/DynamicLookAssistSampler.h") ).simplified();
    ASSERT_EQ( 1, sampler.count( QStringLiteral(
        "if( isCancelled() ) { reportExpiry(); return; } "
        "mlvObject_t *privateMlv = openConfiguredClip( task.job, samplerCores, &graded, isCancelled );") ) );
    // The open asks the same question at each read. One that the deadline ended is reported as that, not as a clip that failed.
    ASSERT_EQ( 1, sampler.count( QStringLiteral(
        "if( isCancelled() ) reportExpiry(); else deliver( task, std::move( result ) ); return;") ) );
    const QString process = readRepoFile( QStringLiteral("platform/qt/DynamicLookAssistProcess.h") ).simplified();
    ASSERT_EQ( 1, process.count( QStringLiteral("if (cancelled()) return {}; Leftovers::ofThisThread().tryAgain();") ) );
    ASSERT_EQ( 1, process.count( QStringLiteral(
        "if (cancelled()) return {}; if (!TempFolder::createUnique(tempPath, settingsPath, settingsId, &settingsHandle))") ) );
    ASSERT_EQ( 1, process.count( QStringLiteral(
        "stopped = cancelled(); if (!stopped) { child.start(); stopped = cancelled(); } child.setCreateProcess") ) );
    // A3 of the same review, here because it reads the same file: one progress record for each frame of the schedule, no fewer.
    ASSERT_EQ( 1, process.count( QStringLiteral(
        "if (frames.records() != sampleFrames.size() || !Sampler::validMeasurementCounts(job, measurement.workersStarted,") ) );
    const QString applier = readRepoFile( QStringLiteral("src/batch/ReceiptApplier.cpp") ).simplified();
    ASSERT_EQ( 1, applier.count( QStringLiteral(
        "if( stopped() ) return sample; hasPatchSolve = ( findMlvWhiteBalanceIsolated( workerMlv,") ) );
    ASSERT_EQ( 1, applier.count( QStringLiteral(
        "if( !stopped() && get_area_average_downscale_thumnail_with_processing_cachefree( mlvObject, anchorFrame,") ) );
}

// A1 of the review of dcf2bd72. The window cannot be driven here, so its order is read: an edit that comes while a frame is drawing is
// kept, and reaches the decoder where the player learns that the render has ended, before it can start another one.
TEST(LookAssistScene, APatternChosenDuringARenderReachesTheDecoderWhenThatRenderEnds)
{
    const QString src = readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") ).simplified();
    ASSERT_EQ( 1, src.count( QStringLiteral(
        "m_pendingDualIsoPattern = m_fileLoaded && m_frameStillDrawing ? index : -1; "
        "if( !m_fileLoaded || m_frameStillDrawing ) return; drainLookAssistWorkers( \"dual_iso_pattern_edit\" );") ) );
    ASSERT_EQ( 1, src.count( QStringLiteral(
        "void MainWindow::applyPendingDualIsoPattern() { "
        "if( m_pendingDualIsoPattern < 0 || !m_fileLoaded || m_frameStillDrawing ) return; "
        "const int index = m_pendingDualIsoPattern;") ) );
    ASSERT_EQ( 1, src.count( QStringLiteral(
        "ui->DualIsoPatternComboBox->setCurrentIndex( index ); ui->DualIsoPatternComboBox->blockSignals( false ); "
        "on_DualIsoPatternComboBox_currentIndexChanged( index ); }") ) );
    ASSERT_EQ( 1, src.count( QStringLiteral(
        "m_frameStillDrawing = renderThreadBusyForPlaybackAdvance( currentPlaybackAdvanceTarget() ); applyPendingDualIsoPattern();") ) );
    ASSERT_EQ( 1, src.count( QStringLiteral( "if( !m_exportQueue.empty() ) return; applyPendingDualIsoPattern();") ) );
    // Another receipt has patterns of its own. With Dynamic on, a detected pattern is shown whenever the control shows another one, and
    // a click to on puts it there first: with Dynamic off the control is set as on the merge base.
    const int sliders = src.indexOf( QStringLiteral("void MainWindow::setSliders(ReceiptSettings *receipt, bool paste)") );
    const int cleared = src.indexOf( QStringLiteral("m_pendingDualIsoPattern = -1;"), sliders );
    ASSERT_TRUE( sliders > 0 && cleared > sliders );
    ASSERT_TRUE( cleared < src.indexOf( QStringLiteral(" void MainWindow::"), sliders + 1 ) );
    ASSERT_EQ( 1, src.count( QStringLiteral(
        "if( !dualIsoWidgetCacheHit || ( activeLookIsDynamic() "
        "&& !dualIsoPatternIsLive( ui->DualIsoPatternComboBox->currentIndex(), readyFrame.dualIsoPattern ) ) )") ) );
    ASSERT_EQ( 1, src.count( QStringLiteral(
        "ui->DualIsoPatternComboBox->setCurrentIndex( dualIsoUiPatternIndexFromCorePattern( live.diso_pattern ) ); } "
        "startDynamicLookAssistSamplingForReceipt(") ) );
}

// The thread can be held up anywhere between the start of the wait and the preview. Whatever the hold-up, and whatever part of a
// millisecond each moment falls on, a preview is taken only strictly before the deadline.
TEST(LookAssistScene, ACalibrationPreviewIsTakenOnlyBeforeTheDeadlineWhateverHoldsTheThreadUp)
{
    using namespace look_assist_lifecycle;
    using Clock = std::chrono::steady_clock;
    using Us = std::chrono::microseconds;
    constexpr int bound = 5000;
    const Clock::time_point start = Clock::time_point( std::chrono::hours( 5 ) ) + Us( 317 );
    int taken = 0, late = 0;
    for( const qint64 leftUs : { qint64( 1 ), qint64( 999 ), qint64( 1000 ), qint64( 1001 ), qint64( 100000 ), qint64( 100999 ),
                                 qint64( 4999999 ), qint64( 5000000 ), qint64( 5000001 ), qint64( 180000000 ) } )
    {
        const Clock::time_point deadline = start + Us( leftUs );
        const int waitBound = calibrationWaitBoundMs( bound, deadline, start );
        for( const qint64 stallUs : { qint64( 0 ), qint64( 400 ), qint64( 50000 ), qint64( 200000 ) } )
            for( const qint64 offsetUs : { qint64( -55000 ), qint64( -1001 ), qint64( -1000 ), qint64( -999 ), qint64( -1 ),
                                           qint64( 0 ), qint64( 1 ), qint64( 5000 ) } )
            {
                const Clock::time_point preview = qMax( start + Us( stallUs ), deadline + Us( offsetUs ) );
                bool finished = false;
                if( takeCalibrationPreview( finished, calibrationWaitedMs( start, preview ), waitBound ) )
                {
                    ASSERT_TRUE( preview < deadline && preview < start + std::chrono::milliseconds( bound ) );
                    ++taken;
                }
                else late += preview >= deadline;
            }
    }
    ASSERT_TRUE( taken > 20 && late > 20 );
    // The finding: 100 ms left, 50 ms lost before the first reading, a preview 5 ms after the deadline.
    bool finished = false;
    const int found = calibrationWaitBoundMs( bound, start + std::chrono::milliseconds( 100 ), start );
    ASSERT_FALSE( takeCalibrationPreview( finished, calibrationWaitedMs( start, start + std::chrono::milliseconds( 105 ) ), found ) );
    // Only a preparation that is gone orphans the wait: not editing, which never had a deadline, nor a request that took over.
    constexpr auto none = Clock::time_point::max();
    ASSERT_TRUE( calibrationWaitOrphaned( start, none ) );
    ASSERT_FALSE( calibrationWaitOrphaned( start, start ) );
    ASSERT_FALSE( calibrationWaitOrphaned( start, start + Us( 1 ) ) );
    ASSERT_FALSE( calibrationWaitOrphaned( none, none ) );
    ASSERT_FALSE( calibrationWaitOrphaned( none, start ) );
}

// What a complete measurement of a cut can give: the anchor alone, or keys from its first to its last frame.
TEST(LookAssistScene, AMeasuredCurveReachesBothEndsOfItsCutOrIsItsAnchor)
{
    using look_assist_lifecycle::measuredCurveFitsCut;
    lookassist::LookAssistKeyframeCurve curve;
    ASSERT_FALSE( measuredCurveFitsCut( curve, 0, 90, 30 ) );
    for( int anchor : { 0, 1, 30, 89, 90, 91 } )
    {
        curve.keyframes = { { anchor, 0, 6000, 0 } };
        ASSERT_EQ( anchor == 30, measuredCurveFitsCut( curve, 0, 90, 30 ) );
    }
    for( int first : { 0, 1, 30 } )
        for( int last : { 91, 90, 89, 60 } )
        {
            curve.keyframes = { { first, 0, 6000, 0 }, { 45, 10, 6000, 0 }, { last, 20, 6000, 0 } };
            ASSERT_EQ( first == 0 && last == 90, measuredCurveFitsCut( curve, 0, 90, 30 ) );
        }
    // The curves the builder makes from a full schedule do.
    const lookassist::LookAssistDynamicConfig config;
    const lookassist::LookAssistWhiteBalanceBounds bounds{ 2000, 10000, -100, 100 };
    int constant = 0, dynamic = 0;
    for( int last : { 1, 7, 90, 1441, 90000 } )
        for( int step : { 0, 40, 160 } )
        {
            const lookassist::LookAssistKeyframe anchor{ last / 3, 0, 6000, 0 };
            std::vector<lookassist::LookAssistDynamicSample> samples;
            for( int frame : lookassist::lookAssistDynamicSampleFrames( 0, last, 24.0, config ) )
            {
                lookassist::LookAssistDynamicSample sample;
                sample.frameIndex = frame;
                sample.exposure = frame > last / 2 ? step : 0;
                sample.temperature = 6000;
                sample.valid = true;
                samples.push_back( sample );
            }
            const auto built = lookassist::buildLookAssistKeyframeCurve( samples, anchor, bounds, config );
            ASSERT_TRUE( measuredCurveFitsCut( built, 0, last, anchor.frameIndex ) );
            ++( built.isDynamic() ? dynamic : constant );
        }
    ASSERT_TRUE( constant > 0 && dynamic > 0 );
    // Nor does the builder leave the exposure bound, whatever the samples and the exposure at launch are. One step past it is refused.
    int atBound = 0;
    for( int launch : { -450, -400, -250, 0, 150, 380, 400 } )
        for( int limit : { 0, 1, 190, 200 } )
            for( int reading : { -400, 400 } )
            {
                lookassist::LookAssistDynamicConfig limited;
                limited.maxExposureExcursion = limit;
                std::vector<lookassist::LookAssistDynamicSample> samples;
                for( int frame = 0; frame <= 900; frame += 30 )
                {
                    lookassist::LookAssistDynamicSample sample;
                    sample.frameIndex = frame;
                    sample.exposure = frame ? reading : launch;
                    sample.temperature = 6000;
                    sample.valid = true;
                    samples.push_back( sample );
                }
                auto built = lookassist::buildLookAssistKeyframeCurve( samples, { 0, launch, 6000, 0 }, bounds, limited );
                ASSERT_TRUE( lookassist::lookAssistCurveWithinExcursion( built, launch, limit ) );
                const int centre = qBound( -400, launch, 400 );
                for( int past : { limit, limit + 1 } )
                    for( int side : { -1, 1 } )
                    {
                        built.keyframes.back().exposure = centre + side * past;
                        ASSERT_EQ( past == limit, lookassist::lookAssistCurveWithinExcursion( built, launch, limit ) );
                        ++atBound;
                    }
            }
    ASSERT_EQ( 224, atBound );
}

// The landing: a measured curve has to be one of its cut, and the deadline is read again after the last thing that can wait.
// Reading the grade on screen takes the lock that a render holds. Both lines a replay is judged by name what they belong to.
TEST(LookAssistScene, ALateOrForeignMeasurementIsNotInstalledAndTheReplayLinesNameTheirRequest)
{
    const QString src = readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") ).simplified();
    const int from = src.indexOf( QStringLiteral("result.recordFields() );") );
    const int install = src.indexOf( QStringLiteral("ACTIVE_RECEIPT->setLookAssistKeyframes( deliveredKeys );"), from );
    ASSERT_TRUE( from > 0 && install > from );
    const QString landing = src.mid( from, install - from );
    ASSERT_TRUE( landing.contains( QStringLiteral(
        "|| ( result.allSamplesMeasured && !look_assist_lifecycle::measuredCurveFitsCut( "
        "result.curve, cutIn0, cutOut0, sampledAnchor ) ) "
        // A2 of the review of dcf2bd72: the exposure bound of the request, around its exposure at launch.
        "|| !lookassist::lookAssistCurveWithinExcursion( result.curve, launchExp, sampledExcursion )") ) );
    ASSERT_EQ( 1, src.count( QStringLiteral("const int sampledExcursion = job.config.maxExposureExcursion;") ) );
    ASSERT_TRUE( landing.contains( QStringLiteral(
        "const auto expired = [sampledDeadline]() { return std::chrono::steady_clock::now() >= sampledDeadline; };") ) );
    ASSERT_EQ( 2, landing.count( QStringLiteral("expired()") ) );
    const int grade = landing.indexOf( QStringLiteral("launchGrade != dynamicSamplingGrade()") );
    const int last = landing.indexOf( QStringLiteral(
        "if( expired() ) { logInteractionEvent( QStringLiteral(\"look_assist.dynamic.sample_rejected\"), "
        "QStringLiteral(\"reason=deadline\") ); noteDynamicLookSampleRefused(); "
        "resumeIfWaiting( result.receiptIdentity ); return; }") );
    ASSERT_TRUE( grade > 0 && last > grade );
    ASSERT_TRUE( landing.trimmed().endsWith( QStringLiteral("resumeIfWaiting( result.receiptIdentity ); return; }") ) );

    // The completion names the inputs of its own sample_start.
    const int complete = src.indexOf( QStringLiteral("QStringLiteral(\"look_assist.dynamic.sample_complete\"),"), install );
    ASSERT_TRUE( complete > install );
    ASSERT_TRUE( src.mid( complete, 1600 ).contains( QStringLiteral(
        "open_generation=%14 inputs_sha256=%15\" \" raw_black=%16 raw_white=%17 chroma_smooth=%18\")") ) );
    ASSERT_TRUE( src.mid( complete, 1600 ).contains( QStringLiteral(
        ".arg( m_clipOpenGeneration ) .arg( inputsDigest ) .arg( ui->horizontalSliderRawBlack->value() ) "
        ".arg( ui->horizontalSliderRawWhite->value() ) .arg( toolButtonChromaSmoothCurrentIndex() ) );") ) );
    // Play names the RAW levels on screen, which the visual state row before it must have shown.
    const int play = src.indexOf( QStringLiteral("const auto replayEvidence = ") );
    ASSERT_TRUE( play > 0 );
    const QString evidence = src.mid( play, 1800 );
    ASSERT_TRUE( evidence.contains( QStringLiteral("play_raw_black=%11 play_raw_white=%12 play_chroma=%13\")") ) );
    ASSERT_TRUE( evidence.contains( QStringLiteral(
        ".arg( ui->horizontalSliderRawBlack->value() ) .arg( ui->horizontalSliderRawWhite->value() ) "
        ".arg( toolButtonChromaSmoothCurrentIndex() );") ) );
}

// A RAW edit after the delivery: the proof holds the grade the sample was measured on, and Play needs that same grade.
TEST(LookAssistScene, AGradeEditedAfterTheDeliveryIsNotTheMeasuredOne)
{
    using namespace look_assist_lifecycle;
    const QByteArray launch( 32, 'a' ), edited( 32, 'b' );
    ASSERT_TRUE( compareSampledGrade( launch, launch, false ) == SampledGrade::Same );
    ASSERT_TRUE( compareSampledGrade( launch, edited, false ) == SampledGrade::Changed );
    ASSERT_TRUE( compareSampledGrade( launch, edited, true ) == SampledGrade::Unknown );
    ASSERT_TRUE( compareSampledGrade( launch, launch, true ) == SampledGrade::Unknown );
    ASSERT_TRUE( compareSampledGrade( launch, QByteArray(), false ) == SampledGrade::Unknown );
    ASSERT_TRUE( compareSampledGrade( QByteArray(), QByteArray(), false ) == SampledGrade::Unknown );
    ASSERT_TRUE( compareSampledGrade( QByteArray(), launch, false ) == SampledGrade::Unknown );

    // One key: the sliders are the look. Several keys: the keys are, and the proof compares those already.
    const QByteArray constant = sampledGrade( launch, 1, 40, 5600, -3 );
    ASSERT_TRUE( constant == sampledGrade( launch, 1, 40, 5600, -3 ) );
    ASSERT_FALSE( constant == sampledGrade( launch, 1, 41, 5600, -3 ) );
    ASSERT_FALSE( constant == sampledGrade( launch, 1, 40, 5610, -3 ) );
    ASSERT_FALSE( constant == sampledGrade( launch, 1, 40, 5600, -2 ) );
    ASSERT_FALSE( constant == sampledGrade( edited, 1, 40, 5600, -3 ) );
    ASSERT_TRUE( sampledGrade( launch, 2, 41, 5600, -3 ) == launch );
    ASSERT_TRUE( sampledGrade( QByteArray(), 1, 40, 5600, -3 ).isEmpty() );

    // The gate: an edited grade is refused at once, unless something else is still working on the look.
    const auto stateFor = []( bool changed, bool landed, bool sampling, bool fallback )
    {
        AutomatedLook look;
        look.enabled = look.needsCurve = true;
        look.gradeLanded = landed;
        look.safetyFallback = fallback;
        look.curveApplied = !changed;
        look.gradeChanged = changed;
        look.setDynamicWork( sampling, false, 0, 9 );
        return look;
    };
    ASSERT_TRUE( stateFor( false, true, false, false ).ready() );
    const auto refused = stateFor( true, true, false, false );
    ASSERT_FALSE( refused.ready() );
    ASSERT_EQ( std::string( "LOOK_ASSIST_FAILED" ), std::string( refused.refusal( true, 0, false ) ) );
    ASSERT_FALSE( stateFor( true, true, true, false ).failed );    // a new sample is on its way
    ASSERT_FALSE( stateFor( true, false, false, false ).failed );  // the look is landing again
    ASSERT_TRUE( stateFor( true, true, false, true ).ready() );    // no curve is needed

    const QString src = readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") ).simplified();
    ASSERT_TRUE( src.contains( QStringLiteral("sampledAnchor, measuredKeys, acceptedDeliveredKeys, "
        "look_assist_lifecycle::sampledGrade( launchGrade, landedCurve.keyframes.size(),") ) );
    ASSERT_TRUE( src.contains( QStringLiteral(
        "return measuredLookCurveGrade( curve ) == look_assist_lifecycle::SampledGrade::Same; }") ) );
    ASSERT_TRUE( src.contains( QStringLiteral(
        "return look_assist_lifecycle::compareSampledGrade( m_completedLookSample.grade,") ) );
    // The external dark frame is part of the grade by its content, and the sampler gets the one on screen to compare.
    const int grade = src.indexOf( QStringLiteral("QByteArray MainWindow::dynamicSamplingGrade(") );
    const int replay = src.indexOf( QStringLiteral("QString MainWindow::dynamicReplayBinding("), grade );
    ASSERT_TRUE( grade > 0 && replay > grade );
    ASSERT_TRUE( src.mid( grade, replay - grade ).contains( QStringLiteral(
        "writer.writeAttribute( QStringLiteral(\"darkFrame\"), QString::fromLatin1( "
        "DynamicLookAssistSampler::darkFrameId( m_pMlvObject ) ) );") ) );
    ASSERT_TRUE( src.contains( QStringLiteral(
        "job.checkDarkFrame = true; job.liveDarkFrame = DynamicLookAssistSampler::darkFrameId( m_pMlvObject ); "
        "job.rawStateMatches = rawMatches && !job.liveDarkFrame.isEmpty(); }") ) );
    // The sampler also gets the clip on screen, to refuse a private open that reads another index.
    ASSERT_TRUE( src.contains( QStringLiteral(
        "if( job.requireSourceIdentity ) job.openClip = "
        "std::make_shared<const DynamicLookAssistSampler::ClipCopy>( *m_pMlvObject );") ) );
    const int state = src.indexOf( QStringLiteral("AutomatedLook MainWindow::automatedLookState()") );
    const int changed = src.indexOf( QStringLiteral("look.gradeChanged ="), state );
    ASSERT_TRUE( state > 0 && changed > state && changed < src.indexOf( QStringLiteral("look.setDynamicWork("), state ) );
}

TEST(LookAssistScene, AutomatedLookChargesSetupAndRemeasuresAfterEachPump)
{
    using namespace look_assist_lifecycle;
    ASSERT_EQ( 20, automatedLookSlice( 0, 20 ) );
    ASSERT_EQ( 2, automatedLookSlice( 179998, 20 ) );
    ASSERT_EQ( 2, automatedLookSlice( 179998, 5 ) );
    ASSERT_EQ( 0, automatedLookSlice( 180000, 5 ) );
    ASSERT_EQ( 0, automatedLookSlice( 209998, 5 ) );
    ASSERT_EQ( 0, automatedLookSlice( -1, 5 ) );
    AutomatedLook ready;
    ready.enabled = ready.gradeLanded = true;
    ASSERT_TRUE( ready.refusal( true, 179999, false ) == nullptr );
    ASSERT_TRUE( ready.refusal( true, 180000, false ) != nullptr );
    ASSERT_TRUE( ready.refusal( true, 209998, false ) != nullptr );
}

TEST(LookAssistScene, SessionSmokeOwnsOnlyTheAutomaticStartOnTheSameVisit)
{
    using namespace look_assist_lifecycle;
    SessionPlayOrigin origin;
    LookTarget visit{ 3, &origin, true, true };
    origin.started();
    ASSERT_FALSE( origin.ownsNext( visit ) );
    const auto before = origin.starts;
    origin.started();
    origin.confirmNext( before, visit, true );
    ASSERT_TRUE( origin.ownsNext( visit ) );
    ASSERT_FALSE( origin.ownsNext( {4, &origin, true, true} ) );
    origin.started();
    ASSERT_FALSE( origin.ownsNext( visit ) );
    origin.confirmNext( before, visit, true );
    ASSERT_FALSE( origin.ownsNext( visit ) );
    origin.confirmNext( origin.starts - 1, visit, false );
    ASSERT_FALSE( origin.ownsNext( visit ) );
}

TEST(LookAssistScene, EmptyAndPartialReadingsCannotProveAConstantLook)
{
    using namespace lookassist;
    using namespace look_assist_lifecycle;
    const LookAssistKeyframe anchor{ 1, 0, 5600, 0 };
    const auto frames = lookAssistDynamicSampleFrames( 0, 599, 24.0, {} );
    ASSERT_TRUE( frames.size() > 2 );
    std::vector<LookAssistDynamicSample> readings;
    for( int frame : frames ) readings.push_back( {frame, false, 0, 5600, 0} );
    const auto fallback = buildLookAssistKeyframeCurve( {}, anchor, {} );
    ASSERT_EQ( 1u, fallback.keyframes.size() );
    auto eligible = [&]() {
        const bool measured = measuredLookAssistCut( 96, anchor.frameIndex, frames, readings );
        return constantSampleForCut( fallback, 600, 0, 599, measured ? anchor.frameIndex : -1 );
    };
    ASSERT_FALSE( eligible() );
    readings.front().valid = true;
    ASSERT_FALSE( eligible() );
    for( auto &reading : readings ) reading.valid = true;
    ASSERT_TRUE( eligible() );
    ASSERT_FALSE( usableLookAssistExposure( 0 ) );
    ASSERT_FALSE( usableLookAssistExposure( 1 ) );
    ASSERT_TRUE( usableLookAssistExposure( 2 ) );
    ASSERT_EQ( 123, lookAssistExposureForTarget( 1, 96, 123 ) );
    readings[1].exposureFallback = !usableLookAssistExposure( 1 );
    ASSERT_TRUE( readings[1].valid );
    ASSERT_FALSE( eligible() );
    readings.back().exposure = 200;
    ASSERT_FALSE( measuredLookAssistCut( 96, 1, frames, readings ) );
    readings[1].exposureFallback = false;
    ASSERT_TRUE( measuredLookAssistCut( 96, 1, frames, readings ) );
    ASSERT_FALSE( measuredLookAssistCut( 0, 1, frames, readings ) );
    ASSERT_FALSE( measuredLookAssistCut( 96, 1, {1}, {{1, true}} ) );
    ASSERT_FALSE( measuredLookAssistCut( 96, 1, {1, 1}, {{1, true}, {1, true}} ) );
    readings.back().frameIndex = 1;
    ASSERT_FALSE( eligible() );
}

TEST(LookAssistScene, OnlyCurrentSamplerCanCompleteAConstantLookForAutoNext)
{
    using namespace look_assist_lifecycle;
    const std::vector<lookassist::LookAssistDynamicSample> samples = {
        {10, true, 0, 5600, 0}, {25, true, 0, 5600, 0}, {40, true, 0, 5600, 0}
    };
    auto curve = lookassist::buildLookAssistKeyframeCurve( samples, {25, 0, 5600, 0}, {} );
    ASSERT_EQ( 1u, curve.keyframes.size() );
    ASSERT_FALSE( curveSpansCut( curve, 100, 10, 40 ) );
    ASSERT_TRUE( constantSampleForCut( curve, 100, 10, 40, 25 ) );
    ASSERT_FALSE( constantSampleForCut( curve, 100, 10, 40, 24 ) );
    ASSERT_FALSE( constantSampleForCut( curve, 100, 26, 40, 25 ) );
    const LookTarget target{ 7, &curve, true, true };
    CompletedLookSample proof;
    ASSERT_FALSE( proof.matches( target, 11, curve, 100, 10, 40 ) );
    proof = { target, 11, 10, 40, 25, curve.serialize(), QString() };
    ASSERT_FALSE( proof.matches( target, 12, curve, 100, 10, 40 ) );
    ASSERT_FALSE( proof.matches( target, 11, curve, 100, 11, 40 ) );
    ASSERT_FALSE( proof.matches( {8, &curve, true, true}, 11, curve, 100, 10, 40 ) );
    ASSERT_FALSE( proof.matches( {7, &proof, true, true}, 11, curve, 100, 10, 40 ) );
    AutomatedLook look;
    look.enabled = look.gradeLanded = look.needsCurve = true;
    ASSERT_FALSE( look.ready() );
    look.curveApplied = proof.matches( target, 11, curve, 100, 10, 40 );
    look_assist_pump::AnalysisPump pump;
    NextClipAdmission admission;
    int plays = 0;
    admission.complete( pump, admission.begin(), [&]() { return look.ready(); },
                        [&]() { ++plays; }, [&]() { --plays; } );
    ASSERT_EQ( 1, plays );
    ++curve.keyframes.front().exposure;
    ASSERT_FALSE( proof.matches( target, 11, curve, 100, 10, 40 ) );
}

TEST(LookAssistLifecycle, ReloadedMultiKeyEstimateNeedsNewMeasurements)
{
    using namespace look_assist_lifecycle;
    lookassist::LookAssistKeyframeCurve curve;
    ASSERT_TRUE( lookassist::LookAssistKeyframeCurve::parse(
        QStringLiteral("0:0:6000:0;599:-100:6000:0"), &curve ) );
    ASSERT_TRUE( savedCurveFitsClip( curve, 600 ) );
    ASSERT_TRUE( curveSpansCut( curve, 600, 0, 599 ) );
    const LookTarget visit{ 4, &curve, true, true }, reload{ 5, &curve, true, true };
    CompletedLookSample proof;
    ASSERT_FALSE( proof.matches( reload, 9, curve, 600, 0, 599 ) );
    proof = { visit, 9, 0, 599, 0, curve.serialize(), QString() };
    ASSERT_TRUE( proof.matches( visit, 9, curve, 600, 0, 599 ) );
    ASSERT_FALSE( proof.matches( reload, 9, curve, 600, 0, 599 ) );
    ASSERT_FALSE( proof.matches( visit, 10, curve, 600, 0, 599 ) );
    ASSERT_FALSE( proof.matches( visit, 9, curve, 600, 0, 500 ) );
    ++curve.keyframes.back().tint;
    ASSERT_FALSE( proof.matches( visit, 9, curve, 600, 0, 599 ) );
}

TEST(LookAssistScene, KeyframesMustInterpolateInTheEffectiveCut)
{
    using look_assist_lifecycle::curveSpansCut;
    lookassist::LookAssistKeyframeCurve curve;
    curve.keyframes.push_back( {700, 0, 5600, 0} );
    curve.keyframes.push_back( {900, 100, 6500, 10} );
    ASSERT_FALSE( curveSpansCut( curve, 1200, 0, 599 ) );
    ASSERT_FALSE( curveSpansCut( curve, 1200, 0, 700 ) );
    ASSERT_FALSE( curveSpansCut( curve, 1200, 900, 1199 ) );
    ASSERT_FALSE( curveSpansCut( curve, 1200, 750, 750 ) );
    ASSERT_FALSE( curveSpansCut( curve, 1200, -1, 799 ) );
    ASSERT_FALSE( curveSpansCut( curve, 1200, 700, 1200 ) );
    ASSERT_TRUE( curveSpansCut( curve, 1200, 750, 850 ) );
    ASSERT_TRUE( curveSpansCut( curve, 1200, 700, 900 ) );
}

TEST(LookAssistScene, RelinkingShorterClipPreservesEditedExposureRamp)
{
    const QString original = QStringLiteral("0:0:6000:0;119:100:6000:0");
    ReceiptSettings receipt;
    receipt.setLookAssistKeyframes( lookassist::canonicalizeLookAssistKeyframes( original ) );
    lookassist::LookAssistKeyframeCurve curve;
    ASSERT_TRUE( lookassist::LookAssistKeyframeCurve::parse( receipt.lookAssistKeyframes(), &curve ) );
    ASSERT_FALSE( curve.isEmpty() );
    // Frame 119 influences the last visible frame of the 60-frame replacement.
    ASSERT_EQ( 50, curve.evaluate( 59 ).exposure );
    ASSERT_FALSE( look_assist_lifecycle::curveSpansCut( curve, 60, 0, 59 ) );
    const QString serialized = lookassist::canonicalizeLookAssistKeyframes( receipt.lookAssistKeyframes() );
    ASSERT_TRUE( serialized == original );
    lookassist::LookAssistKeyframeCurve reopened;
    ASSERT_TRUE( lookassist::LookAssistKeyframeCurve::parse( serialized, &reopened ) );
    ASSERT_TRUE( reopened.keyframes == curve.keyframes );
}

TEST(LookAssistScene, RelinkingShorterClipCacheHitPreservesManualOffsetEdits)
{
    const QString original = QStringLiteral("0:0:6000:0;119:100:6000:0");
    ReceiptSettings receipt;
    receipt.setLookAssistEnabled( true );
    receipt.setLookAssistDynamic( true );
    receipt.setLookAssistKeyframes( original );

    lookassist::LookAssistAnalysisCache cache;
    lookassist::LookAssistAnalysisCacheEntry entry;
    entry.key.receiptIdentity = &receipt;
    entry.key.clipFileName = QStringLiteral("CLIP_A.MLV");
    entry.key.analysisFrame = 0;
    entry.key.dynamicEnabled = true;
    entry.key.baselineValid = true;
    entry.keyframesSerialized = original;
    cache.insert( entry );

    // Manual exposure (+10), temperature (+150), and tint (-5) offsets on a 60-frame relinked clip.
    lookassist::LookAssistKeyframeCurve edited;
    ASSERT_TRUE( lookassist::LookAssistKeyframeCurve::parse( receipt.lookAssistKeyframes(), &edited ) );
    edited.applyManualOffset( 10, 150, -5 );
    receipt.setLookAssistKeyframes( edited.serialize() );
    ASSERT_EQ( 60, edited.evaluate( 59 ).exposure );
    ASSERT_EQ( 6150, edited.evaluate( 59 ).temperature );
    ASSERT_EQ( -5, edited.evaluate( 59 ).tint );
    ASSERT_TRUE( cache.updateKeyframes( &receipt, receipt.lookAssistKeyframes() ) );

    lookassist::LookAssistAnalysisCacheEntry hit;
    ASSERT_TRUE( cache.lookup( entry.key, &hit ) );
    lookassist::LookAssistKeyframeCurve cachedAfterEdit;
    ASSERT_TRUE( lookassist::LookAssistKeyframeCurve::parse( hit.keyframesSerialized, &cachedAfterEdit ) );
    ASSERT_EQ( 60, cachedAfterEdit.evaluate( 59 ).exposure );
    ASSERT_EQ( 6150, cachedAfterEdit.evaluate( 59 ).temperature );
    ASSERT_EQ( -5, cachedAfterEdit.evaluate( 59 ).tint );

    // MainWindow must keep cache keyframes synced on manual offset and prefer the receipt's
    // reusable curve over any stale cache entry on cache hit.
    const QString src = readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") );
    const int offsetStart = src.indexOf( QStringLiteral("void MainWindow::applyDynamicLookAssistManualOffset(") );
    const int offsetEnd = src.indexOf( QStringLiteral("\nGpuPreviewProcessingConfig MainWindow::"), offsetStart );
    ASSERT_TRUE( offsetStart > 0 && offsetEnd > offsetStart );
    const QString offsetBody = src.mid( offsetStart, offsetEnd - offsetStart );
    const int setKfAt = offsetBody.indexOf( QStringLiteral("ACTIVE_RECEIPT->setLookAssistKeyframes( m_activeDynamicLookCurve.serialize() );") );
    const int syncCacheAt = offsetBody.indexOf( QStringLiteral("m_lookAssistAnalysisCache.updateKeyframes( ACTIVE_RECEIPT, ACTIVE_RECEIPT->lookAssistKeyframes() );") );
    ASSERT_TRUE( setKfAt > 0 && syncCacheAt > setKfAt );

    const int cacheStart = src.indexOf( QStringLiteral("bool MainWindow::tryApplyCachedLookAssist(") );
    const int cacheEnd = src.indexOf( QStringLiteral("\nvoid MainWindow::applyLookAssistFromFrameReady("), cacheStart );
    ASSERT_TRUE( cacheStart > 0 && cacheEnd > cacheStart );
    const QString cacheBody = src.mid( cacheStart, cacheEnd - cacheStart );
    const int receiptReuseAt = cacheBody.indexOf( QStringLiteral("canReuseLookCurve( existingCurve )") );
    const int elseIfAt = cacheBody.indexOf( QStringLiteral("else if("), receiptReuseAt );
    const int cachedReuseAt = cacheBody.indexOf( QStringLiteral("canReuseLookCurve( cachedCurve )") );
    const int cachedOverwriteAt = cacheBody.indexOf( QStringLiteral("receipt->setLookAssistKeyframes( cached.keyframesSerialized );") );
    ASSERT_TRUE( receiptReuseAt > 0 && elseIfAt > receiptReuseAt && cachedReuseAt > elseIfAt && cachedOverwriteAt > cachedReuseAt );
    const QString receiptBranch = cacheBody.mid( receiptReuseAt, elseIfAt - receiptReuseAt );
    ASSERT_TRUE( receiptBranch.contains( QStringLiteral("refreshActiveDynamicLookCurveFromReceipt( receipt );") ) );
    ASSERT_TRUE( receiptBranch.contains( QStringLiteral("m_lookAssistAnalysisCache.updateKeyframes( receipt, receipt->lookAssistKeyframes() );") ) );
    ASSERT_FALSE( receiptBranch.contains( QStringLiteral("cached.keyframesSerialized") ) );
}

TEST(LookAssistScene, AutomatedLookRequiresOrderedKeysInsideTheLoadedClip)
{
    using look_assist_lifecycle::savedCurveFitsClip;
    lookassist::LookAssistKeyframeCurve saved;
    ASSERT_FALSE( savedCurveFitsClip( saved, 600 ) );
    saved.keyframes.push_back( {599, 400, 5600, 0} );
    ASSERT_TRUE( savedCurveFitsClip( saved, 600 ) );
    ASSERT_FALSE( savedCurveFitsClip( saved, 599 ) );
    saved.keyframes.front().frameIndex = 600;
    saved.keyframes.push_back( {601, 400, 5600, 0} );
    ASSERT_FALSE( savedCurveFitsClip( saved, 600 ) );
    ASSERT_TRUE( savedCurveFitsClip( saved, 602 ) );
    using look_assist_lifecycle::applicableDynamicCurve;
    lookassist::LookAssistKeyframeCurve curve;
    ASSERT_FALSE( applicableDynamicCurve( curve, 1200 ) );
    curve.keyframes.push_back( {0, 0, 5600, 0} );
    ASSERT_FALSE( applicableDynamicCurve( curve, 1200 ) );
    curve.keyframes.push_back( {1, 100, 6500, 10} );
    ASSERT_FALSE( applicableDynamicCurve( curve, 1 ) );
    ASSERT_TRUE( applicableDynamicCurve( curve, 2 ) );
    curve.keyframes.back().frameIndex = 1199;
    ASSERT_TRUE( applicableDynamicCurve( curve, 1200 ) );
    curve.keyframes.back().frameIndex = 1200;
    ASSERT_FALSE( applicableDynamicCurve( curve, 1200 ) );
    curve.keyframes.front().frameIndex = 1200;
    curve.keyframes.back().frameIndex = 1201;
    ASSERT_FALSE( applicableDynamicCurve( curve, 1200 ) );
    curve.keyframes.front().frameIndex = curve.keyframes.back().frameIndex = 3;
    ASSERT_FALSE( applicableDynamicCurve( curve, 1200 ) );
    curve.keyframes.front().frameIndex = -1;
    ASSERT_FALSE( applicableDynamicCurve( curve, 1200 ) );
}

TEST(LookAssistScene, AutomatedLookRejectsStaleBaselineAndWarmupAfterSeek)
{
    int frame = 0;
    ASSERT_FALSE( look_assist_lifecycle::pausedBaseline( 240, 0, &frame ) );
    ASSERT_FALSE( look_assist_lifecycle::pausedBaseline( 240, 239, &frame ) );
    ASSERT_EQ( 0, frame );
    ASSERT_TRUE( look_assist_lifecycle::pausedBaseline( 240, 240, &frame ) );
    ASSERT_EQ( 240, frame );
    ASSERT_FALSE( look_assist_lifecycle::pausedBaseline( -1, -1, &frame ) );
    ASSERT_TRUE( look_assist_lifecycle::pausedBaseline( 0, 0, nullptr ) );
}

TEST(LookAssistScene, AutomatedPlayRequiresTheSameVisitAndEffectiveMode)
{
    using look_assist_lifecycle::LookTarget;
    int b = 1, c = 2;
    const LookTarget original{ 7, &b, true, true };
    ASSERT_TRUE( original.matches( original ) );
    ASSERT_FALSE( original.matches( LookTarget{ 9, &b, true, true } ) );
    ASSERT_FALSE( original.matches( LookTarget{ 7, &c, true, true } ) );
    ASSERT_FALSE( original.matches( LookTarget{ 7, &b, false, true } ) );
    ASSERT_FALSE( original.matches( LookTarget{ 7, &b, true, false } ) );
    ASSERT_FALSE( LookTarget().matches( LookTarget() ) );
    const LookTarget disabled{ 7, &b, false, true };
    ASSERT_TRUE( disabled.matches( LookTarget{ 7, &b, false, false } ) );
    lookassist::LookAssistKeyframeCurve single;
    ASSERT_TRUE( lookassist::LookAssistKeyframeCurve::parse( QStringLiteral("0:300:5600:0"), &single ) );
    ASSERT_FALSE( single.isDynamic() );
}

TEST(LookAssistScene, BusyCutRefreshSurvivesTurningDynamicOffBeforeRetry)
{
    using look_assist_lifecycle::LookTarget;
    int receipt = 0, other = 1;
    const LookTarget atCut{ 7, &receipt, true, true };
    const LookTarget afterOff{ 7, &receipt, true, false };
    ASSERT_FALSE( atCut.matches( afterOff ) );
    ASSERT_TRUE( atCut.acceptsCutRefresh( afterOff ) );
    ASSERT_FALSE( atCut.acceptsCutRefresh( LookTarget{ 8, &receipt, true, false } ) );
    ASSERT_FALSE( atCut.acceptsCutRefresh( LookTarget{ 7, &other, true, false } ) );
    ASSERT_FALSE( atCut.acceptsCutRefresh( LookTarget{ 7, &receipt, false, false } ) );
}

TEST(LookAssistScene, ManualCutEditRetainsKeysWithoutCertifyingAnotherCut)
{
    using namespace look_assist_lifecycle;
    lookassist::LookAssistKeyframeCurve curve;
    ASSERT_TRUE( lookassist::LookAssistKeyframeCurve::parse( QStringLiteral("0:70:5600:0;719:-10:5600:0"), &curve ) );
    const LookTarget visit{ 1, &curve, true, true };
    const CompletedLookSample proof{ visit, 5, 0, 719, 100, curve.serialize(), QString() };
    ASSERT_TRUE( savedCurveFitsClip( curve, 720 ) );
    ASSERT_TRUE( proof.matches( visit, 5, curve, 720, 0, 719 ) );
    ASSERT_FALSE( proof.matches( visit, 5, curve, 720, 0, 599 ) );
    ASSERT_FALSE( savedCurveFitsClip( curve, 719 ) );
}

TEST(LookAssistScene, AutoNextRetainsClampedSliderHistoryWithoutReapplyingTheDelta)
{
    using namespace look_assist_lifecycle;
    using Curve = lookassist::LookAssistKeyframeCurve;
    Curve saved, measured;
    ASSERT_TRUE( Curve::parse( QStringLiteral("0:390:9990:90;599:-390:2010:-90"), &saved ) );
    ASSERT_TRUE( Curve::parse( QStringLiteral("0:70:5600:0;599:80:5600:0"), &measured ) );
    for( int sign : { -1, 1 } )
    {
        Curve edited = saved;
        const int step = sign * 20;
        edited.applyManualOffset( step, step, step );
        edited.applyManualOffset( -step, -step, -step );
        ASSERT_FALSE( edited.serialize() == saved.serialize() );
        auto landed = deliveryCurve( measured, saved, true, 600, 0, 599, 0, 0, 0, &edited );
        ASSERT_TRUE( landed.serialize() == edited.serialize() );
        edited.applyManualOffset( sign, sign, sign );
        landed = deliveryCurve( measured, saved, true, 600, 0, 599, sign, sign, sign, &edited );
        ASSERT_TRUE( landed.serialize() == edited.serialize() );
        auto expected = measured;
        expected.applyManualOffset( sign, sign, sign );
        landed = deliveryCurve( measured, saved, false, 600, 0, 599, sign, sign, sign, &edited );
        ASSERT_TRUE( landed.serialize() == expected.serialize() );
        edited.keyframes.back().frameIndex = 598;
        landed = deliveryCurve( measured, saved, true, 600, 0, 599, sign, sign, sign, &edited );
        ASSERT_TRUE( landed.serialize() == expected.serialize() );
    }
}

TEST(LookAssistScene, AutoNextKeepsSavedTrimsOnlyForTheSampledTicket)
{
    using namespace look_assist_lifecycle;
    using Curve = lookassist::LookAssistKeyframeCurve;
    Curve measured, saved;
    ASSERT_TRUE( Curve::parse( QStringLiteral("0:70:5600:0;599:-10:5600:0"), &measured ) );
    ASSERT_TRUE( Curve::parse( QStringLiteral("0:120:5700:-1;599:40:5700:-1"), &saved ) );
    NextClipAdmission next;
    const auto ticket = next.begin();
    auto deliver = [&]( bool current, int frames, int first, int last ) {
        return deliveryCurve( measured, saved, current, frames, first, last, 0, 0, 0, &saved );
    };
    auto landed = deliver( next.current( ticket ), 600, 0, 599 );
    const Curve *missing = nullptr;
    ASSERT_TRUE( deliveryCurve( measured, saved, true, 600, 0, 599, 0, 0, 0, missing ).serialize() == measured.serialize() );
    ASSERT_TRUE( landed.serialize() == saved.serialize() );
    landed.applyManualOffset( 10, 100, -1 );
    ASSERT_TRUE( landed.serialize() == QStringLiteral("0:130:5800:-2;599:50:5800:-2") );
    const LookTarget visit{ 1, &saved, true, true };
    const CompletedLookSample proof{ visit, 5, 0, 599, 10, measured.serialize(), landed.serialize() };
    ASSERT_TRUE( proof.matches( visit, 5, landed, 600, 0, 599, true ) );
    ASSERT_FALSE( proof.matches( visit, 5, landed, 600, 0, 599, false ) );
    ASSERT_TRUE( proof.matches( visit, 5, measured, 600, 0, 599, false ) );
    next.begin();
    ASSERT_TRUE( deliver( next.current( ticket ), 600, 0, 599 ).serialize() == measured.serialize() );
    ASSERT_TRUE( deliver( true, 900, 600, 899 ).serialize() == measured.serialize() );
    ASSERT_TRUE( deliver( true, 599, 0, 598 ).serialize() == measured.serialize() );
    saved.keyframes.pop_back();
    ASSERT_TRUE( deliver( true, 600, 0, 599 ).serialize() == measured.serialize() );
}

TEST(LookAssistScene, AutomatedPlaybackWaitsForTheAppliedCurve)
{
    using namespace look_assist_lifecycle;
    AutomatedLook look;
    ASSERT_TRUE( look.ready() ); // disabled
    look.enabled = true;
    ASSERT_FALSE( look.ready() );
    look.gradeLanded = true;
    ASSERT_TRUE( look.ready() ); // static
    look.needsCurve = true;
    ASSERT_FALSE( look.ready() ); // diagnostics alone are not a completed look
    ASSERT_TRUE( look.refusal( true, 179999, false ) == nullptr );
    ASSERT_TRUE( look.refusal( true, 180000, false ) != nullptr );
    ASSERT_TRUE( look.refusal( true, 10, true ) != nullptr );
    look.busy = true;
    look.curveApplied = true;
    ASSERT_FALSE( look.ready() ); // old curve while resampling
    look.busy = false;
    ASSERT_TRUE( look.ready() ); // delivered or restored from cache
    ASSERT_TRUE( look.refusal( true, 6000, false ) == nullptr );
    ASSERT_TRUE( look.refusal( false, 6000, false ) != nullptr );
    ASSERT_TRUE( look.refusal( true, 180001, false ) != nullptr );
    look.failed = true;
    ASSERT_TRUE( look.refusal( true, 0, false ) != nullptr );
    ASSERT_FALSE( look.ready() );
    look.failed = false;
    look.curveApplied = false;
    look.safetyFallback = true;
    ASSERT_TRUE( look.ready() ); // intentional static safety grade
    look.busy = true;
    ASSERT_FALSE( look.ready() );
    look.enabled = false;
    ASSERT_TRUE( look.ready() );
    ASSERT_TRUE( look.refusal( true, 100, false ) != nullptr ); // toggled off mid-wait
}

TEST(LookAssistScene, AutomatedPlaybackChecksReadinessBeforeTheMeasurement)
{
    const QString source = readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") );
    const int smoke = source.indexOf( QStringLiteral("int MainWindow::runGuiPlaybackSmoke(") );
    const int wait = source.indexOf( QStringLiteral("waitForAutomatedLookAssist( \"gui-smoke\""), smoke );
    const int preflight = source.indexOf( QStringLiteral("checkPlayableWindow( \"gui-smoke-measured\""), smoke );
    const int shortWindow = source.indexOf( QStringLiteral("if( !window.ok )"), preflight );
    const int reason = source.indexOf( QStringLiteral("m_programmaticPlayLedger.lastRefusalReason = window.reason;"), shortWindow );
    const int exitGate = source.indexOf( QStringLiteral("return 14;"), reason );
    ASSERT_TRUE( smoke < preflight && preflight < shortWindow && shortWindow < reason && reason < exitGate && exitGate < wait );
    const int sample = source.indexOf( QStringLiteral("void MainWindow::startDynamicLookAssistSamplingForReceipt(") );
    const int range = source.indexOf( QStringLiteral("playback_frame_range::engineCutRangeForPlay("), sample );
    const int submit = source.indexOf( QStringLiteral("job.cutOut0 = cutOut0;"), sample );
    ASSERT_TRUE( sample > 0 && sample < range && range < submit );
    const auto selection = source.mid( range, submit - range );
    ASSERT_TRUE( selection.contains( QStringLiteral("!f3CutRangeRepairDisabledByEnvironment()") ) );
    ASSERT_TRUE( selection.contains( QStringLiteral("cutIn0 = range.cutIn - 1") ) );
    ASSERT_TRUE( selection.contains( QStringLiteral("cutOut0 = qMax( cutIn0, range.cutOut - 1 )") ) );
    const int settle = source.indexOf( QStringLiteral("gui_smoke.look_assist_settle"), smoke );
    const int play = source.indexOf( QStringLiteral("programmaticPlay( \"gui-smoke-measured\""), smoke );
    const int clock = source.indexOf( QStringLiteral("playbackClock.restart()"), play );
    ASSERT_TRUE( smoke > 0 && smoke < wait && wait < settle && settle < play && play < clock );
    const int gate = source.indexOf( QStringLiteral("bool MainWindow::programmaticPlay(") );
    const int check = source.indexOf( QStringLiteral("waitForAutomatedLookAssist( site"), gate );
    const int admit = source.indexOf( QStringLiteral("m_programmaticPlayLedger.admit( verdict )"), gate );
    const int playClockStart = source.indexOf( QStringLiteral("m_lastProgrammaticPlayStartClock.start();"), admit );
    const int actionTrigger = source.indexOf( QStringLiteral("ui->actionPlay->trigger();"), admit );
    ASSERT_TRUE( gate > 0 && gate < check && check < admit );
    ASSERT_TRUE( playClockStart > admit && actionTrigger > playClockStart );
    const int refusal = source.indexOf( QStringLiteral("verdict.reason = \"LOOK_ASSIST_NOT_READY\""), check );
    const int adopt = source.indexOf( QStringLiteral("if( alreadyPlaying && verdict.ok )"), check );
    ASSERT_TRUE( source.mid( adopt, admit - adopt ).contains( QStringLiteral("PLAY_ALREADY_RUNNING") ) );
    ASSERT_FALSE( source.mid( adopt, admit - adopt ).contains( QStringLiteral("return true;") ) );
    ASSERT_TRUE( check < refusal && refusal < adopt && adopt < admit );
    const int exercise = source.indexOf( QStringLiteral("programmaticPlay( \"profile-exercise-play-action\"") );
    const int profileClock = source.indexOf( QStringLiteral("playActionClock = m_lastProgrammaticPlayStartClock;") );
    const int profileElapsed = source.indexOf( QStringLiteral("playActionClock.elapsed()"), exercise );
    ASSERT_TRUE( exercise > 0 && exercise < profileClock && profileClock < profileElapsed );
    ASSERT_TRUE( source.contains( QStringLiteral("if( playActionSmokeStarted )\n        {\n            playActionClock = m_lastProgrammaticPlayStartClock;") ) );
    ASSERT_TRUE( source.contains( QStringLiteral("if( !playActionClock.isValid() || !ui->actionPlay->isChecked() ) return;") ) );
    const int disconnect = source.indexOf( QStringLiteral("disconnect( readyConnection );"), profileClock );
    const int stop = source.indexOf( QStringLiteral("ui->actionPlay->setChecked( false )"), profileElapsed );
    ASSERT_TRUE( profileElapsed < disconnect && disconnect < stop );
    const int refused = source.indexOf( QStringLiteral("if( m_nextClipAdmission.refused() )") );
    const int trigger = source.indexOf( QStringLiteral("startPlayForAutoSessionSmoke();"), refused );
    ASSERT_TRUE( refused > 0 && trigger > refused );
    ASSERT_TRUE( source.contains( QStringLiteral("m_nextClipTarget.matches( automatedLookTarget() ) && automatedLookState().ready()") ) );
    ASSERT_TRUE( source.contains( QStringLiteral("look.curveApplied = m_activeDynamicLookReceipt == receipt") ) );
    ASSERT_TRUE( source.contains( QStringLiteral("&& hasMeasuredLookCurve( m_activeDynamicLookCurve )") ) );
    ASSERT_TRUE( source.contains( QStringLiteral("return hasMeasuredLookCurve( curve );") ) );
    ASSERT_TRUE( source.contains( QStringLiteral("if( result.allSamplesMeasured && sourceVerified )\n                m_completedLookSample =") ) );
    const int captureAnchor = source.indexOf( QStringLiteral("const int sampledAnchor = job.anchorKeyframe.frameIndex;") );
    const int validateCut = source.indexOf( QStringLiteral("curveMatchesPlaybackCut( result.curve, cutIn0, cutOut0,"), captureAnchor );
    const int requireMeasurement = source.indexOf( QStringLiteral("!result.allSamplesMeasured && ( preparing || !result.curve.isDynamic() )"), captureAnchor );
    const int rememberConstant = source.indexOf( QStringLiteral("m_completedLookSample = { sampledTarget, result.generation, cutIn0, cutOut0,"), validateCut );
    ASSERT_TRUE( captureAnchor > 0 && captureAnchor < requireMeasurement && requireMeasurement < validateCut
                 && validateCut < rememberConstant );
    ASSERT_TRUE( source.contains( QStringLiteral("first != sampledFirst || last != sampledLast") ) );
    ASSERT_TRUE( source.contains( QStringLiteral("if( !result.allSamplesMeasured ) m_failedAutomatedLookGeneration = result.generation;") ) );
    const auto sampler = readRepoFile( QStringLiteral("src/batch/ReceiptApplier.cpp") );
    ASSERT_TRUE( sampler.contains( QStringLiteral("sample.exposureFallback = !usableLookAssistExposure( sStats.median );") ) );
    const int verify = source.indexOf( QStringLiteral("if( !smokeTarget.matches( automatedLookTarget() )"), settle );
    ASSERT_TRUE( settle < verify && verify < play );
    ASSERT_TRUE( source.contains( QStringLiteral("m_dynamicLookAssistSampler.isSamplingInFlight()") ) );
    ASSERT_FALSE( source.contains( QStringLiteral("warmup_during_measured_pass=1") ) );
}

TEST(LookAssistScene, SmokeChargesSetupAndFallbackToTheSameDeadline)
{
    QFile file( repo_file_path( QStringLiteral("platform/qt/MainWindow.cpp") ) );
    ASSERT_TRUE( file.open( QIODevice::ReadOnly | QIODevice::Text ) );
    const QString src = QString::fromUtf8( file.readAll() );
    const int entry = src.indexOf( QStringLiteral("int MainWindow::runGuiPlaybackSmoke(") );
    const int timer = src.indexOf( QStringLiteral("m_automatedLookWaitTimer.start();"), entry );
    const int open = src.indexOf( QStringLiteral("openMlvSet("), entry );
    const int receipt = src.indexOf( QStringLiteral("ReceiptLoader::loadFromFile("), entry );
    const int settle = src.indexOf( QStringLiteral("while( fallbackSettleClock.elapsed()"), entry );
    const int pump = src.indexOf( QStringLiteral("qApp->processEvents("), settle );
    const int check = src.indexOf( QStringLiteral("if( smokeExpired() ) return 14;"), pump );
    const int retry = src.indexOf( QStringLiteral("requestFrameRefresh("), pump );
    const int sleep = src.indexOf( QStringLiteral("settleSleep( 10 );"), retry );
    ASSERT_TRUE( entry > 0 && entry < timer && timer < open && open < receipt && receipt < settle );
    ASSERT_TRUE( settle < pump && pump < check && check < retry && retry < sleep );
    ASSERT_TRUE( src.contains( QStringLiteral("job.deadline = automatedLookWorkDeadline();") ) );
    ASSERT_TRUE( src.contains( QStringLiteral("!ok && std::chrono::steady_clock::now() < probeDeadline") ) );
}

TEST(LookAssistScene, SamplingAndPlayShareTheOriginalDeadline)
{
    using namespace look_assist_lifecycle;
    for( int required : { 1, 2000 } )
    {
        const auto allowed = [required]( int elapsed, int transition ) {
            return mayStartLookWork( automatedLookSlice( elapsed, required ), transition, required );
        };
        ASSERT_TRUE( allowed( 180000 - required, required ) );
        ASSERT_FALSE( allowed( 180001 - required, required ) );
        ASSERT_FALSE( allowed( 0, required - 1 ) );
        ASSERT_FALSE( allowed( 181000, 180000 ) );
        ASSERT_FALSE( allowed( 0, -1 ) );
    }
    // A synchronous flush can cross the deadline after readiness was observed.
    ASSERT_TRUE( mayStartLookWork( automatedLookSlice( 179999, 1 ), 1, 1 ) );
    ASSERT_FALSE( mayStartLookWork( automatedLookSlice( 180001, 1 ), 1, 1 ) );
}

TEST(LookAssistScene, AutomatedPreparationChecksTheLastPointBeforeEachLaunch)
{
    const auto src = readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") );
    const int gate = src.indexOf( QStringLiteral("bool MainWindow::programmaticPlay(") );
    const int window = src.indexOf( QStringLiteral("checkPlayableWindow( site, requestedSeconds )"), gate );
    const int guard = src.indexOf( QStringLiteral("if( verdict.ok )"), window );
    const int wait = src.indexOf( QStringLiteral("waitForAutomatedLookAssist( site )"), gate );
    const int grade = src.indexOf( QStringLiteral("m_preparedSmokeGrade != automatedGradeSnapshot()"), gate );
    const int log = src.indexOf( QStringLiteral("play_gate.reserved"), gate );
    ASSERT_FALSE( src.contains( QStringLiteral("play_gate.admitted") ) );
    ASSERT_FALSE( src.contains( QStringLiteral("automation.look_assist_ready") ) );
    ASSERT_TRUE( src.contains( QStringLiteral("automation.look_assist_precheck") ) );
    const int last = src.indexOf( QStringLiteral("if( !automatedLookBudgetAvailable() )"), log );
    const int play = src.indexOf( QStringLiteral("ui->actionPlay->trigger()"), gate );
    ASSERT_TRUE( gate > 0 && gate < window && window < guard && guard < wait && wait < grade );
    ASSERT_TRUE( grade < log && log < last && last < play );
    const int rollback = src.indexOf( QStringLiteral("--m_programmaticPlayLedger.admitted;"), log );
    ASSERT_TRUE( last < rollback && rollback < play );
    for( const auto &assignment : { QStringLiteral("m_sourceAdvance ="), QStringLiteral("m_playRequiredSourceFrames ="),
                                    QStringLiteral("m_playRequestedSeconds ="), QStringLiteral("m_playPaceFps ="),
                                    QStringLiteral("m_playPaceHistory =") } )
    {
        const int at = src.indexOf( assignment, gate );
        ASSERT_TRUE( at > rollback && at < play );
    }
    ASSERT_TRUE( src.contains( QStringLiteral("if( !timer.isValid() ) timer.start();") ) );
    ASSERT_TRUE( src.contains( QStringLiteral("smokeGrade != automatedGradeSnapshot()") ) );
    ASSERT_TRUE( src.contains( QStringLiteral("m_activeDynamicLookCurve.serialize() == lookassist::canonicalizeLookAssistKeyframes(") ) );
    const int progress = src.indexOf( QStringLiteral("updateLookAssistProgress( 70, tr( \"Keyframing Look...\" ) )") );
    const int submit = src.indexOf( QStringLiteral("m_dynamicLookAssistSampler.start("), progress );
    const int budget = src.indexOf( QStringLiteral("if( !automatedLookBudgetAvailable() )"), progress );
    ASSERT_TRUE( progress > 0 && progress < budget && budget < submit );
    const int refusal = src.indexOf( QStringLiteral("if( m_nextClipAdmission.refused() )") );
    const int row = src.indexOf( QStringLiteral("if( row != st->observedClipRow )") );
    ASSERT_TRUE( refusal > 0 && refusal < row );
}

TEST(LookAssistLifecycle, BaselineTimersCannotOutliveTheirAdmission)
{
    using namespace look_assist_lifecycle;
    NextClipAdmission::Clock::time_point now{};
    NextClipAdmission next( [&]() { return now; } );
    const auto first = next.begin();
    now += std::chrono::milliseconds( automatedLookTimeoutMs - 30 );
    ASSERT_TRUE( next.canContinue( first ) );
    now += std::chrono::milliseconds( 50 );
    ASSERT_FALSE( next.canContinue( first ) );
    ASSERT_TRUE( next.reject( first ) );
    ASSERT_FALSE( next.canContinue( first ) );
    const auto again = next.begin();
    ASSERT_TRUE( next.canContinue( again ) );
    ASSERT_FALSE( next.canContinue( first ) );
    const QString src = readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") );
    ASSERT_EQ( 2, src.count( QStringLiteral("const auto baselineAllowed = captureBaselineAdmission();") ) );
    ASSERT_TRUE( src.count( QStringLiteral("if( !baselineAllowed() )") ) >= 8 );
}

TEST(LookAssistLifecycle, StopAndSuppressionCannotRenewAnExpiredAutoNextRequest)
{
    using namespace look_assist_lifecycle;
    NextClipAdmission::Clock::time_point now{};
    NextClipAdmission next( [&]() { return now; } );
    const auto ticket = next.begin();
    std::function<bool()> pending = [&next, ticket]() { return next.canContinue( ticket ); };
    const auto suppressed = pending;
    pending = {};
    ASSERT_TRUE( suppressed() );
    now += std::chrono::seconds( 181 );
    ASSERT_TRUE( next.reject( ticket ) );
    ASSERT_FALSE( suppressed() );
    next.begin();
    ASSERT_FALSE( suppressed() );
    const auto src = readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") );
    ASSERT_EQ( 3, src.count( QStringLiteral("manualEditSerialAtDefer, baselineAllowed );") ) );
    ASSERT_TRUE( src.contains( QStringLiteral("const auto allowed = m_pendingAfterPlayAllowed;") ) );
    ASSERT_TRUE( src.contains( QStringLiteral("const auto allowed = std::move( m_suppressedResumeAllowed );") ) );
    ASSERT_TRUE( src.contains( QStringLiteral("if( !allowed || !allowed() || !m_fileLoaded") ) );
    ASSERT_TRUE( src.contains( QStringLiteral("wbRetreat = !automatedLookBudgetAvailable()") ) );
}

TEST(LookAssistLifecycle, ProfileAndStartupBindTheRequestedVisitBeforeWaiting)
{
    using namespace look_assist_lifecycle;
    int other = 0;
    const LookTarget a{ 2, &a, true, true };
    ASSERT_FALSE( a.matches( {3, &a, true, true} ) );
    ASSERT_FALSE( a.matches( {2, &other, true, true} ) );
    const auto src = readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") );
    const int setup = src.indexOf( QStringLiteral("profileAnchor( m_profileLookStartFrame,") );
    const int open = src.indexOf( QStringLiteral("importNewMlv( options.inputPath );"), setup );
    const int warm = src.indexOf( QStringLiteral("gradeAtStart ? startFrame : startFrame - 1"), open );
    ASSERT_TRUE( setup > 0 && setup < open && open < warm );
    ASSERT_TRUE( src.contains( QStringLiteral("ui->horizontalSliderPosition->value() != m_profileLookStartFrame") ) );
    ASSERT_TRUE( src.contains( QStringLiteral("timeout.start( renderWait );") ) );
    ASSERT_TRUE( src.contains( QStringLiteral("paintTimeout.start( warmup ? profileSlice( 3000 ) : 3000 );") ) );
    const int shortWindow = src.indexOf( QStringLiteral("checkPlayableWindow( \"autoplay\", autoplaySeconds )") );
    const LookTarget empty;
    ASSERT_FALSE( empty.changedAtStartup( {} ) );
    ASSERT_FALSE( empty.matches( {} ) );
    ASSERT_TRUE( empty.changedAtStartup( a ) );
    ASSERT_TRUE( a.changedAtStartup( empty ) );
    ASSERT_TRUE( a.changedAtStartup( {3, &a, true, true} ) );
    ASSERT_FALSE( a.changedAtStartup( a ) );
    const int startup = src.indexOf( QStringLiteral("if( autoplayTarget.changedAtStartup( automatedLookTarget() ) )") );
    const int timeout = src.indexOf( QStringLiteral("!settleFits"), startup );
    ASSERT_TRUE( startup > 0 && startup < shortWindow && shortWindow < timeout );
    const int smoke = src.indexOf( QStringLiteral("if( lookAssistEnabledForSmoke )") );
    const int target = src.indexOf( QStringLiteral("presentedFramesTargetReachesFloor("), smoke );
    const int general = src.indexOf( QStringLiteral("checkPlayableWindow( \"gui-smoke-measured\""), smoke );
    ASSERT_TRUE( smoke > 0 && smoke < target && target < general );
}

TEST(LookAssistLifecycle, StartupProfileAndPlacementSharePreparationTime)
{
    const QString src = readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") );
    for( const auto &sites : { qMakePair( QStringLiteral("startupBudget("), QStringLiteral("openMlvSet( startupFiles );") ),
                               qMakePair( QStringLiteral("profileBudget("), QStringLiteral("importNewMlv( options.inputPath );") ) } )
    {
        const int entry = src.indexOf( sites.first );
        const int start = src.indexOf( QStringLiteral("m_automatedLookWaitTimer.start();"), entry );
        const int open = src.indexOf( sites.second, entry );
        ASSERT_TRUE( entry > 0 && entry < start && start < open );
    }
    ASSERT_TRUE( src.contains( QStringLiteral("resumeBudget( m_automatedLookWaitTimer, autoplayClock )") ) );
    ASSERT_FALSE( src.contains( QStringLiteral("startupBudget.commit();") ) );
    const int timed = src.indexOf( QStringLiteral("if( timedLook )") );
    const int retain = src.indexOf( QStringLiteral("m_startupLookWaitTimer = autoplayClock;") );
    ASSERT_TRUE( timed > 0 && timed < retain );
    ASSERT_TRUE( src.contains( QStringLiteral("m_startupLookTarget.matches( automatedLookTarget() )") ) );
    ASSERT_TRUE( retain > 0 && retain < src.indexOf( QStringLiteral("[startAutoplay]()") ) );
    ASSERT_EQ( 2, src.count( QStringLiteral("endPreparation();") ) );
    ASSERT_TRUE( src.contains( QStringLiteral("m_startupLookWaitTimer.invalidate();") ) );
    const int settle = src.indexOf( QStringLiteral("if( !programmaticPlay( \"profile-look-assist-settle\"") );
    const int release = src.indexOf( QStringLiteral("m_automatedLookWaitTimer.invalidate();"), settle );
    ASSERT_TRUE( settle > 0 && release > settle && release < src.indexOf( QStringLiteral("autoSettleClock.start();"), settle ) );
    const int reuse = src.indexOf( QStringLiteral("bool MainWindow::canReuseLookCurve(") );
    const int endReuse = src.indexOf( QStringLiteral("bool MainWindow::curveMatchesPlaybackCut("), reuse );
    ASSERT_TRUE( reuse > 0 && endReuse > reuse );
    const auto policy = src.mid( reuse, endReuse - reuse );
    ASSERT_TRUE( policy.contains( QStringLiteral("!m_exportInProgress && ( currentLookTimer().isValid() || m_nextClipAdmission.pending() )") ) );
    ASSERT_TRUE( policy.contains( QStringLiteral("return hasMeasuredLookCurve( curve );") ) );
    ASSERT_FALSE( policy.contains( QStringLiteral("savedCurveFitsClip") ) );
    ASSERT_TRUE( policy.contains( QStringLiteral("return !curve.isEmpty();") ) );
    for( const auto *saved : { "cachedCurve", "savedCurve", "existingCurve" } )
        ASSERT_TRUE( src.contains( QStringLiteral("canReuseLookCurve( %1 )").arg( QString::fromLatin1( saved ) ) ) );
    const int next = src.indexOf( QStringLiteral("NEXT_PLAY_TARGET_CHANGED") );
    ASSERT_TRUE( next > 0 && next < src.indexOf( QStringLiteral("if( !running ) startPlayForAutoSessionSmoke();") ) );
    ASSERT_TRUE( src.contains( QStringLiteral("automatedLookBudgetAvailable( autoplaySettleMs )") ) );
    ASSERT_EQ( 2, src.count( QStringLiteral("if( !automatedLookBudgetAvailable( 5 ) ) return false;") ) );
    ASSERT_EQ( 2, src.count( QStringLiteral("if( smokeExpired() ) return 14;\n    forcePlaybackSmokeWindowForeground();") ) );
}

TEST(LookAssistLifecycle, R17SamplerBindsSourceIdentityAndRejectsReplacement)
{
    QTemporaryDir tempDir;
    ASSERT_TRUE( tempDir.isValid() );
    const QString pathA = tempDir.filePath( QStringLiteral("take_a.mlv") );
    const QString pathB = tempDir.filePath( QStringLiteral("take_b.mlv") );
    const QByteArray payload( 1024, 'M' );
    {
        QFile a( pathA );
        ASSERT_TRUE( a.open( QIODevice::WriteOnly ) );
        ASSERT_EQ( payload.size(), a.write( payload ) );
        QFile b( pathB );
        ASSERT_TRUE( b.open( QIODevice::WriteOnly ) );
        ASSERT_EQ( payload.size(), b.write( payload ) );
    }
    FILE *fa1 = std::fopen( pathA.toLocal8Bit().constData(), "rb" );
    FILE *fa2 = std::fopen( pathA.toLocal8Bit().constData(), "rb" );
    FILE *fb = std::fopen( pathB.toLocal8Bit().constData(), "rb" );
    ASSERT_TRUE( fa1 && fa2 && fb );
    const QByteArray stampA1 = visual_capture_source_difference::SourceWriteGuard::openStamp( &fa1, 1 );
    const QByteArray stampA2 = visual_capture_source_difference::SourceWriteGuard::openStamp( &fa2, 1 );
    const QByteArray stampB = visual_capture_source_difference::SourceWriteGuard::openStamp( &fb, 1 );
    std::fclose( fa1 );
    std::fclose( fa2 );
    std::fclose( fb );
    ASSERT_TRUE( look_assist_lifecycle::sampleMatchesExpectedSource( stampA1, stampA2 ) );
    ASSERT_FALSE( look_assist_lifecycle::sampleMatchesExpectedSource( stampA1, stampB ) );
    ASSERT_FALSE( look_assist_lifecycle::sampleMatchesExpectedSource( QByteArray(), stampA1 ) );
    ASSERT_FALSE( look_assist_lifecycle::sampleMatchesExpectedSource( stampA1, QByteArray() ) );

    const QString sampler = readRepoFile( QStringLiteral("platform/qt/DynamicLookAssistSampler.h") );
    ASSERT_TRUE( sampler.contains( QStringLiteral("QByteArray expectedSourceStamp;") ) );
    ASSERT_TRUE( sampler.contains( QStringLiteral("bool sourceIdentityMatched = false;") ) );
    ASSERT_TRUE( sampler.contains( QStringLiteral("SourceWriteGuard::openStamp(") ) );
    ASSERT_TRUE( sampler.contains( QStringLiteral("sampleMatchesExpectedSource(") ) );

    const QString src = readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") );
    const int startAt = src.indexOf( QStringLiteral("void MainWindow::startDynamicLookAssistSamplingForReceipt(") );
    const int endAt = src.indexOf( QStringLiteral("\nvoid MainWindow::applyDynamicLookAssistManualOffset("), startAt );
    ASSERT_TRUE( startAt > 0 && endAt > startAt );
    const QString body = src.mid( startAt, endAt - startAt );
    ASSERT_TRUE( body.contains( QStringLiteral("job.expectedSourceStamp =") ) );
    ASSERT_TRUE( body.contains( QStringLiteral("sourceIdentityAccepted(") ) && body.contains( QStringLiteral("!sourceVerified") ) );
    ASSERT_TRUE( body.contains( QStringLiteral("if( result.allSamplesMeasured && sourceVerified )") ) );
}

TEST(LookAssistLifecycle, R17ClipOpenClearsStaleAppliedMarkerForAutoNextRevisit)
{
    // B3: manual same-row reopen (nextTicket == 0) must keep the applied marker so
    // a restored manual static grade (e.g. Contrast 90 over cached 8) is preserved;
    // only an active Auto Play Next open clears the stale previous-visit marker.
    lookassist::LookAssistAppliedMarker marker;
    look_assist_lifecycle::NextClipAdmission admission;
    const quint64 ticket = admission.begin();
    int receiptB = 0;
    marker.markApplied( &receiptB );
    // Manual double-click on the same row (ticket 0) keeps marker intact.
    const quint64 manualTicket = 0;
    if( manualTicket && admission.current( manualTicket ) ) marker.clear();
    ASSERT_TRUE( marker.isApplied( &receiptB ) );
    // Intended Auto Play Next revisit clears the stale previous-visit marker.
    if( ticket && admission.current( ticket ) ) marker.clear();
    ASSERT_FALSE( marker.isApplied( &receiptB ) );

    const QString src = readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") );
    const int markStart = src.indexOf( QStringLiteral("void MainWindow::markClipOpenSucceeded( quint64 nextTicket )") );
    const int markEnd = src.indexOf( QStringLiteral("\nvoid MainWindow::clearRefusedAutoNext("), markStart );
    ASSERT_TRUE( markStart > 0 && markEnd > markStart );
    const QString markBody = src.mid( markStart, markEnd - markStart );
    const int genAt = markBody.indexOf( QStringLiteral("++m_clipOpenGeneration;") );
    const int guardAt = markBody.indexOf( QStringLiteral("if( nextTicket && m_nextClipAdmission.current( nextTicket ) )") );
    const int clearAt = markBody.indexOf( QStringLiteral("m_lookAssistApplied.clear();") );
    const int rejectAt = markBody.indexOf( QStringLiteral("m_nextClipAdmission.rejectOnUnexpectedOpen( nextTicket )") );
    ASSERT_TRUE( genAt > 0 && guardAt > genAt && clearAt > guardAt && rejectAt > clearAt );
}

TEST(LookAssistLifecycle, R17ProfileCacheWaitAndFinalPumpRespectRemainingBudget)
{
    const QString src = readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") );
    const int openCompleteAt = src.indexOf( QStringLiteral("trace(QStringLiteral(\"open-complete\"));") );
    const int receiptBeginAt = src.indexOf( QStringLiteral("trace(QStringLiteral(\"receipt-begin\"));"), openCompleteAt );
    ASSERT_TRUE( openCompleteAt > 0 && receiptBeginAt > openCompleteAt );
    ASSERT_TRUE( src.mid( openCompleteAt, receiptBeginAt - openCompleteAt ).contains( QStringLiteral("if( !automatedLookBudgetAvailable() )") ) );
    ASSERT_TRUE( src.mid( openCompleteAt, receiptBeginAt - openCompleteAt ).contains( QStringLiteral("return 14;") ) );
    const int receiptLoadAt = src.indexOf( QStringLiteral("ReceiptLoader::loadFromFile( options.receiptPath"), receiptBeginAt );
    const int receiptLoadFailReturnAt = src.indexOf( QStringLiteral("return 5;"), receiptLoadAt );
    ASSERT_TRUE( receiptLoadAt > receiptBeginAt && receiptLoadFailReturnAt > receiptLoadAt );
    ASSERT_TRUE( src.mid( receiptBeginAt, receiptLoadAt - receiptBeginAt ).contains( QStringLiteral("if( !automatedLookBudgetAvailable() )") ) );
    ASSERT_TRUE( src.mid( receiptBeginAt, receiptLoadAt - receiptBeginAt ).contains( QStringLiteral("return 14;") ) );
    const int receiptFailCheck = src.indexOf( QStringLiteral("if( !automatedLookBudgetAvailable() )"), receiptLoadAt );
    const int receiptFailErr = src.indexOf( QStringLiteral("failed to load receipt:"), receiptLoadAt );
    ASSERT_TRUE( receiptFailCheck > receiptLoadAt && receiptFailCheck < receiptFailErr && receiptFailErr < receiptLoadFailReturnAt );
    const int receiptDeclAt = src.indexOf( QStringLiteral("receiptFileDeclaresLookAssistEnabled( options.receiptPath )"), receiptLoadAt );
    const int receiptApplyAt = src.indexOf( QStringLiteral("*ACTIVE_RECEIPT = receipt;"), receiptLoadAt );
    ASSERT_TRUE( receiptDeclAt > receiptLoadAt && receiptApplyAt > receiptDeclAt );
    ASSERT_TRUE( src.mid( receiptDeclAt, receiptApplyAt - receiptDeclAt ).contains( QStringLiteral("if( !automatedLookBudgetAvailable() )") ) );
    ASSERT_TRUE( src.mid( receiptDeclAt, receiptApplyAt - receiptDeclAt ).contains( QStringLiteral("return 14;") ) );
    const int receiptPumpAt = src.indexOf( QStringLiteral("const bool previousDontDraw = m_dontDraw;"), receiptApplyAt );
    ASSERT_TRUE( receiptPumpAt > receiptApplyAt );
    ASSERT_TRUE( src.mid( receiptApplyAt, receiptPumpAt - receiptApplyAt ).contains( QStringLiteral("if( !automatedLookBudgetAvailable() )") ) );
    ASSERT_TRUE( src.mid( receiptApplyAt, receiptPumpAt - receiptApplyAt ).contains( QStringLiteral("return 14;") ) );
    const int receiptRestoreDrawAt = src.indexOf( QStringLiteral("m_dontDraw = previousDontDraw;"), receiptPumpAt );
    const int receiptProblemsAt = src.indexOf( QStringLiteral("if( !problems.isEmpty() )"), receiptRestoreDrawAt );
    ASSERT_TRUE( receiptRestoreDrawAt > receiptPumpAt && receiptProblemsAt > receiptRestoreDrawAt );
    ASSERT_TRUE( src.mid( receiptRestoreDrawAt, receiptProblemsAt - receiptRestoreDrawAt ).contains( QStringLiteral("if( !automatedLookBudgetAvailable() )") ) );
    ASSERT_TRUE( src.mid( receiptRestoreDrawAt, receiptProblemsAt - receiptRestoreDrawAt ).contains( QStringLiteral("return 14;") ) );
    const int rawCacheAt = src.indexOf( QStringLiteral("if( options.rawCacheMB > 0 )"), receiptPumpAt );
    ASSERT_TRUE( rawCacheAt > receiptPumpAt );
    ASSERT_TRUE( src.mid( receiptPumpAt, rawCacheAt - receiptPumpAt ).contains( QStringLiteral("if( !automatedLookBudgetAvailable() )") ) );
    ASSERT_TRUE( src.mid( receiptPumpAt, rawCacheAt - receiptPumpAt ).contains( QStringLiteral("return 14;") ) );

    const int smokeStart = src.indexOf( QStringLiteral("int MainWindow::runGuiPlaybackSmoke(") );
    const int smokeOpenAt = src.indexOf( QStringLiteral("openMlvSet( QStringList() << inputInfo.absoluteFilePath() );"), smokeStart );
    const int smokeLaunchOnly = src.indexOf( QStringLiteral("if( options.launchOnly )"), smokeStart );
    const int smokeReceiptIf = src.indexOf( QStringLiteral("if( !options.receiptPath.isEmpty() )"), smokeLaunchOnly );
    const int smokeReceiptLoad = src.indexOf( QStringLiteral("ReceiptLoader::loadFromFile( options.receiptPath"), smokeReceiptIf );
    const int smokeReceiptErr = src.indexOf( QStringLiteral("failed to load receipt:"), smokeReceiptLoad );
    const int smokeReceiptApply = src.indexOf( QStringLiteral("*ACTIVE_RECEIPT = receipt;"), smokeReceiptLoad );
    const int smokeReceiptPump = src.indexOf( QStringLiteral("qApp->processEvents( QEventLoop::AllEvents );"), smokeReceiptApply );
    const int smokeReceiptDone = src.indexOf( QStringLiteral("forceLookAssistOffForSmoke();"), smokeReceiptPump );
    const int smokeStartFrame = src.indexOf( QStringLiteral("if( startFrame > 0 )"), smokeReceiptDone );
    ASSERT_TRUE( smokeStart > 0 && smokeOpenAt > smokeStart && smokeLaunchOnly > smokeOpenAt && smokeReceiptIf > smokeLaunchOnly );
    ASSERT_TRUE( smokeReceiptLoad > smokeReceiptIf && smokeReceiptErr > smokeReceiptLoad && smokeReceiptApply > smokeReceiptErr );
    ASSERT_TRUE( smokeReceiptPump > smokeReceiptApply && smokeReceiptDone > smokeReceiptPump && smokeStartFrame > smokeReceiptDone );
    ASSERT_TRUE( src.mid( smokeOpenAt, smokeLaunchOnly - smokeOpenAt ).contains( QStringLiteral("if( !automatedLookBudgetAvailable() )") ) );
    ASSERT_TRUE( src.mid( smokeLaunchOnly, smokeReceiptIf - smokeLaunchOnly ).contains( QStringLiteral("if( !automatedLookBudgetAvailable() )") ) );
    const int smokeFailCheck = src.indexOf( QStringLiteral("if( !automatedLookBudgetAvailable() )"), smokeReceiptLoad );
    ASSERT_TRUE( smokeFailCheck > smokeReceiptLoad && smokeFailCheck < smokeReceiptErr );
    ASSERT_TRUE( src.mid( smokeReceiptApply, smokeReceiptPump - smokeReceiptApply ).contains( QStringLiteral("if( !automatedLookBudgetAvailable() )") ) );
    ASSERT_TRUE( src.mid( smokeReceiptPump, smokeReceiptDone - smokeReceiptPump ).contains( QStringLiteral("if( !automatedLookBudgetAvailable() )") ) );
    ASSERT_TRUE( src.mid( smokeReceiptDone, smokeStartFrame - smokeReceiptDone ).contains( QStringLiteral("if( !automatedLookBudgetAvailable() )") ) );

    const int openSetStart = src.indexOf( QStringLiteral("void MainWindow::openMlvSet(") );
    const int showLastAt = src.indexOf( QStringLiteral("showFileInEditor( SESSION_CLIP_COUNT - 1 );"), openSetStart );
    const int openSetEnd = src.indexOf( QStringLiteral("selectDebayerAlgorithm();"), showLastAt );
    ASSERT_TRUE( openSetStart > 0 && showLastAt > openSetStart && openSetEnd > showLastAt );
    const QString showGuardLine = src.mid( showLastAt - 120, 120 );
    ASSERT_TRUE( showGuardLine.contains( QStringLiteral("automatedLookBudgetAvailable()") ) );

    const int startupOpen = src.indexOf( QStringLiteral("openMlvSet( startupFiles );") );
    const int startupSettle = src.indexOf( QStringLiteral("qEnvironmentVariableIntValue( \"MLVAPP_AUTOPLAY_SETTLE_MS\" )"), startupOpen );
    const int startupSmoke = src.indexOf( QStringLiteral("maybeStartAutoSessionSmokeFromEnv();"), startupSettle );
    ASSERT_TRUE( startupOpen > 0 && startupSettle > startupOpen && startupSmoke > startupSettle );
    ASSERT_TRUE( src.mid( startupOpen, startupSettle - startupOpen ).contains( QStringLiteral("if( !automatedLookBudgetAvailable() )") ) );
    // fable r22 B1: startup autoplay expiry must not early-return out of MainWindow::MainWindow
    // before updateCheck, control hiding, and maybeStartAutoSessionSmokeFromEnv().
    {
        const QString ctorSpan = src.mid( startupOpen, startupSmoke - startupOpen );
        const int expiredIfAt = ctorSpan.lastIndexOf( QStringLiteral("if( expiredOnOpen )") );
        ASSERT_TRUE( expiredIfAt > 0 );
        const int expiredClose = ctorSpan.indexOf( QLatin1Char('}'), expiredIfAt );
        ASSERT_TRUE( expiredClose > expiredIfAt );
        const QString expiredBranch = ctorSpan.mid( expiredIfAt, expiredClose - expiredIfAt + 1 );
        ASSERT_FALSE( expiredBranch.contains( QStringLiteral("return;") ) );
        const int nextElse = ctorSpan.indexOf( QStringLiteral("else"), expiredClose );
        const int nextShot = ctorSpan.indexOf( QStringLiteral("QTimer::singleShot( delay"), expiredClose );
        ASSERT_TRUE( nextElse > expiredClose && nextElse < nextShot );
        // Walk braces tracking lambda bodies so any constructor-scope `return;` is caught.
        QVector<bool> isLambdaStack;
        int ctorScopeReturns = 0;
        for( int i = 0; i < ctorSpan.size(); ++i )
        {
            if( ctorSpan.at( i ) == QLatin1Char('{') )
            {
                const QString before = ctorSpan.mid( qMax( 0, i - 160 ), qMin( 160, i ) ).trimmed();
                const bool lambdaOpen = before.contains( QLatin1Char(']') )
                    && ( before.endsWith( QStringLiteral("()") )
                         || before.endsWith( QStringLiteral("mutable") ) );
                isLambdaStack.push_back( lambdaOpen );
            }
            else if( ctorSpan.at( i ) == QLatin1Char('}') )
            {
                if( !isLambdaStack.isEmpty() ) isLambdaStack.pop_back();
            }
            else if( ctorSpan.mid( i, 7 ) == QStringLiteral("return;")
                     && !isLambdaStack.contains( true ) )
            {
                ++ctorScopeReturns;
            }
        }
        ASSERT_EQ( 0, ctorScopeReturns );
    }

    const int sessionBegin = src.indexOf( QStringLiteral("auto_session_smoke.begin dir=") );
    const int sessionOpen = src.indexOf( QStringLiteral("openMlvSet( paths );"), sessionBegin );
    const int sessionEmpty = src.indexOf( QStringLiteral("if( SESSION_CLIP_COUNT <= 0 )"), sessionOpen );
    const int sessionAutoNext = src.indexOf( QStringLiteral("if( ui->actionAutoPlayNext && !ui->actionAutoPlayNext->isChecked() )"), sessionOpen );
    const int sessionActivate = src.indexOf( QStringLiteral("on_listViewSession_activated( firstIdx );"), sessionAutoNext );
    ASSERT_TRUE( sessionBegin > 0 && sessionOpen > sessionBegin && sessionEmpty > sessionOpen && sessionAutoNext > sessionEmpty && sessionActivate > sessionAutoNext );
    ASSERT_TRUE( src.mid( sessionOpen, sessionEmpty - sessionOpen ).contains( QStringLiteral("if( !automatedLookBudgetAvailable() )") ) );
    ASSERT_TRUE( src.mid( sessionOpen, sessionEmpty - sessionOpen ).contains( QStringLiteral("qApp->exit( 14 );") ) );
    ASSERT_TRUE( src.mid( sessionAutoNext, sessionActivate - sessionAutoNext ).contains( QStringLiteral("if( !automatedLookBudgetAvailable() )") ) );

    const int sliceAt = src.indexOf( QStringLiteral("const auto profileSlice = [this]( int maximum )") );
    const int cacheStart = src.indexOf( QStringLiteral("if( playbackDebayerLabel() == QStringLiteral(\"amaze-cached\") )") );
    const int cacheEnd = src.indexOf( QStringLiteral("applyEffectiveDualIsoPlaybackSettings();"), cacheStart );
    ASSERT_TRUE( sliceAt > 0 && cacheStart > sliceAt && cacheEnd > cacheStart );
    const QString cacheLoop = src.mid( cacheStart, cacheEnd - cacheStart );
    ASSERT_TRUE( cacheLoop.contains( QStringLiteral("const int pumpMs = profileSlice( 10 );") ) );
    ASSERT_TRUE( cacheLoop.contains( QStringLiteral("if( !pumpMs ) break;") ) );
    ASSERT_TRUE( cacheLoop.contains( QStringLiteral("const int sleepMs = profileSlice( 10 );") ) );
    ASSERT_TRUE( cacheLoop.contains( QStringLiteral("if( !sleepMs ) break;") ) );
    ASSERT_FALSE( cacheLoop.contains( QStringLiteral("sleepGuiThreadForSmokeRunner( 10 );") ) );
    ASSERT_TRUE( cacheLoop.contains( QStringLiteral("&& !profileSlice( 1 ) )") ) );
    ASSERT_TRUE( cacheLoop.contains( QStringLiteral("return 14;") ) );

    const int prepBeginAt = src.indexOf( QStringLiteral("render-prep-begin frame=") );
    const int setSliderAt = src.indexOf( QStringLiteral("ui->horizontalSliderPosition->setValue( frameIndex );"), prepBeginAt );
    ASSERT_TRUE( prepBeginAt > 0 && setSliderAt > prepBeginAt );
    ASSERT_TRUE( src.mid( prepBeginAt, setSliderAt - prepBeginAt ).contains( QStringLiteral("if( warmup && !profileReady( failureReason ) ) return false;") ) );

    const int paintStart = src.indexOf( QStringLiteral("if( options.waitForPaint && ui->graphicsView && ui->graphicsView->viewport() )") );
    const int paintExec = src.indexOf( QStringLiteral("paintLoop.exec();"), paintStart );
    ASSERT_TRUE( paintStart > 0 && paintExec > paintStart );
    const QString paintBlock = src.mid( paintStart, paintExec - paintStart );
    const int paintReadyAt = paintBlock.indexOf( QStringLiteral("if( warmup && !profileReady( failureReason ) )") );
    const int paintStartAt = paintBlock.indexOf( QStringLiteral("paintTimeout.start( warmup ? profileSlice( 3000 ) : 3000 );") );
    const int paintPumpAt = paintBlock.indexOf( QStringLiteral("const int paintPumpMs = profileSlice( 10 );") );
    const int paintCallAt = paintBlock.indexOf( QStringLiteral("if( paintPumpMs ) qApp->processEvents( QEventLoop::AllEvents, paintPumpMs );") );
    ASSERT_TRUE( paintReadyAt > 0 && paintStartAt > paintReadyAt && paintPumpAt > paintStartAt && paintCallAt > paintPumpAt );

    const int settleWhile = src.indexOf( QStringLiteral("while( lookAssistClock.elapsed() < 8000") );
    const int settleComplete = src.indexOf( QStringLiteral("lookAssistSettleSmokeStable ="), settleWhile );
    ASSERT_TRUE( settleWhile > 0 && settleComplete > settleWhile );
    const QString settleTail = src.mid( settleWhile, settleComplete - settleWhile );
    ASSERT_FALSE( settleTail.contains( QStringLiteral("qApp->processEvents( QEventLoop::AllEvents );") ) );
    ASSERT_TRUE( settleTail.contains( QStringLiteral("const int finalPumpMs = profileSlice( 10 );") ) );
    ASSERT_TRUE( settleTail.contains( QStringLiteral("if( finalPumpMs ) qApp->processEvents( QEventLoop::AllEvents, finalPumpMs );") ) );
}

TEST(LookAssistLifecycle, R17AutomatedBaselineObserverSurvivesPastSixSecondsWithinBudget)
{
    using look_assist_lifecycle::deferredBaselineRetryDelayMs;
    ASSERT_EQ( 0, deferredBaselineRetryDelayMs( false, 174000 ) );
    ASSERT_EQ( 0, deferredBaselineRetryDelayMs( true, 0 ) );
    ASSERT_EQ( 0, deferredBaselineRetryDelayMs( true, -5 ) );
    ASSERT_EQ( 3000, deferredBaselineRetryDelayMs( true, 174000 ) );
    ASSERT_EQ( 250, deferredBaselineRetryDelayMs( true, 250 ) );

    const QString src = readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") );
    const int loadStart = src.indexOf( QStringLiteral("look_assist.setSliders.frame_ready_wait_retry") );
    const int loadEnd = src.indexOf( QStringLiteral("requestFrameRefresh( true, \"look-assist-baseline-load\" );"), loadStart );
    ASSERT_TRUE( loadStart > 0 && loadEnd > loadStart );
    const QString loadRetry = src.mid( loadStart, loadEnd - loadStart );
    ASSERT_TRUE( loadRetry.contains( QStringLiteral("deferredBaselineRetryDelayMs(") ) );

    const int toggleStart = src.indexOf( QStringLiteral("look_assist.toggle.frame_ready_wait_retry") );
    const int toggleEnd = src.indexOf( QStringLiteral("requestFrameRefresh( true, \"look-assist-toggle-baseline\" );"), toggleStart );
    ASSERT_TRUE( toggleStart > 0 && toggleEnd > toggleStart );
    const QString toggleRetry = src.mid( toggleStart, toggleEnd - toggleStart );
    ASSERT_TRUE( toggleRetry.contains( QStringLiteral("deferredBaselineRetryDelayMs(") ) );
}

TEST(LookAssistLifecycle, R18EmptyStampFormatsStayEligibleWhileMismatchRejects)
{
    using look_assist_lifecycle::sourceIdentityAccepted;
    using visual_capture_source_difference::SourceWriteGuard;
    // MotionCam RAW (filenum == 0) and CinemaDNG directories (filenum == 1, file[0] == nullptr)
    // have no stampable OS file handles and stay eligible without a stamp.
    QTemporaryDir tmpDir;
    ASSERT_TRUE( tmpDir.isValid() );
    const QString dummyPath = tmpDir.filePath( QStringLiteral("stamp_handle.bin") );
    QFile dummyFile( dummyPath );
    ASSERT_TRUE( dummyFile.open( QIODevice::WriteOnly ) );
    dummyFile.write( "x" );
    dummyFile.close();
    FILE *nullHandle = nullptr;
    FILE *dummyHandle = std::fopen( dummyPath.toLocal8Bit().constData(), "rb" );
    ASSERT_TRUE( dummyHandle != nullptr );
    ASSERT_FALSE( SourceWriteGuard::hasFileHandles( &dummyHandle, 0 ) );
    ASSERT_FALSE( SourceWriteGuard::hasFileHandles( &nullHandle, 1 ) );
    ASSERT_TRUE( SourceWriteGuard::hasFileHandles( &dummyHandle, 1 ) );
    std::fclose( dummyHandle );

    ASSERT_TRUE( sourceIdentityAccepted( false, QByteArray(), false ) );
    ASSERT_FALSE( sourceIdentityAccepted( false, QByteArray("s;"), false ) );
    // File-backed MLV clips with unreadable metadata (empty stamp) must fail closed,
    // even if a worker ever reported sourceIdentityMatched = true.
    ASSERT_FALSE( sourceIdentityAccepted( true, QByteArray(), false ) );
    ASSERT_FALSE( sourceIdentityAccepted( true, QByteArray(), true ) );
    // File-backed MLV clips with a non-empty stamp require a verified worker handle match.
    ASSERT_FALSE( sourceIdentityAccepted( true, QByteArray("vol:idx:size:mtime;"), false ) );
    ASSERT_TRUE( sourceIdentityAccepted( true, QByteArray("vol:idx:size:mtime;"), true ) );

    const QString sampler = readRepoFile( QStringLiteral("platform/qt/DynamicLookAssistSampler.h") );
    ASSERT_TRUE( sampler.contains( QStringLiteral("bool requireSourceIdentity = false;") ) );
    ASSERT_TRUE( sampler.contains( QStringLiteral("const bool checkSourceIdentity = task.job.requireSourceIdentity || !task.job.expectedSourceStamp.isEmpty();") ) );

    const QString src = readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") );
    const int startAt = src.indexOf( QStringLiteral("void MainWindow::startDynamicLookAssistSamplingForReceipt(") );
    const int endAt = src.indexOf( QStringLiteral("\nvoid MainWindow::applyDynamicLookAssistManualOffset("), startAt );
    ASSERT_TRUE( startAt > 0 && endAt > startAt );
    const QString body = src.mid( startAt, endAt - startAt );
    ASSERT_TRUE( body.contains( QStringLiteral("SourceWriteGuard::hasFileHandles(") ) );
    ASSERT_TRUE( body.contains( QStringLiteral("job.requireSourceIdentity =") ) );
    ASSERT_TRUE( body.contains( QStringLiteral("DynamicLookAssistProcess::childSampler(\n        m_pMlvObject,\n        job.expectedSourceStamp,") ) );
    // fable r27 note: delivery-side stamp comparison must share the launch-side object+generation guard.
    ASSERT_TRUE( body.contains( QStringLiteral("m_clipOpenSourceStampObject == static_cast<const void *>( m_pMlvObject )") ) );
    const int deliveryAt = body.indexOf( QStringLiteral("const bool sourceVerified =") );
    ASSERT_TRUE( deliveryAt > 0 );
    const QString delivery = body.mid( deliveryAt );
    ASSERT_TRUE( delivery.contains( QStringLiteral("m_clipOpenSourceStampObject == static_cast<const void *>( m_pMlvObject )") ) );
    ASSERT_TRUE( delivery.contains( QStringLiteral("m_clipOpenSourceStampGeneration == static_cast<quint64>( m_clipLifecycleBarrier.generation() )") ) );
    ASSERT_TRUE( delivery.contains( QStringLiteral("currentStampMatchesClip && !m_clipOpenSourceStamp.isEmpty()") ) );
    ASSERT_TRUE( body.contains( QStringLiteral("sourceIdentityAccepted(") ) );
    ASSERT_TRUE( body.contains( QStringLiteral("sampledRequireSourceIdentity, sampledSourceStamp, result.sourceIdentityMatched") ) );
    ASSERT_FALSE( body.contains( QStringLiteral("|| ( preparing && !result.sourceIdentityMatched )") ) );
    ASSERT_TRUE( body.contains( QStringLiteral("if( result.allSamplesMeasured && sourceVerified )") ) );
}

TEST(LookAssistLifecycle, R18CompletedSampleProofRecordsMeasuredCurveNotSavedRamp)
{
    using namespace look_assist_lifecycle;
    using Curve = lookassist::LookAssistKeyframeCurve;
    // B1 (AUTO-NEXT-EDITED-CURVE-ALWAYS-REFUSED-1): Auto Play Next to a clip whose
    // saved keys carry a user trim (all readings valid) must admit and play the
    // delivered edited curve while preserving the raw measured curve separately.
    Curve measured, savedTrimmed;
    ASSERT_TRUE( Curve::parse( QStringLiteral("0:70:5600:0;599:-10:5600:0"), &measured ) );
    ASSERT_TRUE( Curve::parse( QStringLiteral("0:80:5600:0;599:0:5600:0"), &savedTrimmed ) );
    bool keptSaved = false;
    const Curve deliveredTrimmed = deliveryCurve(
        measured, savedTrimmed, true, 600, 0, 599, 0, 0, 0, &savedTrimmed, &keptSaved );
    ASSERT_TRUE( keptSaved );
    ASSERT_TRUE( deliveredTrimmed.serialize() == savedTrimmed.serialize() );
    // A saved curve that does not fit the relinked cut is discarded in favor of
    // live-trimmed measurements, so keptSaved must be false (curve_source=live_trim).
    Curve staleLongSaved;
    ASSERT_TRUE( Curve::parse( QStringLiteral("0:80:5600:0;1199:0:5600:0"), &staleLongSaved ) );
    bool keptStale = true;
    const Curve deliveredLiveTrim = deliveryCurve(
        measured, staleLongSaved, true, 600, 0, 599, 10, 0, 0, &staleLongSaved, &keptStale );
    ASSERT_FALSE( keptStale );
    ASSERT_FALSE( deliveredLiveTrim.serialize() == measured.serialize() );
    // Old r18 behavior stored only measured keys, refusing deliveredTrimmed on Auto Play Next:
    const LookTarget visit{ 3, &savedTrimmed, true, true };
    const CompletedLookSample r18Proof{ visit, 7, 0, 599, 0, measured.serialize(), QString() };
    ASSERT_FALSE( r18Proof.matches( visit, 7, deliveredTrimmed, 600, 0, 599, true ) );
    // r19 keeps measured keys in `keys` and sets `deliveredKeys` only for the current
    // Auto Play Next ticket; ticket-less sites (allowDelivered=false) still require `keys`:
    const CompletedLookSample r19Proof{
        visit, 7, 0, 599, 0, measured.serialize(), deliveredTrimmed.serialize() };
    ASSERT_TRUE( r19Proof.matches( visit, 7, deliveredTrimmed, 600, 0, 599, true ) );
    ASSERT_FALSE( r19Proof.matches( visit, 7, deliveredTrimmed, 600, 0, 599, false ) );
    ASSERT_TRUE( r19Proof.matches( visit, 7, measured, 600, 0, 599, false ) );
    ASSERT_TRUE( r19Proof.keys == measured.serialize() );
    ASSERT_FALSE( r19Proof.keys == r19Proof.deliveredKeys );
    AutomatedLook look;
    look.enabled = look.gradeLanded = look.needsCurve = true;
    look.curveApplied = r19Proof.matches( visit, 7, deliveredTrimmed, 600, 0, 599, true );
    look_assist_pump::AnalysisPump pump;
    NextClipAdmission admission;
    int plays = 0;
    admission.complete( pump, admission.begin(), [&]() { return look.ready(); },
                        [&]() { ++plays; }, [&]() { --plays; } );
    ASSERT_EQ( 1, plays );

    // Constant 1-key measurement with a saved 2-key ramp also admits delivered ramp
    // on Auto Play Next while ticket-less sites still require the 1-key measurement.
    Curve constantMeasured, savedRamp;
    ASSERT_TRUE( Curve::parse( QStringLiteral("0:50:5600:0"), &constantMeasured ) );
    ASSERT_TRUE( Curve::parse( QStringLiteral("0:120:5700:-1;599:40:5700:-1"), &savedRamp ) );
    ASSERT_TRUE( constantSampleForCut( constantMeasured, 600, 0, 599, 0 ) );
    const Curve deliveredRamp = deliveryCurve(
        constantMeasured, savedRamp, true, 600, 0, 599, 0, 0, 0, &savedRamp );
    const CompletedLookSample constantProof{
        visit, 7, 0, 599, 0, constantMeasured.serialize(), deliveredRamp.serialize() };
    ASSERT_TRUE( constantProof.matches( visit, 7, deliveredRamp, 600, 0, 599, true ) );
    ASSERT_FALSE( constantProof.matches( visit, 7, deliveredRamp, 600, 0, 599, false ) );
    ASSERT_TRUE( constantProof.keys == constantMeasured.serialize() );

    const QString src = readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") );
    const int hasMeasuredAt = src.indexOf( QStringLiteral("bool MainWindow::hasMeasuredLookCurve(") );
    const int canReuseAt = src.indexOf( QStringLiteral("\nbool MainWindow::canReuseLookCurve("), hasMeasuredAt );
    ASSERT_TRUE( hasMeasuredAt > 0 && canReuseAt > hasMeasuredAt );
    ASSERT_TRUE( src.mid( hasMeasuredAt, canReuseAt - hasMeasuredAt ).contains( QStringLiteral("m_nextClipAdmission.pending()") ) );
    const int startAt = src.indexOf( QStringLiteral("void MainWindow::startDynamicLookAssistSamplingForReceipt(") );
    const int endAt = src.indexOf( QStringLiteral("\nvoid MainWindow::applyDynamicLookAssistManualOffset("), startAt );
    ASSERT_TRUE( startAt > 0 && endAt > startAt );
    const QString body = src.mid( startAt, endAt - startAt );
    ASSERT_TRUE( body.contains( QStringLiteral("const QString acceptedDeliveredKeys = m_nextClipAdmission.current( sampledTicket )") ) );
    const int proofAt = body.indexOf( QStringLiteral("m_completedLookSample = { sampledTarget, result.generation, cutIn0, cutOut0,") );
    ASSERT_TRUE( proofAt > 0 );
    const QString proofStmt = body.mid( proofAt, 200 );
    ASSERT_TRUE( proofStmt.contains( QStringLiteral("sampledAnchor, measuredKeys, acceptedDeliveredKeys") ) );
    ASSERT_FALSE( proofStmt.contains( QStringLiteral("sampledAnchor, result.curve.serialize()") ) );
    ASSERT_TRUE( body.contains( QStringLiteral("curve_source=%3") ) );
    ASSERT_TRUE( body.contains( QStringLiteral("keptSavedEdit ? QStringLiteral(\"saved_edit\") : QStringLiteral(\"live_trim\")") ) );
    ASSERT_TRUE( body.contains( QStringLiteral("measured_keyframes=%4 measured_dynamic=%5") ) );
    ASSERT_TRUE( body.contains( QStringLiteral("keys=%9 measured_keys=%10") ) );
}

TEST(LookAssistLifecycle, R27SessionSmokeAcceptsAdmittedAutoNextDeliveredCurve)
{
    using namespace look_assist_lifecycle;
    using Curve = lookassist::LookAssistKeyframeCurve;
    // B1 (sol + opus r26): after Auto Play Next admits a saved edit or saved ramp over
    // a constant measurement, admission.complete() clears m_pending BEFORE triggering Play.
    // The session-smoke observer must honor m_sessionPlayOrigin.ownsNext() instead of
    // re-calling automatedLookState() with allowDelivered=false after the ticket cleared.
    const auto checkCase = []( const char *measuredText, const char *savedText )
    {
        Curve measured, saved;
        ASSERT_TRUE( Curve::parse( QString::fromLatin1( measuredText ), &measured ) );
        ASSERT_TRUE( Curve::parse( QString::fromLatin1( savedText ), &saved ) );
        bool keptSaved = false;
        const Curve delivered = deliveryCurve(
            measured, saved, true, 600, 0, 599, 0, 0, 0, &saved, &keptSaved );
        ASSERT_TRUE( keptSaved );
        const LookTarget visit{ 5, &saved, true, true };
        const CompletedLookSample proof{
            visit, 9, 0, 599, 0, measured.serialize(), delivered.serialize() };
        AutomatedLook admittedLook;
        admittedLook.enabled = admittedLook.gradeLanded = admittedLook.needsCurve = true;
        admittedLook.curveApplied = proof.matches( visit, 9, delivered, 600, 0, 599, true );
        ASSERT_TRUE( admittedLook.ready() );

        look_assist_pump::AnalysisPump pump;
        NextClipAdmission admission;
        SessionPlayOrigin origin;
        bool playing = false;
        admission.complete( pump, admission.begin(), [&]() { return admittedLook.ready(); },
                            [&]() {
                                const auto before = origin.starts;
                                playing = true;
                                origin.started();
                                origin.confirmNext( before, visit, playing );
                            },
                            [&]() { playing = false; } );
        ASSERT_TRUE( playing );
        ASSERT_FALSE( admission.pending() );
        ASSERT_TRUE( origin.ownsNext( visit ) );
        // Re-running readiness with the cleared ticket would wrongly refuse this delivered curve.
        ASSERT_FALSE( proof.matches( visit, 9, delivered, 600, 0, 599, admission.pending() ) );
        // An un-admitted manual Play on the same row still fails ownsNext().
        origin.started();
        ASSERT_FALSE( origin.ownsNext( visit ) );
    };
    checkCase( "0:70:5600:0;599:-10:5600:0", "0:80:5600:0;599:0:5600:0" );
    checkCase( "0:50:5600:0", "0:120:5700:-1;599:40:5700:-1" );

    const QString src = readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") );
    const int runningGuardAt = src.indexOf( QStringLiteral("!m_sessionPlayOrigin.ownsNext( automatedLookTarget() )") );
    const int firstStartCheckAt = src.indexOf( QStringLiteral("if( !m_automatedLookWaitTimer.isValid() && !running )"), runningGuardAt );
    const int startPlayAt = src.indexOf( QStringLiteral("if( !running ) startPlayForAutoSessionSmoke();"), firstStartCheckAt );
    ASSERT_TRUE( runningGuardAt > 0 && firstStartCheckAt > runningGuardAt && startPlayAt > firstStartCheckAt );
    const QString between = src.mid( firstStartCheckAt, startPlayAt - firstStartCheckAt );
    const int notRunningIfAt = between.indexOf( QStringLiteral("if( !running )") );
    const int lookStateAt = between.indexOf( QStringLiteral("const auto look = automatedLookState();") );
    const int lookReadyAt = between.indexOf( QStringLiteral("if( !look.ready() ) return;") );
    ASSERT_TRUE( notRunningIfAt > 0 && lookStateAt > notRunningIfAt && lookReadyAt > lookStateAt );
    // fable r27 note: confirm both look-readiness statements lie strictly inside the `if( !running ) { ... }` block.
    const int blockOpen = between.indexOf( QLatin1Char('{'), notRunningIfAt );
    ASSERT_TRUE( blockOpen > notRunningIfAt && blockOpen < lookStateAt );
    int depth = 1;
    int blockClose = -1;
    for( int i = blockOpen + 1; i < between.size(); ++i )
    {
        if( between.at( i ) == QLatin1Char('{') ) ++depth;
        else if( between.at( i ) == QLatin1Char('}') && --depth == 0 )
        {
            blockClose = i;
            break;
        }
    }
    ASSERT_TRUE( blockClose > lookReadyAt );
}

TEST(LookAssistLifecycle, R28NoLookAssistEnvSkipsDeadlineTimerAndPreservesImports)
{
    // sol r27 B1: with MLVAPP_NO_LOOK_ASSIST=1 no Look Assist preparation clock is armed,
    // so openMlvSet continues importing B.MLV even past 180 s and no LOOK_ASSIST_TIMEOUT fires.
    ASSERT_TRUE( look_assist_lifecycle::mayStartLookWork( 1, 1, 1 ) );
    const QString src = readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") );
    const QString needle = QStringLiteral("m_automatedLookWaitTimer.start();");
    int count = 0;
    int guardedCount = 0;
    for( int pos = src.indexOf( needle ); pos >= 0; pos = src.indexOf( needle, pos + needle.size() ) )
    {
        ++count;
        const QString guard = src.mid( qMax( 0, pos - 220 ), qMin( 220, pos ) );
        const bool directEnv = guard.contains( QStringLiteral("!export_receipt::isLookAssistDisabledByEnv()") );
        const bool cachedEnv = guard.contains( QStringLiteral("const bool lookAssistDisabled = export_receipt::isLookAssistDisabledByEnv();") )
            && guard.contains( QStringLiteral("if( !lookAssistDisabled )") );
        if( directEnv || cachedEnv ) ++guardedCount;
    }
    ASSERT_EQ( 4, count );
    ASSERT_EQ( 4, guardedCount );

    // Startup: autoplay with MLVAPP_NO_LOOK_ASSIST=1 leaves timer unarmed before openMlvSet.
    const int startupEntry = src.indexOf( QStringLiteral("startupBudget( m_automatedLookWaitTimer )") );
    const int startupOpen = src.indexOf( QStringLiteral("openMlvSet( startupFiles );"), startupEntry );
    ASSERT_TRUE( startupEntry > 0 && startupOpen > startupEntry );
    ASSERT_TRUE( src.mid( startupEntry, startupOpen - startupEntry ).contains( QStringLiteral("!export_receipt::isLookAssistDisabledByEnv()") ) );

    // Profile: opt-out skips arming the preparation timer.
    const int profileEntry = src.indexOf( QStringLiteral("profileBudget( m_automatedLookWaitTimer )") );
    const int profileOpen = src.indexOf( QStringLiteral("importNewMlv( options.inputPath );"), profileEntry );
    ASSERT_TRUE( profileEntry > 0 && profileOpen > profileEntry );
    ASSERT_TRUE( src.mid( profileEntry, profileOpen - profileEntry ).contains( QStringLiteral("!export_receipt::isLookAssistDisabledByEnv()") ) );

    // Session smoke: opt-out skips arming before openMlvSet, allows only the first clip start,
    // and keeps later un-admitted non-running visits gated on NEXT_PLAY_TARGET_CHANGED.
    const int sessionBegin = src.indexOf( QStringLiteral("auto_session_smoke.begin dir=") );
    const int sessionOpen = src.indexOf( QStringLiteral("openMlvSet( paths );"), sessionBegin );
    ASSERT_TRUE( sessionBegin > 0 && sessionOpen > sessionBegin );
    const QString sessionSetup = src.mid( sessionBegin, sessionOpen - sessionBegin );
    ASSERT_TRUE( sessionSetup.contains( QStringLiteral("const bool lookAssistDisabled = export_receipt::isLookAssistDisabledByEnv();") ) );
    ASSERT_TRUE( sessionSetup.contains( QStringLiteral("if( !lookAssistDisabled )") ) );
    const int firstCheck = src.indexOf( QStringLiteral("if( !m_automatedLookWaitTimer.isValid() && !running )"), sessionOpen );
    const int startPlay = src.indexOf( QStringLiteral("if( !running ) startPlayForAutoSessionSmoke();"), firstCheck );
    const int clipStarted = src.indexOf( QStringLiteral("st->clipPlayStarted = true;"), startPlay );
    ASSERT_TRUE( firstCheck > sessionOpen && startPlay > firstCheck && clipStarted > startPlay );
    const QString firstGuard = src.mid( firstCheck, startPlay - firstCheck );
    ASSERT_TRUE( firstGuard.contains( QStringLiteral("if( st->firstVisitStarted || !lookAssistDisabled )") ) );
    ASSERT_TRUE( src.mid( startPlay, clipStarted - startPlay + 30 ).contains( QStringLiteral("st->firstVisitStarted = true;") ) );
}

TEST(LookAssistLifecycle, R18ProfilePostWarmupSeekPumpChecksAndBoundsBudget)
{
    const QString src = readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") );
    const int beginAt = src.indexOf( QStringLiteral("play-action-smoke-begin") );
    const int initAt = src.indexOf( QStringLiteral("playActionSmokeInitialFrame ="), beginAt );
    ASSERT_TRUE( beginAt > 0 && initAt > beginAt );
    const QString seekBlock = src.mid( beginAt, initAt - beginAt );
    const int preCheckAt = seekBlock.indexOf( QStringLiteral("if( !profileReady( &renderFailure ) ) return 14;") );
    const int setSliderAt = seekBlock.indexOf( QStringLiteral("ui->horizontalSliderPosition->setValue( startFrame );") );
    const int pumpSliceAt = seekBlock.indexOf( QStringLiteral("const int seekPumpMs = profileSlice( 10 );") );
    const int pumpCallAt = seekBlock.indexOf( QStringLiteral("if( seekPumpMs ) qApp->processEvents( QEventLoop::AllEvents, seekPumpMs );") );
    const int postCheckAt = seekBlock.lastIndexOf( QStringLiteral("if( !profileReady( &renderFailure ) ) return 14;") );
    ASSERT_TRUE( preCheckAt > 0 && setSliderAt > preCheckAt && pumpSliceAt > setSliderAt
                 && pumpCallAt > pumpSliceAt && postCheckAt > pumpCallAt );
    ASSERT_FALSE( seekBlock.contains( QStringLiteral("qApp->processEvents( QEventLoop::AllEvents );") ) );
}

TEST(LookAssistScene, PreparationNeverBorrowsFractionalMilliseconds)
{
    using namespace look_assist_lifecycle;
    ASSERT_EQ( 0, wholeLookBudgetMs( -1 ) );
    ASSERT_EQ( 2000, wholeLookBudgetMs( 178000000000LL ) );
    ASSERT_EQ( 1999, wholeLookBudgetMs( 178000900000LL ) );
    ASSERT_EQ( 0, wholeLookBudgetMs( 179999999999LL ) );
    ASSERT_EQ( 0, wholeLookBudgetMs( 180002000000LL ) );
    NextClipAdmission::Clock::time_point now{};
    NextClipAdmission next( [&]() { return now; } );
    next.begin();
    now += std::chrono::microseconds( 178000900 );
    ASSERT_EQ( 1999, next.remainingMs() );
    ASSERT_FALSE( mayStartLookWork( 2000, next.remainingMs(), 2000 ) );
}

TEST(LookAssistScene, AutoNextCleanupPreservesGpuFallbackAndReplacementNotices)
{
    struct Bar {
        QString text;
        int clears = 0;
        int lastTimeout = -1;
        std::function<void()> onClear;
        void showMessage( const QString &value, int timeout ) { text = value; lastTimeout = timeout; }
        QString currentMessage() const { return text; }
        void clearMessage() { ++clears; text.clear(); if( onClear ) onClear(); }
    } bar;
    QString activeGpuNotice;
    look_assist_lifecycle::ProgressMessage progress;
    progress.setPersistentNoticeProvider( [&]() { return activeGpuNotice; } );
    const QString warning = QStringLiteral("GPU playback stopped. Playback continues on the CPU.");
    const QString analyzing = QStringLiteral("Analyzing Look Assist...");
    const QString wb = QStringLiteral("Solving white balance...");
    const QString next = QStringLiteral("Analyzing Look Assist for next clip...");
    const QString refusal = QStringLiteral("Look Assist was not ready in time. Automatic playback stopped.");

    // A2 (startup warning active): progress updates must never displace it and cleanup keeps it.
    activeGpuNotice = warning;
    bar.showMessage( warning, 0 );
    progress.clear( &bar );
    ASSERT_TRUE( bar.text == warning );
    progress.show( &bar, analyzing );
    ASSERT_TRUE( bar.text == warning );
    ASSERT_EQ( 0, bar.lastTimeout );
    progress.show( &bar, wb );
    ASSERT_TRUE( bar.text == warning );
    progress.clear( &bar );
    ASSERT_TRUE( bar.text == warning );

    // A3 (Auto Next refusal while GPU warning active): persistent warning stays visible without expiry.
    progress.showTemporary( &bar, refusal, 10000 );
    ASSERT_TRUE( bar.text == warning );
    ASSERT_EQ( 0, bar.lastTimeout );

    // A2 (GPU fault lands between two progress updates): subsequent progress preserves warning.
    activeGpuNotice.clear();
    bar.clearMessage();
    bar.clears = 0;
    progress.show( &bar, analyzing );
    ASSERT_TRUE( bar.text == analyzing );
    activeGpuNotice = warning;
    bar.showMessage( warning, 0 );
    progress.show( &bar, wb );
    ASSERT_TRUE( bar.text == warning );
    progress.clear( &bar );
    ASSERT_TRUE( bar.text == warning );

    // A2 (GPU notice active before sink updates bar): cleanup clears stale progress and restores warning.
    activeGpuNotice.clear();
    bar.clearMessage();
    bar.clears = 0;
    progress.show( &bar, analyzing );
    ASSERT_TRUE( bar.text == analyzing );
    activeGpuNotice = warning;
    progress.clear( &bar );
    ASSERT_TRUE( bar.text == warning );
    ASSERT_EQ( 0, bar.lastTimeout );

    // Reentrant clear that drops the GPU notice must not resurrect the cleared warning.
    activeGpuNotice.clear();
    bar.clearMessage();
    bar.clears = 0;
    progress.show( &bar, analyzing );
    activeGpuNotice = warning;
    bar.onClear = [&]() { activeGpuNotice.clear(); };
    progress.clear( &bar );
    ASSERT_TRUE( bar.text.isEmpty() );
    bar.onClear = {};

    // A3 (no GPU warning active): temporary refusal shows for 10s and retires progress ownership.
    progress.show( &bar, next );
    bar.clears = 0;
    progress.showTemporary( &bar, refusal, 10000 );
    ASSERT_TRUE( bar.text == refusal );
    ASSERT_EQ( 10000, bar.lastTimeout );
    progress.clear( &bar );
    ASSERT_TRUE( bar.text == refusal );
    ASSERT_EQ( 0, bar.clears );

    // Once retired, the same text posted by another owner is unrelated.
    bar.showMessage( next, 0 );
    progress.clear( &bar );
    ASSERT_EQ( 0, bar.clears );

    progress.show( &bar, next );
    bar.onClear = [&]() { progress.show( &bar, QStringLiteral("Keyframing Look...") ); };
    progress.clear( &bar );
    ASSERT_TRUE( bar.text == QStringLiteral("Keyframing Look...") );
    bar.onClear = {};
    progress.clear( &bar );
    ASSERT_TRUE( bar.text.isEmpty() );
    ASSERT_EQ( 2, bar.clears );

    // MainWindow must wire GpuDeviceLossBreaker::currentNotice() and route Auto Next refusal through showTemporary.
    const QString src = readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") );
    const int providerAt = src.indexOf( QStringLiteral("m_lookAssistProgressMessage.setPersistentNoticeProvider(") );
    const int sinkAt = src.indexOf( QStringLiteral("GpuDeviceLossBreaker::setNoticeSink(") );
    ASSERT_TRUE( providerAt > 0 && sinkAt > providerAt );
    ASSERT_TRUE( src.mid( providerAt, sinkAt - providerAt ).contains( QStringLiteral("GpuDeviceLossBreaker::currentNotice()") ) );
    const int resumeStart = src.indexOf( QStringLiteral("void MainWindow::maybeResumeAutoPlayNextAfterLookAssist(") );
    const int resumeEnd = src.indexOf( QStringLiteral("\nvoid MainWindow::maybeStartAutoSessionSmokeFromEnv("), resumeStart );
    ASSERT_TRUE( resumeStart > 0 && resumeEnd > resumeStart );
    const QString resumeBody = src.mid( resumeStart, resumeEnd - resumeStart );
    ASSERT_TRUE( resumeBody.contains( QStringLiteral("m_lookAssistProgressMessage.showTemporary(") ) );
    ASSERT_FALSE( resumeBody.contains( QStringLiteral("statusBar()->showMessage(") ) );
}

TEST(LookAssistScene, PreparationChecksLiveControlsFirstClipAndRepeatedWork)
{
    const QString src = readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") );
    const int grade = src.indexOf( QStringLiteral("QByteArray MainWindow::automatedGradeSnapshot()") );
    const int controls = src.indexOf( QStringLiteral("captureReceiptControls( &live );"), grade );
    const int serialize = src.indexOf( QStringLiteral("writeXmlElementsToFile( &xml, &live );"), controls );
    ASSERT_TRUE( grade > 0 && grade < controls && controls < serialize );
    ASSERT_TRUE( src.contains( QStringLiteral("receipt->setSaturation( ui->horizontalSliderSaturation->value() );") ) );
    const int first = src.indexOf( QStringLiteral("void MainWindow::maybeStartAutoSessionSmokeFromEnv") );
    const int timer = src.indexOf( QStringLiteral("m_automatedLookWaitTimer.start();"), first );
    const int open = src.indexOf( QStringLiteral("openMlvSet( paths );"), first );
    const int failure = src.indexOf( QStringLiteral("if( look.failed || !automatedLookBudgetAvailable() )"), open );
    const int play = src.indexOf( QStringLiteral("startPlayForAutoSessionSmoke();"), open );
    ASSERT_TRUE( first > 0 && first < timer && timer < open && open < failure && failure < play );
    ASSERT_TRUE( src.mid( failure, play - failure ).contains( QStringLiteral("qApp->exit( 14 );") ) );
    const int candidate = src.indexOf( QStringLiteral("if( candFrame == analysisFrame ) continue;") );
    const int check = src.indexOf( QStringLiteral("if( !automatedLookBudgetAvailable() ) return;"), candidate );
    const int probe = src.indexOf( QStringLiteral("get_fast_subsampled_raw_thumbnail("), candidate );
    ASSERT_TRUE( candidate > 0 && candidate < check && check < probe );
    const int timerCheck = src.indexOf( QStringLiteral("if( !stillWaiting && !( stillCurrent && playing ) ) return;") );
    const int deferred = src.indexOf( QStringLiteral("scheduleLookAssistAfterPlay( ACTIVE_RECEIPT, manualEditSerialAtDefer, baselineAllowed );"), timerCheck );
    ASSERT_TRUE( timerCheck > 0 && timerCheck < deferred );
}

TEST(LookAssistScene, DelayedAnalysisRejectsASeekOrReplacedPresentation)
{
    using look_assist_lifecycle::currentPausedSample;
    ASSERT_TRUE( currentPausedSample( 1, 1, 2, 2, true ) );
    ASSERT_FALSE( currentPausedSample( 0, 1, 2, 2, true ) );
    ASSERT_FALSE( currentPausedSample( 1, 1, 2, 3, true ) );
    ASSERT_FALSE( currentPausedSample( 1, 1, 2, 2, false ) );
    ASSERT_FALSE( currentPausedSample( -1, -1, 2, 2, true ) );
}

TEST(LookAssistScene, P1LifecyclePlayRaceDrainTimeoutAndEarlyDisconnect)
{
    // P0-6: Playback skip, post-play resume, & drainUntil timeout abort predicates.
    ASSERT_TRUE( look_assist_lifecycle::shouldSkipDueToPlayback( true ) );
    ASSERT_FALSE( look_assist_lifecycle::shouldSkipDueToPlayback( false ) );
    ASSERT_TRUE( look_assist_lifecycle::shouldAbortOnRenderDrainTimeout( false ) );
    ASSERT_FALSE( look_assist_lifecycle::shouldAbortOnRenderDrainTimeout( true ) );

    ASSERT_TRUE( look_assist_lifecycle::shouldResumeAfterPlayStop( true, true, true, true, false, true ) );
    ASSERT_FALSE( look_assist_lifecycle::shouldResumeAfterPlayStop( false, true, true, true, false, true ) );
    ASSERT_FALSE( look_assist_lifecycle::shouldResumeAfterPlayStop( true, false, true, true, false, true ) );
    ASSERT_FALSE( look_assist_lifecycle::shouldResumeAfterPlayStop( true, true, false, true, false, true ) );
    ASSERT_FALSE( look_assist_lifecycle::shouldResumeAfterPlayStop( true, true, true, false, false, true ) );
    ASSERT_FALSE( look_assist_lifecycle::shouldResumeAfterPlayStop( true, true, true, true, true, true ) );
    ASSERT_FALSE( look_assist_lifecycle::shouldResumeAfterPlayStop( true, true, true, true, false, false ) );

    // P1-13: Early disconnect predicate fires whenever clip is unloaded, generation superseded, switched, or disabled.
    ASSERT_FALSE( look_assist_lifecycle::shouldDisconnectDeferredFrameReadyEarly( true, true, true, true ) );
    ASSERT_TRUE( look_assist_lifecycle::shouldDisconnectDeferredFrameReadyEarly( false, true, true, true ) );
    ASSERT_TRUE( look_assist_lifecycle::shouldDisconnectDeferredFrameReadyEarly( true, false, true, true ) );
    ASSERT_TRUE( look_assist_lifecycle::shouldDisconnectDeferredFrameReadyEarly( true, true, false, true ) );
    ASSERT_TRUE( look_assist_lifecycle::shouldDisconnectDeferredFrameReadyEarly( true, true, true, false ) );

    const QString window = readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") );
    // P0-6: AnalysisPump::drainUntil is ONLY ever called inside beginSession()/endSession() (exactly 1 site in MainWindow.cpp);
    // non-session routes (inline applyLookAssistFromFrameReady + toggle) use non-pumping, non-blocking drainRenderAndPrepBoundedNoPump()
    // with isIdleNoWait(), std::try_to_lock, and strict boundMs enforcement.
    ASSERT_EQ( 1, window.count( QStringLiteral("m_lookAssistPump.drainUntil(") ) );
    ASSERT_TRUE( window.contains( QStringLiteral("automatedLookBudgetAvailable( kToggleDrainBoundMs )") ) );
    ASSERT_EQ( 3, window.count( QStringLiteral("renderIdle = renderIdle && drainAllowed();") ) );
    const int noPumpFn = window.indexOf( QStringLiteral("bool MainWindow::drainRenderAndPrepBoundedNoPump(") );
    const int applyFromReady = window.indexOf( QStringLiteral("void MainWindow::applyLookAssistFromFrameReady(") );
    ASSERT_TRUE( noPumpFn > 0 && applyFromReady > noPumpFn );
    const QString noPumpBody = window.mid( noPumpFn, applyFromReady - noPumpFn );
    ASSERT_TRUE( noPumpBody.contains( QStringLiteral("m_pRenderThread->isIdleNoWait()") ) );
    ASSERT_FALSE( noPumpBody.contains( QStringLiteral("m_pRenderThread->isIdle()") ) );
    ASSERT_TRUE( noPumpBody.contains( QStringLiteral("std::try_to_lock") ) );
    ASSERT_TRUE( noPumpBody.contains( QStringLiteral("return idle && observedNs < boundNs;") ) );
    const int applyFromReadyEnd = window.indexOf( QStringLiteral("MainWindow::LookAssistApplyTimingScope::LookAssistApplyTimingScope("), applyFromReady );
    ASSERT_TRUE( applyFromReady > 0 && applyFromReadyEnd > applyFromReady );
    const QString applyFromReadyBody = window.mid( applyFromReady, applyFromReadyEnd - applyFromReady );
    // Inline route: non-pumping bounded drain precedes abort check, prepareBaselineBeforeApply, and applyLookAssistToReceipt.
    const int inlineDrain = applyFromReadyBody.indexOf( QStringLiteral("drainRenderAndPrepBoundedNoPump( kRenderDrainBoundMs, &renderWaitMs )") );
    const int inlineAbort = applyFromReadyBody.indexOf( QStringLiteral("if( look_assist_lifecycle::shouldAbortOnRenderDrainTimeout( renderIdle ) )"), inlineDrain );
    const int inlinePrep = applyFromReadyBody.indexOf( QStringLiteral("prepareBaselineBeforeApply( receipt );"), inlineAbort );
    const int inlineApply = applyFromReadyBody.indexOf( QStringLiteral("applyLookAssistToReceipt( receipt, analysisFrame );"), inlinePrep );
    ASSERT_TRUE( inlineDrain > 0 && inlineAbort > inlineDrain && inlinePrep > inlineAbort && inlineApply > inlinePrep );
    // Worker route: beginSession precedes m_lookAssistPump.drainUntil, which precedes abort check, prepareBaselineBeforeApply, and applyLookAssistToReceipt.
    const int workerBegin = applyFromReadyBody.indexOf( QStringLiteral("m_lookAssistPump.beginSession("), inlineApply );
    const int workerDrain = applyFromReadyBody.indexOf( QStringLiteral("m_lookAssistPump.drainUntil("), workerBegin );
    const int workerAbort = applyFromReadyBody.indexOf( QStringLiteral("if( look_assist_lifecycle::shouldAbortOnRenderDrainTimeout( renderIdle ) )"), workerDrain );
    const int workerPrep = applyFromReadyBody.indexOf( QStringLiteral("prepareBaselineBeforeApply( receipt );"), workerAbort );
    const int workerApply = applyFromReadyBody.indexOf( QStringLiteral("applyLookAssistToReceipt( receipt, analysisFrame );"), workerPrep );
    ASSERT_TRUE( workerBegin > inlineApply && workerDrain > workerBegin && workerAbort > workerDrain && workerPrep > workerAbort && workerApply > workerPrep );
    ASSERT_EQ( 2, applyFromReadyBody.count( QStringLiteral("prepareBaselineBeforeApply( receipt );") ) );
    ASSERT_TRUE( applyFromReadyBody.mid( workerAbort, workerPrep - workerAbort ).contains( QStringLiteral("m_lookAssistPump.endSession()") ) );
    ASSERT_TRUE( applyFromReadyBody.mid( workerAbort, workerPrep - workerAbort ).contains( QStringLiteral("m_lastLookAssistFrameReadyAborted = true;") ) );
    // Three callers stop on an aborted analysis; the one of setSliders says so to kept_grade::gradeOnFrame.
    ASSERT_EQ( 2, window.count( QStringLiteral("if( m_lastLookAssistFrameReadyAborted ) return;") ) );
    ASSERT_EQ( 1, window.count( QStringLiteral("return !m_lastLookAssistFrameReadyAborted;") ) );

    // P0-6: Toggle ON/OFF runs non-pumping drainRenderAndPrepBoundedNoPump BEFORE mutating setLookAssistEnabled(checked)
    // and reverts ui->checkBoxLookAssistEnable under QSignalBlocker on timeout (zero partial state).
    const int toggleFn = window.indexOf( QStringLiteral("void MainWindow::on_checkBoxLookAssistEnable_clicked( bool checked )") );
    const int toggleDrain = window.indexOf( QStringLiteral("drainRenderAndPrepBoundedNoPump( kToggleDrainBoundMs, &toggleWaitMs )"), toggleFn );
    const int toggleAbort = window.indexOf( QStringLiteral("shouldAbortOnRenderDrainTimeout( toggleRenderIdle )"), toggleDrain );
    const int toggleRevert = window.indexOf( QStringLiteral("ui->checkBoxLookAssistEnable->setChecked( previousEnabled );"), toggleAbort );
    const int toggleMutateEnabled = window.indexOf( QStringLiteral("ACTIVE_RECEIPT->setLookAssistEnabled( checked );"), toggleFn );
    const int toggleRestore = window.indexOf( QStringLiteral("restoreLookAssistBaseline( ACTIVE_RECEIPT );"), toggleMutateEnabled );
    ASSERT_TRUE( toggleFn > 0 && toggleDrain > toggleFn && toggleAbort > toggleDrain && toggleRevert > toggleAbort && toggleMutateEnabled > toggleRevert && toggleRestore > toggleMutateEnabled );

    // P0-6 + P1-13: Play-race guards + resumePendingLookAssistAfterPlayStop / executePendingLookAssistResume wired into
    // on_actionPlay_toggled(!checked), invoking applyLookAssistFromFrameReady directly (bypassing WarmupHq catch-22)
    // with resumeGen + m_lookAssistPump.hold(...) deferral if a pump session is open.
    ASSERT_TRUE( window.count( QStringLiteral("look_assist_lifecycle::shouldSkipDueToPlayback(") ) >= 6 );
    ASSERT_TRUE( window.count( QStringLiteral("scheduleLookAssistAfterPlay(") ) >= 6 );
    ASSERT_TRUE( window.contains( QStringLiteral("reason=playing_at_delivery generation=%1") ) );
    const int resumeFn = window.indexOf( QStringLiteral("void MainWindow::resumePendingLookAssistAfterPlayStop()") );
    ASSERT_TRUE( resumeFn > 0 && applyFromReady > resumeFn );
    const QString resumeBody = window.mid( resumeFn, applyFromReady - resumeFn );
    ASSERT_TRUE( resumeBody.contains( QStringLiteral("const uint64_t resumeGen = ++m_lookAssistDeferredGeneration;") ) );
    ASSERT_TRUE( resumeBody.contains( QStringLiteral("|| m_lookAssistDeferredGeneration != resumeGen") ) );
    ASSERT_TRUE( resumeBody.contains( QStringLiteral("if( m_lookAssistPump.sessionOpen() )\n    {\n        m_lookAssistPump.hold(") ) );
    ASSERT_TRUE( resumeBody.contains( QStringLiteral("applyLookAssistFromFrameReady( ACTIVE_RECEIPT, stoppedFrame );") ) );
    ASSERT_FALSE( resumeBody.contains( QStringLiteral("on_checkBoxLookAssistEnable_clicked( true )") ) );
    const int playToggled = window.indexOf( QStringLiteral("void MainWindow::on_actionPlay_toggled(bool checked)") );
    ASSERT_TRUE( playToggled > 0 );
    const int playStopDrain = window.indexOf( QStringLiteral("drainPlaybackPrepInFlight( \"play-stop\", 2000 );"), playToggled );
    const int playStopResume = window.indexOf( QStringLiteral("resumePendingLookAssistAfterPlayStop();"), playToggled );
    ASSERT_TRUE( playStopDrain > playToggled && playStopResume > playStopDrain );

    // P1-13: Monotonic m_lookAssistDeferredGeneration + early disconnect BEFORE isLookAssistFrameSettledForAnalysis
    // in BOTH setSliders and toggle callbacks + 3000ms retry timers.
    ASSERT_TRUE( window.count( QStringLiteral("const uint64_t expectedDeferredGen = ++m_lookAssistDeferredGeneration;") ) == 2 );
    ASSERT_TRUE( window.count( QStringLiteral("m_lookAssistDeferredGeneration == expectedDeferredGen") ) >= 4 );
    for( const QString &where : { QStringLiteral("look-assist-setsliders-frame-ready"), QStringLiteral("look-assist-toggle-frame-ready") } )
    {
        const int ownerCheck = window.indexOf( where );
        ASSERT_TRUE( ownerCheck > 0 );
        const int earlyCheck = window.lastIndexOf( QStringLiteral("shouldDisconnectDeferredFrameReadyEarly("), ownerCheck );
        const int settleCheck = window.lastIndexOf( QStringLiteral("isLookAssistFrameSettledForAnalysis("), ownerCheck );
        ASSERT_TRUE( earlyCheck > 0 && settleCheck > earlyCheck && ownerCheck > settleCheck );
    }
}

TEST(LookAssistScene, P1ResetReceiptManualEditsFlavorImportPasteAndOwnershipParity)
{
    // P1-10: ProgrammaticSliderScope, manual-edit async invalidation, and Toggle-OFF restore guard.
    int depth = 0;
    ASSERT_TRUE( look_assist_lifecycle::shouldInvalidateAsyncOnManualEdit( false, depth, true ) );
    ASSERT_FALSE( look_assist_lifecycle::shouldInvalidateAsyncOnManualEdit( true, depth, true ) );
    ASSERT_FALSE( look_assist_lifecycle::shouldInvalidateAsyncOnManualEdit( false, depth, false ) );
    {
        look_assist_lifecycle::ProgrammaticSliderScope scope( depth );
        ASSERT_EQ( 1, depth );
        ASSERT_FALSE( look_assist_lifecycle::shouldInvalidateAsyncOnManualEdit( false, depth, true ) );
    }
    ASSERT_EQ( 0, depth );

    ASSERT_TRUE( look_assist_lifecycle::shouldRestoreBaselineOnToggleOff( true, true ) );
    ASSERT_FALSE( look_assist_lifecycle::shouldRestoreBaselineOnToggleOff( true, false ) );
    ASSERT_FALSE( look_assist_lifecycle::shouldRestoreBaselineOnToggleOff( false, true ) );
    ASSERT_FALSE( look_assist_lifecycle::shouldRestoreBaselineOnToggleOff( false, false ) );

    // P1-11a: Classic graded receipt (empty flavor, baselineValid=true) selects "classic" when no env override is active;
    // fresh ungraded clip / legacy ungraded Default Receipt (baselineValid=false, empty flavor) keeps user's current UI selector.
    ASSERT_EQ( std::string("classic"),
               look_assist_lifecycle::effectiveSelectorFlavorForLoadedReceipt( QString(), true, false ).toStdString() );
    ASSERT_TRUE( look_assist_lifecycle::effectiveSelectorFlavorForLoadedReceipt( QString(), true, true ).isEmpty() );
    ASSERT_TRUE( look_assist_lifecycle::effectiveSelectorFlavorForLoadedReceipt( QString(), false, false ).isEmpty() );
    ASSERT_EQ( std::string("alexa"),
               look_assist_lifecycle::effectiveSelectorFlavorForLoadedReceipt( QStringLiteral("alexa"), true, false ).toStdString() );

    // P1-11c: Cross-receipt paste never copies clip-local baseline fields; clipboard copy & same-receipt do.
    int clipA = 0, clipB = 0, clipboard = 0;
    ASSERT_TRUE( look_assist_lifecycle::shouldCopyClipLocalBaselineOnPaste( &clipA, &clipA, &clipboard ) );
    ASSERT_TRUE( look_assist_lifecycle::shouldCopyClipLocalBaselineOnPaste( &clipboard, &clipA, &clipboard ) );
    ASSERT_FALSE( look_assist_lifecycle::shouldCopyClipLocalBaselineOnPaste( &clipB, &clipboard, &clipboard ) );
    ASSERT_FALSE( look_assist_lifecycle::shouldCopyClipLocalBaselineOnPaste( &clipB, &clipA, &clipboard ) );

    const QString window = readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") );

    // P1-9: Reset Receipt unconditionally invalidates async generation/target + deferred gen + pending-after-play,
    // clears dedup marker + flavor outcome + relabels, and resets baseline chroma smooth before setSliders.
    const int resetAt = window.indexOf( QStringLiteral("void MainWindow::on_actionResetReceipt_triggered()") );
    ASSERT_TRUE( resetAt > 0 );
    const QString resetBody = window.mid( resetAt, 3500 );
    const int resetChroma = resetBody.indexOf( QStringLiteral("ACTIVE_RECEIPT->setLookAssistBaselineChromaSmooth( receipt->lookAssistBaselineChromaSmooth() );") );
    const int resetAsyncGen = resetBody.indexOf( QStringLiteral("++m_lookAssistAsyncGeneration;") );
    const int resetClearApplied = resetBody.indexOf( QStringLiteral("m_lookAssistApplied.clearIf( ACTIVE_RECEIPT );") );
    const int resetClearOutcome = resetBody.indexOf( QStringLiteral("m_lookAssistFlavorOutcome.clear();") );
    const int resetSetSliders = resetBody.indexOf( QStringLiteral("setSliders( ACTIVE_RECEIPT, false );") );
    ASSERT_TRUE( resetChroma > 0 && resetAsyncGen > resetChroma && resetClearApplied > resetAsyncGen && resetClearOutcome > resetClearApplied && resetSetSliders > resetClearOutcome );
    ASSERT_TRUE( resetBody.contains( QStringLiteral("m_lookAssistAsyncTarget = nullptr;") ) );
    ASSERT_TRUE( resetBody.contains( QStringLiteral("++m_lookAssistDeferredGeneration;") ) );
    ASSERT_TRUE( resetBody.contains( QStringLiteral("clearLookAssistPendingAfterPlay();") ) );

    // P1-10: Toggle-OFF restores baseline ONLY when grade actually landed (hadLandedGradeBeforeToggle) and clears baselineValid;
    // manual slider handlers call invalidateLookAssistAsyncOnManualEdit; programmatic init/replay calls use ProgrammaticSliderScope.
    ASSERT_TRUE( window.contains( QStringLiteral("const bool hadLandedGradeBeforeToggle = ACTIVE_RECEIPT->lookAssistGradeLanded();") ) );
    ASSERT_TRUE( window.contains( QStringLiteral("if( look_assist_lifecycle::shouldRestoreBaselineOnToggleOff(\n                ACTIVE_RECEIPT->lookAssistBaselineValid(),\n                hadLandedGradeBeforeToggle ) )") ) );
    ASSERT_TRUE( window.contains( QStringLiteral("invalidateLookAssistAsyncOnManualEdit( \"exposure\" );") ) );
    ASSERT_TRUE( window.contains( QStringLiteral("invalidateLookAssistAsyncOnManualEdit( \"temperature\" );") ) );
    ASSERT_TRUE( window.contains( QStringLiteral("invalidateLookAssistAsyncOnManualEdit( \"tint\" );") ) );
    ASSERT_TRUE( window.contains( QStringLiteral("look_assist_lifecycle::ProgrammaticSliderScope initRawScope(") ) );
    ASSERT_TRUE( window.contains( QStringLiteral("look_assist_lifecycle::ProgrammaticSliderScope camMatrixTempScope(") ) );
    ASSERT_TRUE( window.contains( QStringLiteral("look_assist_lifecycle::ProgrammaticSliderScope rawFixReplayScope(") ) );

    // P1-11: ImportReceipt uses a fresh ReceiptSettings; readXml does NOT unconditionally stamp "classic" on absent flavor
    // (delegating to effectiveSelectorFlavorForLoadedReceipt); replaceReceipt gates ALL baseline fields (including
    // lookAssistBaselineValid & Temperature/Tint) on shouldCopyClipLocalBaselineOnPaste, and chroma baseline under ChromaSmooth.
    const int importAt = window.indexOf( QStringLiteral("void MainWindow::on_actionImportReceipt_triggered()") );
    ASSERT_TRUE( importAt > 0 );
    const QString importBody = window.mid( importAt, 1800 );
    ASSERT_TRUE( importBody.contains( QStringLiteral("ReceiptSettings imported;") ) );
    ASSERT_FALSE( importBody.contains( QStringLiteral("ReceiptSettings imported = *m_pReceiptClipboard;") ) );
    const int readXmlAt = window.indexOf( QStringLiteral("void MainWindow::readXmlElementsFromFile(") );
    const int writeXmlAt = window.indexOf( QStringLiteral("void MainWindow::writeXmlElementsToFile(") );
    ASSERT_TRUE( readXmlAt > 0 && writeXmlAt > readXmlAt );
    const QString readXmlBody = window.mid( readXmlAt, writeXmlAt - readXmlAt );
    ASSERT_FALSE( readXmlBody.contains( QStringLiteral("receipt->setLookAssistFlavor( QStringLiteral(\"classic\") );") ) );
    ASSERT_TRUE( readXmlBody.contains( QStringLiteral("receipt->setLookAssistGradeLanded( receipt->lookAssistEnabled() && receipt->lookAssistBaselineValid() );") ) );
    ASSERT_TRUE( window.contains( QStringLiteral("effectiveSelectorFlavorForLoadedReceipt(") ) );

    const int replaceAt = window.indexOf( QStringLiteral("void MainWindow::replaceReceipt(") );
    const int replaceEnd = window.indexOf( QStringLiteral("bool MainWindow::addClipToExportQueue("), replaceAt );
    ASSERT_TRUE( replaceAt > 0 && replaceEnd > replaceAt );
    const QString replaceBody = window.mid( replaceAt, replaceEnd - replaceAt );
    const int gradCurveMask = replaceBody.indexOf( QStringLiteral("if( paste && cdui->checkBoxGradationCurve->isChecked() )") );
    const int chromaSmoothMask = replaceBody.indexOf( QStringLiteral("if( paste && cdui->checkBoxChromaSmooth->isChecked() )") );
    const int rawCorrectMask = replaceBody.indexOf( QStringLiteral("if( paste && cdui->checkBoxRawCorrectEnable->isChecked() )\n    {") );
    const int gradCurveBaselineCopy = replaceBody.indexOf( QStringLiteral("receiptTarget->setLookAssistBaselineGradationCurve( receiptSource->lookAssistBaselineGradationCurve() );") );
    const int chromaBaselineCopy = replaceBody.indexOf( QStringLiteral("receiptTarget->setLookAssistBaselineChromaSmooth( receiptSource->lookAssistBaselineChromaSmooth() );") );
    const int rawClipLocalGuard = replaceBody.indexOf( QStringLiteral("if( look_assist_lifecycle::shouldCopyClipLocalBaselineOnPaste( receiptTarget, receiptSource, m_pReceiptClipboard ) )\n        {"), rawCorrectMask );
    const int baselineValidCopy = replaceBody.indexOf( QStringLiteral("receiptTarget->setLookAssistBaselineValid( receiptSource->lookAssistBaselineValid() );"), rawCorrectMask );
    ASSERT_TRUE( gradCurveMask > 0 && chromaSmoothMask > gradCurveMask && rawCorrectMask > chromaSmoothMask );
    ASSERT_TRUE( gradCurveBaselineCopy > gradCurveMask && gradCurveBaselineCopy < chromaSmoothMask );
    ASSERT_TRUE( chromaBaselineCopy > chromaSmoothMask && chromaBaselineCopy < rawCorrectMask );
    ASSERT_TRUE( rawClipLocalGuard > rawCorrectMask && baselineValidCopy > rawClipLocalGuard );
    // Audit EVERY setLookAssistBaseline* call inside replaceReceipt: all 15 must be guarded by shouldCopyClipLocalBaselineOnPaste.
    ASSERT_EQ( 3, replaceBody.count( QStringLiteral("look_assist_lifecycle::shouldCopyClipLocalBaselineOnPaste( receiptTarget, receiptSource, m_pReceiptClipboard )") ) );
    const QRegularExpression baselineSetterRe( QStringLiteral("receiptTarget->setLookAssistBaseline\\w+\\(") );
    int baselineSetterCount = 0;
    QRegularExpressionMatchIterator baselineIt = baselineSetterRe.globalMatch( replaceBody );
    while( baselineIt.hasNext() )
    {
        const QRegularExpressionMatch m = baselineIt.next();
        ++baselineSetterCount;
        const int guardBefore = replaceBody.lastIndexOf( QStringLiteral("shouldCopyClipLocalBaselineOnPaste("), m.capturedStart() );
        ASSERT_TRUE( guardBefore > 0 );
    }
    ASSERT_EQ( 15, baselineSetterCount );

    // P1-12b: Both GUI restore paths + applyRawLevelsAutoFix (#1036) check rawlevels::levelsOwnership;
    // manual GUI RAW slider edits record SourceUser; async worker sets colorAnalysisExposureLiftStops.
    ASSERT_TRUE( window.count( QStringLiteral("rawlevels::levelsOwnership(") ) >= 3 );
    ASSERT_TRUE( window.contains( QStringLiteral("ACTIVE_RECEIPT->setRawLevelsSource( rawlevels::SourceUser );") ) );
    ASSERT_EQ( 2, window.count( QStringLiteral("markManualRawLevelsUserOwned();") ) );
    ASSERT_TRUE( window.contains( QStringLiteral("wbRequest.colorAnalysisExposureLiftStops = colorAnalysisExposureLiftStopsCopy;") ) );
}

namespace {

struct SyntheticTungstenRoom
{
    int width = 80;
    int height = 60;
    int downscale = 4;
    int rawWidth = 320;
    int rawHeight = 240;
    int neutralTemperature = 3200;
    int neutralTint = 0;
    bool includeWarmWood = false;
    bool includePurpleGreenNeon = false;
    bool includePureRedMagentaNeon = false;
    bool includeGreenFoliage = false;
    bool includeMostlyAmberPaintedRoom = false;
    bool darkSilhouette = false;
    bool alreadyNeutralAtBase = false;
    bool asymmetricWhitePatchTopLeft = false;
    int displayRenders = 0;
    double lastDisplayExposureStops = 0.0;

    static unsigned char clampByte( double v )
    {
        return static_cast<unsigned char>( qBound( 0, static_cast<int>( qRound( v ) ), 255 ) );
    }

    LookAssistRenderBalanceFn displayRenderer()
    {
        return [this]( double exposureStops, int temperature, int tint, LookAssistRenderedPicture *out ) -> bool
        {
            ++displayRenders;
            lastDisplayExposureStops = exposureStops;
            if( !out ) return false;
            out->width = width;
            out->height = height;
            out->downscaleFactor = downscale;
            out->rgb.assign( static_cast<size_t>( width ) * static_cast<size_t>( height ) * 3u, 0 );

            const double dMired = ( 1.0e6 / static_cast<double>( qMax( 1, temperature ) ) )
                                - ( 1.0e6 / static_cast<double>( qMax( 1, neutralTemperature ) ) );
            const double dTint = static_cast<double>( tint - neutralTint );

            for( int y = 0; y < height; ++y )
            {
                for( int x = 0; x < width; ++x )
                {
                    double r = 148.0, g = 148.0, b = 148.0;
                    if( darkSilhouette )
                    {
                        if( x < 8 && y < 8 ) { r = 110.0; g = 108.0; b = 104.0; }
                        else { r = 8.0; g = 7.0; b = 6.0; }
                    }
                    else if( alreadyNeutralAtBase )
                    {
                        // Already neutral at 6000 K regardless of tungsten probe
                        r = 135.0; g = 135.0; b = 135.0;
                    }
                    else if( includeGreenFoliage )
                    {
                        if( y < height / 2 ) { r = 68.0; g = 148.0; b = 52.0; }
                        else { r = 142.0; g = 142.0; b = 142.0; }
                    }
                    else if( includePurpleGreenNeon )
                    {
                        if( y < height / 4 ) { r = 192.0; g = 42.0; b = 198.0; }      // magenta-purple neon (B > G, B-R < 20)
                        else if( y < height / 2 ) { r = 42.0; g = 188.0; b = 54.0; }  // green neon (G > R)
                        else { r = 145.0; g = 145.0; b = 145.0; }
                    }
                    else if( includePureRedMagentaNeon )
                    {
                        // Pure red-heavy magenta / hot-pink neon (220, 40, 195) with NO green neon and R > B.
                        if( y < height / 5 ) { r = 220.0; g = 40.0; b = 195.0; }
                        else { r = 148.0; g = 148.0; b = 148.0; }
                    }
                    else if( includeMostlyAmberPaintedRoom )
                    {
                        // 90% saturated orange/amber painted walls (stays warm-locus even at 3200 K) + 10% central gray card.
                        if( x >= 30 && x < 50 && y >= 18 && y < 42 ) { r = 145.0; g = 145.0; b = 145.0; }
                        else { r = 205.0; g = 122.0; b = 42.0; }
                    }
                    else if( asymmetricWhitePatchTopLeft )
                    {
                        // Bright neutral target strictly in top-left quadrant (away from center); rest is mid-gray wall.
                        if( x >= 10 && x < 26 && y >= 8 && y < 22 ) { r = 175.0; g = 175.0; b = 175.0; }
                        else { r = 110.0; g = 110.0; b = 110.0; }
                    }
                    else if( includeWarmWood )
                    {
                        // Top 45% warm orange-red wood (R > G > B at 6000 K; G-(R+B)/2 < -16 at 6000 K, normal at 3200 K),
                        // bottom 55% bright white fabric.
                        if( y < ( height * 45 ) / 100 ) { r = 122.0; g = 78.0; b = 52.0; }
                        else { r = 152.0; g = 152.0; b = 152.0; }
                    }

                    double outR = r;
                    double outG = g;
                    double outB = b;
                    if( !alreadyNeutralAtBase
                     && !( includePurpleGreenNeon && y < height / 2 )
                     && !( includePureRedMagentaNeon && y < height / 5 )
                     && !( includeGreenFoliage && y < height / 2 ) )
                    {
                        // Cool camera WB (> neutralTemp -> dMired < 0) pushes neutral tungsten white strongly amber (R up, B down).
                        outR = r - dMired * 0.36;
                        outG = g - dTint * 0.32;
                        outB = b + dMired * 0.44;
                    }

                    const size_t idx = ( static_cast<size_t>( y ) * static_cast<size_t>( width ) + static_cast<size_t>( x ) ) * 3u;
                    out->rgb[idx + 0u] = clampByte( outR );
                    out->rgb[idx + 1u] = clampByte( outG );
                    out->rgb[idx + 2u] = clampByte( outB );
                }
            }
            out->stats = analyzeLookAssistThumbnail( out->rgb.data(), width, height );
            return out->stats.median > 0.0;
        };
    }

    LookAssistWhiteBalanceRequest request( const LookAssistStats *stats,
                                           LookAssistScene scene = LookAssistScene::Night,
                                           int baseTemp = 6000,
                                           int baseTint = 0 )
    {
        LookAssistWhiteBalanceRequest req;
        req.stats = stats;
        req.scene = scene;
        req.baseTemperature = baseTemp;
        req.baseTint = baseTint;
        req.rawWidth = rawWidth;
        req.rawHeight = rawHeight;
        req.renderTungstenBalance = displayRenderer();
        return req;
    }
};

LookAssistStats flatFloorNightRawStats()
{
    LookAssistStats s;
    s.median = 33.0;
    s.p05 = 32.0;
    s.p95 = 36.0;
    s.p99 = 44.0;
    s.balanceR = 33.0;
    s.balanceG = 33.0;
    s.balanceB = 33.0;
    s.balanceSamples = 40000;
    s.sceneRecoveryStops = 4.0;
    return s;
}

} // namespace

TEST(LookAssistScene, IndoorTungstenRoomRefinesAndVerifiesNeutralWhiteBalance)
{
    // Test 1: Synthetic warm-tungsten indoor rooms (3250 K and 2850 K) at 6000 K camera WB.
    for( int targetKelvin : { 3250, 2850 } )
    {
        SyntheticTungstenRoom room;
        room.neutralTemperature = targetKelvin;
        room.neutralTint = 2;
        const LookAssistStats raw = flatFloorNightRawStats();
        LookAssistWhiteBalanceRequest req = room.request( &raw );
        LookAssistPreset preset = presetForLookAssistScene( LookAssistScene::Night, raw );
        preset.exposure = 220;

        const LookAssistWhiteBalanceResolution wb = resolveLookAssistWhiteBalance(
            req,
            [&]( int, int, int *t, int *tint ) { *t = targetKelvin; *tint = 2; },
            &preset );

        ASSERT_TRUE( wb.tungstenRefineAttempted );
        ASSERT_TRUE( wb.tungstenRefined );
        ASSERT_TRUE( wb.autoValid );
        ASSERT_EQ( std::string( "rendered-tungsten-patch" ), wb.source.toStdString() );
        ASSERT_EQ( std::string( "accepted" ), wb.decision.toStdString() );
        ASSERT_EQ( std::string( "accepted" ), wb.tungstenRefineReason.toStdString() );
        ASSERT_EQ( targetKelvin, wb.temperature );
        ASSERT_EQ( 2, wb.tint );
        ASSERT_EQ( targetKelvin - 6000, preset.temperatureDelta );
        ASSERT_EQ( 2, preset.tintDelta );
        ASSERT_TRUE( wb.tungstenPatch.valid );
        ASSERT_TRUE( wb.tungstenRefineRenders >= 3 && wb.tungstenRefineRenders <= 4 );
        // Display exposure includes the +1.2 offset matching receipt_grade::exposureStops.
        ASSERT_TRUE( fabs( room.lastDisplayExposureStops - ( 2.20 + 1.2 ) ) < 0.001 );
        // Post-applied room at the verified tungsten WB passes lookAssistPostAppliedBalanceIsVerifiedNeutral.
        LookAssistRenderedPicture verifiedPic;
        ASSERT_TRUE( room.displayRenderer()( 2.20 + 1.2, wb.temperature, wb.tint, &verifiedPic ) );
        const double visG = verifiedPic.stats.visibleMeanG - ( verifiedPic.stats.visibleMeanR + verifiedPic.stats.visibleMeanB ) * 0.5;
        ASSERT_TRUE( lookAssistPostAppliedBalanceIsVerifiedNeutral( true, verifiedPic.stats, visG ) );
    }
}

TEST(LookAssistScene, IndoorTungstenWithWarmRedWoodIsNotFalselyRejectedAsMagentaNeon)
{
    // Test 2: Warm orange-red wood + white fabric under 2900 K tungsten at 6000 K WB.
    // Warm wood has negative G-(R+B)/2 at 6000 K (R > G > B), NOT purple neon (B > G); cools cleanly at 2900 K.
    SyntheticTungstenRoom room;
    room.neutralTemperature = 2900;
    room.includeWarmWood = true;
    const LookAssistStats raw = flatFloorNightRawStats();
    LookAssistWhiteBalanceRequest req = room.request( &raw );
    LookAssistPreset preset = presetForLookAssistScene( LookAssistScene::Night, raw );
    preset.exposure = 350;

    const LookAssistWhiteBalanceResolution wb = resolveLookAssistWhiteBalance(
        req,
        []( int, int, int *t, int *tint ) { *t = 2900; *tint = 0; },
        &preset );

    ASSERT_TRUE( wb.tungstenRefineAttempted );
    ASSERT_TRUE( wb.tungstenRefined );
    ASSERT_TRUE( wb.autoValid );
    ASSERT_EQ( std::string( "rendered-tungsten-patch" ), wb.source.toStdString() );
    ASSERT_EQ( 2900, wb.temperature );
    ASSERT_EQ( 0, wb.tint );
}

TEST(LookAssistScene, IndoorTungstenRejectsPurpleGreenNeonAndGreenFoliage)
{
    // Test 3: Green + purple neon night tunnel must be rejected before probing.
    {
        SyntheticTungstenRoom room;
        room.includePurpleGreenNeon = true;
        const LookAssistStats raw = flatFloorNightRawStats();
        LookAssistWhiteBalanceRequest req = room.request( &raw );
        LookAssistPreset preset = presetForLookAssistScene( LookAssistScene::Night, raw );
        const LookAssistWhiteBalanceResolution wb = resolveLookAssistWhiteBalance(
            req,
            []( int, int, int *t, int *tint ) { *t = 3200; *tint = 0; },
            &preset );
        ASSERT_TRUE( wb.tungstenRefineAttempted );
        ASSERT_FALSE( wb.tungstenRefined );
        ASSERT_FALSE( wb.autoValid );
        ASSERT_EQ( std::string( "colored-lighting-present" ), wb.tungstenRefineReason.toStdString() );
        ASSERT_EQ( 1, room.displayRenders );
        ASSERT_EQ( 6000, wb.temperature );
    }
    // Test 4: Green-dominant foliage / mossy rock must be rejected before probing.
    {
        SyntheticTungstenRoom room;
        room.includeGreenFoliage = true;
        const LookAssistStats raw = flatFloorNightRawStats();
        LookAssistWhiteBalanceRequest req = room.request( &raw );
        LookAssistPreset preset = presetForLookAssistScene( LookAssistScene::Night, raw );
        const LookAssistWhiteBalanceResolution wb = resolveLookAssistWhiteBalance(
            req,
            []( int, int, int *t, int *tint ) { *t = 3200; *tint = 0; },
            &preset );
        ASSERT_TRUE( wb.tungstenRefineAttempted );
        ASSERT_FALSE( wb.tungstenRefined );
        ASSERT_FALSE( wb.autoValid );
        ASSERT_EQ( std::string( "colored-lighting-present" ), wb.tungstenRefineReason.toStdString() );
        ASSERT_EQ( 1, room.displayRenders );
        ASSERT_EQ( 6000, wb.temperature );
    }
}

TEST(LookAssistScene, IndoorTungstenRejectsDarkSilhouetteAlreadyNeutralAndDaylight)
{
    // Test 5: Dark silhouetted night frame exits early in 1 render (low warm-locus coverage).
    {
        SyntheticTungstenRoom room;
        room.darkSilhouette = true;
        const LookAssistStats raw = flatFloorNightRawStats();
        LookAssistWhiteBalanceRequest req = room.request( &raw );
        LookAssistPreset preset = presetForLookAssistScene( LookAssistScene::Night, raw );
        const LookAssistWhiteBalanceResolution wb = resolveLookAssistWhiteBalance(
            req,
            []( int, int, int *t, int *tint ) { *t = 3200; *tint = 0; },
            &preset );
        ASSERT_TRUE( wb.tungstenRefineAttempted );
        ASSERT_FALSE( wb.tungstenRefined );
        ASSERT_FALSE( wb.autoValid );
        ASSERT_EQ( std::string( "low-warm-locus-coverage" ), wb.tungstenRefineReason.toStdString() );
        ASSERT_EQ( 1, room.displayRenders );
        ASSERT_EQ( 6000, wb.temperature );
    }
    // Test 6a: Already-neutral Night frame exits early in 1 render (already-neutral-at-base).
    {
        SyntheticTungstenRoom room;
        room.alreadyNeutralAtBase = true;
        const LookAssistStats raw = flatFloorNightRawStats();
        LookAssistWhiteBalanceRequest req = room.request( &raw );
        LookAssistPreset preset = presetForLookAssistScene( LookAssistScene::Night, raw );
        const LookAssistWhiteBalanceResolution wb = resolveLookAssistWhiteBalance(
            req,
            []( int, int, int *t, int *tint ) { *t = 3200; *tint = 0; },
            &preset );
        ASSERT_TRUE( wb.tungstenRefineAttempted );
        ASSERT_FALSE( wb.tungstenRefined );
        ASSERT_FALSE( wb.autoValid );
        ASSERT_EQ( std::string( "already-neutral-at-base" ), wb.tungstenRefineReason.toStdString() );
        ASSERT_EQ( 1, room.displayRenders );
        ASSERT_EQ( 6000, wb.temperature );
    }
    // Test 6b: Corroborated daylight never attempts tungsten refinement (0 display renders).
    {
        SyntheticTungstenRoom room;
        const LookAssistStats day = daylightWithPrior( 6000, 0 );
        LookAssistWhiteBalanceRequest req = room.request( &day, LookAssistScene::Shade, 6000, 0 );
        LookAssistPreset preset = presetForLookAssistScene( LookAssistScene::Shade, day );
        const LookAssistWhiteBalanceResolution wb = resolveLookAssistWhiteBalance(
            req,
            []( int, int, int *t, int *tint ) { *t = 3200; *tint = 0; },
            &preset );
        ASSERT_FALSE( wb.tungstenRefineAttempted );
        ASSERT_FALSE( wb.tungstenRefined );
        ASSERT_EQ( 0, room.displayRenders );
    }
}

TEST(LookAssistScene, IndoorTungstenRetriesOvercoolingOnlyWithVerifiedWarmerPicture)
{
    const LookAssistStats raw = flatFloorNightRawStats();
    LookAssistWhiteBalanceRequest req;
    req.stats = &raw;
    req.scene = LookAssistScene::Night;
    req.baseTemperature = 6000;
    req.rawWidth = 320;
    req.rawHeight = 240;
    // An amber room with a reliable neutral patch. The first solve leaves
    // a weak blue cast that passes the patch test but fails the room check.
    int renders = 0;
    req.renderTungstenBalance = [&renders]( double, int temperature, int, LookAssistRenderedPicture *out )
    {
        ++renders;
        out->width = 80;
        out->height = 60;
        out->downscaleFactor = 4;
        out->rgb.resize( 80 * 60 * 3 );
        for( int i = 0; i < 80 * 60; ++i )
        {
            const bool base = temperature >= 5000;
            const bool blue = temperature <= 2950;
            out->rgb[i * 3]     = base ? 185 : ( blue ? 128 : 132 );
            out->rgb[i * 3 + 1] = base ? 130 : 132;
            out->rgb[i * 3 + 2] = base ? 62 : ( blue ? 136 : 132 );
        }
        out->stats = analyzeLookAssistThumbnail( out->rgb.data(), 80, 60 );
        return true;
    };
    const auto solve = []( int, int, int *t, int *tint ) { *t = 2950; *tint = 0; };
    // With Dynamic off the rejection is final: the base, the probe and the first solve are rendered, and no more.
    LookAssistPreset off = presetForLookAssistScene( req.scene, raw );
    const auto kept = resolveLookAssistWhiteBalance( req, solve, &off );
    ASSERT_FALSE( kept.tungstenRefined );
    ASSERT_EQ( std::string( "verify-room-cool-cast-rejected" ), kept.tungstenRefineReason.toStdString() );
    ASSERT_EQ( 6000, kept.temperature );
    ASSERT_EQ( 3, renders );
    ASSERT_TRUE( off.dependsOnDynamic );
    renders = 0;
    LookAssistPreset preset = presetForLookAssistScene( req.scene, raw, nullptr, nullptr, LookAssistFlavor::Classic, true );
    const auto wb = resolveLookAssistWhiteBalance( req, solve, &preset );
    ASSERT_TRUE( renders > 3 );
    ASSERT_TRUE( wb.tungstenRefined );
    ASSERT_TRUE( wb.temperature > 2950 && wb.temperature < 3500 );
    ASSERT_EQ( 0.0, wb.tungstenVerifyBalBA );
}

TEST(LookAssistScene, IndoorTungstenRejectsUnverifiableOrOverCooledSolverAnswers)
{
    // Test 7a: Dark Dual-ISO degenerate raw solver (2300 K / -100) records candidate telemetry and recovers via
    // direct rendered-picture convergence fallback on the acquired display-level surface.
    {
        SyntheticTungstenRoom room;
        room.neutralTemperature = 3250;
        room.neutralTint = 0;
        const LookAssistStats raw = flatFloorNightRawStats();
        LookAssistWhiteBalanceRequest req = room.request( &raw );
        LookAssistPreset preset = presetForLookAssistScene( LookAssistScene::Night, raw );
        const LookAssistWhiteBalanceResolution wb = resolveLookAssistWhiteBalance(
            req,
            []( int, int, int *t, int *tint ) { *t = 2300; *tint = -100; },
            &preset );
        ASSERT_TRUE( wb.tungstenRefineAttempted );
        ASSERT_TRUE( wb.tungstenRefined );
        ASSERT_TRUE( wb.autoValid );
        ASSERT_EQ( 2300, wb.candidateTemperature );
        ASSERT_EQ( -100, wb.candidateTint );
        ASSERT_EQ( std::string( "rendered-tungsten-patch" ), wb.source.toStdString() );
        ASSERT_EQ( std::string( "accepted-rendered-fallback" ), wb.tungstenRefineReason.toStdString() );
        ASSERT_TRUE( qAbs( wb.temperature - 3250 ) <= 180 );
        ASSERT_TRUE( qAbs( wb.tint ) <= 3 );
    }
    // Test 7b: Pure red-heavy magenta / hot-pink neon (220, 40, 195) with NO green neon is rejected at base.
    {
        SyntheticTungstenRoom room;
        room.includePureRedMagentaNeon = true;
        const LookAssistStats raw = flatFloorNightRawStats();
        LookAssistWhiteBalanceRequest req = room.request( &raw );
        LookAssistPreset preset = presetForLookAssistScene( LookAssistScene::Night, raw );
        const LookAssistWhiteBalanceResolution wb = resolveLookAssistWhiteBalance(
            req,
            []( int, int, int *t, int *tint ) { *t = 3200; *tint = 0; },
            &preset );
        ASSERT_TRUE( wb.tungstenRefineAttempted );
        ASSERT_FALSE( wb.tungstenRefined );
        ASSERT_FALSE( wb.autoValid );
        ASSERT_EQ( std::string( "colored-lighting-present" ), wb.tungstenRefineReason.toStdString() );
        ASSERT_EQ( 1, room.displayRenders );
        ASSERT_EQ( 6000, wb.temperature );
    }
    // Test 7c: 90%-amber painted room + 10%-gray card stays overwhelmingly amber even at 3600 K:
    // raw solve neutralizes the gray card, and Render 3 definitively rejects via verify-room-still-amber (no fallback).
    {
        SyntheticTungstenRoom room;
        room.neutralTemperature = 3600;
        room.includeMostlyAmberPaintedRoom = true;
        const LookAssistStats raw = flatFloorNightRawStats();
        LookAssistWhiteBalanceRequest req = room.request( &raw );
        LookAssistPreset preset = presetForLookAssistScene( LookAssistScene::Night, raw );
        const LookAssistWhiteBalanceResolution wb = resolveLookAssistWhiteBalance(
            req,
            []( int, int, int *t, int *tint ) { *t = 3600; *tint = 0; },
            &preset );
        ASSERT_TRUE( wb.tungstenRefineAttempted );
        ASSERT_FALSE( wb.tungstenRefined );
        ASSERT_FALSE( wb.autoValid );
        ASSERT_EQ( std::string( "verify-room-still-amber" ), wb.tungstenRefineReason.toStdString() );
        ASSERT_EQ( 6000, wb.temperature );
    }
    // Test 7d: 180-degree rotated clips unflip (rawX, rawY) into unrotated sensor coordinates before calling raw solve().
    {
        SyntheticTungstenRoom unrotatedRoom;
        unrotatedRoom.asymmetricWhitePatchTopLeft = true;
        const LookAssistStats raw = flatFloorNightRawStats();
        LookAssistWhiteBalanceRequest reqNormal = unrotatedRoom.request( &raw );
        reqNormal.rotated180 = false;
        LookAssistPreset presetNormal = presetForLookAssistScene( LookAssistScene::Night, raw );
        int seenNormalX = -1, seenNormalY = -1;
        const LookAssistWhiteBalanceResolution wbNormal = resolveLookAssistWhiteBalance(
            reqNormal,
            [&]( int rx, int ry, int *t, int *tint ) { seenNormalX = rx; seenNormalY = ry; *t = 3200; *tint = 0; },
            &presetNormal );
        ASSERT_TRUE( wbNormal.tungstenRefined );
        ASSERT_TRUE( seenNormalX >= 0 && seenNormalY >= 0 );

        SyntheticTungstenRoom rotatedRoom;
        rotatedRoom.asymmetricWhitePatchTopLeft = true;
        LookAssistWhiteBalanceRequest reqRotated = rotatedRoom.request( &raw );
        reqRotated.rotated180 = true;
        LookAssistPreset presetRotated = presetForLookAssistScene( LookAssistScene::Night, raw );
        int seenRotX = -1, seenRotY = -1;
        const LookAssistWhiteBalanceResolution wbRotated = resolveLookAssistWhiteBalance(
            reqRotated,
            [&]( int rx, int ry, int *t, int *tint ) { seenRotX = rx; seenRotY = ry; *t = 3200; *tint = 0; },
            &presetRotated );
        ASSERT_TRUE( wbRotated.tungstenRefined );
        ASSERT_EQ( reqRotated.rawWidth - 1 - seenNormalX, seenRotX );
        ASSERT_EQ( reqRotated.rawHeight - 1 - seenNormalY, seenRotY );
    }
    // Test 7e: Non-flat-floor ArtificialLights clip with solvedOnProcessedPicture=true and no initial patch
    // gets identical tungsten refinement (parity across non-Dual-ISO / processed-color clips), and masterScenePass
    // (unset renderTungstenBalance) performs 0 renders.
    {
        SyntheticTungstenRoom room;
        room.neutralTemperature = 3100;
        LookAssistStats nonFlatRaw;
        nonFlatRaw.median = 52.0;
        nonFlatRaw.p05 = 12.0;
        nonFlatRaw.p95 = 195.0;
        nonFlatRaw.p99 = 238.0;
        nonFlatRaw.balanceSamples = 500;
        LookAssistWhiteBalanceRequest req = room.request( &nonFlatRaw, LookAssistScene::ArtificialLights, 6000, 0 );
        req.solvedOnProcessedPicture = true;
        LookAssistPreset preset = presetForLookAssistScene( LookAssistScene::ArtificialLights, nonFlatRaw );
        const LookAssistWhiteBalanceResolution wb = resolveLookAssistWhiteBalance(
            req,
            []( int, int, int *t, int *tint ) { *t = 3100; *tint = 0; },
            &preset );
        ASSERT_TRUE( wb.tungstenRefined );
        ASSERT_EQ( 3100, wb.temperature );

        // Master scene pass (no renderTungstenBalance wired): 0 renders, baseline preserved.
        req.renderTungstenBalance = LookAssistRenderBalanceFn();
        room.displayRenders = 0;
        LookAssistPreset masterPreset = presetForLookAssistScene( LookAssistScene::ArtificialLights, nonFlatRaw );
        const LookAssistWhiteBalanceResolution masterWb = resolveLookAssistWhiteBalance(
            req,
            []( int, int, int *t, int *tint ) { *t = 3100; *tint = 0; },
            &masterPreset );
        ASSERT_FALSE( masterWb.tungstenRefineAttempted );
        ASSERT_EQ( 0, room.displayRenders );
    }
    // Test 7f: Degenerate raw solve (2300 K / -100) enters rendered-picture fallback on a 90%-amber painted room +
    // 10%-gray card, finds the gray patch, and STILL rejects via verify-room-still-amber (fallback never bypasses room guard).
    {
        SyntheticTungstenRoom room;
        room.neutralTemperature = 3600;
        room.includeMostlyAmberPaintedRoom = true;
        const LookAssistStats raw = flatFloorNightRawStats();
        LookAssistWhiteBalanceRequest req = room.request( &raw );
        LookAssistPreset preset = presetForLookAssistScene( LookAssistScene::Night, raw );
        const LookAssistWhiteBalanceResolution wb = resolveLookAssistWhiteBalance(
            req,
            []( int, int, int *t, int *tint ) { *t = 2300; *tint = -100; },
            &preset );
        ASSERT_TRUE( wb.tungstenRefineAttempted );
        ASSERT_FALSE( wb.tungstenRefined );
        ASSERT_FALSE( wb.autoValid );
        ASSERT_EQ( 2300, wb.candidateTemperature );
        ASSERT_EQ( -100, wb.candidateTint );
        ASSERT_EQ( std::string( "verify-room-still-amber" ), wb.tungstenRefineReason.toStdString() );
        ASSERT_EQ( 6000, wb.temperature );
    }
    // Test 7g: Warm indoor tungsten+LED scene solving to 2950 K / tint +42 is accepted at full +42 tint
    // (never chopped down to +18 or +22) when the rendered room verifies cleanly neutral.
    {
        SyntheticTungstenRoom room;
        room.neutralTemperature = 2950;
        room.neutralTint = 42;
        const LookAssistStats raw = flatFloorNightRawStats();
        LookAssistWhiteBalanceRequest req = room.request( &raw );
        LookAssistPreset preset = presetForLookAssistScene( LookAssistScene::Night, raw );
        const LookAssistWhiteBalanceResolution wb = resolveLookAssistWhiteBalance(
            req,
            []( int, int, int *t, int *tint ) { *t = 2950; *tint = 42; },
            &preset );
        ASSERT_TRUE( wb.tungstenRefineAttempted );
        ASSERT_TRUE( wb.tungstenRefined );
        ASSERT_TRUE( wb.autoValid );
        ASSERT_EQ( 2950, wb.temperature );
        ASSERT_EQ( 42, wb.tint );
        ASSERT_EQ( 42, preset.tintDelta );
        ASSERT_EQ( std::string( "rendered-tungsten-patch" ), wb.source.toStdString() );
    }
    // Test 7h: Out-of-range baseTint (-60) is clamped into [-28, +50] BEFORE probing so a 0-step rendered
    // fallback can never accept an out-of-window tint.
    {
        SyntheticTungstenRoom room;
        room.neutralTemperature = 3200;
        room.neutralTint = -28;
        const LookAssistStats raw = flatFloorNightRawStats();
        LookAssistWhiteBalanceRequest req = room.request( &raw, LookAssistScene::Night, 6000, -60 );
        LookAssistPreset preset = presetForLookAssistScene( LookAssistScene::Night, raw );
        const LookAssistWhiteBalanceResolution wb = resolveLookAssistWhiteBalance(
            req,
            []( int, int, int *t, int *tint ) { *t = 2300; *tint = -100; },
            &preset );
        ASSERT_TRUE( wb.tungstenRefineAttempted );
        ASSERT_TRUE( wb.tungstenRefined );
        ASSERT_TRUE( wb.tint >= -28 && wb.tint <= 60 );
        ASSERT_EQ( -28, wb.tint );
    }
    // Test 7i: Codex r3 guard -- verifyWarmFraction > baseWarmFraction (e.g. 10% -> 40%) is ALWAYS rejected
    // via verify-room-still-amber even with >= 10x neutral sample gain and verifyWarmFraction <= 0.45.
    {
        const LookAssistStats raw = flatFloorNightRawStats();
        LookAssistWhiteBalanceRequest req;
        req.stats = &raw;
        req.scene = LookAssistScene::Night;
        req.baseTemperature = 6000;
        req.baseTint = 0;
        req.rawWidth = 320;
        req.rawHeight = 240;
        req.renderTungstenBalance = []( double, int temperature, int, LookAssistRenderedPicture *out ) -> bool
        {
            const int w = 80, h = 60;
            out->width = w; out->height = h; out->downscaleFactor = 4;
            out->rgb.assign( static_cast<size_t>( w * h ) * 3u, 0 );
            for( int y = 0; y < h; ++y )
            {
                for( int x = 0; x < w; ++x )
                {
                    unsigned char r = 10, g = 10, b = 10;
                    if( temperature >= 5000 )
                    {
                        // Base at 6000 K: 12% warm-locus strip in center (0.12 >= 0.08), rest dark.
                        if( x >= 24 && x < 56 && y >= 21 && y < 39 ) { r = 185; g = 135; b = 75; }
                    }
                    else
                    {
                        // Cooled to tungsten: same 12% rectangle neutralizes (huge gain!), while 30% of the
                        // surrounding frame becomes warm-locus (0.30 > base 0.12, yet <= 0.45!).
                        if( x >= 24 && x < 56 && y >= 21 && y < 39 ) { r = 150; g = 150; b = 150; }
                        else if( y < 18 ) { r = 195; g = 135; b = 75; }
                    }
                    const size_t idx = ( static_cast<size_t>( y ) * w + x ) * 3u;
                    out->rgb[idx + 0u] = r; out->rgb[idx + 1u] = g; out->rgb[idx + 2u] = b;
                }
            }
            out->stats = analyzeLookAssistThumbnail( out->rgb.data(), w, h );
            return true;
        };
        LookAssistPreset preset = presetForLookAssistScene( LookAssistScene::Night, raw );
        const LookAssistWhiteBalanceResolution wb = resolveLookAssistWhiteBalance(
            req, []( int, int, int *t, int *tint ) { *t = 3200; *tint = 0; }, &preset );
        ASSERT_TRUE( wb.tungstenRefineAttempted );
        ASSERT_FALSE( wb.tungstenRefined );
        ASSERT_EQ( std::string( "verify-room-still-amber" ), wb.tungstenRefineReason.toStdString() );
        ASSERT_EQ( 6000, wb.temperature );
    }
    // Test 7j: Warm-wood portrait background (balG=0, balBA=-4, visG=-7.5, mArt<1%) is accepted when
    // !solvedOnProcessedPicture, and strictly rejected when solvedOnProcessedPicture (aligned with verified-neutral).
    {
        const LookAssistStats raw = flatFloorNightRawStats();
        auto makeWoodPortraitRenderer = []() -> LookAssistRenderBalanceFn
        {
            return []( double, int temperature, int, LookAssistRenderedPicture *out ) -> bool
            {
                const int w = 80, h = 60;
                out->width = w; out->height = h; out->downscaleFactor = 4;
                out->rgb.assign( static_cast<size_t>( w * h ) * 3u, 0 );
                for( int y = 0; y < h; ++y )
                {
                    for( int x = 0; x < w; ++x )
                    {
                        unsigned char r, g, b;
                        if( temperature >= 5000 )
                        {
                            // Base at 6000 K: 100% warm tungsten (0 neutral samples).
                            r = 185; g = 128; b = 60;
                        }
                        else
                        {
                            // At 3000 K: 35% dead-neutral white fabric (152,150,148 -> balG=0, balBA=-4),
                            // 65% dark warm mahogany wood (98, 50, 24 -> luma 58, G-(R+B)/2=-11, mArt=0%, pulls visG to ~-7.2).
                            if( y >= 39 ) { r = 152; g = 150; b = 148; }
                            else { r = 98; g = 50; b = 24; }
                        }
                        const size_t idx = ( static_cast<size_t>( y ) * w + x ) * 3u;
                        out->rgb[idx + 0u] = r; out->rgb[idx + 1u] = g; out->rgb[idx + 2u] = b;
                    }
                }
                out->stats = analyzeLookAssistThumbnail( out->rgb.data(), w, h );
                return true;
            };
        };
        LookAssistWhiteBalanceRequest req;
        req.stats = &raw;
        req.scene = LookAssistScene::Night;
        req.baseTemperature = 6000;
        req.baseTint = 0;
        req.rawWidth = 320;
        req.rawHeight = 240;
        req.solvedOnProcessedPicture = false;
        req.renderTungstenBalance = makeWoodPortraitRenderer();
        LookAssistPreset preset = presetForLookAssistScene( LookAssistScene::Night, raw );
        const LookAssistWhiteBalanceResolution wbAccepted = resolveLookAssistWhiteBalance(
            req, []( int, int, int *t, int *tint ) { *t = 2980; *tint = 42; }, &preset );
        ASSERT_TRUE( wbAccepted.tungstenRefined );
        ASSERT_EQ( 2980, wbAccepted.temperature );
        ASSERT_EQ( 42, wbAccepted.tint );
        ASSERT_TRUE( wbAccepted.tungstenVerifyVisG <= -6.0 && wbAccepted.tungstenVerifyVisG > -8.0 );

        req.solvedOnProcessedPicture = true;
        LookAssistPreset presetStrict = presetForLookAssistScene( LookAssistScene::Night, raw );
        const LookAssistWhiteBalanceResolution wbStrict = resolveLookAssistWhiteBalance(
            req, []( int, int, int *t, int *tint ) { *t = 2980; *tint = 42; }, &presetStrict );
        ASSERT_FALSE( wbStrict.tungstenRefined );
        ASSERT_EQ( std::string( "verify-room-cast-rejected" ), wbStrict.tungstenRefineReason.toStdString() );
    }
    // Test 7k: Residual room balG (+18 at raw solve 2650 K / +35) and residual room balBA (-13 at raw solve
    // 3400 K / +44) both seed rendered fallback directly from (solvedTemp, solvedTint) and converge to neutral.
    {
        // (i) Residual green tint bias (+9 balG at 2650 K / +30) -> seeded fallback converges to ~+52..+58 tint.
        SyntheticTungstenRoom greenBiasRoom;
        greenBiasRoom.neutralTemperature = 2650;
        greenBiasRoom.neutralTint = 58;
        const LookAssistStats raw = flatFloorNightRawStats();
        LookAssistWhiteBalanceRequest reqG = greenBiasRoom.request( &raw );
        LookAssistPreset presetG = presetForLookAssistScene( LookAssistScene::Night, raw );
        const LookAssistWhiteBalanceResolution wbG = resolveLookAssistWhiteBalance(
            reqG, []( int, int, int *t, int *tint ) { *t = 2650; *tint = 30; }, &presetG );
        ASSERT_TRUE( wbG.tungstenRefined );
        ASSERT_EQ( std::string( "accepted-rendered-fallback" ), wbG.tungstenRefineReason.toStdString() );
        ASSERT_TRUE( wbG.tint >= 46 && wbG.tint <= 60 );
        ASSERT_TRUE( fabs( wbG.tungstenVerifyBalG ) <= 6.0 );

        // (ii) Residual amber bias (-13 B-R) at 3400 K / +44 -> cools to ~3100 K / +44 (neutral room).
        SyntheticTungstenRoom amberBiasRoom;
        amberBiasRoom.neutralTemperature = 3100;
        amberBiasRoom.neutralTint = 44;
        LookAssistWhiteBalanceRequest reqA = amberBiasRoom.request( &raw );
        LookAssistPreset presetA = presetForLookAssistScene( LookAssistScene::Night, raw );
        const LookAssistWhiteBalanceResolution wbA = resolveLookAssistWhiteBalance(
            reqA, []( int, int, int *t, int *tint ) { *t = 3400; *tint = 44; }, &presetA );
        ASSERT_TRUE( wbA.tungstenRefined );
        ASSERT_EQ( std::string( "accepted-rendered-fallback" ), wbA.tungstenRefineReason.toStdString() );
        ASSERT_TRUE( qAbs( wbA.temperature - 3100 ) <= 180 );
        ASSERT_TRUE( fabs( wbA.tungstenVerifyBalBA ) <= 8.0 );

        // (iii) Over-cooled 2400 K / +47 raw solve on a 2800 K / +58 room (M15-2314 frame=352 pattern) recovers to neutral.
        SyntheticTungstenRoom overCooledRoom;
        overCooledRoom.neutralTemperature = 2800;
        overCooledRoom.neutralTint = 58;
        LookAssistWhiteBalanceRequest reqO = overCooledRoom.request( &raw );
        LookAssistPreset presetO = presetForLookAssistScene( LookAssistScene::Night, raw );
        const LookAssistWhiteBalanceResolution wbO = resolveLookAssistWhiteBalance(
            reqO, []( int, int, int *t, int *tint ) { *t = 2400; *tint = 47; }, &presetO );
        ASSERT_TRUE( wbO.tungstenRefined );
        ASSERT_TRUE( qAbs( wbO.temperature - 2800 ) <= 250 );
        ASSERT_TRUE( wbO.tint >= 48 && wbO.tint <= 60 );

        // (iv) Warm street/masonry tungsten clip (M12-1901 / M12-2122 / M15-1654 pattern) where rendered neutralization
        // expands neutral samples >20x across >1/7 of the frame with slight warm residual (-16.5 <= balBA < -6, |balG| <= 5.2,
        // negligible green/magenta artifacts) accepts the clean ~3200-3400 K solve instead of retreating to 6000 K.
        LookAssistWhiteBalanceRequest reqWarmStreet;
        reqWarmStreet.stats = &raw;
        reqWarmStreet.scene = LookAssistScene::Night;
        reqWarmStreet.baseTemperature = 6000;
        reqWarmStreet.baseTint = 0;
        reqWarmStreet.rawWidth = 320;
        reqWarmStreet.rawHeight = 240;
        reqWarmStreet.renderTungstenBalance = []( double, int temperature, int, LookAssistRenderedPicture *out ) -> bool
        {
            const int w = 80, h = 60;
            out->width = w; out->height = h; out->downscaleFactor = 4;
            out->rgb.assign( static_cast<size_t>( w * h ) * 3u, 0 );
            for( int y = 0; y < h; ++y )
            {
                for( int x = 0; x < w; ++x )
                {
                    const size_t idx = static_cast<size_t>( y * w + x ) * 3u;
                    if( temperature >= 5000 )
                    {
                        // Heavy 6000 K amber cast: ~50% warm locus, tiny neutral count (10 pixels).
                        if( y < 30 ) { out->rgb[idx] = 175; out->rgb[idx + 1] = 118; out->rgb[idx + 2] = 68; }
                        else if( x < 2 && y < 35 ) { out->rgb[idx] = 110; out->rgb[idx + 1] = 110; out->rgb[idx + 2] = 108; }
                        else { out->rgb[idx] = 18; out->rgb[idx + 1] = 14; out->rgb[idx + 2] = 10; }
                    }
                    else
                    {
                        // At ~3300 K: 40% of frame is clean slightly-warm stone (R=118, G=116, B=106 -> balBA=-12, balG=+4),
                        // warm locus reduced below 12%, zero green/magenta artifacts.
                        if( y < 24 ) { out->rgb[idx] = 118; out->rgb[idx + 1] = 116; out->rgb[idx + 2] = 106; }
                        else if( y < 28 ) { out->rgb[idx] = 150; out->rgb[idx + 1] = 108; out->rgb[idx + 2] = 74; }
                        else { out->rgb[idx] = 20; out->rgb[idx + 1] = 19; out->rgb[idx + 2] = 18; }
                    }
                }
            }
            out->stats = analyzeLookAssistThumbnail( out->rgb.data(), w, h );
            return true;
        };
        LookAssistPreset presetWarmStreet = presetForLookAssistScene( LookAssistScene::Night, raw );
        const LookAssistWhiteBalanceResolution wbWarmStreet = resolveLookAssistWhiteBalance(
            reqWarmStreet, []( int, int, int *t, int *tint ) { *t = 3320; *tint = 20; }, &presetWarmStreet );
        ASSERT_TRUE( wbWarmStreet.tungstenRefined );
        ASSERT_TRUE( wbWarmStreet.temperature <= 3800 );

        // (v) Non-Dual-ISO mild-warm indoor clip (M30-1215..M30-1323 pattern: !solvedOnProcessedPicture, raw patch=-1,
        // basePicture has neutral samples with bal_ba <= -8 and >= 6% warm locus) -> cools from 6000 K to neutral!
        LookAssistWhiteBalanceRequest reqMildWarmIndoor;
        reqMildWarmIndoor.stats = &raw;
        reqMildWarmIndoor.scene = LookAssistScene::Night;
        reqMildWarmIndoor.baseTemperature = 6000;
        reqMildWarmIndoor.baseTint = 0;
        reqMildWarmIndoor.rawWidth = 320;
        reqMildWarmIndoor.rawHeight = 240;
        reqMildWarmIndoor.renderTungstenBalance = []( double, int temperature, int, LookAssistRenderedPicture *out ) -> bool
        {
            const int w = 80, h = 60;
            out->width = w; out->height = h; out->downscaleFactor = 4;
            out->rgb.assign( static_cast<size_t>( w * h ) * 3u, 0 );
            for( int y = 0; y < h; ++y )
            {
                for( int x = 0; x < w; ++x )
                {
                    const size_t idx = static_cast<size_t>( y * w + x ) * 3u;
                    if( temperature >= 5000 )
                    {
                        // Base 6000 K: 25% warm locus + 50% mild-warm walls (R=136, G=132, B=124 -> bal_ba=-12).
                        if( y < 15 ) { out->rgb[idx] = 178; out->rgb[idx + 1] = 134; out->rgb[idx + 2] = 92; }
                        else if( y < 45 ) { out->rgb[idx] = 136; out->rgb[idx + 1] = 132; out->rgb[idx + 2] = 124; }
                        else { out->rgb[idx] = 24; out->rgb[idx + 1] = 22; out->rgb[idx + 2] = 20; }
                    }
                    else
                    {
                        // Neutralized at ~3900 K: clean neutral walls (R=132, G=132, B=130 -> bal_ba=-2, bal_g=+1).
                        if( y < 10 ) { out->rgb[idx] = 160; out->rgb[idx + 1] = 148; out->rgb[idx + 2] = 130; }
                        else if( y < 45 ) { out->rgb[idx] = 132; out->rgb[idx + 1] = 132; out->rgb[idx + 2] = 130; }
                        else { out->rgb[idx] = 22; out->rgb[idx + 1] = 22; out->rgb[idx + 2] = 21; }
                    }
                }
            }
            out->stats = analyzeLookAssistThumbnail( out->rgb.data(), w, h );
            return true;
        };
        LookAssistPreset presetMildWarm = presetForLookAssistScene( LookAssistScene::Night, raw );
        const LookAssistWhiteBalanceResolution wbMildWarm = resolveLookAssistWhiteBalance(
            reqMildWarmIndoor, []( int, int, int *t, int *tint ) { *t = 3900; *tint = 8; }, &presetMildWarm );
        ASSERT_TRUE( wbMildWarm.tungstenRefined );
        ASSERT_TRUE( wbMildWarm.temperature <= 4400 );

        // (vi) Non-Dual-ISO mild-warm indoor clip (M30-1214/1215 pattern): base 6000 K has >= 6% warm locus +
        // neutral samples (bal_ba <= -8); cooling to 4160 K leaves 30% cool-shaded pixels (B-R = +24) and
        // visBA = +7.2 while neutral surfaces are dead-neutral (bal_ba = -1.0, bal_g = 0). Must cool off cleanly!
        LookAssistWhiteBalanceRequest reqMildWarmCoolShaded = reqMildWarmIndoor;
        reqMildWarmCoolShaded.renderTungstenBalance = []( double, int temperature, int, LookAssistRenderedPicture *out ) -> bool
        {
            const int w = 80, h = 60;
            out->width = w; out->height = h; out->downscaleFactor = 4;
            out->rgb.assign( static_cast<size_t>( w * h ) * 3u, 0 );
            for( int y = 0; y < h; ++y )
            {
                for( int x = 0; x < w; ++x )
                {
                    const size_t idx = static_cast<size_t>( y * w + x ) * 3u;
                    if( temperature >= 5000 )
                    {
                        if( y < 15 ) { out->rgb[idx] = 178; out->rgb[idx + 1] = 134; out->rgb[idx + 2] = 92; }
                        else if( y < 45 ) { out->rgb[idx] = 136; out->rgb[idx + 1] = 132; out->rgb[idx + 2] = 124; }
                        else { out->rgb[idx] = 24; out->rgb[idx + 1] = 22; out->rgb[idx + 2] = 20; }
                    }
                    else
                    {
                        // 26.7% cool-shaded window/wall at bottom (112/130/148 -> chroma=36/255>0.14, B-R=+36, coolFraction=0.267 > 0.25),
                        // 73.3% dead-neutral room (132/132/131 -> bal_ba=-1.0), net visBA = +8.9 (<= 10.0, > 6.0).
                        if( y >= 44 ) { out->rgb[idx] = 112; out->rgb[idx + 1] = 130; out->rgb[idx + 2] = 148; }
                        else { out->rgb[idx] = 132; out->rgb[idx + 1] = 132; out->rgb[idx + 2] = 131; }
                    }
                }
            }
            out->stats = analyzeLookAssistThumbnail( out->rgb.data(), w, h );
            return true;
        };
        LookAssistPreset presetCoolShaded = presetForLookAssistScene( LookAssistScene::Night, raw );
        const LookAssistWhiteBalanceResolution wbCoolShaded = resolveLookAssistWhiteBalance(
            reqMildWarmCoolShaded, []( int, int, int *t, int *tint ) { *t = 4160; *tint = 4; }, &presetCoolShaded );
        ASSERT_TRUE( wbCoolShaded.tungstenRefined );
        ASSERT_EQ( 4160, wbCoolShaded.temperature );

        // (vii) Non-Dual-ISO mild-warm indoor clip where raw solve (4140 K) over-cools past the relaxed cool-cast
        // envelope (> 38% cool / visBA > +10), triggering room-steered warmer fallback to ~4500 K where it passes.
        LookAssistWhiteBalanceRequest reqMildWarmOverCooled = reqMildWarmIndoor;
        reqMildWarmOverCooled.renderTungstenBalance = []( double, int temperature, int, LookAssistRenderedPicture *out ) -> bool
        {
            const int w = 80, h = 60;
            out->width = w; out->height = h; out->downscaleFactor = 4;
            out->rgb.assign( static_cast<size_t>( w * h ) * 3u, 0 );
            for( int y = 0; y < h; ++y )
            {
                for( int x = 0; x < w; ++x )
                {
                    const size_t idx = static_cast<size_t>( y * w + x ) * 3u;
                    if( temperature >= 5000 )
                    {
                        if( y < 15 ) { out->rgb[idx] = 178; out->rgb[idx + 1] = 134; out->rgb[idx + 2] = 92; }
                        else if( y < 45 ) { out->rgb[idx] = 136; out->rgb[idx + 1] = 132; out->rgb[idx + 2] = 124; }
                        else { out->rgb[idx] = 24; out->rgb[idx + 1] = 22; out->rgb[idx + 2] = 20; }
                    }
                    else if( temperature < 4240 )
                    {
                        // Over-cooled at 4140 K: 45% cool-blue at bottom (108/132/152 -> chroma>0.14, B-R=+44, coolFraction=0.45 > 0.38).
                        if( y >= 33 ) { out->rgb[idx] = 108; out->rgb[idx + 1] = 132; out->rgb[idx + 2] = 152; }
                        else { out->rgb[idx] = 132; out->rgb[idx + 1] = 132; out->rgb[idx + 2] = 131; }
                    }
                    else
                    {
                        // Warmed-back 4350..4800 K: clean neutral walls (bal_ba=-1.5, coolFraction=0.0).
                        out->rgb[idx] = 133; out->rgb[idx + 1] = 132; out->rgb[idx + 2] = 131;
                    }
                }
            }
            out->stats = analyzeLookAssistThumbnail( out->rgb.data(), w, h );
            return true;
        };
        LookAssistPreset presetOverCooled = presetForLookAssistScene( LookAssistScene::Night, raw );
        const LookAssistWhiteBalanceResolution wbOverCooled = resolveLookAssistWhiteBalance(
            reqMildWarmOverCooled, []( int, int, int *t, int *tint ) { *t = 4140; *tint = 2; }, &presetOverCooled );
        ASSERT_TRUE( wbOverCooled.tungstenRefined );
        ASSERT_TRUE( wbOverCooled.temperature >= 4350 && wbOverCooled.temperature <= 4800 );

        // (viii) Non-Dual-ISO mild-warm indoor clip where even warming back stays catastrophically cool-blue
        // (coolFraction = 0.45 > 0.38 across all cooled temperatures): must still reject with verify-room-cool-cast-rejected.
        LookAssistWhiteBalanceRequest reqMildWarmTrueCoolCast = reqMildWarmIndoor;
        reqMildWarmTrueCoolCast.renderTungstenBalance = []( double, int temperature, int, LookAssistRenderedPicture *out ) -> bool
        {
            const int w = 80, h = 60;
            out->width = w; out->height = h; out->downscaleFactor = 4;
            out->rgb.assign( static_cast<size_t>( w * h ) * 3u, 0 );
            for( int y = 0; y < h; ++y )
            {
                for( int x = 0; x < w; ++x )
                {
                    const size_t idx = static_cast<size_t>( y * w + x ) * 3u;
                    if( temperature >= 5000 )
                    {
                        if( y < 15 ) { out->rgb[idx] = 178; out->rgb[idx + 1] = 134; out->rgb[idx + 2] = 92; }
                        else if( y < 45 ) { out->rgb[idx] = 136; out->rgb[idx + 1] = 132; out->rgb[idx + 2] = 124; }
                        else { out->rgb[idx] = 24; out->rgb[idx + 1] = 22; out->rgb[idx + 2] = 20; }
                    }
                    else
                    {
                        if( y >= 33 ) { out->rgb[idx] = 108; out->rgb[idx + 1] = 132; out->rgb[idx + 2] = 152; }
                        else { out->rgb[idx] = 132; out->rgb[idx + 1] = 132; out->rgb[idx + 2] = 131; }
                    }
                }
            }
            out->stats = analyzeLookAssistThumbnail( out->rgb.data(), w, h );
            return true;
        };
        LookAssistPreset presetTrueCoolCast = presetForLookAssistScene( LookAssistScene::Night, raw );
        const LookAssistWhiteBalanceResolution wbTrueCoolCast = resolveLookAssistWhiteBalance(
            reqMildWarmTrueCoolCast, []( int, int, int *t, int *tint ) { *t = 4140; *tint = 2; }, &presetTrueCoolCast );
        ASSERT_FALSE( wbTrueCoolCast.tungstenRefined );
        ASSERT_EQ( std::string( "verify-room-cool-cast-rejected" ), wbTrueCoolCast.tungstenRefineReason.toStdString() );
        ASSERT_EQ( 6000, wbTrueCoolCast.temperature );
    }
    // Test 7l: Codex r4 guard -- verifyBalBA >= 4.0 at tungsten Kelvin is rejected so cool-blue-cast never fires.
    {
        const LookAssistStats raw = flatFloorNightRawStats();
        LookAssistWhiteBalanceRequest req;
        req.stats = &raw;
        req.scene = LookAssistScene::Night;
        req.baseTemperature = 6000;
        req.baseTint = 0;
        req.rawWidth = 320;
        req.rawHeight = 240;
        req.renderTungstenBalance = []( double, int temperature, int, LookAssistRenderedPicture *out ) -> bool
        {
            const int w = 80, h = 60;
            out->width = w; out->height = h; out->downscaleFactor = 4;
            out->rgb.assign( static_cast<size_t>( w * h ) * 3u, 0 );
            for( int y = 0; y < h; ++y )
            {
                for( int x = 0; x < w; ++x )
                {
                    // Base 6000 K: amber tungsten; cooled: slightly cool blue (R=146, G=148, B=151 -> balBA=+5.0 >= 4.0).
                    const unsigned char r = ( temperature >= 5000 ) ? 185 : 146;
                    const unsigned char g = ( temperature >= 5000 ) ? 128 : 148;
                    const unsigned char b = ( temperature >= 5000 ) ? 60  : 151;
                    const size_t idx = ( static_cast<size_t>( y ) * w + x ) * 3u;
                    out->rgb[idx + 0u] = r; out->rgb[idx + 1u] = g; out->rgb[idx + 2u] = b;
                }
            }
            out->stats = analyzeLookAssistThumbnail( out->rgb.data(), w, h );
            return true;
        };
        LookAssistPreset preset = presetForLookAssistScene( LookAssistScene::Night, raw );
        const LookAssistWhiteBalanceResolution wb = resolveLookAssistWhiteBalance(
            req, []( int, int, int *t, int *tint ) { *t = 3200; *tint = 0; }, &preset );
        ASSERT_FALSE( wb.tungstenRefined );
        ASSERT_EQ( std::string( "verify-room-cast-rejected" ), wb.tungstenRefineReason.toStdString() );
    }
    // Test 7m: Codex r5 guard -- dead-neutral warm-wood/skin room (balG=0, visG=-8.5, visBA=-30, mArt=0.004)
    // returns "none", while 55% (70,70,70) + 45% (90,70,90) magenta (visBA=0, visG=-9) AND genuine magenta
    // (balG=-6 OR visG=-13 OR mArt=0.03) ALL still trigger "global-magenta-cast".
    {
        LookAssistStats s;
        s.balanceSamples = 5000;
        s.balanceR = 70.0; s.balanceG = 70.0; s.balanceB = 70.0;
        s.visibleMeanR = 105.0; s.visibleMeanG = 81.5; s.visibleMeanB = 75.0; // visBA = -30 <= -15 (warm wood/skin)
        s.magentaArtifactRatio = 0.004;
        ASSERT_EQ( std::string( "none" ),
                   lookAssistColorCastWarning( true, s, -8.5, 3000, 0.0 ).toStdString() );
        // Codex counterexample: 55% neutral (70,70,70) + 45% magenta (90,70,90) has visBA = 0 (NOT warm wood!).
        LookAssistStats neutralPlusMagenta;
        neutralPlusMagenta.balanceSamples = 5000;
        neutralPlusMagenta.balanceR = 70.0; neutralPlusMagenta.balanceG = 70.0; neutralPlusMagenta.balanceB = 70.0;
        neutralPlusMagenta.visibleMeanR = 79.0; neutralPlusMagenta.visibleMeanG = 70.0; neutralPlusMagenta.visibleMeanB = 79.0;
        neutralPlusMagenta.magentaArtifactRatio = 0.0;
        ASSERT_EQ( std::string( "global-magenta-cast" ),
                   lookAssistColorCastWarning( true, neutralPlusMagenta, -9.0, 3000, 0.0 ).toStdString() );
        // Genuine extreme visG (-13) still triggers global-magenta-cast even with warm visBA.
        ASSERT_EQ( std::string( "global-magenta-cast" ),
                   lookAssistColorCastWarning( true, s, -13.0, 3000, 0.0 ).toStdString() );
        // Genuine magenta shift on neutral pixels (balG = -6) still triggers global-magenta-cast.
        LookAssistStats shiftedNeutral = s;
        shiftedNeutral.balanceG = 64.0;
        ASSERT_EQ( std::string( "global-magenta-cast" ),
                   lookAssistColorCastWarning( true, shiftedNeutral, -8.5, 3000, 0.0 ).toStdString() );
        // Genuine magenta artifacts (3%) still trigger global-magenta-cast.
        LookAssistStats withArtifacts = s;
        withArtifacts.magentaArtifactRatio = 0.03;
        ASSERT_EQ( std::string( "global-magenta-cast" ),
                   lookAssistColorCastWarning( true, withArtifacts, -8.5, 3000, 0.0 ).toStdString() );
        // Codex r6 guard: finite channel means whose difference overflows to -inf must NOT satisfy visBA <= -15.
        LookAssistStats overflowVisBA = s;
        overflowVisBA.visibleMeanB = -1.0e308;
        overflowVisBA.visibleMeanR = 1.0e308;
        ASSERT_EQ( std::string( "global-magenta-cast" ),
                   lookAssistColorCastWarning( true, overflowVisBA, -8.5, 3000, 0.0 ).toStdString() );
    }
    // Test 7n: Room-steered fallback when the acquired handrail patch is already neutral at 3410 K while the
    // surrounding room neutral walls still have balBA = -13 -> cools directly on room balBA to ~3100 K neutral.
    {
        const LookAssistStats raw = flatFloorNightRawStats();
        LookAssistWhiteBalanceRequest req;
        req.stats = &raw;
        req.scene = LookAssistScene::Night;
        req.baseTemperature = 6000;
        req.baseTint = 0;
        req.rawWidth = 320;
        req.rawHeight = 240;
        req.renderTungstenBalance = []( double, int temperature, int tint, LookAssistRenderedPicture *out ) -> bool
        {
            const int w = 80, h = 60;
            out->width = w; out->height = h; out->downscaleFactor = 4;
            out->rgb.assign( static_cast<size_t>( w * h ) * 3u, 0 );
            const double dMiredHandrail = ( 1.0e6 / qMax( 1, temperature ) ) - ( 1.0e6 / 3410.0 );
            const double dMiredWalls    = ( 1.0e6 / qMax( 1, temperature ) ) - ( 1.0e6 / 3220.0 );
            const double dTint = static_cast<double>( tint - 44 );
            for( int y = 0; y < h; ++y )
            {
                for( int x = 0; x < w; ++x )
                {
                    const bool isHandrail = ( x >= 24 && x < 44 && y >= 20 && y < 30 );
                    const double baseL = isHandrail ? 172.0 : 128.0;
                    const double dM = isHandrail ? dMiredHandrail : dMiredWalls;
                    const double outR = baseL - dM * 0.36;
                    const double outG = baseL - dTint * 0.32;
                    const double outB = baseL + dM * 0.44;
                    const size_t idx = ( static_cast<size_t>( y ) * w + x ) * 3u;
                    out->rgb[idx + 0u] = SyntheticTungstenRoom::clampByte( outR );
                    out->rgb[idx + 1u] = SyntheticTungstenRoom::clampByte( outG );
                    out->rgb[idx + 2u] = SyntheticTungstenRoom::clampByte( outB );
                }
            }
            out->stats = analyzeLookAssistThumbnail( out->rgb.data(), w, h );
            return out->stats.median > 0.0;
        };
        LookAssistPreset preset = presetForLookAssistScene( LookAssistScene::Night, raw );
        const LookAssistWhiteBalanceResolution wb = resolveLookAssistWhiteBalance(
            req, []( int, int, int *t, int *tint ) { *t = 3410; *tint = 44; }, &preset );
        ASSERT_TRUE( wb.tungstenRefined );
        ASSERT_EQ( std::string( "accepted-rendered-fallback" ), wb.tungstenRefineReason.toStdString() );
        ASSERT_TRUE( wb.temperature < 3320 && wb.temperature >= 3100 );
        ASSERT_TRUE( wb.tungstenVerifyBalBA < 4.0 && wb.tungstenVerifyBalBA >= -6.0 );
    }
    // Test 7o: Codex r6 [+4.0..+6.0] balBA trigger range + small green prop that reads warm/olive (R > G,
    // greenDominantFraction == 0.0) at 6000 K and emerges as 5.3% localized green after amber removal (with
    // >= 20% dead-neutral room, |balG| <= 3, |visG| < 4) -> warms from balBA = +5.0 into < 4.0 and accepts cleanly.
    {
        const LookAssistStats raw = flatFloorNightRawStats();
        LookAssistWhiteBalanceRequest req;
        req.stats = &raw;
        req.scene = LookAssistScene::Night;
        req.baseTemperature = 6000;
        req.baseTint = 0;
        req.rawWidth = 320;
        req.rawHeight = 240;
        req.renderTungstenBalance = []( double, int temperature, int tint, LookAssistRenderedPicture *out ) -> bool
        {
            const int w = 80, h = 60;
            out->width = w; out->height = h; out->downscaleFactor = 4;
            out->rgb.assign( static_cast<size_t>( w * h ) * 3u, 0 );
            const double dM = ( 1.0e6 / qMax( 1, temperature ) ) - ( 1.0e6 / 3150.0 );
            const double dT = static_cast<double>( tint );
            for( int y = 0; y < h; ++y )
            {
                for( int x = 0; x < w; ++x )
                {
                    // 5.33% small green corner prop: at 6000 K reads olive/warm (R > G, greenDominantFraction == 0),
                    // once amber is removed at ~3150 K emerges as localized green (G=106, R=58, B=58 -> GA=+48, visG ~ +2.6).
                    if( x >= 64 && y < 16 )
                    {
                        const size_t idx = ( static_cast<size_t>( y ) * w + x ) * 3u;
                        if( temperature >= 5000 )
                        {
                            out->rgb[idx + 0u] = 128; out->rgb[idx + 1u] = 110; out->rgb[idx + 2u] = 48;
                        }
                        else
                        {
                            out->rgb[idx + 0u] = 58; out->rgb[idx + 1u] = 106; out->rgb[idx + 2u] = 58;
                        }
                        continue;
                    }
                    const double outR = 142.0 - dM * 0.36;
                    const double outG = 142.0 - dT * 0.32;
                    const double outB = 142.0 + dM * 0.44;
                    const size_t idx = ( static_cast<size_t>( y ) * w + x ) * 3u;
                    out->rgb[idx + 0u] = SyntheticTungstenRoom::clampByte( outR );
                    out->rgb[idx + 1u] = SyntheticTungstenRoom::clampByte( outG );
                    out->rgb[idx + 2u] = SyntheticTungstenRoom::clampByte( outB );
                }
            }
            out->stats = analyzeLookAssistThumbnail( out->rgb.data(), w, h );
            return out->stats.median > 0.0;
        };
        LookAssistPreset preset = presetForLookAssistScene( LookAssistScene::Night, raw );
        // Raw solve 3090 K yields room balBA = +5.0 (strictly inside Codex's [4.0, 6.0] range) -> warms to ~3150 K.
        const LookAssistWhiteBalanceResolution wb = resolveLookAssistWhiteBalance(
            req, []( int, int, int *t, int *tint ) { *t = 3090; *tint = 0; }, &preset );
        ASSERT_TRUE( wb.tungstenRefined );
        ASSERT_EQ( std::string( "accepted-rendered-fallback" ), wb.tungstenRefineReason.toStdString() );
        ASSERT_TRUE( wb.temperature > 3090 && wb.temperature <= 3250 );
        ASSERT_TRUE( wb.tungstenVerifyBalBA < 4.0 && wb.tungstenVerifyBalBA >= -6.0 );
        ASSERT_TRUE( wb.tungstenVerifyGreenArt >= 0.045 && wb.tungstenVerifyGreenArt < 0.08 );
    }
    // Test 7p: Truncated-sample warm-wall progression -- raw solve 3410 K neutralizes a local 4% metallic highlight
    // while 80%+ warm walls sit at 2900-3100 K (with moderate room green bias +4.5 at tint +44). Room-steered
    // fallback actively adjusts BOTH Kelvin and tint, cools cleanly to ~2950 K without pushing the frame cool-blue
    // (visBA <= 6.0, coolFrac <= 0.25), and lands inside |balG| <= 3.5, balBA <= 1.5!
    {
        const LookAssistStats raw = flatFloorNightRawStats();
        LookAssistWhiteBalanceRequest req;
        req.stats = &raw;
        req.scene = LookAssistScene::Night;
        req.baseTemperature = 6000;
        req.baseTint = 0;
        req.rawWidth = 320;
        req.rawHeight = 240;
        req.renderTungstenBalance = []( double, int temperature, int tint, LookAssistRenderedPicture *out ) -> bool
        {
            const int w = 80, h = 60;
            out->width = w; out->height = h; out->downscaleFactor = 4;
            out->rgb.assign( static_cast<size_t>( w * h ) * 3u, 0 );
            const double dTint = static_cast<double>( tint - 56 ); // +44 raw tint leaves +3.8..+4.5 room green bias
            for( int y = 0; y < h; ++y )
            {
                for( int x = 0; x < w; ++x )
                {
                    // Realistic wall distribution: small 4% bright highlight at 3410 K, 20% upper trim at 3080 K,
                    // 76% main walls at 2920 K (never creates 44% cool-blue area at solution).
                    double targetK = 2920.0;
                    double baseL = 132.0;
                    if( x >= 24 && x < 44 && y >= 20 && y < 30 ) { targetK = 3410.0; baseL = 172.0; }
                    else if( y < 12 ) { targetK = 3080.0; baseL = 136.0; }
                    const double dM = ( 1.0e6 / qMax( 1, temperature ) ) - ( 1.0e6 / targetK );
                    const double outR = baseL - dM * 0.36;
                    const double outG = baseL - dTint * 0.32;
                    const double outB = baseL + dM * 0.44;
                    const size_t idx = ( static_cast<size_t>( y ) * w + x ) * 3u;
                    out->rgb[idx + 0u] = SyntheticTungstenRoom::clampByte( outR );
                    out->rgb[idx + 1u] = SyntheticTungstenRoom::clampByte( outG );
                    out->rgb[idx + 2u] = SyntheticTungstenRoom::clampByte( outB );
                }
            }
            out->stats = analyzeLookAssistThumbnail( out->rgb.data(), w, h );
            return out->stats.median > 0.0;
        };
        LookAssistPreset preset = presetForLookAssistScene( LookAssistScene::Night, raw );
        const LookAssistWhiteBalanceResolution wb = resolveLookAssistWhiteBalance(
            req, []( int, int, int *t, int *tint ) { *t = 3410; *tint = 44; }, &preset );
        ASSERT_TRUE( wb.tungstenRefined );
        ASSERT_EQ( std::string( "accepted-rendered-fallback" ), wb.tungstenRefineReason.toStdString() );
        ASSERT_TRUE( wb.temperature < 3150 && wb.temperature >= 2750 );
        ASSERT_TRUE( wb.tint > 44 && wb.tint <= 60 );
        ASSERT_TRUE( wb.tungstenVerifyBalBA <= 1.5 && wb.tungstenVerifyBalBA >= -6.0 );
        ASSERT_TRUE( fabs( wb.tungstenVerifyBalG ) <= 3.5 );
    }
    // Test 7q-a (mean-only cool guard): broad mild blue bias (B-R = +14 < 20 -> coolFraction = 0.0 <= 0.25)
    // with frame-wide verifyVisBA = +11.2 > 6.0 MUST be rejected by verifyVisBA > 6.0.
    {
        const LookAssistStats raw = flatFloorNightRawStats();
        double observedVerifyVisBA = 0.0;
        LookAssistWhiteBalanceRequest req;
        req.stats = &raw;
        req.scene = LookAssistScene::Night;
        req.baseTemperature = 6000;
        req.baseTint = 0;
        req.rawWidth = 320;
        req.rawHeight = 240;
        req.renderTungstenBalance = [&observedVerifyVisBA]( double, int temperature, int, LookAssistRenderedPicture *out ) -> bool
        {
            const int w = 80, h = 60;
            out->width = w; out->height = h; out->downscaleFactor = 4;
            out->rgb.assign( static_cast<size_t>( w * h ) * 3u, 0 );
            for( int y = 0; y < h; ++y )
            {
                for( int x = 0; x < w; ++x )
                {
                    // Base 6000 K: 100% warm-locus; cooled (< 4500 K): bottom 20% neutral (132/132/132),
                    // top 80% mild blue (125/132/139 -> B-R=+14 < 20 so coolFraction=0.0, visBA=+11.2 > 6.0).
                    unsigned char r, g, b;
                    if( temperature >= 5000 )
                    {
                        r = 185; g = 130; b = 62;
                    }
                    else if( y < 48 )
                    {
                        r = 125; g = 132; b = 139;
                    }
                    else
                    {
                        r = 132; g = 132; b = 132;
                    }
                    const size_t idx = ( static_cast<size_t>( y ) * w + x ) * 3u;
                    out->rgb[idx + 0u] = r; out->rgb[idx + 1u] = g; out->rgb[idx + 2u] = b;
                }
            }
            out->stats = analyzeLookAssistThumbnail( out->rgb.data(), w, h );
            if( temperature < 4500 )
                observedVerifyVisBA = out->stats.visibleMeanB - out->stats.visibleMeanR;
            return out->stats.median > 0.0;
        };
        LookAssistPreset preset = presetForLookAssistScene( LookAssistScene::Night, raw );
        const LookAssistWhiteBalanceResolution wb = resolveLookAssistWhiteBalance(
            req, []( int, int, int *t, int *tint ) { *t = 2950; *tint = 0; }, &preset );
        ASSERT_TRUE( observedVerifyVisBA > 6.0 );
        ASSERT_FALSE( wb.tungstenRefined );
        ASSERT_EQ( std::string( "verify-room-cool-cast-rejected" ), wb.tungstenRefineReason.toStdString() );
        ASSERT_EQ( 6000, wb.temperature );
    }
    // Test 7q-b (population-only cool guard): 30% cool-blue (B-R = +32 >= 20 -> coolFraction = 0.30 > 0.25)
    // balanced by 35% neutral and 35% warm (B-R = -26) so frame-wide verifyVisBA <= +6.0 MUST still be
    // rejected solely by verifyCoolFraction > 0.25.
    {
        const LookAssistStats raw = flatFloorNightRawStats();
        double observedVerifyVisBA = 999.0;
        LookAssistWhiteBalanceRequest req;
        req.stats = &raw;
        req.scene = LookAssistScene::Night;
        req.baseTemperature = 6000;
        req.baseTint = 0;
        req.rawWidth = 320;
        req.rawHeight = 240;
        req.renderTungstenBalance = [&observedVerifyVisBA]( double, int temperature, int, LookAssistRenderedPicture *out ) -> bool
        {
            const int w = 80, h = 60;
            out->width = w; out->height = h; out->downscaleFactor = 4;
            out->rgb.assign( static_cast<size_t>( w * h ) * 3u, 0 );
            for( int y = 0; y < h; ++y )
            {
                for( int x = 0; x < w; ++x )
                {
                    // Base 6000 K: 100% warm-locus; cooled (< 4500 K): top 30% cool-blue (116/132/148 -> B-R=+32),
                    // middle 35% neutral (132/132/132), bottom 35% warm (156/144/130 -> B-R=-26);
                    // net visBA = 0.30*32 + 0.35*(-26) = +0.5 <= 6.0 while coolFraction = 0.30 > 0.25.
                    unsigned char r, g, b;
                    if( temperature >= 5000 )
                    {
                        r = 185; g = 130; b = 62;
                    }
                    else if( y < 18 )
                    {
                        r = 116; g = 132; b = 148;
                    }
                    else if( y < 39 )
                    {
                        r = 132; g = 132; b = 132;
                    }
                    else
                    {
                        r = 156; g = 144; b = 130;
                    }
                    const size_t idx = ( static_cast<size_t>( y ) * w + x ) * 3u;
                    out->rgb[idx + 0u] = r; out->rgb[idx + 1u] = g; out->rgb[idx + 2u] = b;
                }
            }
            out->stats = analyzeLookAssistThumbnail( out->rgb.data(), w, h );
            if( temperature < 4500 )
                observedVerifyVisBA = out->stats.visibleMeanB - out->stats.visibleMeanR;
            return out->stats.median > 0.0;
        };
        LookAssistPreset preset = presetForLookAssistScene( LookAssistScene::Night, raw );
        const LookAssistWhiteBalanceResolution wb = resolveLookAssistWhiteBalance(
            req, []( int, int, int *t, int *tint ) { *t = 2950; *tint = 0; }, &preset );
        ASSERT_TRUE( observedVerifyVisBA <= 6.0 );
        ASSERT_FALSE( wb.tungstenRefined );
        ASSERT_EQ( std::string( "verify-room-cool-cast-rejected" ), wb.tungstenRefineReason.toStdString() );
        ASSERT_EQ( 6000, wb.temperature );
    }
    // Test 7r: Finite balance channel means whose subtraction overflows to +Inf pass finiteStats, write
    // verifyBalBA = +Inf into the caller out-param, fail verifyCandidatePicture, and are blocked solely by
    // residualRoomBalanceBias's std::isfinite guard (no fallback entered).
    {
        const LookAssistStats raw = flatFloorNightRawStats();
        int renders = 0;
        LookAssistWhiteBalanceRequest req;
        req.stats = &raw;
        req.scene = LookAssistScene::Night;
        req.baseTemperature = 6000;
        req.baseTint = 0;
        req.rawWidth = 320;
        req.rawHeight = 240;
        req.renderTungstenBalance = [&renders]( double, int temperature, int, LookAssistRenderedPicture *out ) -> bool
        {
            ++renders;
            const int w = 80, h = 60;
            out->width = w; out->height = h; out->downscaleFactor = 4;
            out->rgb.assign( static_cast<size_t>( w * h ) * 3u, 0 );
            const unsigned char r = ( temperature >= 5000 ) ? 185 : 145;
            const unsigned char g = ( temperature >= 5000 ) ? 130 : 145;
            const unsigned char b = ( temperature >= 5000 ) ? 62  : 145;
            for( size_t i = 0; i < static_cast<size_t>( w * h ); ++i )
            {
                out->rgb[i * 3u + 0u] = r; out->rgb[i * 3u + 1u] = g; out->rgb[i * 3u + 2u] = b;
            }
            out->stats = analyzeLookAssistThumbnail( out->rgb.data(), w, h );
            if( renders == 3 )
            {
                // All individual channel means are finite: balanceR + balanceB == 0.0 gives finite verifyBalG = +5.0
                // (not > 5.0, so only verifyBalBA = +Inf could trigger residualRoomBalanceBias, yet > 2.5 gDeadBand
                // so entering fallback would take a tint step and increment renders from 3 to 4).
                out->stats.balanceR = -1e308;
                out->stats.balanceG = 5.0;
                out->stats.balanceB = 1e308;
            }
            return true;
        };
        LookAssistPreset preset = presetForLookAssistScene( LookAssistScene::Night, raw );
        const LookAssistWhiteBalanceResolution wb = resolveLookAssistWhiteBalance(
            req, []( int, int, int *t, int *tint ) { *t = 3200; *tint = 0; }, &preset );
        ASSERT_FALSE( wb.tungstenRefined );
        ASSERT_TRUE( std::isfinite( wb.tungstenVerifyBalG ) && fabs( wb.tungstenVerifyBalG - 5.0 ) < 0.01 );
        ASSERT_FALSE( std::isfinite( wb.tungstenVerifyBalBA ) );
        ASSERT_EQ( 3, renders ); // Base + probe + verify only; fallback MUST NOT run on +Inf verifyBalBA.
        ASSERT_EQ( 3, wb.tungstenRefineRenders );
        ASSERT_EQ( std::string( "verify-room-cast-rejected" ), wb.tungstenRefineReason.toStdString() );
    }
}

// ---- LOOK-ASSIST-WB-REGIMES-AND-TONE-1: P1-2, P1-3, P1-4, P1-5, P1-6 ----

TEST(LookAssistScene, P1_4_DisplayMeterEnforcesBrightSunAndNightExposureInvariants)
{
    const LookAssistStats raw = lookAssistMedianOneRaw1457();

    // Dark display meter must NEVER push BrightSun exposure > 0.
    const LookAssistStats darkDisplay = lookAssistMedianOneMeter( 50, 100, 120 );
    ASSERT_TRUE( presetForLookAssistScene( LookAssistScene::BrightSun, raw, nullptr, &darkDisplay ).exposure <= 0 );
    ASSERT_EQ( 0, presetForLookAssistScene( LookAssistScene::BrightSun, raw, nullptr, &darkDisplay ).exposure );

    const LookAssistStats medianOneDisplay = lookAssistMedianOneMeter( 1, 96, 128 );
    ASSERT_EQ( 0, presetForLookAssistScene( LookAssistScene::BrightSun, raw, nullptr, &medianOneDisplay ).exposure );

    // Bright display meter on BrightSun may still pull exposure negative.
    const LookAssistStats brightDisplay = lookAssistMedianOneMeter( 190, 235, 245 );
    ASSERT_TRUE( presetForLookAssistScene( LookAssistScene::BrightSun, raw, nullptr, &brightDisplay ).exposure < 0 );

    // Bright display meter must NEVER pull Night exposure negative.
    const LookAssistStats brightNightDisplay = lookAssistMedianOneMeter( 128, 185, 210 );
    ASSERT_TRUE( presetForLookAssistScene( LookAssistScene::Night, raw, nullptr, &brightNightDisplay ).exposure >= 0 );
    ASSERT_EQ( 0, presetForLookAssistScene( LookAssistScene::Night, raw, nullptr, &brightNightDisplay ).exposure );

    // Dark display meter on Night still lifts cleanly.
    ASSERT_EQ( 36, presetForLookAssistScene( LookAssistScene::Night, raw, nullptr, &darkDisplay ).exposure );
    // Shade and ArtificialLights remain unconstrained by the BrightSun/Night sign invariants.
    ASSERT_EQ( 94, presetForLookAssistScene( LookAssistScene::Shade, raw, nullptr, &darkDisplay ).exposure );
    ASSERT_EQ( 71, presetForLookAssistScene( LookAssistScene::ArtificialLights, raw, nullptr, &darkDisplay ).exposure );

    // P1-4 r2: kept safety retreat for Night must never darken exposure below 0 (even when baseline < 0).
    {
        LookAssistStats greenPost;
        greenPost.median = 60.0;
        greenPost.balanceSamples = 200;
        greenPost.balanceR = 100.0; greenPost.balanceG = 104.0; greenPost.balanceB = 100.0; // neutralG = +4 <= 8
        greenPost.visibleSamples = 400;
        greenPost.visibleMeanR = 100.0; greenPost.visibleMeanG = 114.0; greenPost.visibleMeanB = 100.0; // visG = +14 -> global-green-cast

        LookAssistPostSafetyInput in;
        in.scene = LookAssistScene::Night;
        in.canAnalyzeProcessedColor = true;
        in.postStatsValid = true;
        in.postStats = greenPost;

        // When retreat floor (0) is clean and intermediate rungs fail -> keeps 0 (>= 0), never -100.
        int shown = 40;
        const LookAssistPostSafetyOutcome keptZero = lookAssistResolvePostSafety(
            in, 40, -100,
            [&]( int exp ) { shown = exp; return exp; },
            [&]() {
                LookAssistRetreatMeasurement m;
                m.valid = true;
                m.stats = greenPost;
                m.visibleGreenAxis = ( shown == 0 ) ? 2.0 : 12.0;
                m.warning = ( shown == 0 ) ? QStringLiteral("none") : QStringLiteral("global-green-cast");
                return m;
            } );
        ASSERT_TRUE( keptZero.finalAction == LookAssistSafetyAction::Keep );
        ASSERT_EQ( 0, keptZero.finalExposure );
        ASSERT_EQ( 0, shown );

        // When even 0 fails safety -> RevertBaseline (caller restores user's -100 baseline).
        const LookAssistPostSafetyOutcome reverted = lookAssistResolvePostSafety(
            in, 40, -100,
            [&]( int exp ) { shown = exp; return exp; },
            [&]() {
                LookAssistRetreatMeasurement m;
                m.valid = true;
                m.stats = greenPost;
                m.visibleGreenAxis = 12.0;
                m.warning = QStringLiteral("global-green-cast");
                return m;
            } );
        ASSERT_TRUE( reverted.finalAction == LookAssistSafetyAction::RevertBaseline );
    }
}

TEST(LookAssistScene, P1_5_HighKeyScenesPreserveCleanBrightLuminanceWithoutCrushingHardSun)
{
    // Clean snow / white-studio high-key scene: bright neutral midtones, bright unclipped p95/p99, clipHigh == 0.
    const LookAssistStats snow = analyzeFrame( 64, 64, []( int x, int y ) {
        if( x < 10 && y < 20 ) return std::vector<int>{ 95, 96, 98 };
        const int v = 196 + ( ( x + y ) % 34 );   // 196..229
        return std::vector<int>{ v, v, v };
    } );
    ASSERT_TRUE( lookAssistIsHighKeyScene( snow ) );
    ASSERT_TRUE( classifyLookAssistScene( snow ) == LookAssistScene::Shade );
    const LookAssistPreset snowPreset = presetForLookAssistScene( classifyLookAssistScene( snow ), snow );
    ASSERT_TRUE( snowPreset.exposure >= -35 && snowPreset.exposure <= 0 );
    ASSERT_TRUE( snowPreset.highlights >= -18 );
    const LookAssistPreset snowDisplayPreset = presetForLookAssistScene( LookAssistScene::Shade, snow, &snow, &snow );
    ASSERT_TRUE( snowDisplayPreset.exposure >= -35 && snowDisplayPreset.exposure <= 0 );
    ASSERT_TRUE( snowDisplayPreset.highlights >= -18 );

    // Clean bright white studio cyclorama near 232 (balanceSamples == 0 above luma 230, but visibleSamples + neutral medianRGB).
    const LookAssistStats whiteStudio = analyzeFrame( 64, 64, []( int x, int ) {
        const int v = ( x < 6 ) ? 150 : 232;
        return std::vector<int>{ v, v, v };
    } );
    ASSERT_TRUE( lookAssistIsHighKeyScene( whiteStudio ) );
    const LookAssistPreset studioPreset = presetForLookAssistScene( classifyLookAssistScene( whiteStudio ), whiteStudio );
    ASSERT_TRUE( studioPreset.exposure >= -35 && studioPreset.exposure <= 0 );
    ASSERT_TRUE( studioPreset.highlights >= -18 );

    // Negative control 1: hard overexposed sun (pegged at 250 over > 60% of frame) stays BrightSun and pulls down hard.
    const LookAssistStats hardSun = analyzeFrame( 64, 64, []( int x, int ) {
        return ( x < 40 ) ? std::vector<int>{ 250, 250, 250 } : std::vector<int>{ 90, 100, 110 };
    } );
    ASSERT_FALSE( lookAssistIsHighKeyScene( hardSun ) );
    ASSERT_TRUE( classifyLookAssistScene( hardSun ) == LookAssistScene::BrightSun );
    ASSERT_TRUE( presetForLookAssistScene( LookAssistScene::BrightSun, hardSun ).exposure <= -60 );

    // Negative control 2: blown clipped highlights (clipHigh > 0.02) stays BrightSun.
    const LookAssistStats blown = analyzeFrame( 64, 64, []( int x, int ) {
        return ( x < 8 ) ? std::vector<int>{ 255, 255, 255 } : std::vector<int>{ 195, 195, 195 };
    } );
    ASSERT_FALSE( lookAssistIsHighKeyScene( blown ) );
    ASSERT_TRUE( classifyLookAssistScene( blown ) == LookAssistScene::BrightSun );

    // Negative control 3: strong blue cast is NOT clean neutral high-key.
    const LookAssistStats blueCast = analyzeFrame( 64, 64, []( int, int ) {
        return std::vector<int>{ 150, 195, 240 };
    } );
    ASSERT_FALSE( lookAssistIsHighKeyScene( blueCast ) );

    // Negative control 4 (P1-5 r2): single-channel highlight clipping (70% (220,220,220) + 30% (255,220,220))
    // has luma clipHigh == 0.0 (luma ~ 227) but channelClipHigh == 0.30 > 0.02 -> must NOT qualify as high-key.
    const LookAssistStats singleChannelClip = analyzeFrame( 100, 100, []( int x, int ) {
        return ( x < 30 ) ? std::vector<int>{ 255, 220, 220 } : std::vector<int>{ 220, 220, 220 };
    } );
    ASSERT_TRUE( singleChannelClip.clipHigh <= 0.001 );
    ASSERT_TRUE( singleChannelClip.channelClipHigh >= 0.25 );
    ASSERT_FALSE( lookAssistIsHighKeyScene( singleChannelClip ) );
    ASSERT_TRUE( classifyLookAssistScene( singleChannelClip ) == LookAssistScene::BrightSun );

    // P1-5 r3: lookAssistDisplayMeterAggregate propagates single-channel clipping (channelClipHigh) via qMax
    // so even 1 clipped-channel display frame disqualifies high-key on the display-meter path.
    const LookAssistStats displaySamples[3] = { snow, singleChannelClip, snow };
    const LookAssistStats aggregatedDisplay = lookAssistDisplayMeterAggregate( displaySamples, 3 );
    ASSERT_TRUE( aggregatedDisplay.channelClipHigh >= 0.25 );
    ASSERT_FALSE( lookAssistIsHighKeyScene( snow, &snow, &aggregatedDisplay ) );
    // Without high-key preservation, BrightSun / Shade display meter pulls median ~210 well below -35.
    const LookAssistPreset clippedDisplayPreset = presetForLookAssistScene( LookAssistScene::BrightSun, snow, &snow, &aggregatedDisplay );
    ASSERT_TRUE( clippedDisplayPreset.exposure < -40 );
}

TEST(LookAssistScene, P1_2_CoolToDaylightRescueUnlocksTungstenWbDaylightAndProtectsBlueNeonAndSky)
{
    // Helper: daylight scene that renders deeply blue at <= 4000 K and clean neutral at 5600 K / tint 0.
    auto makeCoolDaylightRenderer = []( bool rotated ) {
        return [rotated]( double, int temperature, int tint, LookAssistRenderedPicture *out ) -> bool {
            const int w = 80, h = 60;
            out->width = w; out->height = h; out->downscaleFactor = 4;
            out->rgb.assign( static_cast<size_t>( w * h ) * 3u, 0 );
            // Linearized mired shift relative to 5600 K neutral: at 3200 K -> deeply blue (B-R ~ +85).
            const double dMired = ( 1.0e6 / static_cast<double>( temperature ) ) - ( 1.0e6 / 5600.0 );
            const int r = qBound( 0, qRound( 145.0 - dMired * 0.34 - tint * 0.3 ), 255 );
            const int g = qBound( 0, qRound( 145.0 - tint * 0.6 ), 255 );
            const int b = qBound( 0, qRound( 145.0 + dMired * 0.34 - tint * 0.3 ), 255 );
            for( int y = 0; y < h; ++y )
            {
                for( int x = 0; x < w; ++x )
                {
                    const bool patchArea = rotated ? ( x >= 60 && y >= 45 ) : ( x < 20 && y < 15 );
                    const int boost = patchArea ? 15 : 0;
                    const size_t idx = ( static_cast<size_t>( y ) * static_cast<size_t>( w ) + static_cast<size_t>( x ) ) * 3u;
                    out->rgb[idx + 0u] = static_cast<unsigned char>( qBound( 0, r + boost, 255 ) );
                    out->rgb[idx + 1u] = static_cast<unsigned char>( qBound( 0, g + boost, 255 ) );
                    out->rgb[idx + 2u] = static_cast<unsigned char>( qBound( 0, b + boost, 255 ) );
                }
            }
            out->stats = analyzeLookAssistThumbnail( out->rgb.data(), w, h );
            return true;
        };
    };

    // Positive case: daylight Shade clip left on 3200 K Tungsten WB rescues cleanly to ~5600 K.
    {
        LookAssistStats raw = withEv( analyzeFrame( 64, 64, []( int, int ) {
            return std::vector<int>{ 95, 130, 180 };
        } ), 100, 4000, 400 );
        ASSERT_TRUE( lookAssistIsCoolDaylightRescueCandidate( raw, LookAssistScene::Shade, 3200 ) );
        ASSERT_FALSE( lookAssistIsCoolDaylightRescueCandidate( raw, LookAssistScene::Shade, 5500 ) );

        LookAssistWhiteBalanceRequest req;
        req.stats = &raw;
        req.scene = LookAssistScene::Shade;
        req.baseTemperature = 3200;
        req.baseTint = 0;
        req.rawWidth = 320;
        req.rawHeight = 240;
        req.renderBalance = makeCoolDaylightRenderer( false );
        LookAssistPreset preset = presetForLookAssistScene( LookAssistScene::Shade, raw );
        int solvedX = -1, solvedY = -1;
        const LookAssistWhiteBalanceResolution wb = resolveLookAssistWhiteBalance(
            req,
            [&]( int rx, int ry, int *t, int *tint ) { solvedX = rx; solvedY = ry; *t = 5600; *tint = 0; },
            &preset );
        ASSERT_TRUE( wb.coolDaylightRescueAttempted );
        ASSERT_TRUE( wb.coolDaylightRescued );
        ASSERT_TRUE( wb.autoValid );
        ASSERT_TRUE( wb.temperature >= 5200 && wb.temperature <= 6000 );
        ASSERT_TRUE( solvedX >= 0 && solvedX < 100 && solvedY >= 0 && solvedY < 80 );
    }

    // Positive case with 180-degree rotation: patch in bottom-right of rotated thumbnail unmaps to top-left RAW.
    {
        LookAssistStats raw = withEv( analyzeFrame( 64, 64, []( int, int ) {
            return std::vector<int>{ 95, 130, 180 };
        } ), 100, 4000, 400 );
        LookAssistWhiteBalanceRequest req;
        req.stats = &raw;
        req.scene = LookAssistScene::Shade;
        req.baseTemperature = 3200;
        req.baseTint = 0;
        req.rawWidth = 320;
        req.rawHeight = 240;
        req.rotated180 = true;
        req.renderBalance = makeCoolDaylightRenderer( true );
        LookAssistPreset preset = presetForLookAssistScene( LookAssistScene::Shade, raw );
        int solvedX = -1, solvedY = -1;
        const LookAssistWhiteBalanceResolution wb = resolveLookAssistWhiteBalance(
            req,
            [&]( int rx, int ry, int *t, int *tint ) { solvedX = rx; solvedY = ry; *t = 5600; *tint = 0; },
            &preset );
        ASSERT_TRUE( wb.coolDaylightRescued );
        ASSERT_TRUE( solvedX >= 0 && solvedX < 100 && solvedY >= 0 && solvedY < 80 );
    }

    // Negative control 1: blue night / club stage light (Night OR ArtificialLights, even at EV100 = 9.0) is NEVER rescued.
    {
        const LookAssistStats nightBlue = withEv( analyzeFrame( 64, 64, []( int, int ) {
            return std::vector<int>{ 18, 30, 65 };
        } ), 3200, 33333, 180 );
        ASSERT_FALSE( lookAssistIsCoolDaylightRescueCandidate( nightBlue, LookAssistScene::Night, 3200 ) );
        ASSERT_FALSE( lookAssistIsCoolDaylightRescueCandidate( nightBlue, LookAssistScene::ArtificialLights, 3200 ) );
        const LookAssistStats brightStageBlue = withEv( analyzeFrame( 64, 64, []( int, int ) {
            return std::vector<int>{ 30, 45, 110 };
        } ), 200, 4000, 280 ); // EV100 ~ 10.0
        ASSERT_FALSE( lookAssistIsCoolDaylightRescueCandidate( brightStageBlue, LookAssistScene::ArtificialLights, 3200 ) );
    }

    // Negative control 2: real blue sky/water scene that stays blue even at daylight Kelvin fails verification.
    {
        const LookAssistStats blueSky = withEv( analyzeFrame( 64, 64, []( int, int ) {
            return std::vector<int>{ 80, 130, 210 };
        } ), 100, 2000, 560 );
        LookAssistWhiteBalanceRequest req;
        req.stats = &blueSky;
        req.scene = LookAssistScene::Shade;
        req.baseTemperature = 3200;
        req.baseTint = 0;
        req.rawWidth = 320;
        req.rawHeight = 240;
        req.renderBalance = []( double, int, int, LookAssistRenderedPicture *out ) -> bool {
            const int w = 80, h = 60;
            out->width = w; out->height = h; out->downscaleFactor = 4;
            out->rgb.assign( static_cast<size_t>( w * h ) * 3u, 0 );
            for( size_t i = 0; i < static_cast<size_t>( w * h ); ++i )
            {
                // Still strongly blue at daylight Kelvin (real sky / water).
                out->rgb[i * 3u + 0u] = 85; out->rgb[i * 3u + 1u] = 135; out->rgb[i * 3u + 2u] = 205;
            }
            out->stats = analyzeLookAssistThumbnail( out->rgb.data(), w, h );
            return true;
        };
        LookAssistPreset preset = presetForLookAssistScene( LookAssistScene::Shade, blueSky );
        const LookAssistWhiteBalanceResolution wb = resolveLookAssistWhiteBalance(
            req, []( int, int, int *t, int *tint ) { *t = 5800; *tint = 0; }, &preset );
        ASSERT_FALSE( wb.coolDaylightRescued );
    }

    // Negative control 3 (P1-2 r2/r3/r4): baseline carries 3.75% warm pixels (<= 0.04 base cap, so
    // baseWarmFraction + 0.08 = 11.75%); warming turns blue sky neutral while shifting 10.83% of pixels
    // warm (0.10 < 10.83% <= 11.75% <= 0.15), isolating the 0.10 absolute warm-overshoot cap!
    {
        const LookAssistStats skyOverForeground = withEv( analyzeFrame( 64, 64, []( int, int y ) {
            return ( y < 56 ) ? std::vector<int>{ 85, 135, 195 } : std::vector<int>{ 135, 135, 135 };
        } ), 100, 2000, 560 );
        LookAssistWhiteBalanceRequest req;
        req.stats = &skyOverForeground;
        req.scene = LookAssistScene::Shade;
        req.baseTemperature = 3200;
        req.baseTint = 0;
        req.rawWidth = 320;
        req.rawHeight = 240;
        req.renderTungstenBalance = []( double, int temperature, int, LookAssistRenderedPicture *out ) -> bool {
            const int w = 80, h = 60;
            const int total = w * h; // 4800 pixels
            out->width = w; out->height = h; out->downscaleFactor = 4;
            out->rgb.assign( static_cast<size_t>( total ) * 3u, 0 );
            for( int i = 0; i < total; ++i )
            {
                const size_t idx = static_cast<size_t>( i ) * 3u;
                if( temperature < 4500 )
                {
                    // Base 3200 K: 180 warm pixels (3.75% <= 4.0%), rest cool blue sky.
                    const bool baseWarm = i >= total - 180;
                    out->rgb[idx + 0u] = baseWarm ? 195 : 85;
                    out->rgb[idx + 1u] = baseWarm ? 140 : 135;
                    out->rgb[idx + 2u] = baseWarm ? 85  : 195;
                }
                else
                {
                    // Warmed to 5600 K: 520 warm pixels (10.83% > 10.0% absolute cap, but <= 3.75% + 8.0% = 11.75%),
                    // rest neutral so only the 0.10 absolute warm-overshoot ceiling rejects it.
                    const bool verifyWarm = i >= total - 520;
                    out->rgb[idx + 0u] = verifyWarm ? 195 : 145;
                    out->rgb[idx + 1u] = verifyWarm ? 140 : 145;
                    out->rgb[idx + 2u] = verifyWarm ? 85  : 145;
                }
            }
            out->stats = analyzeLookAssistThumbnail( out->rgb.data(), w, h );
            return true;
        };
        LookAssistPreset preset = presetForLookAssistScene( LookAssistScene::Shade, skyOverForeground );
        const LookAssistWhiteBalanceResolution wb = resolveLookAssistWhiteBalance(
            req, []( int, int, int *t, int *tint ) { *t = 5600; *tint = 0; }, &preset );
        ASSERT_FALSE( wb.coolDaylightRescued );
        ASSERT_EQ( std::string( "verify-overshot-warm" ), wb.coolDaylightRescueReason.toStdString() );
    }

    // P1-2 r2: renderTungstenBalance is preferred over renderBalance, and masterScenePass blocks rescue.
    {
        LookAssistStats raw = withEv( analyzeFrame( 64, 64, []( int, int ) {
            return std::vector<int>{ 95, 130, 180 };
        } ), 100, 4000, 400 );
        int displayCalls = 0, balanceCalls = 0;
        LookAssistWhiteBalanceRequest req;
        req.stats = &raw;
        req.scene = LookAssistScene::Shade;
        req.baseTemperature = 3200;
        req.baseTint = 0;
        req.rawWidth = 320;
        req.rawHeight = 240;
        auto baseRenderer = makeCoolDaylightRenderer( false );
        req.renderTungstenBalance = [&]( double e, int t, int ti, LookAssistRenderedPicture *o ) {
            ++displayCalls;
            return baseRenderer( e, t, ti, o );
        };
        req.renderBalance = [&]( double e, int t, int ti, LookAssistRenderedPicture *o ) {
            ++balanceCalls;
            return baseRenderer( e, t, ti, o );
        };
        LookAssistPreset preset = presetForLookAssistScene( LookAssistScene::Shade, raw );
        const LookAssistWhiteBalanceResolution wb = resolveLookAssistWhiteBalance(
            req, []( int, int, int *t, int *tint ) { *t = 5600; *tint = 0; }, &preset );
        ASSERT_TRUE( wb.coolDaylightRescued );
        ASSERT_TRUE( displayCalls > 0 );
        ASSERT_EQ( 0, balanceCalls );

        // masterScenePass suppresses cool rescue completely.
        req.masterScenePass = true;
        displayCalls = 0;
        LookAssistPreset masterPreset = presetForLookAssistScene( LookAssistScene::Shade, raw );
        const LookAssistWhiteBalanceResolution masterWb = resolveLookAssistWhiteBalance(
            req, []( int, int, int *t, int *tint ) { *t = 5600; *tint = 0; }, &masterPreset );
        ASSERT_FALSE( masterWb.coolDaylightRescueAttempted );
        ASSERT_EQ( 0, displayCalls );
    }
}

TEST(LookAssistScene, P1_3_FluorescentIndoorRefinementGrantsVerifiedMagentaHeadroomAndRejectsUncorrectableGreen)
{
    auto makeFluorescentRenderer = []( bool uncorrectableGreen ) {
        return [uncorrectableGreen]( double, int temperature, int tint, LookAssistRenderedPicture *out ) -> bool {
            const int w = 80, h = 60;
            out->width = w; out->height = h; out->downscaleFactor = 4;
            out->rgb.assign( static_cast<size_t>( w * h ) * 3u, 0 );
            const double dMired = ( 1.0e6 / static_cast<double>( temperature ) ) - ( 1.0e6 / 4400.0 );
            for( size_t i = 0; i < static_cast<size_t>( w * h ); ++i )
            {
                int r = 135, g = 166, b = 135;
                if( uncorrectableGreen )
                {
                    // Synthetic uncorrectable green screen: pushing magenta creates heavy magenta artifacts elsewhere.
                    const bool split = ( i % 2u ) == 0u;
                    r = qBound( 0, split ? 120 + tint * 2 : 90 + tint * 2, 255 );
                    g = qBound( 0, split ? 185 - tint / 3 : 80 - tint / 2, 255 );
                    b = qBound( 0, split ? 120 + tint * 2 : 90 + tint * 2, 255 );
                }
                else
                {
                    // True fluorescent room: neutralizes cleanly near 4400 K / tint +48.
                    const double remainingGreen = 31.0 - tint * 0.65;
                    r = qBound( 0, qRound( 145.0 - dMired * 0.25 - remainingGreen * 0.25 ), 255 );
                    g = qBound( 0, qRound( 145.0 + remainingGreen * 0.75 ), 255 );
                    b = qBound( 0, qRound( 145.0 + dMired * 0.25 - remainingGreen * 0.25 ), 255 );
                }
                out->rgb[i * 3u + 0u] = static_cast<unsigned char>( r );
                out->rgb[i * 3u + 1u] = static_cast<unsigned char>( g );
                out->rgb[i * 3u + 2u] = static_cast<unsigned char>( b );
            }
            out->stats = analyzeLookAssistThumbnail( out->rgb.data(), w, h );
            return true;
        };
    };

    // Positive case 1: greenish indoor fluorescent room (no initial patch because greenAxis ~ +31 > 14)
    // refines cleanly to verified neutral with tint ~ +48 (above the legacy +18 rail).
    {
        const LookAssistStats greenRoom = withEv( analyzeFrame( 64, 64, []( int, int ) {
            return std::vector<int>{ 135, 166, 135 };
        } ), 800, 20000, 280 );
        ASSERT_TRUE( lookAssistIsFluorescentRefineCandidate( greenRoom, nullptr, LookAssistScene::ArtificialLights ) );

        LookAssistWhiteBalanceRequest req;
        req.stats = &greenRoom;
        req.scene = LookAssistScene::ArtificialLights;
        req.baseTemperature = 4400;
        req.baseTint = 0;
        req.rawWidth = 320;
        req.rawHeight = 240;
        req.renderBalance = makeFluorescentRenderer( false );
        LookAssistPreset preset = presetForLookAssistScene( LookAssistScene::ArtificialLights, greenRoom );
        const LookAssistWhiteBalanceResolution wb = resolveLookAssistWhiteBalance(
            req, []( int, int, int *t, int *tint ) { *t = 4400; *tint = 48; }, &preset );
        ASSERT_TRUE( wb.fluorescentRefineAttempted );
        ASSERT_TRUE( wb.fluorescentRefined );
        ASSERT_TRUE( wb.autoValid );
        ASSERT_TRUE( wb.tint >= 42 && wb.tint <= 54 );
    }

    // Positive case 2: initial patch exists and solver answers tint +46; verified neutral unlocks +46 instead of clamping +18.
    {
        const LookAssistStats mildGreenRoom = withEv( analyzeFrame( 64, 64, []( int, int ) {
            return std::vector<int>{ 138, 150, 138 };
        } ), 800, 20000, 280 );
        LookAssistWhiteBalanceRequest req;
        req.stats = &mildGreenRoom;
        req.scene = LookAssistScene::ArtificialLights;
        req.baseTemperature = 4400;
        req.baseTint = 0;
        req.rawWidth = 320;
        req.rawHeight = 240;
        req.solvedOnProcessedPicture = true;
        req.patch.valid = true;
        req.patch.thumbnailX = 40;
        req.patch.thumbnailY = 30;
        req.patch.rawX = 160;
        req.patch.rawY = 120;
        req.patch.downscaleFactor = 4;
        req.patch.luma = 146.0;
        req.patch.chroma = 12.0;
        req.patch.greenAxis = 12.0;
        req.patch.blueAmberAxis = 0.0;
        req.renderTungstenBalance = makeFluorescentRenderer( false );
        LookAssistPreset preset = presetForLookAssistScene( LookAssistScene::ArtificialLights, mildGreenRoom );
        const LookAssistWhiteBalanceResolution wb = resolveLookAssistWhiteBalance(
            req, []( int, int, int *t, int *tint ) { *t = 4400; *tint = 46; }, &preset );
        ASSERT_TRUE( wb.autoValid );
        ASSERT_EQ( 46, wb.tint );
    }

    // Positive case 3 (P1-3 r2): bright fluorescent patch (luma >= 200, chroma >= 12, |tempDelta| >= 1800,
    // |tintDelta| >= 34) that verifies neutral is accepted instead of rejected by implausibleDualAxisSwing.
    {
        const LookAssistStats brightFlRoom = withEv( analyzeFrame( 64, 64, []( int, int ) {
            return std::vector<int>{ 135, 166, 135 };
        } ), 800, 20000, 280 );
        LookAssistWhiteBalanceRequest req;
        req.stats = &brightFlRoom;
        req.scene = LookAssistScene::ArtificialLights;
        req.baseTemperature = 6400;
        req.baseTint = 0;
        req.rawWidth = 320;
        req.rawHeight = 240;
        req.solvedOnProcessedPicture = true;
        req.patch.valid = true;
        req.patch.thumbnailX = 40;
        req.patch.thumbnailY = 30;
        req.patch.rawX = 160;
        req.patch.rawY = 120;
        req.patch.downscaleFactor = 4;
        req.patch.luma = 205.0;
        req.patch.chroma = 14.0;
        req.patch.greenAxis = 14.0;
        req.patch.blueAmberAxis = 0.0;
        req.renderTungstenBalance = makeFluorescentRenderer( false );
        LookAssistPreset preset = presetForLookAssistScene( LookAssistScene::ArtificialLights, brightFlRoom );
        const LookAssistWhiteBalanceResolution wb = resolveLookAssistWhiteBalance(
            req, []( int, int, int *t, int *tint ) { *t = 4400; *tint = 48; }, &preset );
        ASSERT_TRUE( wb.autoValid );
        ASSERT_EQ( 48, wb.tint );
    }

    // Negative control 0 (P1-3 r2): non-fluorescent neutral Shade clip stays capped at +18 (sync/async parity).
    {
        const LookAssistStats neutralShade = withEv( analyzeFrame( 64, 64, []( int, int ) {
            return std::vector<int>{ 140, 140, 140 };
        } ), 800, 20000, 280 );
        ASSERT_FALSE( lookAssistIsFluorescentRefineCandidate( neutralShade, nullptr, LookAssistScene::Shade ) );
        LookAssistWhiteBalanceRequest req;
        req.stats = &neutralShade;
        req.scene = LookAssistScene::Shade;
        req.baseTemperature = 4400;
        req.baseTint = 0;
        req.rawWidth = 320;
        req.rawHeight = 240;
        req.solvedOnProcessedPicture = true;
        req.patch.valid = true;
        req.patch.thumbnailX = 40;
        req.patch.thumbnailY = 30;
        req.patch.rawX = 160;
        req.patch.rawY = 120;
        req.patch.downscaleFactor = 4;
        req.patch.luma = 140.0;
        req.patch.chroma = 4.0;
        req.renderTungstenBalance = makeFluorescentRenderer( false );
        LookAssistPreset preset = presetForLookAssistScene( LookAssistScene::Shade, neutralShade );
        const LookAssistWhiteBalanceResolution wb = resolveLookAssistWhiteBalance(
            req, []( int, int, int *t, int *tint ) { *t = 4400; *tint = 46; }, &preset );
        ASSERT_TRUE( wb.tint <= 18 );
    }

    // Negative control 1: genuine uncorrectable green cast is rejected and post-safety still fails closed.
    {
        const LookAssistStats badGreen = withEv( analyzeFrame( 64, 64, []( int, int ) {
            return std::vector<int>{ 110, 185, 110 };
        } ), 800, 20000, 280 );
        LookAssistWhiteBalanceRequest req;
        req.stats = &badGreen;
        req.scene = LookAssistScene::ArtificialLights;
        req.baseTemperature = 4400;
        req.baseTint = 0;
        req.rawWidth = 320;
        req.rawHeight = 240;
        req.renderBalance = makeFluorescentRenderer( true );
        LookAssistPreset preset = presetForLookAssistScene( LookAssistScene::ArtificialLights, badGreen );
        const LookAssistWhiteBalanceResolution wb = resolveLookAssistWhiteBalance(
            req, []( int, int, int *t, int *tint ) { *t = 4400; *tint = 55; }, &preset );
        ASSERT_FALSE( wb.fluorescentRefined );
        const QString warn = lookAssistColorCastWarning( true, badGreen, 75.0, 4400, 0.0 );
        ASSERT_TRUE( lookAssistColorCastShouldFailClosed( warn, badGreen.greenArtifactRatio,
                                                          badGreen.greenArtifactMeanAxis, 75.0, true ) );
    }

    // Negative control 2: outdoor daylight clip (EV100 >= 11) is NEVER treated as indoor fluorescent.
    {
        const LookAssistStats outdoorGreen = withEv( analyzeFrame( 64, 64, []( int, int ) {
            return std::vector<int>{ 120, 150, 120 };
        } ), 100, 2000, 400 );
        ASSERT_FALSE( lookAssistIsFluorescentRefineCandidate( outdoorGreen, nullptr, LookAssistScene::Shade ) );
    }

    // P1-3 r3: extended-tint surface check maps (patch.rawX, patch.rawY) into verifyPic's grid & orientation
    // when solvedOnProcessedPicture == false + rotated180 == true + mismatched downscaleFactor (12 vs 4).
    {
        const LookAssistStats greenRoom = withEv( analyzeFrame( 64, 64, []( int, int ) {
            return std::vector<int>{ 135, 166, 135 };
        } ), 800, 20000, 280 );

        auto makeCornerRenderer = []( bool trueCornerNeutral ) {
            return [trueCornerNeutral]( double, int, int, LookAssistRenderedPicture *out ) -> bool {
                // verifyPic is 80x60 at downscaleFactor=4 (320x240 raw), rotated 180 degrees.
                // Raw patch is at top-left sensor (18, 18) (from unrotated coarse scale=12: tx=1, ty=1).
                // In rotated verifyPic (scale=4), (18, 18) maps to (319-18)/4 = 75, (239-18)/4 = 55 (bottom-right!).
                const int w = 80, h = 60;
                out->width = w; out->height = h; out->downscaleFactor = 4;
                out->rgb.assign( static_cast<size_t>( w * h ) * 3u, 145 ); // neutral frame overall
                // Paint ONLY a small 6x6 region at either the true mapped corner (72..78, 52..58)
                // or the wrong unmapped corner (0..6, 0..6) strongly green so frame stats stay verified neutral
                // while surface verification distinguishes true vs wrong corner!
                for( int y = 0; y < h; ++y )
                {
                    for( int x = 0; x < w; ++x )
                    {
                        const bool inWrongCorner = ( x < 8 && y < 8 );
                        const bool inTrueCorner = ( x >= 70 && y >= 50 );
                        const bool paintGreen = trueCornerNeutral ? inWrongCorner : inTrueCorner;
                        if( paintGreen )
                        {
                            const size_t idx = ( static_cast<size_t>( y ) * static_cast<size_t>( w ) + static_cast<size_t>( x ) ) * 3u;
                            out->rgb[idx + 0u] = 115;
                            out->rgb[idx + 1u] = 170;
                            out->rgb[idx + 2u] = 115;
                        }
                    }
                }
                out->stats = analyzeLookAssistThumbnail( out->rgb.data(), w, h );
                return true;
            };
        };

        // Case A: neutral at wrong unmapped corner, green at true rotated corner -> MUST reject extended tint (<= 18).
        {
            LookAssistWhiteBalanceRequest req;
            req.stats = &greenRoom;
            req.scene = LookAssistScene::ArtificialLights;
            req.baseTemperature = 4400;
            req.baseTint = 0;
            req.rawWidth = 320;
            req.rawHeight = 240;
            req.solvedOnProcessedPicture = false;
            req.rotated180 = true;
            req.patch.valid = true;
            req.patch.thumbnailX = 1;
            req.patch.thumbnailY = 1;
            req.patch.rawX = 18;
            req.patch.rawY = 18;
            req.patch.downscaleFactor = 12;
            req.patch.luma = 146.0;
            req.patch.chroma = 10.0;
            req.renderTungstenBalance = makeCornerRenderer( false );
            LookAssistPreset preset = presetForLookAssistScene( LookAssistScene::ArtificialLights, greenRoom );
            const LookAssistWhiteBalanceResolution wb = resolveLookAssistWhiteBalance(
                req, []( int, int, int *t, int *tint ) { *t = 4400; *tint = 46; }, &preset );
            ASSERT_TRUE( wb.tint <= 18 );
        }

        // Case B: green at wrong unmapped corner, neutral at true rotated corner -> MUST accept extended tint (46).
        {
            LookAssistWhiteBalanceRequest req;
            req.stats = &greenRoom;
            req.scene = LookAssistScene::ArtificialLights;
            req.baseTemperature = 4400;
            req.baseTint = 0;
            req.rawWidth = 320;
            req.rawHeight = 240;
            req.solvedOnProcessedPicture = false;
            req.rotated180 = true;
            req.patch.valid = true;
            req.patch.thumbnailX = 1;
            req.patch.thumbnailY = 1;
            req.patch.rawX = 18;
            req.patch.rawY = 18;
            req.patch.downscaleFactor = 12;
            req.patch.luma = 146.0;
            req.patch.chroma = 10.0;
            req.renderTungstenBalance = makeCornerRenderer( true );
            LookAssistPreset preset = presetForLookAssistScene( LookAssistScene::ArtificialLights, greenRoom );
            const LookAssistWhiteBalanceResolution wb = resolveLookAssistWhiteBalance(
                req, []( int, int, int *t, int *tint ) { *t = 4400; *tint = 46; }, &preset );
            ASSERT_TRUE( wb.autoValid );
            ASSERT_EQ( 46, wb.tint );
        }
    }
}

TEST(LookAssistScene, P1_6_Rotated180MapsProcessedPatchCoordsWithoutDoubleFlipAcrossAllPaths)
{
    // Direct helper tests.
    {
        int x = 0, y = 0;
        lookAssistMapPatchToRawSolveCoords( 40, 25, 1920, 1080, false, &x, &y );
        ASSERT_EQ( 40, x );
        ASSERT_EQ( 25, y );
        lookAssistMapPatchToRawSolveCoords( 40, 25, 1920, 1080, true, &x, &y );
        ASSERT_EQ( 1920 - 1 - 40, x );
        ASSERT_EQ( 1080 - 1 - 25, y );
        // Out-of-bounds input clamps cleanly before flipping.
        lookAssistMapPatchToRawSolveCoords( -5, 5000, 320, 240, true, &x, &y );
        ASSERT_EQ( 319, x );
        ASSERT_EQ( 0, y );
        // P1-6 r2: non-divisible raw extent (4096x2160 at downscale=12 -> cropped extent 4092x2160)
        // flips against croppedW=4092 so tx=0 (rawX=6) maps to exact block center 4085, not 4089.
        lookAssistMapPatchToRawSolveCoords( 6, 6, 4096, 2160, true, &x, &y, 12 );
        ASSERT_EQ( 4092 - 1 - 6, x );
        ASSERT_EQ( 2160 - 1 - 6, y );
    }

    const LookAssistStats shade = analyzeFrame( 64, 64, []( int, int ) {
        return std::vector<int>{ 130, 130, 130 };
    } );

    // Primary processed-thumbnail solve with rotated180 == true MUST flip into unrotated sensor coordinates.
    {
        LookAssistWhiteBalanceRequest req;
        req.stats = &shade;
        req.scene = LookAssistScene::Shade;
        req.solvedOnProcessedPicture = true;
        req.rotated180 = true;
        req.rawWidth = 1920;
        req.rawHeight = 1080;
        req.patch.valid = true;
        req.patch.rawX = 120;
        req.patch.rawY = 90;
        req.patch.luma = 130.0;
        LookAssistPreset preset = presetForLookAssistScene( LookAssistScene::Shade, shade );
        int gotX = -1, gotY = -1;
        resolveLookAssistWhiteBalance( req, [&]( int rx, int ry, int *t, int *tint ) {
            gotX = rx; gotY = ry; *t = 5800; *tint = 0;
        }, &preset );
        ASSERT_EQ( 1920 - 1 - 120, gotX );
        ASSERT_EQ( 1080 - 1 - 90, gotY );
    }

    // Primary RAW-thumbnail solve with rotated180 == true MUST NOT flip (RAW thumbnail is already unrotated).
    {
        LookAssistWhiteBalanceRequest req;
        req.stats = &shade;
        req.scene = LookAssistScene::Shade;
        req.solvedOnProcessedPicture = false;
        req.rotated180 = true;
        req.rawWidth = 1920;
        req.rawHeight = 1080;
        req.patch.valid = true;
        req.patch.rawX = 120;
        req.patch.rawY = 90;
        req.patch.luma = 130.0;
        LookAssistPreset preset = presetForLookAssistScene( LookAssistScene::Shade, shade );
        int gotX = -1, gotY = -1;
        resolveLookAssistWhiteBalance( req, [&]( int rx, int ry, int *t, int *tint ) {
            gotX = rx; gotY = ry; *t = 5800; *tint = 0;
        }, &preset );
        ASSERT_EQ( 120, gotX );
        ASSERT_EQ( 90, gotY );
    }

    // Wiring parity across GUI sync, GUI async, and Headless ReceiptApplier: all populate rotated180 + rawWidth/rawHeight.
    const QString window = readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") );
    const QString applier = readRepoFile( QStringLiteral("src/batch/ReceiptApplier.cpp") );
    const QString analysis = readRepoFile( QStringLiteral("src/batch/LookAssistAnalysis.cpp") );
    ASSERT_TRUE( window.contains( QStringLiteral("wbRequest.rotated180 = rotated180Copy;") ) );
    ASSERT_TRUE( window.contains( QStringLiteral("wbRequest.rawWidth = raw_w_copy;") ) );
    ASSERT_TRUE( window.contains( QStringLiteral("wbRequest.rawHeight = raw_h_copy;") ) );
    ASSERT_TRUE( window.contains( QStringLiteral("wbRequest.rotated180 = ( m_pMlvObject && m_pMlvObject->processing") ) );
    ASSERT_TRUE( window.contains( QStringLiteral("wbRequest.masterScenePass = s_lookAssistMasterScenePass;") ) );
    ASSERT_TRUE( applier.contains( QStringLiteral("wbRequest.rotated180 = ( processingObject && processingObject->transformation == TR_ROT180 );") ) );
    ASSERT_TRUE( applier.contains( QStringLiteral("wbRequest.masterScenePass = masterScenePass;") ) );
    ASSERT_TRUE( analysis.count( QStringLiteral("lookAssistMapPatchToRawSolveCoords(") ) >= 5 );
}

TEST(LookAssistScene, FluorescentPostSolveRenderHandoffSetsFlagWithoutRendererAndHandsOffToSync)
{
    // Build an ArtificialLights indoor clip whose pre-solve stats have a neutral green axis
    // (so lookAssistIsFluorescentRefineCandidate is FALSE and GUI genuinely routes it to the
    // async worker), while the initial neutral patch solves to +46 tint (clamped at the +18
    // positive rail without a renderer -> fluorescentNeedsRenderRefinement == true).
    LookAssistStats flRaw;
    flRaw.median = 62.0;
    flRaw.p95 = 165.0;
    flRaw.p99 = 195.0;
    flRaw.visibleSamples = 4000;
    flRaw.visibleMeanR = 112.0;
    flRaw.visibleMeanG = 113.0;
    flRaw.visibleMeanB = 112.0;
    flRaw.balanceSamples = 800;
    flRaw.balanceR = 120.0;
    flRaw.balanceG = 121.0;
    flRaw.balanceB = 120.0;
    flRaw.hasSceneEv100 = true;
    flRaw.sceneEv100 = 7.5;

    // Must explicitly miss the pre-dispatch green-bias gate so async mode would dispatch it to the worker.
    ASSERT_FALSE( lookAssistIsFluorescentRefineCandidate( flRaw, &flRaw, LookAssistScene::ArtificialLights ) );

    LookAssistWhiteBalanceRequest baseReq;
    baseReq.stats = &flRaw;
    baseReq.colorStats = &flRaw;
    baseReq.scene = LookAssistScene::ArtificialLights;
    baseReq.solvedOnProcessedPicture = true;
    baseReq.baseTemperature = 4400;
    baseReq.baseTint = 0;
    baseReq.minTemperature = 2000;
    baseReq.maxTemperature = 12000;
    baseReq.minTint = -100;
    baseReq.maxTint = 100;
    baseReq.rawWidth = 1920;
    baseReq.rawHeight = 1080;
    baseReq.patch.valid = true;
    baseReq.patch.rawX = 960;
    baseReq.patch.rawY = 540;
    baseReq.patch.thumbnailX = 30;
    baseReq.patch.thumbnailY = 20;
    baseReq.patch.downscaleFactor = 16;
    baseReq.patch.luma = 140.0;
    baseReq.patch.chroma = 6.0;
    baseReq.patch.greenAxis = 2.0;

    auto solveToHighMagenta = []( int, int, int *t, int *tint ) {
        *t = 4400;
        *tint = 46;
    };

    // 1) Without a renderer (async worker): initialTintClampedAtPositiveRail triggers even though
    //    lookAssistIsFluorescentRefineCandidate was false, signalling fluorescentNeedsRenderRefinement
    //    so the UI thread hands off cleanly to synchronous analysis.
    {
        LookAssistPreset preset = presetForLookAssistScene( LookAssistScene::ArtificialLights, flRaw );
        const LookAssistWhiteBalanceResolution wb = resolveLookAssistWhiteBalance( baseReq, solveToHighMagenta, &preset );
        ASSERT_TRUE( wb.fluorescentNeedsRenderRefinement );
        ASSERT_FALSE( wb.fluorescentRefined );
        ASSERT_EQ( 18, wb.candidateTint );
    }

    // 2) With a renderer attached (sync / headless): fluorescentNeedsRenderRefinement stays false
    //    and verified neutral extended tint +46 is accepted cleanly.
    {
        LookAssistWhiteBalanceRequest withRenderer = baseReq;
        withRenderer.renderTungstenBalance = []( double, int, int, LookAssistRenderedPicture *out ) -> bool {
            const int w = 60, h = 40;
            out->width = w;
            out->height = h;
            out->downscaleFactor = 16;
            out->rgb.assign( static_cast<size_t>( w * h * 3 ), 135u );
            out->stats = analyzeLookAssistThumbnail( out->rgb.data(), w, h );
            out->stats.aboveVideoWhite = 0.0;
            return true;
        };
        LookAssistPreset preset = presetForLookAssistScene( LookAssistScene::ArtificialLights, flRaw );
        const LookAssistWhiteBalanceResolution wb = resolveLookAssistWhiteBalance( withRenderer, solveToHighMagenta, &preset );
        ASSERT_FALSE( wb.fluorescentNeedsRenderRefinement );
        ASSERT_EQ( 46, wb.tint );
    }

    // 3) Under masterScenePass without a renderer: fluorescent refinement is gated off, flag stays false.
    {
        LookAssistWhiteBalanceRequest masterReq = baseReq;
        masterReq.masterScenePass = true;
        LookAssistPreset preset = presetForLookAssistScene( LookAssistScene::ArtificialLights, flRaw );
        const LookAssistWhiteBalanceResolution wb = resolveLookAssistWhiteBalance( masterReq, solveToHighMagenta, &preset );
        ASSERT_FALSE( wb.fluorescentNeedsRenderRefinement );
    }

    // 4) Source-wiring pin in MainWindow.cpp: async worker attaches an isolated display-level renderer
    //    (so fluorescent refinement runs off-thread on the worker) and propagates fluorescentNeedsRenderRefinement;
    //    if no renderer was available (e.g. OOM), landAsyncResult drops cleanly after the delivery guards with
    //    ZERO synchronous GUI-thread ForceSyncLookAssistScope / applyLookAssistFromFrameReady re-entry.
    const QString window = readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") );
    ASSERT_FALSE( window.isEmpty() );
    ASSERT_TRUE( window.contains( QStringLiteral("r.requestedFrame       = requestedFrameCopy;") ) );
    ASSERT_TRUE( window.contains( QStringLiteral("r.fluorescentNeedsRenderRefinement     = wb.fluorescentNeedsRenderRefinement;") ) );
    ASSERT_TRUE( window.contains( QStringLiteral("&& ( m_lookAssistForceSyncDepth == 0 );") ) );
    ASSERT_EQ( 2, window.count( QStringLiteral("m_lastLookAssistSyncGradeApplied = false;") ) );
    ASSERT_EQ( 2, window.count( QStringLiteral("m_lastLookAssistSyncGradeApplied = true;") ) );
    const int reqFramePos = window.indexOf( QStringLiteral("const int requestedFrame = analysisFrame;") );
    const int resolveFramePos = window.indexOf( QStringLiteral("mlvResolveDisplayFrame( m_pMlvObject") );
    ASSERT_TRUE( reqFramePos > 0 && resolveFramePos > reqFramePos );
    const int landPos = window.indexOf( QStringLiteral("std::function<void()> landAsyncResult =") );
    ASSERT_TRUE( landPos > 0 );
    const int genGuardPos = window.indexOf( QStringLiteral("if( m_lookAssistAsyncGeneration.load() != dispatchGeneration )"), landPos );
    const int offGuardPos = window.indexOf( QStringLiteral("reason=look_assist_off_at_delivery generation=%1"), landPos );
    const int playGuardPos = window.indexOf( QStringLiteral("reason=playing_at_delivery generation=%1"), landPos );
    const int curveGuardPos = window.indexOf( QStringLiteral("reason=gradation_curve_edited_during_analysis generation=%1"), landPos );
    const int handoffPos = window.indexOf( QStringLiteral("if( r.fluorescentNeedsRenderRefinement )"), landPos );
    const int hardStopPos = window.indexOf( QStringLiteral("const bool hardPreApplyStop ="), landPos );
    ASSERT_TRUE( genGuardPos > landPos && offGuardPos > genGuardPos && playGuardPos > offGuardPos && curveGuardPos > playGuardPos );
    ASSERT_TRUE( handoffPos > curveGuardPos );
    ASSERT_TRUE( hardStopPos > handoffPos );
    const QString handoffSlice = window.mid( handoffPos, hardStopPos - handoffPos );
    ASSERT_FALSE( handoffSlice.contains( QStringLiteral("ForceSyncLookAssistScope") ) );
    ASSERT_FALSE( handoffSlice.contains( QStringLiteral("applyLookAssistFromFrameReady") ) );
    ASSERT_TRUE( handoffSlice.contains( QStringLiteral("m_lookAssistApplied.clearIf( activeReceipt );") ) );
    ASSERT_TRUE( handoffSlice.contains( QStringLiteral("reason=fluorescent_renderer_unavailable") ) );
}

TEST(LookAssistScene, RawPatchClippedHighlightRejectedAndGlobalBlueCastGuardPreservesTungsten)
{
    // 1) Raw-thumbnail 85% white-level ceiling rejects clipped Bayer highlights (R==G==B, chroma==0)
    //    such as dual-iso-bright-window-clip (14-bit low-ISO white ceiling 2047/5529), handles HQ Dual-ISO
    //    16-bit output levels, and returns 255.0 cleanly on malformed metadata (rawWhite <= rawBlack).
    {
        const double ceilingDualIsoLowWhite = lookAssistRawThumbnailWhiteCeiling8Bit( 2047, 5529, 14 );
        ASSERT_TRUE( ceilingDualIsoLowWhite > 70.0 && ceilingDualIsoLowWhite < 82.0 );

        const double ceiling13Bit = lookAssistRawThumbnailWhiteCeiling8Bit( 1024, 6000, 13 );
        ASSERT_TRUE( ceiling13Bit > 155.0 && ceiling13Bit < 170.0 );

        const double ceiling14BitFull = lookAssistRawThumbnailWhiteCeiling8Bit( 2048, 15000, 14 );
        ASSERT_TRUE( ceiling14BitFull > 195.0 && ceiling14BitFull < 210.0 );

        // HQ Dual-ISO 16-bit output levels (dng_bit_depth=16): ceiling derived in 16-bit output space.
        const double ceilingHqDualIso16 = lookAssistRawThumbnailWhiteCeiling8Bit( 8192, 48800, 16 );
        ASSERT_TRUE( ceilingHqDualIso16 > 162.0 && ceilingHqDualIso16 < 172.0 );
        const double ceilingHqDualIsoFull16 = lookAssistRawThumbnailWhiteCeiling8Bit( 8192, 65535, 16 );
        ASSERT_TRUE( ceilingHqDualIsoFull16 > 218.0 && ceilingHqDualIsoFull16 < 226.0 );

        // Malformed metadata (rawWhite <= rawBlack, negative black, bad bit depth) must fail open to 255.0,
        // never clamping rawBlack to 0 and producing a bogus ~54.4 ceiling.
        ASSERT_NEAR( 255.0, lookAssistRawThumbnailWhiteCeiling8Bit( 256, 256, 14 ), 1e-6 );
        ASSERT_NEAR( 255.0, lookAssistRawThumbnailWhiteCeiling8Bit( 2048, 1024, 14 ), 1e-6 );
        ASSERT_NEAR( 255.0, lookAssistRawThumbnailWhiteCeiling8Bit( -10, 15000, 14 ), 1e-6 );
        ASSERT_NEAR( 255.0, lookAssistRawThumbnailWhiteCeiling8Bit( 0, 0, 14 ), 1e-6 );

        // Build a synthetic 64x64 raw thumbnail: dark indoor floor (32,32,32) with a bright clipped window
        // region at (190,190,190) (chroma == 0.0) and an unclipped neutral midtone patch at (115,115,115).
        std::vector<unsigned char> rawThumb( 64 * 64 * 3, 32u );
        for( int y = 8; y < 20; ++y )
        {
            for( int x = 8; x < 20; ++x )
            {
                const size_t idx = ( static_cast<size_t>( y ) * 64u + static_cast<size_t>( x ) ) * 3u;
                rawThumb[idx + 0] = 190;
                rawThumb[idx + 1] = 190;
                rawThumb[idx + 2] = 190;
            }
        }
        // Without raw ceiling (processed thumbnail default 255.0), the 190 pixel wins.
        const LookAssistAutoWhiteBalancePatch uncapped =
            findLookAssistAutoWhiteBalancePatch( rawThumb.data(), 64, 64, 8, 512, 512 );
        ASSERT_TRUE( uncapped.valid );
        ASSERT_NEAR( 190.0, uncapped.luma, 0.5 );

        // With dual-iso-bright-window-clip's raw white ceiling (~78.2) or HQ 16-bit ceiling (~166.8),
        // the clipped 190 window is rejected cleanly.
        const LookAssistAutoWhiteBalancePatch lowWhiteFiltered =
            findLookAssistAutoWhiteBalancePatch( rawThumb.data(), 64, 64, 8, 512, 512, ceilingDualIsoLowWhite );
        ASSERT_FALSE( lowWhiteFiltered.valid );
        const LookAssistAutoWhiteBalancePatch hqFiltered =
            findLookAssistAutoWhiteBalancePatch( rawThumb.data(), 64, 64, 8, 512, 512, ceilingHqDualIso16 );
        ASSERT_FALSE( hqFiltered.valid );

        // Adding a valid unclipped 115 midtone patch on a 13-bit clip (ceiling ~164.2) skips the 190 window
        // and selects the unclipped 115 midtone patch instead.
        for( int y = 30; y < 40; ++y )
        {
            for( int x = 30; x < 40; ++x )
            {
                const size_t idx = ( static_cast<size_t>( y ) * 64u + static_cast<size_t>( x ) ) * 3u;
                rawThumb[idx + 0] = 115;
                rawThumb[idx + 1] = 115;
                rawThumb[idx + 2] = 115;
            }
        }
        const LookAssistAutoWhiteBalancePatch unclippedChoice =
            findLookAssistAutoWhiteBalancePatch( rawThumb.data(), 64, 64, 8, 512, 512, ceiling13Bit );
        ASSERT_TRUE( unclippedChoice.valid );
        ASSERT_NEAR( 115.0, unclippedChoice.luma, 0.5 );
    }

    // 2) Unverified raw-neutral-patch MUST NOT slam temperature >1000 K below daylight (e.g. 6000 -> 2300 K).
    {
        LookAssistStats rawNight;
        rawNight.median = 32.0;
        rawNight.p05 = 32.0;
        rawNight.p95 = 58.0;
        rawNight.p99 = 139.0;
        rawNight.dynamicRange = 26.0;
        rawNight.balanceR = 32.0;
        rawNight.balanceG = 32.0;
        rawNight.balanceB = 32.0;
        rawNight.balanceSamples = 500;

        LookAssistWhiteBalanceRequest baseReq;
        baseReq.stats = &rawNight;
        baseReq.scene = LookAssistScene::Night;
        baseReq.solvedOnProcessedPicture = false;
        baseReq.baseTemperature = 6000;
        baseReq.baseTint = 0;
        baseReq.rawWidth = 1920;
        baseReq.rawHeight = 1080;
        baseReq.patch.valid = true;
        baseReq.patch.rawX = 945;
        baseReq.patch.rawY = 105;
        baseReq.patch.luma = 190.0;
        baseReq.patch.chroma = 0.0;

        auto bogusClippedSolver = []( int, int, int *t, int *tint ) { *t = 2300; *tint = 18; };

        // 2a) Without a renderer: rejected as unverified raw cooling, stays at daylight 6000 K.
        {
            LookAssistPreset preset = presetForLookAssistScene( LookAssistScene::Night, rawNight );
            const LookAssistWhiteBalanceResolution wb = resolveLookAssistWhiteBalance( baseReq, bogusClippedSolver, &preset );
            ASSERT_FALSE( wb.autoValid );
            ASSERT_EQ( std::string("rejected-unverified-raw-cool"), wb.source.toStdString() );
            ASSERT_EQ( 6000, wb.temperature );
        }

        // 2b) With a renderer showing Smurf-blue cafeteria at 2300 K (and neutral cafeteria at 6000 K):
        //     raw-neutral-patch is rejected as blue-cast and tungsten refine sees already-neutral-at-base.
        {
            LookAssistWhiteBalanceRequest withRenderer = baseReq;
            withRenderer.renderTungstenBalance = []( double, int temp, int, LookAssistRenderedPicture *out ) -> bool {
                const int w = 64, h = 48;
                out->width = w; out->height = h; out->downscaleFactor = 8;
                out->rgb.resize( static_cast<size_t>( w * h * 3 ) );
                for( int i = 0; i < w * h; ++i )
                {
                    if( temp < 3500 )
                    {
                        out->rgb[i * 3 + 0] = 55;
                        out->rgb[i * 3 + 1] = 105;
                        out->rgb[i * 3 + 2] = 185; // Smurf blue over-cooled daylight!
                    }
                    else
                    {
                        out->rgb[i * 3 + 0] = 128;
                        out->rgb[i * 3 + 1] = 128;
                        out->rgb[i * 3 + 2] = 128; // Neutral daylight at 6000 K
                    }
                }
                out->stats = analyzeLookAssistThumbnail( out->rgb.data(), w, h );
                return true;
            };
            LookAssistPreset preset = presetForLookAssistScene( LookAssistScene::Night, rawNight );
            const LookAssistWhiteBalanceResolution wb = resolveLookAssistWhiteBalance( withRenderer, bogusClippedSolver, &preset );
            ASSERT_FALSE( wb.autoValid );
            ASSERT_EQ( std::string("rejected-raw-patch-blue-cast"), wb.source.toStdString() );
            ASSERT_EQ( 6000, wb.temperature );
        }

        // 2c) Genuine indoor tungsten scene where raw-neutral-patch solves to 2850 K and renders neutral
        //     (B - R = -2.0): verified clean and ACCEPTED!
        {
            LookAssistWhiteBalanceRequest tungstenReq = baseReq;
            tungstenReq.patch.luma = 160.0;
            tungstenReq.renderTungstenBalance = []( double, int, int, LookAssistRenderedPicture *out ) -> bool {
                const int w = 64, h = 48;
                out->width = w; out->height = h; out->downscaleFactor = 8;
                out->rgb.resize( static_cast<size_t>( w * h * 3 ) );
                for( int i = 0; i < w * h; ++i )
                {
                    out->rgb[i * 3 + 0] = 126;
                    out->rgb[i * 3 + 1] = 125;
                    out->rgb[i * 3 + 2] = 124; // Neutral-warm tungsten result (B - R = -2)
                }
                out->stats = analyzeLookAssistThumbnail( out->rgb.data(), w, h );
                return true;
            };
            LookAssistPreset preset = presetForLookAssistScene( LookAssistScene::Night, rawNight );
            const LookAssistWhiteBalanceResolution wb = resolveLookAssistWhiteBalance(
                tungstenReq, []( int, int, int *t, int *tint ) { *t = 2850; *tint = 4; }, &preset );
            ASSERT_TRUE( wb.autoValid );
            ASSERT_EQ( 2850, wb.temperature );
            ASSERT_EQ( 4, wb.tint );
        }
    }

    // 3) Mandatory post-balance verification predicate covers large WB shifts (>= 800 K) and raw-neutral-patch cooling.
    {
        ASSERT_TRUE( lookAssistNeedsPostBalanceVerification( 6000, 2300, QStringLiteral("raw-neutral-patch"), true ) );
        ASSERT_TRUE( lookAssistNeedsPostBalanceVerification( 6000, 5100, QStringLiteral("processed-neutral-patch"), true ) );
        ASSERT_TRUE( lookAssistNeedsPostBalanceVerification( 6000, 6900, QStringLiteral("processed-neutral-patch"), true ) );
        ASSERT_TRUE( lookAssistNeedsPostBalanceVerification( 5600, 4800, QStringLiteral("processed-neutral-patch"), true ) );
        ASSERT_TRUE( lookAssistNeedsPostBalanceVerification( 5600, 6400, QStringLiteral("processed-neutral-patch"), true ) );
        ASSERT_FALSE( lookAssistNeedsPostBalanceVerification( 5600, 4801, QStringLiteral("processed-neutral-patch"), true ) );
        ASSERT_TRUE( lookAssistNeedsPostBalanceVerification( 4800, 4400, QStringLiteral("raw-neutral-patch"), true ) );
        ASSERT_FALSE( lookAssistNeedsPostBalanceVerification( 6000, 5600, QStringLiteral("raw-neutral-patch"), true ) );
        ASSERT_FALSE( lookAssistNeedsPostBalanceVerification( 6000, 6200, QStringLiteral("none"), false ) );
    }

    // 4) Symmetric global-blue-cast guard catches over-cooled daylight frames (both with neutral samples and
    //    neutral-starved Smurf-blue frames) while keeping real indoor tungsten scenes 100% preserved.
    {
        // 4a) Over-cooled daylight cafeteria with neutral samples (6000 -> 2300 K, B-R = +18, vis B-R = +24).
        LookAssistPostSafetyInput blueCafeteria;
        blueCafeteria.scene = LookAssistScene::Night;
        blueCafeteria.baseTemperature = 6000;
        blueCafeteria.finalTemperature = 2300;
        blueCafeteria.autoWhiteBalanceValid = true;
        blueCafeteria.postStatsValid = true;
        blueCafeteria.postStatsRendered = true;
        blueCafeteria.postStats.median = 85.0;
        blueCafeteria.postStats.balanceSamples = 500;
        blueCafeteria.postStats.visibleSamples = 4000;
        blueCafeteria.postStats.balanceR = 112.0;
        blueCafeteria.postStats.balanceG = 122.0;
        blueCafeteria.postStats.balanceB = 130.0; // B - R = +18
        blueCafeteria.postStats.visibleMeanR = 88.0;
        blueCafeteria.postStats.visibleMeanG = 98.0;
        blueCafeteria.postStats.visibleMeanB = 112.0; // vis B - R = +24
        const LookAssistPostSafetyDecision dBlue = evaluateLookAssistPostSafety( blueCafeteria, 134, 0 );
        ASSERT_EQ( std::string("global-blue-cast"), dBlue.warning.toStdString() );
        ASSERT_TRUE( dBlue.action == LookAssistSafetyAction::RevertBaseline );

        // 4b) Catastrophic Smurf-blue over-cooling that wipes out neutral balanceSamples (postStatsValid == false,
        //     postStatsRendered == true, balanceSamples == 0, visibleMean = 50/105/195).
        LookAssistPostSafetyInput smurfBlue;
        smurfBlue.scene = LookAssistScene::Night;
        smurfBlue.baseTemperature = 6000;
        smurfBlue.finalTemperature = 2300;
        smurfBlue.autoWhiteBalanceValid = true;
        smurfBlue.postStatsValid = false;
        smurfBlue.postStatsRendered = true;
        smurfBlue.postStats.median = 96.0;
        smurfBlue.postStats.balanceSamples = 0;
        smurfBlue.postStats.visibleSamples = 4000;
        smurfBlue.postStats.visibleMeanR = 50.0;
        smurfBlue.postStats.visibleMeanG = 105.0;
        smurfBlue.postStats.visibleMeanB = 195.0;
        const LookAssistPostSafetyDecision dSmurf = evaluateLookAssistPostSafety( smurfBlue, 134, 0 );
        ASSERT_EQ( std::string("global-blue-cast"), dSmurf.warning.toStdString() );
        ASSERT_TRUE( dSmurf.action == LookAssistSafetyAction::RevertBaseline );

        // 4c) Real indoor tungsten control clips (6000 -> 2750 K, neutral B - R in -5..0) MUST stay
        //     warning="none" and action=Keep on Classic AND Vision50d!
        for( double ba : { -5.0, -2.0, 0.0 } )
        {
            for( LookAssistFlavor fl : { LookAssistFlavor::Classic, LookAssistFlavor::Vision50d } )
            {
                LookAssistPostSafetyInput realTungsten;
                realTungsten.scene = LookAssistScene::Night;
                realTungsten.baseTemperature = 6000;
                realTungsten.finalTemperature = 2750;
                realTungsten.autoWhiteBalanceValid = true;
                realTungsten.postStatsValid = true;
                realTungsten.postStatsRendered = true;
                realTungsten.flavor = fl;
                realTungsten.postStats.median = 95.0;
                realTungsten.postStats.balanceSamples = 2000;
                realTungsten.postStats.visibleSamples = 4000;
                realTungsten.postStats.balanceR = 110.0;
                realTungsten.postStats.balanceG = 109.0;
                realTungsten.postStats.balanceB = 110.0 + ba;
                realTungsten.postStats.visibleMeanR = 118.0;
                realTungsten.postStats.visibleMeanG = 110.0;
                realTungsten.postStats.visibleMeanB = 100.0;
                const LookAssistPostSafetyDecision dTungsten = evaluateLookAssistPostSafety( realTungsten, 140, 0 );
                ASSERT_EQ( std::string("none"), dTungsten.warning.toStdString() );
                ASSERT_TRUE( dTungsten.action == LookAssistSafetyAction::Keep );
            }
        }

        // 4d) Daylight blue pool / sky clip (no large cooling shift: 6000 -> 6000 K) NEVER triggers global-blue-cast.
        LookAssistPostSafetyInput bluePool;
        bluePool.scene = LookAssistScene::BrightSun;
        bluePool.baseTemperature = 6000;
        bluePool.finalTemperature = 6000;
        bluePool.postStatsValid = true;
        bluePool.postStatsRendered = true;
        bluePool.postStats.median = 120.0;
        bluePool.postStats.balanceSamples = 500;
        bluePool.postStats.visibleSamples = 4000;
        bluePool.postStats.balanceR = 110.0;
        bluePool.postStats.balanceG = 125.0;
        bluePool.postStats.balanceB = 140.0;
        bluePool.postStats.visibleMeanR = 80.0;
        bluePool.postStats.visibleMeanG = 115.0;
        bluePool.postStats.visibleMeanB = 165.0;
        ASSERT_FALSE( lookAssistHasGlobalBlueCast( true, bluePool.postStats, 0, 6000 ) );

        // 4d-iv) When the native auto-patch solver explicitly rejects a near-clipped patch
        //        (returning kLookAssistWhiteBalanceRejectedTemp), resolveLookAssistWhiteBalance
        //        MUST NOT mistake untouched (baseTemp, baseTint) for a successful solve, and
        //        MUST leave autoValid == false so rendered tungsten refinement can run.
        {
            LookAssistStats s;
            s.median = 32.0; s.p05 = 12.0; s.p95 = 95.0; s.p99 = 165.0;
            LookAssistAutoWhiteBalancePatch nearClippedPatch;
            nearClippedPatch.valid = true;
            nearClippedPatch.rawX = 500; nearClippedPatch.rawY = 200;
            nearClippedPatch.luma = 185.0; nearClippedPatch.chroma = 0.0;
            LookAssistWhiteBalanceRequest req;
            req.stats = &s;
            req.scene = LookAssistScene::Night;
            req.patch = nearClippedPatch;
            req.solvedOnProcessedPicture = false;
            req.baseTemperature = 6000;
            req.baseTint = 0;
            req.rawWidth = 1000; req.rawHeight = 500;
            bool tungstenRenderCalled = false;
            req.renderTungstenBalance = [&]( double, int, int, LookAssistRenderedPicture * ) -> bool {
                tungstenRenderCalled = true;
                return false;
            };
            LookAssistPreset preset;
            preset.exposure = 150;
            const LookAssistWhiteBalanceResolution wb = resolveLookAssistWhiteBalance(
                req,
                []( int, int, int *t, int *ti ) {
                    *t = kLookAssistWhiteBalanceRejectedTemp;
                    *ti = 0;
                },
                &preset );
            ASSERT_FALSE( wb.autoValid );
            ASSERT_EQ( std::string("rejected-patch"), wb.decision.toStdString() );
            ASSERT_EQ( std::string("rejected-solver-patch"), wb.source.toStdString() );
            ASSERT_TRUE( tungstenRenderCalled );
        }

        // 4d-ii) Tiny 32..99-sample neutral patch (40 samples in a 10,000-pixel frame, B-R = 0)
        //        MUST NOT mask catastrophic whole-frame blue cast (visibleBlueAmber = 24.0) when
        //        postStatsValid/neutralBalanceValid is false OR balanceSamples < visibleSamples/100.
        {
            LookAssistPostSafetyInput tinyNeutralBlue;
            tinyNeutralBlue.scene = LookAssistScene::Shade;
            tinyNeutralBlue.baseTemperature = 6000;
            tinyNeutralBlue.finalTemperature = 2300;
            tinyNeutralBlue.autoWhiteBalanceValid = true;
            tinyNeutralBlue.postStatsValid = false;
            tinyNeutralBlue.postStatsRendered = true;
            tinyNeutralBlue.postStats.median = 60.0;
            tinyNeutralBlue.postStats.balanceSamples = 40;
            tinyNeutralBlue.postStats.visibleSamples = 10000;
            tinyNeutralBlue.postStats.balanceR = 0.0;
            tinyNeutralBlue.postStats.balanceG = 0.0;
            tinyNeutralBlue.postStats.balanceB = 0.0;
            tinyNeutralBlue.postStats.visibleMeanR = 90.0;
            tinyNeutralBlue.postStats.visibleMeanG = 102.0;
            tinyNeutralBlue.postStats.visibleMeanB = 114.0; // visibleBlueAmber = +24.0, B > G + 4
            ASSERT_TRUE( lookAssistHasGlobalBlueCast( true, tinyNeutralBlue.postStats, -3700, 2300, false ) );
            ASSERT_TRUE( lookAssistHasGlobalBlueCast( true, tinyNeutralBlue.postStats, -3700, 2300 ) );
            const LookAssistPostSafetyDecision dTiny = evaluateLookAssistPostSafety( tinyNeutralBlue, 134, 0 );
            ASSERT_EQ( std::string("global-blue-cast"), dTiny.warning.toStdString() );
            ASSERT_TRUE( dTiny.action == LookAssistSafetyAction::RevertBaseline );
        }

        // 4d-iii) Advisory localized-green-artifact (12% green, NOT fail-closed) MUST NOT mask
        //         catastrophic global-blue-cast during visible-only exposure retreat (or initial
        //         classification) when 40 neutral pixels sit in a 10,000-pixel frame with visibleBlueAmber=43.8.
        {
            LookAssistStats mixedGreenBlue;
            mixedGreenBlue.median = 72.0;
            mixedGreenBlue.balanceSamples = 40;
            mixedGreenBlue.visibleSamples = 10000;
            mixedGreenBlue.balanceR = 0.0;
            mixedGreenBlue.balanceG = 0.0;
            mixedGreenBlue.balanceB = 0.0;
            mixedGreenBlue.visibleMeanR = 70.0;
            mixedGreenBlue.visibleMeanG = 95.0;
            mixedGreenBlue.visibleMeanB = 113.8; // visibleBlueAmber = +43.8, B > G + 4
            mixedGreenBlue.greenArtifactRatio = 0.12;
            mixedGreenBlue.greenArtifactMeanAxis = 30.0;
            const double mixedVisG = mixedGreenBlue.visibleMeanG
                                   - ( ( mixedGreenBlue.visibleMeanR + mixedGreenBlue.visibleMeanB ) * 0.5 ); // +3.1 (< 14)

            ASSERT_EQ( std::string("global-blue-cast"),
                       lookAssistColorCastWarning(
                           true, mixedGreenBlue, mixedVisG, 2300, 0.0, true, LookAssistFlavor::Classic, -3700 ).toStdString() );
            ASSERT_EQ( std::string("global-blue-cast"),
                       lookAssistPromoteGlobalBlueCastWarning(
                           QStringLiteral("localized-green-artifact"), true, mixedGreenBlue,
                           mixedVisG, -3700, 2300, false ).toStdString() );
            // Control: without a large cooling blue cast, advisory localized-green-artifact is preserved.
            ASSERT_EQ( std::string("localized-green-artifact"),
                       lookAssistPromoteGlobalBlueCastWarning(
                           QStringLiteral("localized-green-artifact"), true, mixedGreenBlue,
                           mixedVisG, -500, 5500, false ).toStdString() );

            LookAssistPostSafetyInput retreatIn;
            retreatIn.scene = LookAssistScene::Night;
            // Verify parity when ordinary canAnalyzeProcessedColor is false but required WB-shift
            // verification rendered a usable thumbnail: RetreatExposure MUST be allowed (not reverted).
            retreatIn.canAnalyzeProcessedColor = false;
            retreatIn.baseTemperature = 6000;
            retreatIn.finalTemperature = 2300;
            retreatIn.autoWhiteBalanceValid = true;
            retreatIn.allowGreenCastEscalation = true;
            retreatIn.postStatsValid = true;
            retreatIn.postStatsRendered = true;
            retreatIn.postBalanceVerificationRequired = true;
            retreatIn.postStats.median = 95.0;
            retreatIn.postStats.balanceSamples = 5000;
            retreatIn.postStats.visibleSamples = 10000;
            retreatIn.postStats.balanceR = 120.0;
            retreatIn.postStats.balanceG = 126.0; // neutralG = +6.0 <= 8 -> triggers RetreatExposure
            retreatIn.postStats.balanceB = 120.0;
            retreatIn.postStats.visibleMeanR = 100.0;
            retreatIn.postStats.visibleMeanG = 115.0;
            retreatIn.postStats.visibleMeanB = 100.0;

            const LookAssistPostSafetyDecision initialDecision = evaluateLookAssistPostSafety( retreatIn, 150, 0 );
            ASSERT_TRUE( initialDecision.action == LookAssistSafetyAction::RetreatExposure );

            // Clean exposure floor (exp == 0) + mixed-cast higher rungs (exp > 0):
            // without promoting advisory localized-green-artifact -> global-blue-cast, the retreat loop
            // would accept the higher rung (exp == 75) because 12% localized green is non-fail-closed.
            // With promotion, EVERY higher rung is rejected as global-blue-cast and retreat lands on
            // the clean floor (exp == 0, warning == "none") instead of accepting a catastrophically blue rung.
            LookAssistStats cleanFloor;
            cleanFloor.median = 72.0;
            cleanFloor.balanceSamples = 5000;
            cleanFloor.visibleSamples = 10000;
            cleanFloor.balanceR = 90.0;
            cleanFloor.balanceG = 90.0;
            cleanFloor.balanceB = 90.0;
            cleanFloor.visibleMeanR = 90.0;
            cleanFloor.visibleMeanG = 90.0;
            cleanFloor.visibleMeanB = 90.0;

            int probeExp = 150;
            int higherRungCalls = 0;
            QString lastHigherRungWarning;
            const LookAssistPostSafetyOutcome outcome = lookAssistResolvePostSafety(
                retreatIn,
                150,
                0,
                [&]( int exp ) -> int { probeExp = exp; return probeExp; },
                [&]() -> LookAssistRetreatMeasurement {
                    LookAssistRetreatMeasurement m;
                    m.valid = true;
                    if( probeExp <= 0 )
                    {
                        m.stats = cleanFloor;
                        m.visibleGreenAxis = 0.0;
                        m.warning = QStringLiteral("none");
                        return m;
                    }
                    ++higherRungCalls;
                    m.stats = mixedGreenBlue;
                    m.visibleGreenAxis = mixedVisG;
                    m.warning = lookAssistColorCastWarning(
                        true, m.stats, m.visibleGreenAxis, retreatIn.finalTemperature, 0.0,
                        retreatIn.allowGreenCastEscalation, retreatIn.flavor );
                    m.warning = lookAssistPromoteGlobalBlueCastWarning(
                        m.warning, true, m.stats, m.visibleGreenAxis,
                        retreatIn.finalTemperature - retreatIn.baseTemperature,
                        retreatIn.finalTemperature, false );
                    lastHigherRungWarning = m.warning;
                    return m;
                } );
            ASSERT_TRUE( higherRungCalls >= 2 );
            ASSERT_EQ( std::string("global-blue-cast"), lastHigherRungWarning.toStdString() );
            ASSERT_TRUE( outcome.finalAction == LookAssistSafetyAction::Keep );
            ASSERT_TRUE( outcome.retreated );
            ASSERT_EQ( 0, outcome.finalExposure );
            ASSERT_EQ( std::string("none"), outcome.finalWarning.toStdString() );
        }

        // 4e) Fail-closed when required post-balance verification fails to render or yields < 32 visible samples.
        {
            LookAssistPostSafetyInput failedVerify;
            failedVerify.scene = LookAssistScene::Shade;
            failedVerify.baseTemperature = 6000;
            failedVerify.finalTemperature = 2300;
            failedVerify.autoWhiteBalanceValid = true;
            failedVerify.postStatsValid = false;
            failedVerify.postStatsRendered = false;
            failedVerify.postBalanceVerificationRequired = true;
            const LookAssistPostSafetyDecision dFail = evaluateLookAssistPostSafety( failedVerify, 134, 0 );
            ASSERT_EQ( std::string("unverified-wb-shift-post-invalid"), dFail.warning.toStdString() );
            ASSERT_TRUE( dFail.action == LookAssistSafetyAction::RevertBaseline );

            LookAssistPostSafetyInput lowCoverage = failedVerify;
            lowCoverage.postStatsRendered = true;
            lowCoverage.postStats.visibleSamples = 20; // < 32 required visible samples
            const LookAssistPostSafetyDecision dLow = evaluateLookAssistPostSafety( lowCoverage, 134, 0 );
            ASSERT_EQ( std::string("unverified-wb-shift-post-invalid"), dLow.warning.toStdString() );
            ASSERT_TRUE( dLow.action == LookAssistSafetyAction::RevertBaseline );
        }

        // 4f) Shared green-cast escalation predicate across GUI sync, GUI async, and headless:
        //     escalates on floor-lifted / analysis-lifted / unstable AWB OR strong negative tint (<= -20),
        //     while protecting unlifted sunlit turquoise/foliage outdoor scenes with accepted non-negative WB.
        ASSERT_TRUE( lookAssistAllowGreenCastEscalation( true, true, 0, 0 ) );
        ASSERT_FALSE( lookAssistAllowGreenCastEscalation( true, false, 0, 7 ) );
        ASSERT_TRUE( lookAssistAllowGreenCastEscalation( true, false, 0, -24 ) );
        ASSERT_FALSE( lookAssistAllowGreenCastEscalation( false, true, 0, -5 ) );
        ASSERT_TRUE( lookAssistAllowGreenCastEscalation( false, false, 0, -24 ) );
        ASSERT_TRUE( lookAssistAllowGreenCastEscalation( false, false, 10, -10 ) );

        // 4g) Verified dead-neutral tungsten room with warm wood/skin background keeps
        //     lookAssistPostAppliedBalanceIsVerifiedNeutral strict (protecting solvedOnProcessedPicture
        //     verification), while lookAssistProcessedFloorLiftedAwbRisk accepts dead-neutral warm wood
        //     with near-zero artifacts and strictly rejects elevated greenArtifactRatio (0.075).
        {
            LookAssistStats deadNeutralWarmWood;
            deadNeutralWarmWood.median = 75.0;
            deadNeutralWarmWood.aboveVideoWhite = 0.01;
            deadNeutralWarmWood.balanceSamples = 2000;
            deadNeutralWarmWood.balanceR = 136.0;
            deadNeutralWarmWood.balanceG = 134.0;
            deadNeutralWarmWood.balanceB = 133.0; // bal_ba = -3.0, bal_g = -0.5
            deadNeutralWarmWood.visibleSamples = 4000;
            deadNeutralWarmWood.visibleMeanR = 128.0;
            deadNeutralWarmWood.visibleMeanG = 109.0;
            deadNeutralWarmWood.visibleMeanB = 105.0; // vis_ba = -23, vis_g = -7.5
            deadNeutralWarmWood.greenArtifactRatio = 0.0002;
            deadNeutralWarmWood.magentaArtifactRatio = 0.0005;
            ASSERT_FALSE( lookAssistPostAppliedBalanceIsVerifiedNeutral( true, deadNeutralWarmWood, -7.5 ) );
            ASSERT_FALSE( lookAssistProcessedFloorLiftedAwbRisk(
                true, true, true, 6000, 0, 3693, 34, true, deadNeutralWarmWood, -7.5 ) );

            LookAssistStats elevatedGreenArtifact = deadNeutralWarmWood;
            elevatedGreenArtifact.greenArtifactRatio = 0.075;
            ASSERT_FALSE( lookAssistPostAppliedBalanceIsVerifiedNeutral( true, elevatedGreenArtifact, -7.5 ) );
            ASSERT_TRUE( lookAssistProcessedFloorLiftedAwbRisk(
                true, true, true, 6000, 0, 3693, 34, true, elevatedGreenArtifact, -7.5 ) );
            ASSERT_TRUE( lookAssistProcessedFloorLiftedAwbRisk(
                true, true, true, 6000, 0, 3693, 34, true, elevatedGreenArtifact, -7.5,
                QStringLiteral("rendered-tungsten-patch") ) );

            // Verified rendered-tungsten-patch solve with dead-neutral balance & near-zero artifacts (< 1%)
            // is accepted even when visBA is -12 (above -15 warm-wood threshold), while non-tungsten AWB stays strict.
            LookAssistStats mildWarmRenderedTungsten = deadNeutralWarmWood;
            mildWarmRenderedTungsten.visibleMeanR = 122.0;
            mildWarmRenderedTungsten.visibleMeanG = 109.0;
            mildWarmRenderedTungsten.visibleMeanB = 110.0; // visBA = -12.0, visG = -7.0
            ASSERT_FALSE( lookAssistProcessedFloorLiftedAwbRisk(
                true, true, true, 6000, 0, 3693, 34, true, mildWarmRenderedTungsten, -7.0,
                QStringLiteral("rendered-tungsten-patch") ) );
            ASSERT_TRUE( lookAssistProcessedFloorLiftedAwbRisk(
                true, true, true, 6000, 0, 3693, 34, true, mildWarmRenderedTungsten, -7.0,
                QStringLiteral("processed-neutral-patch") ) );
        }
    }

    // 5) Night-headlight extreme negative tint (night-headlight-clip: 4150 K / -35 -> localized-green-artifact):
    //    retrying with neutral tint=0 adopts (4150, 0) when verified clean, and preserves failure if still green.
    {
        LookAssistStats nightStats;
        nightStats.median = 32.0;
        nightStats.p05 = 30.0;
        nightStats.p95 = 50.0;
        nightStats.dynamicRange = 20.0;
        nightStats.balanceR = 32.0;
        nightStats.balanceG = 32.0;
        nightStats.balanceB = 32.0;
        nightStats.balanceSamples = 500;

        LookAssistWhiteBalanceRequest headlightReq;
        headlightReq.stats = &nightStats;
        headlightReq.scene = LookAssistScene::Night;
        headlightReq.solvedOnProcessedPicture = true;
        headlightReq.baseTemperature = 6000;
        headlightReq.baseTint = 0;
        headlightReq.rawWidth = 1920;
        headlightReq.rawHeight = 1080;
        headlightReq.patch.valid = true;
        headlightReq.patch.luma = 175.0;
        headlightReq.patch.chroma = 6.0;

        auto makeHeadlightRenderer = []( bool stillGreenAtZeroTint ) {
            return [stillGreenAtZeroTint]( double, int, int tint, LookAssistRenderedPicture *out ) -> bool {
                const int w = 64, h = 48;
                out->width = w; out->height = h; out->downscaleFactor = 8;
                out->rgb.resize( static_cast<size_t>( w * h * 3 ) );
                const bool paintGreen = ( tint <= -24 ) || stillGreenAtZeroTint;
                for( int i = 0; i < w * h; ++i )
                {
                    if( paintGreen && ( i % 3 == 0 ) )
                    {
                        out->rgb[i * 3 + 0] = 60;
                        out->rgb[i * 3 + 1] = 140; // strong green artifact
                        out->rgb[i * 3 + 2] = 60;
                    }
                    else
                    {
                        out->rgb[i * 3 + 0] = 110;
                        out->rgb[i * 3 + 1] = 110;
                        out->rgb[i * 3 + 2] = 110;
                    }
                }
                out->stats = analyzeLookAssistThumbnail( out->rgb.data(), w, h );
                return true;
            };
        };

        auto headlightSolver = []( int, int, int *t, int *tint ) { *t = 4150; *tint = -35; };

        // 5a) Clean at tint=0 -> adopts (4150, 0) instead of Baseline fallback.
        {
            LookAssistWhiteBalanceRequest req = headlightReq;
            req.renderTungstenBalance = makeHeadlightRenderer( false );
            LookAssistPreset preset = presetForLookAssistScene( LookAssistScene::Night, nightStats );
            const LookAssistWhiteBalanceResolution wb = resolveLookAssistWhiteBalance( req, headlightSolver, &preset );
            ASSERT_TRUE( wb.autoValid );
            ASSERT_EQ( 4150, wb.temperature );
            ASSERT_EQ( 0, wb.tint );
            ASSERT_EQ( std::string("accepted-tint-neutralized"), wb.decision.toStdString() );
        }

        // 5b) Still green at tint=0 -> does NOT falsely adopt tint=0 (leaves -35 for fail-closed safety).
        {
            LookAssistWhiteBalanceRequest req = headlightReq;
            req.renderTungstenBalance = makeHeadlightRenderer( true );
            LookAssistPreset preset = presetForLookAssistScene( LookAssistScene::Night, nightStats );
            const LookAssistWhiteBalanceResolution wb = resolveLookAssistWhiteBalance( req, headlightSolver, &preset );
            ASSERT_TRUE( wb.autoValid );
            ASSERT_EQ( -35, wb.tint );
            ASSERT_EQ( std::string("accepted"), wb.decision.toStdString() );
        }
    }

    // 6) Source-wiring parity across GUI (MainWindow.cpp sync & async) and headless (ReceiptApplier.cpp).
    {
        const QString window = readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") );
        const QString applier = readRepoFile( QStringLiteral("src/batch/ReceiptApplier.cpp") );
        ASSERT_TRUE( window.contains( QStringLiteral("ReceiptApplier::lookAssistRawThumbnailWhiteCeiling(") ) );
        ASSERT_TRUE( applier.contains( QStringLiteral("lookAssistRawThumbnailWhiteCeiling( mlvObject )") ) );
        ASSERT_EQ( 2, window.count( QStringLiteral("lookAssistNeedsPostBalanceVerification(") ) );
        ASSERT_EQ( 1, applier.count( QStringLiteral("lookAssistNeedsPostBalanceVerification(") ) );
        ASSERT_EQ( 2, window.count( QStringLiteral("lookAssistAllowGreenCastEscalation(") ) );
        ASSERT_EQ( 1, applier.count( QStringLiteral("lookAssistAllowGreenCastEscalation(") ) );
        ASSERT_EQ( 4, window.count( QStringLiteral("lookAssistPromoteGlobalBlueCastWarning(") ) );
        ASSERT_EQ( 1, applier.count( QStringLiteral("lookAssistPromoteGlobalBlueCastWarning(") ) );
        ASSERT_TRUE( window.contains( QStringLiteral("asyncSafetyInput.postStatsRendered = asyncPostStatsRendered;") ) );
        ASSERT_TRUE( window.contains( QStringLiteral("asyncSafetyInput.postBalanceVerificationRequired = asyncNeedsPostBalanceVerification;") ) );
        ASSERT_TRUE( window.contains( QStringLiteral("asyncSafetyInput.canAnalyzeProcessedColor =\n                r.canAnalyzeProcessedColor\n                || ( asyncNeedsPostBalanceVerification && colorWidthCopy > 0 && colorHeightCopy > 0 );") ) );
        ASSERT_TRUE( window.contains( QStringLiteral("safetyInput.postStatsRendered = lastPostRendered && shown.visibleSamples >= 32;") ) );
        ASSERT_TRUE( window.contains( QStringLiteral("safetyInput.postBalanceVerificationRequired = needsPostBalanceVerification;") ) );
        ASSERT_TRUE( applier.contains( QStringLiteral("safetyInput.postStatsRendered = postRendered && postStats.visibleSamples >= 32;") ) );
        ASSERT_TRUE( applier.contains( QStringLiteral("safetyInput.postBalanceVerificationRequired = needsPostBalanceVerification;") ) );
        ASSERT_TRUE( window.contains( QStringLiteral("r.workerPostStatsAttempted = true;") ) );
        ASSERT_TRUE( window.contains( QStringLiteral("const int minWalkTempDelta = autoWhiteBalanceValid") ) );
        // Sync GUI display-level parity (HQ Dual-ISO) + post-walk needsPostBalanceVerification freshness
        // + mutex-synchronized shared DNG level read in mlvSetAnalysisProcessingDisplayLevels.
        {
            const int syncAnalyzeAt = window.indexOf( QStringLiteral("auto measurePostLook =") );
            ASSERT_TRUE( syncAnalyzeAt > 0 );
            const int syncAnalyzeEnd = window.indexOf( QStringLiteral("\n    if( canAnalyzeProcessedColor )"), syncAnalyzeAt );
            ASSERT_TRUE( syncAnalyzeEnd > syncAnalyzeAt );
            const QString syncAnalyzeBody = window.mid( syncAnalyzeAt, syncAnalyzeEnd - syncAnalyzeAt );
            ASSERT_TRUE( syncAnalyzeBody.contains( QStringLiteral("measurePostLook( 0, 0, &fresh );") ) );
            ASSERT_TRUE( syncAnalyzeBody.contains( QStringLiteral("if( !postRendered )") ) );
            ASSERT_TRUE( syncAnalyzeBody.contains( QStringLiteral("processingSetWhiteBalance( postClone, testTemperature, testTint / 10.0 );") ) );
            ASSERT_EQ( 2, window.count( QStringLiteral("lookAssistTryBaselineWhiteBalance(") ) );
            ASSERT_EQ( 1, applier.count( QStringLiteral("lookAssistTryBaselineWhiteBalance(") ) );
            ASSERT_TRUE( syncAnalyzeBody.contains( QStringLiteral("postSettings.flags = MLV_PROCESSED_THUMBNAIL_DISPLAY_LEVELS;") ) );
            ASSERT_TRUE( syncAnalyzeBody.contains( QStringLiteral("get_area_average_downscale_thumnail_with_processing_cachefree(") ) );
            ASSERT_TRUE( syncAnalyzeBody.contains( QStringLiteral("processingFreeClone( postClone );") ) );

            const int flavorLaidAt = window.indexOf( QStringLiteral("flavorLaidOver = true;"), syncAnalyzeEnd );
            const int needsVerifyAt = window.indexOf( QStringLiteral("const bool needsPostBalanceVerification ="), syncAnalyzeEnd );
            const int rawPostCheckAt = window.indexOf( QStringLiteral("if( !canAnalyzeProcessedColor && needsPostBalanceVerification"), syncAnalyzeEnd );
            ASSERT_TRUE( flavorLaidAt > 0 );
            ASSERT_TRUE( needsVerifyAt > flavorLaidAt );
            ASSERT_TRUE( rawPostCheckAt > needsVerifyAt );
        }
        {
            const QString videoMlv = readRepoFile( QStringLiteral("src/mlv/video_mlv.c") );
            const int dispStart = videoMlv.indexOf( QStringLiteral("int mlvSetAnalysisProcessingDisplayLevels(") );
            ASSERT_TRUE( dispStart > 0 );
            const int dispEnd = videoMlv.indexOf( QStringLiteral("\nstatic int mlv_can_use_direct_processed_frame8_path"), dispStart );
            ASSERT_TRUE( dispEnd > dispStart );
            const QString dispBody = videoMlv.mid( dispStart, dispEnd - dispStart );
            const int lockPos = dispBody.indexOf( QStringLiteral("pthread_mutex_lock(&video->llrawproc_mutex);") );
            const int readPos = dispBody.indexOf( QStringLiteral("video->llrawproc->dng_bit_depth;") );
            const int unlockPos = dispBody.indexOf( QStringLiteral("pthread_mutex_unlock(&video->llrawproc_mutex);") );
            ASSERT_TRUE( lockPos > 0 );
            ASSERT_TRUE( readPos > lockPos );
            ASSERT_TRUE( unlockPos > readPos );
        }
        // Headless ReceiptApplier post-safety parity (cachefree + display levels) and mutex-locked
        // HQ Dual-ISO DNG level read in lookAssistRawThumbnailWhiteCeiling.
        {
            const int headlessPostAt = applier.indexOf( QStringLiteral("auto renderHeadlessPost =") );
            ASSERT_TRUE( headlessPostAt > 0 );
            const int headlessPostEnd = applier.indexOf( QStringLiteral("\n        };"), headlessPostAt );
            ASSERT_TRUE( headlessPostEnd > headlessPostAt );
            const QString headlessPostBody = applier.mid( headlessPostAt, headlessPostEnd - headlessPostAt );
            ASSERT_TRUE( headlessPostBody.contains( QStringLiteral("postSettings.flags = MLV_PROCESSED_THUMBNAIL_DISPLAY_LEVELS;") ) );
            ASSERT_TRUE( headlessPostBody.contains( QStringLiteral("get_area_average_downscale_thumnail_with_processing_cachefree(") ) );

            const int ceilAt = applier.indexOf( QStringLiteral("double ReceiptApplier::lookAssistRawThumbnailWhiteCeiling(") );
            ASSERT_TRUE( ceilAt > 0 );
            const int ceilEnd = applier.indexOf( QStringLiteral("\nint ReceiptApplier::lookAssistRecoveryIso("), ceilAt );
            ASSERT_TRUE( ceilEnd > ceilAt );
            const QString ceilBody = applier.mid( ceilAt, ceilEnd - ceilAt );
            const int ceilLock = ceilBody.indexOf( QStringLiteral("pthread_mutex_lock( &mlvObject->llrawproc_mutex );") );
            const int ceilRead = ceilBody.indexOf( QStringLiteral("mlvObject->llrawproc->dng_black_level;") );
            const int ceilUnlock = ceilBody.indexOf( QStringLiteral("pthread_mutex_unlock( &mlvObject->llrawproc_mutex );") );
            ASSERT_TRUE( ceilLock > 0 );
            ASSERT_TRUE( ceilRead > ceilLock );
            ASSERT_TRUE( ceilUnlock > ceilRead );
        }
    }
}

TEST(LookAssistScene, DarkAtZeroEvIndoorTungstenAndResidualAmberRefinement)
{
    auto makeDarkTungstenRoomRenderer = []( bool isWarmTungsten, int *maxExposureSeenTenths ) {
        return [isWarmTungsten, maxExposureSeenTenths]( double exposureStops, int temp, int, LookAssistRenderedPicture *out ) -> bool {
            const int w = 64, h = 48;
            out->width = w; out->height = h; out->downscaleFactor = 8;
            out->rgb.resize( static_cast<size_t>( w * h * 3 ) );
            if( maxExposureSeenTenths )
                *maxExposureSeenTenths = qMax( *maxExposureSeenTenths, static_cast<int>( qRound( exposureStops * 10.0 ) ) );
            // At base display exposure (~3.6 stops = preset_exp 240 + 1.2 without shadows), room sits dark in
            // luma 20..50 (warm_fraction at luma >= 70 is ~0.015). Lifting analysis exposure by >= +0.8 EV
            // (capped at <= +5.0 EV total) brings the room into luma 95..140 where tungsten warmth is readable.
            const bool lifted = ( exposureStops >= 4.4 );
            for( int i = 0; i < w * h; ++i )
            {
                if( !isWarmTungsten )
                {
                    // Dark neutral night street: stays neutral whether lifted or not.
                    const unsigned char v = lifted ? 85 : 22;
                    out->rgb[i * 3 + 0] = v;
                    out->rgb[i * 3 + 1] = v;
                    out->rgb[i * 3 + 2] = v;
                }
                else if( temp <= 3400 )
                {
                    // Neutralized at tungsten WB (~2800 K).
                    const unsigned char v = lifted ? 120 : 34;
                    out->rgb[i * 3 + 0] = v;
                    out->rgb[i * 3 + 1] = v;
                    out->rgb[i * 3 + 2] = static_cast<unsigned char>( v - 2 );
                }
                else
                {
                    // Indoor tungsten bulb at 6000 K (R/G ~ 1.45, R/B ~ 2.40): dark at unlifted exposure, warm when lifted.
                    if( !lifted )
                    {
                        out->rgb[i * 3 + 0] = 48;
                        out->rgb[i * 3 + 1] = 32;
                        out->rgb[i * 3 + 2] = 16; // luma ~ 34, R/G = 1.50, R/B = 3.00 (dark warm locus, < 70)
                    }
                    else
                    {
                        out->rgb[i * 3 + 0] = 168;
                        out->rgb[i * 3 + 1] = 116;
                        out->rgb[i * 3 + 2] = 70; // luma ~ 124, R/G = 1.45, R/B = 2.40 (indoor tungsten locus)
                    }
                }
            }
            out->stats = analyzeLookAssistThumbnail( out->rgb.data(), w, h );
            return true;
        };
    };

    // 1) Dark-at-0EV indoor tungsten kitchen (dark-indoor-tungsten-clip): lifts analysis exposure (capped <= +5.0 EV)
    //    from multi-region dark warm-locus pixels, unlocks rendered-tungsten-patch, and neutralizes cleanly to 2800 K.
    {
        LookAssistStats darkRaw;
        darkRaw.median = 32.0; darkRaw.p05 = 31.0; darkRaw.p95 = 32.0; darkRaw.p99 = 32.0;
        darkRaw.dynamicRange = 1.0; darkRaw.balanceR = 32.0; darkRaw.balanceG = 32.0; darkRaw.balanceB = 32.0;
        darkRaw.balanceSamples = 500;

        LookAssistWhiteBalanceRequest req;
        req.stats = &darkRaw;
        req.scene = LookAssistScene::Night;
        req.baseTemperature = 6000;
        req.baseTint = 0;
        req.rawWidth = 512;
        req.rawHeight = 384;
        int maxExpTenths = 0;
        req.renderTungstenBalance = makeDarkTungstenRoomRenderer( true, &maxExpTenths );

        LookAssistPreset preset = presetForLookAssistScene( LookAssistScene::Night, darkRaw );
        preset.exposure = 240;
        const LookAssistWhiteBalanceResolution wb = resolveLookAssistWhiteBalance(
            req, []( int, int, int *t, int *tint ) { *t = 2800; *tint = 12; }, &preset );
        ASSERT_TRUE( wb.tungstenRefined );
        ASSERT_TRUE( wb.autoValid );
        ASSERT_EQ( std::string("rendered-tungsten-patch"), wb.source.toStdString() );
        ASSERT_EQ( 2800, wb.temperature );
        ASSERT_TRUE( maxExpTenths >= 44 && maxExpTenths <= 50 );
    }

    // 1b) Dark indoor kitchen with dark cabinetry occupying the lower half (2 of 4 quadrants warm,
    //     R/G ~ 1.45, R/B ~ 2.40): recalibrated >= 2/4 quadrant gate still lifts & neutralizes cleanly!
    {
        LookAssistStats darkRaw;
        darkRaw.median = 32.0; darkRaw.p05 = 31.0; darkRaw.p95 = 32.0; darkRaw.p99 = 32.0;
        darkRaw.dynamicRange = 1.0; darkRaw.balanceR = 32.0; darkRaw.balanceG = 32.0; darkRaw.balanceB = 32.0;
        darkRaw.balanceSamples = 500;

        LookAssistWhiteBalanceRequest req;
        req.stats = &darkRaw;
        req.scene = LookAssistScene::Night;
        req.baseTemperature = 6000;
        req.baseTint = 0;
        req.rawWidth = 512;
        req.rawHeight = 384;
        req.renderTungstenBalance = []( double exposureStops, int temp, int, LookAssistRenderedPicture *out ) -> bool {
            const int w = 64, h = 48;
            out->width = w; out->height = h; out->downscaleFactor = 8;
            const bool lifted = ( exposureStops >= 4.4 );
            // Lower 2 quadrants: dark cabinets (0% warm-locus, below neutral balance floor at 6000 K;
            // clean dark shadow at 2800 K so frame median stays >= 32).
            const unsigned char lowerVal = ( temp <= 3400 && lifted ) ? 34u : ( lifted ? 14u : 8u );
            out->rgb.assign( static_cast<size_t>( w * h * 3 ), lowerVal );
            for( int y = 0; y < h / 2; ++y ) // strictly upper 2 quadrants lit by indoor tungsten
            {
                for( int x = 0; x < w; ++x )
                {
                    const size_t idx = ( static_cast<size_t>( y ) * static_cast<size_t>( w ) + static_cast<size_t>( x ) ) * 3u;
                    if( temp <= 3400 )
                    {
                        out->rgb[idx + 0] = lifted ? 124 : 36;
                        out->rgb[idx + 1] = lifted ? 123 : 35;
                        out->rgb[idx + 2] = lifted ? 121 : 34;
                    }
                    else
                    {
                        out->rgb[idx + 0] = lifted ? 168 : 48;
                        out->rgb[idx + 1] = lifted ? 116 : 32;
                        out->rgb[idx + 2] = lifted ? 70 : 16; // R/G=1.45, R/B=2.40
                    }
                }
            }
            out->stats = analyzeLookAssistThumbnail( out->rgb.data(), w, h );
            return true;
        };
        LookAssistPreset preset = presetForLookAssistScene( LookAssistScene::Night, darkRaw );
        preset.exposure = 240;
        const LookAssistWhiteBalanceResolution wb = resolveLookAssistWhiteBalance(
            req, []( int, int, int *t, int *tint ) { *t = 2800; *tint = 12; }, &preset );
        ASSERT_TRUE( wb.tungstenRefined );
        ASSERT_EQ( std::string("rendered-tungsten-patch"), wb.source.toStdString() );
        ASSERT_EQ( 2800, wb.temperature );
    }

    // 1c) Dark shadow-toe indoor tungsten portrait (pre-lift R=28, G=18, B=5 -> R/G=1.56, R/B=5.60 near
    //     Rec.709/sRGB black toe): MUST still lift, and once lifted (R=145, G=100, B=60 -> R/G=1.45, R/B=2.42)
    //     neutralizes cleanly to 2800 K!
    {
        LookAssistStats darkRaw;
        darkRaw.median = 32.0; darkRaw.p05 = 31.0; darkRaw.p95 = 32.0; darkRaw.p99 = 32.0;
        darkRaw.dynamicRange = 1.0; darkRaw.balanceR = 32.0; darkRaw.balanceG = 32.0; darkRaw.balanceB = 32.0;
        darkRaw.balanceSamples = 500;

        LookAssistWhiteBalanceRequest req;
        req.stats = &darkRaw;
        req.scene = LookAssistScene::Night;
        req.baseTemperature = 6000;
        req.baseTint = 0;
        req.rawWidth = 512;
        req.rawHeight = 384;
        req.renderTungstenBalance = []( double exposureStops, int temp, int, LookAssistRenderedPicture *out ) -> bool {
            const int w = 64, h = 48;
            out->width = w; out->height = h; out->downscaleFactor = 8;
            out->rgb.resize( static_cast<size_t>( w * h * 3 ) );
            const bool lifted = ( exposureStops >= 4.4 );
            for( int i = 0; i < w * h; ++i )
            {
                if( temp <= 3400 )
                {
                    out->rgb[i * 3 + 0] = lifted ? 122 : 24;
                    out->rgb[i * 3 + 1] = lifted ? 121 : 24;
                    out->rgb[i * 3 + 2] = lifted ? 120 : 23;
                }
                else if( !lifted )
                {
                    // Shadow-toe indoor tungsten: R/G=1.56 <= 2.05, B=5 < 16 gives R/B=5.60 purely from black toe
                    out->rgb[i * 3 + 0] = 28;
                    out->rgb[i * 3 + 1] = 18;
                    out->rgb[i * 3 + 2] = 5;
                }
                else
                {
                    // Lifted above black toe: true indoor tungsten R/G=1.45, R/B=2.42
                    out->rgb[i * 3 + 0] = 145;
                    out->rgb[i * 3 + 1] = 100;
                    out->rgb[i * 3 + 2] = 60;
                }
            }
            out->stats = analyzeLookAssistThumbnail( out->rgb.data(), w, h );
            return true;
        };
        LookAssistPreset preset = presetForLookAssistScene( LookAssistScene::Night, darkRaw );
        preset.exposure = 240;
        const LookAssistWhiteBalanceResolution wb = resolveLookAssistWhiteBalance(
            req, []( int, int, int *t, int *tint ) { *t = 2800; *tint = 12; }, &preset );
        ASSERT_TRUE( wb.tungstenRefined );
        ASSERT_EQ( std::string("rendered-tungsten-patch"), wb.source.toStdString() );
        ASSERT_EQ( 2800, wb.temperature );
    }

    // 1d) Dark indoor tungsten portrait/room with dark cabinetry/clothing filling >90% of the frame:
    //     post-lift warmFraction ~ 0.065 (200/3072 across 2 quadrants, above lifted 5% floor and below
    //     non-lifted 8% floor) neutralizes cleanly when dark-frame lifted, while an unlifted frame at the
    //     same 6.5% coverage remains rejected by the 8% non-lifted floor.
    {
        LookAssistStats darkRaw;
        darkRaw.median = 32.0; darkRaw.p05 = 31.0; darkRaw.p95 = 32.0; darkRaw.p99 = 32.0;
        darkRaw.dynamicRange = 1.0; darkRaw.balanceR = 32.0; darkRaw.balanceG = 32.0; darkRaw.balanceB = 32.0;
        darkRaw.balanceSamples = 500;

        auto makeSparseCabinetRenderer = []( bool alreadyBrightAtBase ) {
            return [alreadyBrightAtBase]( double exposureStops, int temp, int, LookAssistRenderedPicture *out ) -> bool {
                const int w = 64, h = 48;
                out->width = w; out->height = h; out->downscaleFactor = 8;
                out->rgb.resize( static_cast<size_t>( w * h * 3 ) );
                const bool bright = alreadyBrightAtBase || ( exposureStops >= 4.4 );
                // Dark cabinetry/clothing fills >90% of the frame: sits below luma 70 even after lift
                // (so warmLocusCount only counts the 200 brighter wall/skin pixels = 6.51% across 2 quadrants),
                // while lifting median into >= 32 so verified neutral balance passes post-solve.
                // When alreadyBrightAtBase is true, median sits at ~60 (>= 55) so dark-frame lift does NOT run.
                const unsigned char bgR = ( temp <= 3400 )
                    ? ( bright ? 40 : 12 )
                    : ( alreadyBrightAtBase ? 74 : ( bright ? 52 : 12 ) );
                const unsigned char bgG = ( temp <= 3400 )
                    ? ( bright ? 39 : 12 )
                    : ( alreadyBrightAtBase ? 58 : ( bright ? 36 : 9 ) );
                const unsigned char bgB = ( temp <= 3400 )
                    ? ( bright ? 38 : 11 )
                    : ( alreadyBrightAtBase ? 42 : ( bright ? 20 : 5 ) );
                for( int i = 0; i < w * h; ++i )
                {
                    out->rgb[i * 3 + 0] = bgR;
                    out->rgb[i * 3 + 1] = bgG;
                    out->rgb[i * 3 + 2] = bgB;
                }
                for( int y = 4; y < 14; ++y )
                {
                    for( int x = 4; x < 14; ++x )
                    {
                        const size_t idxL = ( static_cast<size_t>( y ) * static_cast<size_t>( w ) + static_cast<size_t>( x ) ) * 3u;
                        const size_t idxR = ( static_cast<size_t>( y ) * static_cast<size_t>( w ) + static_cast<size_t>( x + 32 ) ) * 3u;
                        const unsigned char r = ( temp <= 3400 ) ? ( bright ? 122 : 24 ) : ( bright ? 150 : 28 );
                        const unsigned char g = ( temp <= 3400 ) ? ( bright ? 121 : 24 ) : ( bright ? 104 : 18 );
                        const unsigned char b = ( temp <= 3400 ) ? ( bright ? 120 : 23 ) : ( bright ? 62 : 5 );
                        out->rgb[idxL + 0] = r; out->rgb[idxL + 1] = g; out->rgb[idxL + 2] = b;
                        out->rgb[idxR + 0] = r; out->rgb[idxR + 1] = g; out->rgb[idxR + 2] = b;
                    }
                }
                out->stats = analyzeLookAssistThumbnail( out->rgb.data(), w, h );
                return true;
            };
        };

        // Lifted dark indoor tungsten portrait (~6.5% warm fraction across 2 quadrants) -> neutralizes!
        {
            LookAssistWhiteBalanceRequest req;
            req.stats = &darkRaw;
            req.scene = LookAssistScene::Night;
            req.baseTemperature = 6000;
            req.baseTint = 0;
            req.rawWidth = 512;
            req.rawHeight = 384;
            req.renderTungstenBalance = makeSparseCabinetRenderer( false );
            LookAssistPreset preset = presetForLookAssistScene( LookAssistScene::Night, darkRaw );
            preset.exposure = 240;
            const LookAssistWhiteBalanceResolution wb = resolveLookAssistWhiteBalance(
                req, []( int, int, int *t, int *tint ) { *t = 2800; *tint = 12; }, &preset );
            ASSERT_TRUE( wb.tungstenRefined );
            ASSERT_EQ( std::string("rendered-tungsten-patch"), wb.source.toStdString() );
            ASSERT_EQ( 2800, wb.temperature );
            ASSERT_TRUE( wb.tungstenRefineWarmFraction > 0.05 );
            ASSERT_TRUE( wb.tungstenRefineWarmFraction < 0.08 );
        }

        // Unlifted frame with identical ~6.5% warm fraction -> stays rejected by 8% non-lifted floor!
        {
            LookAssistWhiteBalanceRequest req;
            req.stats = &darkRaw;
            req.scene = LookAssistScene::Night;
            req.baseTemperature = 6000;
            req.baseTint = 0;
            req.rawWidth = 512;
            req.rawHeight = 384;
            req.renderTungstenBalance = makeSparseCabinetRenderer( true );
            LookAssistPreset preset = presetForLookAssistScene( LookAssistScene::Night, darkRaw );
            preset.exposure = 240;
            const LookAssistWhiteBalanceResolution wb = resolveLookAssistWhiteBalance(
                req, []( int, int, int *t, int *tint ) { *t = 2800; *tint = 12; }, &preset );
            ASSERT_FALSE( wb.tungstenRefined );
            ASSERT_EQ( std::string("low-warm-locus-coverage"), wb.tungstenRefineReason.toStdString() );
            ASSERT_EQ( 6000, wb.temperature );
        }
    }

    // 1e) Post-lift firelight check MUST measure lifted luma >= 70 warm-locus pixels ONLY:
    //     a lifted dark indoor tungsten room with ~7% lifted indoor tungsten walls (145/100/60, R/B=2.42)
    //     AND ~45% dark shadow cabinetry still at luma 10..69 (28/18/5, R/B=5.60) MUST NOT be drowned out
    //     by the cabinetry shadows as dark-warm-deep-firelight and MUST neutralize cleanly!
    //     Meanwhile, lifted < 2200 K firelight walls (135/71/29, R/B=4.66) MUST still be rejected!
    {
        LookAssistStats darkRaw;
        darkRaw.median = 32.0; darkRaw.p05 = 31.0; darkRaw.p95 = 32.0; darkRaw.p99 = 32.0;
        darkRaw.dynamicRange = 1.0; darkRaw.balanceR = 32.0; darkRaw.balanceG = 32.0; darkRaw.balanceB = 32.0;
        darkRaw.balanceSamples = 500;

        auto makeMixedWallsAndDarkCabinetryRenderer = []( bool firelightWalls ) {
            return [firelightWalls]( double exposureStops, int temp, int, LookAssistRenderedPicture *out ) -> bool {
                const int w = 64, h = 48;
                out->width = w; out->height = h; out->downscaleFactor = 8;
                out->rgb.resize( static_cast<size_t>( w * h * 3 ) );
                const bool lifted = ( exposureStops >= 4.4 );
                for( int y = 0; y < h; ++y )
                {
                    for( int x = 0; x < w; ++x )
                    {
                        const size_t idx = ( static_cast<size_t>( y ) * static_cast<size_t>( w ) + static_cast<size_t>( x ) ) * 3u;
                        const bool isWall = ( y >= 4 && y < 15 && ( ( x >= 4 && x < 14 ) || ( x >= 36 && x < 46 ) ) ); // 220/3072 = 7.16%
                        const bool isDarkCabinetry = ( !isWall && y >= 24 ); // 50% of frame in lower half
                        if( temp <= 3400 )
                        {
                            if( isWall )
                            {
                                out->rgb[idx + 0] = lifted ? 122 : 24;
                                out->rgb[idx + 1] = lifted ? 121 : 24;
                                out->rgb[idx + 2] = lifted ? 120 : 23;
                            }
                            else
                            {
                                out->rgb[idx + 0] = lifted ? 38 : 10;
                                out->rgb[idx + 1] = lifted ? 37 : 10;
                                out->rgb[idx + 2] = lifted ? 36 : 10;
                            }
                        }
                        else if( isWall )
                        {
                            if( !lifted )
                            {
                                out->rgb[idx + 0] = firelightWalls ? 55 : 28;
                                out->rgb[idx + 1] = firelightWalls ? 29 : 18;
                                out->rgb[idx + 2] = firelightWalls ? 12 : 5;
                            }
                            else
                            {
                                out->rgb[idx + 0] = firelightWalls ? 135 : 145;
                                out->rgb[idx + 1] = firelightWalls ? 71 : 100;
                                out->rgb[idx + 2] = firelightWalls ? 29 : 60;
                            }
                        }
                        else if( isDarkCabinetry )
                        {
                            // Unlifted shadow cabinetry stays at luma ~19 (R/B = 5.60) even after lift!
                            out->rgb[idx + 0] = 28;
                            out->rgb[idx + 1] = 18;
                            out->rgb[idx + 2] = 5;
                        }
                        else
                        {
                            // Mid-dark wood/clothing (luma ~38 lifted, below warm-locus luma >= 70)
                            out->rgb[idx + 0] = lifted ? 52 : 12;
                            out->rgb[idx + 1] = lifted ? 36 : 9;
                            out->rgb[idx + 2] = lifted ? 20 : 5;
                        }
                    }
                }
                out->stats = analyzeLookAssistThumbnail( out->rgb.data(), w, h );
                return true;
            };
        };

        // Indoor tungsten walls (7.16%, R/B=2.42) + 50% dark cabinetry shadows (R/B=5.60) -> neutralizes!
        {
            LookAssistWhiteBalanceRequest req;
            req.stats = &darkRaw;
            req.scene = LookAssistScene::Night;
            req.baseTemperature = 6000;
            req.baseTint = 0;
            req.rawWidth = 512;
            req.rawHeight = 384;
            req.renderTungstenBalance = makeMixedWallsAndDarkCabinetryRenderer( false );
            LookAssistPreset preset = presetForLookAssistScene( LookAssistScene::Night, darkRaw );
            preset.exposure = 240;
            const LookAssistWhiteBalanceResolution wb = resolveLookAssistWhiteBalance(
                req, []( int, int, int *t, int *tint ) { *t = 2800; *tint = 12; }, &preset );
            ASSERT_TRUE( wb.tungstenRefined );
            ASSERT_EQ( std::string("rendered-tungsten-patch"), wb.source.toStdString() );
            ASSERT_EQ( 2800, wb.temperature );
        }

        // Lifted < 2200 K firelight walls (7.16%, R/B=4.66) -> STILL rejected as dark-warm-deep-firelight!
        {
            LookAssistWhiteBalanceRequest req;
            req.stats = &darkRaw;
            req.scene = LookAssistScene::Night;
            req.baseTemperature = 6000;
            req.baseTint = 0;
            req.rawWidth = 512;
            req.rawHeight = 384;
            req.renderTungstenBalance = makeMixedWallsAndDarkCabinetryRenderer( true );
            LookAssistPreset preset = presetForLookAssistScene( LookAssistScene::Night, darkRaw );
            preset.exposure = 240;
            const LookAssistWhiteBalanceResolution wb = resolveLookAssistWhiteBalance(
                req, []( int, int, int *t, int *tint ) { *t = 2800; *tint = 12; }, &preset );
            ASSERT_FALSE( wb.tungstenRefined );
            ASSERT_EQ( std::string("dark-warm-deep-firelight"), wb.tungstenRefineReason.toStdString() );
            ASSERT_EQ( 6000, wb.temperature );
        }
    }

    // 1f) Dark-foreground lifted indoor tungsten portrait (median = 18 < 32 due to dark clothing/cabinetry,
    //     p95 = 121 >= 64, balanceSamples ~ 18% >= 10%, dead-neutral axes): MUST accept cleanly when
    //     artifacts are negligible, while elevated green (>= 2%) or magenta (>= 1%) artifacts MUST reject!
    {
        LookAssistStats darkRaw;
        darkRaw.median = 32.0; darkRaw.p05 = 31.0; darkRaw.p95 = 32.0; darkRaw.p99 = 32.0;
        darkRaw.dynamicRange = 1.0; darkRaw.balanceR = 32.0; darkRaw.balanceG = 32.0; darkRaw.balanceB = 32.0;
        darkRaw.balanceSamples = 500;

        auto makeDarkForegroundPortraitRenderer = []( int artifactMode /* 0=clean, 1=green, 2=magenta */ ) {
            return [artifactMode]( double exposureStops, int temp, int, LookAssistRenderedPicture *out ) -> bool {
                const int w = 64, h = 48;
                out->width = w; out->height = h; out->downscaleFactor = 8;
                out->rgb.resize( static_cast<size_t>( w * h * 3 ) );
                const bool lifted = ( exposureStops >= 4.4 );
                for( int y = 0; y < h; ++y )
                {
                    for( int x = 0; x < w; ++x )
                    {
                        const size_t idx = ( static_cast<size_t>( y ) * static_cast<size_t>( w ) + static_cast<size_t>( x ) ) * 3u;
                        const bool isWall = ( y >= 4 && y < 15 && ( ( x >= 4 && x < 29 ) || ( x >= 35 && x < 60 ) ) ); // 550/3072 = 17.9%
                        // Distinct near-threshold coverages: ~2.21% green (68/3072, pinning < 2.0%)
                        // and ~1.30% magenta (40/3072, strictly < 2.0% to independently pin < 1.0%).
                        const bool isArtifact = ( temp <= 3400 && lifted && artifactMode != 0
                                               && y >= 20 && y < 24 && x >= 10
                                               && x < ( artifactMode == 1 ? 27 : 20 ) );
                        if( isArtifact )
                        {
                            if( artifactMode == 1 )
                            {
                                out->rgb[idx + 0] = 60; out->rgb[idx + 1] = 140; out->rgb[idx + 2] = 60;
                            }
                            else
                            {
                                out->rgb[idx + 0] = 140; out->rgb[idx + 1] = 60; out->rgb[idx + 2] = 140;
                            }
                        }
                        else if( temp <= 3400 )
                        {
                            if( isWall )
                            {
                                out->rgb[idx + 0] = lifted ? 122 : 24;
                                out->rgb[idx + 1] = lifted ? 121 : 24;
                                out->rgb[idx + 2] = lifted ? 120 : 23;
                            }
                            else
                            {
                                // Dark clothing/cabinetry keeps verify median at 18 (< 32)
                                out->rgb[idx + 0] = lifted ? 18 : 6;
                                out->rgb[idx + 1] = lifted ? 18 : 6;
                                out->rgb[idx + 2] = lifted ? 18 : 6;
                            }
                        }
                        else if( isWall )
                        {
                            out->rgb[idx + 0] = lifted ? 145 : 28;
                            out->rgb[idx + 1] = lifted ? 100 : 18;
                            out->rgb[idx + 2] = lifted ? 60 : 5;
                        }
                        else
                        {
                            // Dark clothing/cabinetry shadows
                            out->rgb[idx + 0] = lifted ? 24 : 8;
                            out->rgb[idx + 1] = lifted ? 16 : 6;
                            out->rgb[idx + 2] = lifted ? 6 : 3;
                        }
                    }
                }
                out->stats = analyzeLookAssistThumbnail( out->rgb.data(), w, h );
                return true;
            };
        };

        // Clean dark-foreground lifted tungsten (median=18 < 32, p95=121, 17.9% neutral) -> ACCEPTED!
        {
            LookAssistWhiteBalanceRequest req;
            req.stats = &darkRaw;
            req.scene = LookAssistScene::Night;
            req.baseTemperature = 6000;
            req.baseTint = 0;
            req.rawWidth = 512;
            req.rawHeight = 384;
            req.renderTungstenBalance = makeDarkForegroundPortraitRenderer( 0 );
            LookAssistPreset preset = presetForLookAssistScene( LookAssistScene::Night, darkRaw );
            preset.exposure = 240;
            const LookAssistWhiteBalanceResolution wb = resolveLookAssistWhiteBalance(
                req, []( int, int, int *t, int *tint ) { *t = 2800; *tint = 12; }, &preset );
            ASSERT_TRUE( wb.tungstenRefined );
            ASSERT_EQ( std::string("rendered-tungsten-patch"), wb.source.toStdString() );
            ASSERT_EQ( 2800, wb.temperature );
        }

        // Elevated green artifact (>= 2%) on dark-foreground lifted tungsten -> REJECTED!
        {
            LookAssistWhiteBalanceRequest req;
            req.stats = &darkRaw;
            req.scene = LookAssistScene::Night;
            req.baseTemperature = 6000;
            req.baseTint = 0;
            req.rawWidth = 512;
            req.rawHeight = 384;
            req.renderTungstenBalance = makeDarkForegroundPortraitRenderer( 1 );
            LookAssistPreset preset = presetForLookAssistScene( LookAssistScene::Night, darkRaw );
            preset.exposure = 240;
            const LookAssistWhiteBalanceResolution wb = resolveLookAssistWhiteBalance(
                req, []( int, int, int *t, int *tint ) { *t = 2800; *tint = 12; }, &preset );
            ASSERT_FALSE( wb.tungstenRefined );
            ASSERT_EQ( 6000, wb.temperature );
        }

        // Elevated magenta artifact (>= 1%) on dark-foreground lifted tungsten -> REJECTED!
        {
            LookAssistWhiteBalanceRequest req;
            req.stats = &darkRaw;
            req.scene = LookAssistScene::Night;
            req.baseTemperature = 6000;
            req.baseTint = 0;
            req.rawWidth = 512;
            req.rawHeight = 384;
            req.renderTungstenBalance = makeDarkForegroundPortraitRenderer( 2 );
            LookAssistPreset preset = presetForLookAssistScene( LookAssistScene::Night, darkRaw );
            preset.exposure = 240;
            const LookAssistWhiteBalanceResolution wb = resolveLookAssistWhiteBalance(
                req, []( int, int, int *t, int *tint ) { *t = 2800; *tint = 12; }, &preset );
            ASSERT_FALSE( wb.tungstenRefined );
            ASSERT_EQ( 6000, wb.temperature );
        }
    }

    // 2) Negative control: dark neutral night scene MUST NOT trigger dark-warm lift or false cooling.
    {
        LookAssistStats darkRaw;
        darkRaw.median = 32.0; darkRaw.p05 = 31.0; darkRaw.p95 = 32.0; darkRaw.p99 = 32.0;
        darkRaw.dynamicRange = 1.0; darkRaw.balanceR = 32.0; darkRaw.balanceG = 32.0; darkRaw.balanceB = 32.0;
        darkRaw.balanceSamples = 500;

        LookAssistWhiteBalanceRequest req;
        req.stats = &darkRaw;
        req.scene = LookAssistScene::Night;
        req.baseTemperature = 6000;
        req.baseTint = 0;
        req.rawWidth = 512;
        req.rawHeight = 384;
        int maxExpTenths = 0;
        req.renderTungstenBalance = makeDarkTungstenRoomRenderer( false, &maxExpTenths );

        LookAssistPreset preset = presetForLookAssistScene( LookAssistScene::Night, darkRaw );
        preset.exposure = 240;
        const LookAssistWhiteBalanceResolution wb = resolveLookAssistWhiteBalance(
            req, []( int, int, int *t, int *tint ) { *t = 2800; *tint = 12; }, &preset );
        ASSERT_FALSE( wb.tungstenRefined );
        ASSERT_EQ( 6000, wb.temperature );
    }

    // 2b) Intentionally-warm negative controls:
    //     (i) localized firelit corner (1 quadrant only -> rejected pre-lift by >= 2 quadrant gate),
    //     (ii) intense red-orange late-sunset horizon strip (top 2 quadrants, R/G ~ 2.23, R/B ~ 5.33 -> rejected pre-lift),
    //     (iii) frame-wide deep firelight across ALL 4 quadrants (R/G ~ 2.32, R/B ~ 4.52 -> rejected pre-lift),
    //     (iv) dark low-B firelight (55, 29, 12 -> R/G = 1.90 <= 2.05, lifted 135, 71, 29 -> R/B = 4.66 > 3.80)
    //          MUST be rejected post-lift as dark-warm-deep-firelight and NOT over-cooled!
    {
        LookAssistStats darkRaw;
        darkRaw.median = 32.0; darkRaw.p05 = 31.0; darkRaw.p95 = 32.0; darkRaw.p99 = 32.0;
        darkRaw.dynamicRange = 1.0; darkRaw.balanceR = 32.0; darkRaw.balanceG = 32.0; darkRaw.balanceB = 32.0;
        darkRaw.balanceSamples = 500;

        for( int mode = 0; mode < 4; ++mode )
        {
            LookAssistWhiteBalanceRequest req;
            req.stats = &darkRaw;
            req.scene = LookAssistScene::Night;
            req.baseTemperature = 6000;
            req.baseTint = 0;
            req.rawWidth = 512;
            req.rawHeight = 384;
            int maxExpTenths = 0;
            req.renderTungstenBalance = [mode, &maxExpTenths]( double exposureStops, int temp, int, LookAssistRenderedPicture *out ) -> bool {
                const int w = 64, h = 48;
                out->width = w; out->height = h; out->downscaleFactor = 8;
                out->rgb.assign( static_cast<size_t>( w * h * 3 ), 6u );
                maxExpTenths = qMax( maxExpTenths, static_cast<int>( qRound( exposureStops * 10.0 ) ) );
                const bool lifted = ( exposureStops >= 4.4 );
                for( int y = 0; y < h; ++y )
                {
                    for( int x = 0; x < w; ++x )
                    {
                        // mode 0: firelit corner (1 quad); mode 1: red-orange sunset band (2 quads);
                        // mode 2: frame-wide deep firelight (4 quads); mode 3: dark low-B firelight (4 quads, B=12 < 16)
                        const bool inWarmRegion = ( mode == 0 )
                            ? ( y >= 4 && y < 20 && x >= 4 && x < 28 )
                            : ( mode == 1 ? ( y >= 4 && y < 18 ) : true );
                        if( !inWarmRegion ) continue;
                        const size_t idx = ( static_cast<size_t>( y ) * static_cast<size_t>( w ) + static_cast<size_t>( x ) ) * 3u;
                        if( temp <= 3400 )
                        {
                            out->rgb[idx + 0] = lifted ? 120 : 35;
                            out->rgb[idx + 1] = lifted ? 120 : 35;
                            out->rgb[idx + 2] = lifted ? 118 : 34;
                        }
                        else if( mode == 0 )
                        {
                            out->rgb[idx + 0] = lifted ? 168 : 48;
                            out->rgb[idx + 1] = lifted ? 116 : 32;
                            out->rgb[idx + 2] = lifted ? 70 : 16;
                        }
                        else if( mode == 1 )
                        {
                            // Intense red-orange sunset wash: R/G = 2.23, R/B = 5.33
                            out->rgb[idx + 0] = lifted ? 192 : 58;
                            out->rgb[idx + 1] = lifted ? 86 : 26;
                            out->rgb[idx + 2] = lifted ? 36 : 10;
                        }
                        else if( mode == 2 )
                        {
                            // Frame-wide deep firelight / ember glow across all 4 quadrants: R/G = 2.32, R/B = 4.52
                            out->rgb[idx + 0] = lifted ? 190 : 58;
                            out->rgb[idx + 1] = lifted ? 82 : 25;
                            out->rgb[idx + 2] = lifted ? 42 : 12;
                        }
                        else
                        {
                            // Dark low-B firelight band (55, 29, 12 -> lifted 135, 71, 29):
                            // R/G = 1.90 <= 2.05, lifted R/B = 4.66 > 3.80 -> rejected post-lift as dark-warm-deep-firelight!
                            out->rgb[idx + 0] = lifted ? 135 : 55;
                            out->rgb[idx + 1] = lifted ? 71 : 29;
                            out->rgb[idx + 2] = lifted ? 29 : 12;
                        }
                    }
                }
                out->stats = analyzeLookAssistThumbnail( out->rgb.data(), w, h );
                return true;
            };
            LookAssistPreset preset = presetForLookAssistScene( LookAssistScene::Night, darkRaw );
            preset.exposure = 240;
            const LookAssistWhiteBalanceResolution wb = resolveLookAssistWhiteBalance(
                req, []( int, int, int *t, int *tint ) { *t = 2800; *tint = 12; }, &preset );
            ASSERT_FALSE( wb.tungstenRefined );
            ASSERT_EQ( 6000, wb.temperature );
            if( mode < 3 )
            {
                ASSERT_TRUE( maxExpTenths <= 36 ); // rejected pre-lift!
            }
            else
            {
                ASSERT_EQ( std::string("dark-warm-deep-firelight"), wb.tungstenRefineReason.toStdString() );
            }
        }
    }

    // 2c) Probe exposure total cap: even with high preset.exposure, dark-frame lift MUST NEVER push
    //     probe exposure above +5.0 EV total (neither when already near the cap nor when clamping a +2.0 lift).
    {
        LookAssistStats darkRaw;
        darkRaw.median = 32.0; darkRaw.p05 = 31.0; darkRaw.p95 = 32.0; darkRaw.p99 = 32.0;
        darkRaw.dynamicRange = 1.0; darkRaw.balanceR = 32.0; darkRaw.balanceG = 32.0; darkRaw.balanceB = 32.0;
        darkRaw.balanceSamples = 500;

        // Still dark at <= 5.0 EV (would need > 5.0 EV to lift), so at preset.exposure=350 (display=4.7 EV)
        // remaining headroom is only 0.3 EV (< 0.5 EV minimum lift): dark lift is skipped and maxExp <= 5.0 EV.
        {
            LookAssistWhiteBalanceRequest req;
            req.stats = &darkRaw;
            req.scene = LookAssistScene::Night;
            req.baseTemperature = 6000;
            req.baseTint = 0;
            req.rawWidth = 512;
            req.rawHeight = 384;
            int maxExpTenths = 0;
            req.renderTungstenBalance = [&maxExpTenths]( double exposureStops, int, int, LookAssistRenderedPicture *out ) -> bool {
                const int w = 64, h = 48;
                out->width = w; out->height = h; out->downscaleFactor = 8;
                out->rgb.resize( static_cast<size_t>( w * h * 3 ) );
                maxExpTenths = qMax( maxExpTenths, static_cast<int>( qRound( exposureStops * 10.0 ) ) );
                for( int i = 0; i < w * h; ++i )
                {
                    out->rgb[i * 3 + 0] = 36;
                    out->rgb[i * 3 + 1] = 20;
                    out->rgb[i * 3 + 2] = 7;
                }
                out->stats = analyzeLookAssistThumbnail( out->rgb.data(), w, h );
                return true;
            };
            LookAssistPreset preset = presetForLookAssistScene( LookAssistScene::Night, darkRaw );
            preset.exposure = 350; // displayExposureStops = 4.7 -> headroom 0.3 < 0.5
            const LookAssistWhiteBalanceResolution wb = resolveLookAssistWhiteBalance(
                req, []( int, int, int *t, int *tint ) { *t = 2800; *tint = 12; }, &preset );
            ASSERT_FALSE( wb.tungstenRefined );
            ASSERT_TRUE( maxExpTenths <= 50 );
        }

        // At preset.exposure=260 (displayExposureStops = 3.8 EV), a +2.0 EV dark lift would request 5.8 EV,
        // which MUST be clamped to <= 5.0 EV total.
        {
            LookAssistWhiteBalanceRequest req;
            req.stats = &darkRaw;
            req.scene = LookAssistScene::Night;
            req.baseTemperature = 6000;
            req.baseTint = 0;
            req.rawWidth = 512;
            req.rawHeight = 384;
            int maxExpTenths = 0;
            req.renderTungstenBalance = makeDarkTungstenRoomRenderer( true, &maxExpTenths );
            LookAssistPreset preset = presetForLookAssistScene( LookAssistScene::Night, darkRaw );
            preset.exposure = 260; // displayExposureStops = 3.8 -> lifted probe clamped to 5.0 EV
            const LookAssistWhiteBalanceResolution wb = resolveLookAssistWhiteBalance(
                req, []( int, int, int *t, int *tint ) { *t = 2800; *tint = 12; }, &preset );
            ASSERT_TRUE( wb.tungstenRefined );
            ASSERT_TRUE( maxExpTenths <= 50 );
        }
    }

    // 3) Residual-amber tungsten room (residual-amber-indoor-clip): processed-neutral-patch solves to 5370 K / +18,
    //    but the exposure-lifted display picture still has bal_ba = -22 (strong tungsten amber) -> enters
    //    rendered-tungsten-patch and neutralizes cleanly to 2800 K!
    {
        LookAssistStats rawNight;
        rawNight.median = 34.0; rawNight.p05 = 32.0; rawNight.p95 = 44.0; rawNight.p99 = 50.0;
        rawNight.dynamicRange = 12.0;
        LookAssistStats procWarm;
        procWarm.median = 51.0; procWarm.p95 = 127.0; procWarm.balanceSamples = 500;
        procWarm.balanceR = 90.0; procWarm.balanceG = 95.0; procWarm.balanceB = 81.0; // ba = -9

        auto makeResidualAmberRenderer = []( bool stillAmberAt5370 ) {
            return [stillAmberAt5370]( double, int temp, int, LookAssistRenderedPicture *out ) -> bool {
                const int w = 64, h = 48;
                out->width = w; out->height = h; out->downscaleFactor = 8;
                out->rgb.resize( static_cast<size_t>( w * h * 3 ) );
                for( int i = 0; i < w * h; ++i )
                {
                    if( temp <= 3400 )
                    {
                        out->rgb[i * 3 + 0] = 128;
                        out->rgb[i * 3 + 1] = 128;
                        out->rgb[i * 3 + 2] = 126; // Dead neutral (bal_ba = -2)
                    }
                    else if( stillAmberAt5370 )
                    {
                        // Half warm-locus tungsten walls + half near-neutral amber surfaces (bal_ba = -22)
                        if( i % 2 == 0 )
                        {
                            out->rgb[i * 3 + 0] = 182;
                            out->rgb[i * 3 + 1] = 174;
                            out->rgb[i * 3 + 2] = 160; // saturationProxy=22 <= luma/5=34 -> balance sample, ba=-22!
                        }
                        else
                        {
                            out->rgb[i * 3 + 0] = 185;
                            out->rgb[i * 3 + 1] = 135;
                            out->rgb[i * 3 + 2] = 75;  // strong warm-locus tungsten pixel
                        }
                    }
                    else
                    {
                        out->rgb[i * 3 + 0] = 130;
                        out->rgb[i * 3 + 1] = 129;
                        out->rgb[i * 3 + 2] = 127; // Already neutral at 5370 K (bal_ba = -3)
                    }
                }
                out->stats = analyzeLookAssistThumbnail( out->rgb.data(), w, h );
                return true;
            };
        };

        // 3a) Still strongly amber at 5370 K (bal_ba = -22) -> refined to 2800 K!
        {
            LookAssistWhiteBalanceRequest req;
            req.stats = &rawNight;
            req.colorStats = &procWarm;
            req.scene = LookAssistScene::Night;
            req.solvedOnProcessedPicture = true;
            req.baseTemperature = 6000;
            req.baseTint = 0;
            req.rawWidth = 512;
            req.rawHeight = 384;
            req.patch.valid = true;
            req.patch.rawX = 200;
            req.patch.rawY = 150;
            req.patch.luma = 138.0;
            req.patch.chroma = 8.0;
            req.patch.blueAmberAxis = -8.0;
            req.renderTungstenBalance = makeResidualAmberRenderer( true );
            int solveCalls = 0;
            auto solver = [&]( int, int, int *t, int *tint ) {
                ++solveCalls;
                if( solveCalls == 1 ) { *t = 5370; *tint = 18; }
                else { *t = 2800; *tint = 30; }
            };
            LookAssistPreset preset = presetForLookAssistScene( LookAssistScene::Night, rawNight, &procWarm );
            preset.exposure = 268;
            const LookAssistWhiteBalanceResolution wb = resolveLookAssistWhiteBalance( req, solver, &preset );
            ASSERT_TRUE( wb.tungstenRefined );
            ASSERT_EQ( std::string("rendered-tungsten-patch"), wb.source.toStdString() );
            ASSERT_EQ( 2800, wb.temperature );
        }

        // 3b) Negative control: already neutral at 5370 K (bal_ba = -3) -> keeps 5370 K / +18 untouched!
        {
            LookAssistWhiteBalanceRequest req;
            req.stats = &rawNight;
            req.colorStats = &procWarm;
            req.scene = LookAssistScene::Night;
            req.solvedOnProcessedPicture = true;
            req.baseTemperature = 6000;
            req.baseTint = 0;
            req.rawWidth = 512;
            req.rawHeight = 384;
            req.patch.valid = true;
            req.patch.rawX = 200;
            req.patch.rawY = 150;
            req.patch.luma = 138.0;
            req.patch.chroma = 8.0;
            req.patch.blueAmberAxis = -8.0;
            req.renderTungstenBalance = makeResidualAmberRenderer( false );
            LookAssistPreset preset = presetForLookAssistScene( LookAssistScene::Night, rawNight, &procWarm );
            preset.exposure = 268;
            const LookAssistWhiteBalanceResolution wb = resolveLookAssistWhiteBalance(
                req, []( int, int, int *t, int *tint ) { *t = 5370; *tint = 18; }, &preset );
            ASSERT_FALSE( wb.tungstenRefined );
            ASSERT_TRUE( wb.autoValid );
            ASSERT_EQ( std::string("processed-neutral-patch"), wb.source.toStdString() );
            ASSERT_EQ( 5370, wb.temperature );
        }
    }
}

TEST(LookAssistScene, WhiteBalanceRetreatKeepsGradeOnlyOnFreshCleanMeasurement)
{
    LookAssistPostSafetyInput risk;
    risk.floorLiftedNight = risk.useProcessedColorStats = risk.canAnalyzeProcessedColor = true;
    risk.autoWhiteBalanceValid = risk.postStatsRendered = risk.postStatsValid = true;
    risk.baseTemperature = 6000;
    risk.baseTint = 5;
    risk.finalTemperature = 4200;
    risk.finalTint = -25;
    risk.postStats.balanceSamples = risk.postStats.visibleSamples = 200;
    risk.postStats.balanceR = risk.postStats.balanceG = risk.postStats.balanceB = 70.0;
    risk.postStats.visibleMeanR = risk.postStats.visibleMeanG = risk.postStats.visibleMeanB = 70.0;
    risk.postStats.median = 25.0;
    LookAssistStats clean = risk.postStats;
    clean.median = 70.0;
    LookAssistPostSafetyInput green = risk;
    green.floorLiftedNight = false;
    green.finalTemperature = green.baseTemperature;
    green.postStats = clean;
    green.postStats.visibleMeanG = 88.0;
    green.postStats.greenArtifactRatio = 0.30;
    green.postStats.greenArtifactMeanAxis = 45.0;
    LookAssistPostSafetyInput cast = green;
    cast.postStats.balanceG = 90.0;
    for( auto in : { risk, green, cast } )
    {
        const auto before = evaluateLookAssistPostSafety( in, 240, 0 );
        ASSERT_TRUE( before.action != LookAssistSafetyAction::Keep );
        int calls = 0;
        // With Dynamic off the attempt is not made: no render, and the measured input goes on as it is.
        LookAssistPreset withoutDynamic;
        ASSERT_FALSE( lookAssistTryBaselineWhiteBalance( withoutDynamic, in, 240, 0, 100,
            [&]( int, int, LookAssistStats *out ) { ++calls; *out = clean; return true; } ) );
        ASSERT_EQ( 0, calls );
        ASSERT_EQ( 4200 * int( in.floorLiftedNight ) + 6000 * int( !in.floorLiftedNight ), in.finalTemperature );
        ASSERT_EQ( -25, in.finalTint );
        ASSERT_TRUE( in.autoWhiteBalanceValid && withoutDynamic.dependsOnDynamic );
        LookAssistPreset preset;
        preset.dynamicLook = true;
        const bool recovered = lookAssistTryBaselineWhiteBalance( preset, in, 240, 0, 100,
            [&]( int temperature, int tint, LookAssistStats *out ) {
                ++calls;
                *out = clean;
                return temperature == 6000 && tint == 5;
            } );
        ASSERT_TRUE( recovered );
        ASSERT_EQ( 1, calls );
        ASSERT_EQ( 6000, in.finalTemperature );
        ASSERT_EQ( 5, in.finalTint );
        ASSERT_TRUE( !in.autoWhiteBalanceValid );
        const auto kept = lookAssistResolvePostSafety( in, 240, 0, {}, {} );
        ASSERT_TRUE( kept.finalAction == LookAssistSafetyAction::Keep && !kept.retreated );
        ASSERT_EQ( 240, kept.finalExposure );
    }
    /* Read only, because the window cannot be run here: batch, both grades of the window and the session thumbnails hand the mode of
     * their receipt to the preset, and a click on Dynamic makes a grade that depends on it again. */
    const QString window = readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") ).simplified();
    ASSERT_EQ( 1, window.count( QStringLiteral("flavorCopy, dynamicCopy );") ) );
    ASSERT_EQ( 1, window.count( QStringLiteral("dynamicCopy = receipt->lookAssistDynamic(),") ) );
    ASSERT_EQ( 1, window.count( QStringLiteral("flavorForTheWalk, receipt->lookAssistDynamic() );") ) );
    ASSERT_EQ( 1, readRepoFile( QStringLiteral("src/batch/ReceiptApplier.cpp") ).count( QStringLiteral("flavor, receipt->lookAssistDynamic() );") ) );
    ASSERT_EQ( 1, readRepoFile( QStringLiteral("platform/qt/SessionThumbnailLookAssistWorker.h") )
                      .count( QStringLiteral("flavor, result.gradedReceipt.lookAssistDynamic());") ) );
    ASSERT_EQ( 1, window.count( QStringLiteral("m_lastLookAssistDependsOnDynamic = r.preset.dependsOnDynamic;") ) );
    ASSERT_EQ( 1, window.count( QStringLiteral("m_lastLookAssistDependsOnDynamic = preset.dependsOnDynamic;") ) );
    ASSERT_EQ( 1, window.count( QStringLiteral(
        "const auto regrade = [this]() { m_lookAssistApplied.flavorChanged( ACTIVE_RECEIPT, true ); m_lookAssistAsyncTarget = nullptr; "
        "// the analysis of the other mode, which the handler below ends m_lookAssistFlavorOutcome.clear(); "
        "const QScopedValueRollback<bool> idle( m_lookToggleRenderIdle, true ); on_checkBoxLookAssistEnable_clicked( true ); };") ) );
    ASSERT_EQ( 1, window.count( QStringLiteral("if( needsBaselineRestore && !m_lookToggleRenderIdle )") ) );
    for( int failure = 0; failure < 7; ++failure )
    {
        auto in = risk;
        if( failure == 5 ) in.postStatsRendered = false;
        if( failure == 6 ) in.autoWhiteBalanceValid = false;
        int calls = 0;
        LookAssistPreset preset;
        preset.dynamicLook = true;
        const bool recovered = lookAssistTryBaselineWhiteBalance( preset, in, 240, 0, 100,
            [&]( int, int, LookAssistStats *out ) {
                ++calls;
                *out = clean;
                if( failure == 1 ) out->balanceSamples = 99;
                if( failure == 2 ) out->visibleSamples = 31;
                if( failure == 3 ) *out = cast.postStats;
                if( failure == 4 ) out->balanceG = 45.0;
                return failure != 0;
            } );
        ASSERT_TRUE( !recovered );
        ASSERT_EQ( failure >= 5 ? 0 : 1, calls );
        ASSERT_EQ( 4200, in.finalTemperature );
        ASSERT_EQ( -25, in.finalTint );
        ASSERT_EQ( 25, static_cast<int>( in.postStats.median ) );
    }
}

TEST(LookAssistScene, RepresentativeFrameSkipsDarkAndOverexposedSections)
{
    LookAssistStats darkCurrent;
    darkCurrent.median = 6.0;
    darkCurrent.p95 = 12.0;
    ASSERT_TRUE( lookAssistShouldScanRepresentativeFrame( darkCurrent ) );

    LookAssistStats wellLitCurrent;
    wellLitCurrent.median = 52.0;
    wellLitCurrent.p95 = 140.0;
    ASSERT_FALSE( lookAssistShouldScanRepresentativeFrame( wellLitCurrent ) );

    // Exclude dark (<18), flat-floor Dual-ISO dark frames (median=32, dynamicRange=5),
    // and blown-out (clipHigh > 0.08 or p95 > 235) candidates, then pick the representative frame.
    const QVector<LookAssistFrameCandidate> candidates = {
        { 10, 5.0, 11.0, 0.0, 6.0, false },     // too dark -> excluded
        { 20, 32.0, 36.0, 0.0, 4.0, true },     // flat-floor Dual-ISO dark -> excluded!
        { 30, 120.0, 248.0, 0.14, 180.0, false }, // too bright/clipped -> excluded
        { 50, 32.0, 90.0, 0.002, 70.0, false },  // eligible #0
        { 70, 48.0, 125.0, 0.004, 105.0, false }, // eligible #1
        { 90, 62.0, 155.0, 0.008, 130.0, false }, // eligible #2
    };
    const int picked = lookAssistSelectRepresentativeFrame( 0, darkCurrent, candidates );
    ASSERT_EQ( 70, picked );

    // Dual-ISO flat-floor current frame (median=32, p05=30, p95=36, dynamicRange=6) MUST
    // skip other flat-floor frames and jump to a brighter frame with real dynamic range!
    LookAssistStats flatFloorCurrent;
    flatFloorCurrent.median = 32.0;
    flatFloorCurrent.p05 = 30.0;
    flatFloorCurrent.p95 = 36.0;
    flatFloorCurrent.dynamicRange = 6.0;
    ASSERT_TRUE( lookAssistShouldScanRepresentativeFrame( flatFloorCurrent ) );
    const QVector<LookAssistFrameCandidate> dualIsoCands = {
        { 100, 32.0, 36.0, 0.0, 5.0, true },     // another flat-floor dark frame
        { 500, 34.0, 82.0, 0.002, 50.0, false }, // brighter section with real tonal range
        { 900, 32.0, 37.0, 0.0, 6.0, true },     // another flat-floor dark frame
    };
    ASSERT_EQ( 500, lookAssistSelectRepresentativeFrame( 0, flatFloorCurrent, dualIsoCands ) );

    // Uniform indoor Dual-ISO clip where ALL frames are flat-floor with 1-code-value sensor jitter
    // (e.g. M15-2314.MLV frame=0 median=34/p95=39/DR=7 vs frame=352 median=35/p95=40/DR=8) MUST keep frame 0.
    LookAssistStats uniformIndoorStart;
    uniformIndoorStart.median = 34.0;
    uniformIndoorStart.p05 = 32.0;
    uniformIndoorStart.p95 = 39.0;
    uniformIndoorStart.dynamicRange = 7.0;
    const QVector<LookAssistFrameCandidate> uniformIndoorCands = {
        { 120, 34.0, 39.0, 0.0, 7.0, true },
        { 352, 35.0, 40.0, 0.0, 8.0, true },
    };
    ASSERT_EQ( 0, lookAssistSelectRepresentativeFrame( 0, uniformIndoorStart, uniformIndoorCands ) );

    // Well-lit current frame returns immediately without switching.
    ASSERT_EQ( 0, lookAssistSelectRepresentativeFrame( 0, wellLitCurrent, candidates ) );

    // Processed-thumbnail fallback retry: skips blown-out, pitch-black, and heavy purple/green
    // reflection frames and selects the brightest clean processed section.
    const QVector<LookAssistProcessedFrameCandidate> retryCands = {
        { 100, 4.0, 3.0, 0.0, 0.0, 0.0 },          // pitch black -> excluded
        { 480, 66.0, 124.0, 0.0, 0.1391, 0.0280 }, // M12-1845 30%: bright but heavy Dual-ISO green/magenta corruption
        { 686, 37.0, 103.0, 0.0, 0.0933, 0.0669 }, // M12-1845 40%: also heavy Dual-ISO artifacts
        { 772, 33.0, 136.0, 0.0, 0.0012, 0.0034 }, // M12-1845 45%: clean lit section -> MUST win #1!
        { 858, 21.0, 114.0, 0.0, 0.0109, 0.0334 }, // M12-1845 50%: clean lit section -> #2!
        { 1115, 8.0, 70.0, 0.0, 0.0013, 0.0097 },  // M12-1845 65%: clean lit section -> #3!
        { 1500, 130.0, 248.0, 0.12, 0.0, 0.0 },    // blown out -> excluded
    };
    ASSERT_EQ( 772, lookAssistSelectFallbackRetryFrame( 515, retryCands ) );
    const QVector<int> ranked = lookAssistRankFallbackRetryFrames( 515, retryCands, 3 );
    ASSERT_EQ( 3, ranked.size() );
    ASSERT_EQ( 772, ranked[0] );
    ASSERT_EQ( 858, ranked[1] );
    ASSERT_EQ( 1115, ranked[2] );
}

TEST(LookAssistScene, AnalysisCacheHitsRestoresAndEvictsLruWithStrictKeyValidation)
{
    LookAssistAnalysisCache cache( 2 );
    int receiptA = 1;
    int receiptB = 2;
    int receiptC = 3;

    auto makeEntry = []( const void *id, const QString &file, int exp, int temp )
    {
        LookAssistAnalysisCacheEntry e;
        e.key.receiptIdentity = id;
        e.key.clipFileName = file;
        e.key.analysisFrame = 0;
        e.key.dualIsoMode = 1;
        e.key.flavorId = static_cast<int>( LookAssistFlavor::Cinematic );
        e.key.dynamicEnabled = true;
        e.key.baselineValid = true;
        e.exposure = exp;
        e.temperature = temp;
        e.tint = 60;
        e.appliedFlavorName = QStringLiteral("cinematic");
        return e;
    };

    const LookAssistAnalysisCacheEntry entryA = makeEntry( &receiptA, QStringLiteral("A.MLV"), 142, 2740 );
    const LookAssistAnalysisCacheEntry entryB = makeEntry( &receiptB, QStringLiteral("B.MLV"), 220, 5600 );
    const LookAssistAnalysisCacheEntry entryC = makeEntry( &receiptC, QStringLiteral("C.MLV"), 310, 3200 );

    cache.insert( entryA );
    cache.insert( entryB );
    ASSERT_EQ( 2, cache.size() );

    // Hit on A promotes A to MRU; keyframe update attaches to A without invalidating.
    ASSERT_TRUE( cache.updateKeyframes( &receiptA, QStringLiteral("0:142:2740:60") ) );
    LookAssistAnalysisCacheEntry hit;
    ASSERT_TRUE( cache.lookup( entryA.key, &hit ) );
    ASSERT_EQ( 142, hit.exposure );
    ASSERT_EQ( 2740, hit.temperature );
    ASSERT_EQ( std::string("0:142:2740:60"), hit.keyframesSerialized.toStdString() );

    // Mismatched flavor, frame, or baseline must miss.
    LookAssistAnalysisCacheKey changedFlavor = entryA.key;
    changedFlavor.flavorId = static_cast<int>( LookAssistFlavor::Classic );
    ASSERT_FALSE( cache.lookup( changedFlavor, &hit ) );

    LookAssistAnalysisCacheKey changedBaseline = entryA.key;
    changedBaseline.baselineExposure = 50;
    ASSERT_FALSE( cache.lookup( changedBaseline, &hit ) );

    // Inserting C evicts LRU (B), keeping A and C.
    cache.insert( entryC );
    ASSERT_EQ( 2, cache.size() );
    ASSERT_FALSE( cache.lookup( entryB.key, &hit ) );
    ASSERT_TRUE( cache.lookup( entryA.key, &hit ) );
    ASSERT_TRUE( cache.lookup( entryC.key, &hit ) );

    // Explicit invalidation removes A only.
    cache.invalidateReceipt( &receiptA );
    ASSERT_EQ( 1, cache.size() );
    ASSERT_FALSE( cache.lookup( entryA.key, &hit ) );
    ASSERT_TRUE( cache.lookup( entryC.key, &hit ) );

    // Dot advisory fix pin: applyLookAssistFromFrameReady MUST drain render/prep to idle BEFORE
    // tryApplyCachedLookAssist mutates live m_pProcessingObject settings, and abort on timeout.
    const QString window = readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") );
    const int fnStart = window.indexOf( QStringLiteral("void MainWindow::applyLookAssistFromFrameReady(") );
    ASSERT_TRUE( fnStart > 0 );
    const int fnEnd = window.indexOf( QStringLiteral("\nbool MainWindow::isLookAssistFrameSettledForAnalysis("), fnStart );
    const QString body = fnEnd > fnStart ? window.mid( fnStart, fnEnd - fnStart ) : window.mid( fnStart, 6000 );
    const int firstCacheApply = body.indexOf( QStringLiteral("tryApplyCachedLookAssist( receipt, analysisFrame )") );
    const int firstDrain = body.indexOf( QStringLiteral("drainRenderAndPrepBoundedNoPump( kRenderDrainBoundMs, &renderWaitMs )") );
    const int firstAbortCheck = body.indexOf( QStringLiteral("shouldAbortOnRenderDrainTimeout( renderIdle )") );
    ASSERT_TRUE( firstDrain > 0 );
    ASSERT_TRUE( firstAbortCheck > firstDrain );
    ASSERT_TRUE( firstCacheApply > firstAbortCheck );
}

// G3: User RAW-level edits after Look Assist lands must invalidate the receipt's cache entry,
// rawBlack/rawWhite must be part of the cache key, and tryApplyCachedLookAssist must not overwrite
// user-owned RAW levels.
TEST(LookAssistScene, AnalysisCachePreservesUserRawLevelsAfterRepeatedEditsAndClipSwitch)
{
    LookAssistAnalysisCache cache;
    ReceiptSettings receipt;
    receipt.setLookAssistEnabled( true );
    receipt.setLookAssistDynamic( true );
    receipt.setRawBlack( 20480 );
    receipt.setRawWhite( 16000 );
    receipt.setRawLevelsSource( rawlevels::SourceLegacy );

    auto makeKeyFor = []( ReceiptSettings *r, int frame )
    {
        LookAssistAnalysisCacheKey k;
        k.receiptIdentity = r;
        k.clipFileName = QStringLiteral("CLIP_A.MLV");
        k.analysisFrame = frame;
        k.dualIsoMode = 0;
        k.flavorId = static_cast<int>( LookAssistFlavor::Classic );
        k.dynamicEnabled = r->lookAssistDynamic();
        k.rawLevelsSource = r->rawLevelsSource();
        const rawlevels::LevelsOwnership kOwned = rawlevels::levelsOwnership( r );
        resolveAnalysisCacheKeyRawLevels(
            kOwned.black, kOwned.white, r->rawBlack(), r->rawWhite(),
            &k.rawBlack, &k.rawWhite );
        k.baselineValid = true;
        return k;
    };

    // 1. Look Assist lands and stores a cache entry with Look Assist's levels.
    // Adversarial G12 case: at store time, receipt holds Look Assist's auto-written white (16000),
    // while switching away and back restores baseline white (15000). Auto-owned levels key on 0
    // via resolveAnalysisCacheKeyRawLevels so the unchanged auto-level clip still hits.
    LookAssistAnalysisCacheEntry entry;
    entry.key = makeKeyFor( &receipt, 0 );
    entry.exposure = 100;
    entry.rawBlack = 20480;
    entry.rawWhite = 16000;
    entry.rawLevelsSource = rawlevels::SourceLegacy;
    cache.insert( entry );
    ASSERT_EQ( 1, cache.size() );

    receipt.setRawWhite( 15000 );
    LookAssistAnalysisCacheEntry autoHit;
    ASSERT_TRUE( cache.lookup( makeKeyFor( &receipt, 0 ), &autoHit ) );
    int autoBlack = -1, autoWhite = -1, autoSource = -1, sliderB = -1, sliderW = -1;
    const rawlevels::LevelsOwnership autoOwned = rawlevels::levelsOwnership( &receipt );
    applyCachedRawLevels( autoHit, autoOwned.black, autoOwned.white,
                          receipt.rawBlack(), receipt.rawWhite(), receipt.rawLevelsSource(),
                          &autoBlack, &autoWhite, &autoSource, &sliderB, &sliderW );
    ASSERT_EQ( 20480, autoBlack );
    ASSERT_EQ( 16000, autoWhite );
    ASSERT_EQ( static_cast<int>( rawlevels::SourceLegacy ), autoSource );

    // 2. User edits RAW levels once after landing -> receipt cache invalidated, source becomes SourceUser.
    receipt.setRawBlack( 19000 );
    receipt.setRawWhite( 15000 );
    receipt.setRawLevelsSource( rawlevels::SourceUser );
    cache.invalidateReceipt( &receipt );
    ASSERT_EQ( 0, cache.size() );

    // Even if a cache entry had been stored with the first user edit (19000, 15000),
    // a second user edit (21000, 15500) must miss the old key and invalidate the receipt.
    LookAssistAnalysisCacheEntry firstUserEntry;
    firstUserEntry.key = makeKeyFor( &receipt, 0 );
    firstUserEntry.rawBlack = 19000;
    firstUserEntry.rawWhite = 15000;
    firstUserEntry.rawLevelsSource = rawlevels::SourceUser;
    cache.insert( firstUserEntry );

    // Second user RAW-level edit after landing:
    receipt.setRawBlack( 21000 );
    receipt.setRawWhite( 15500 );
    receipt.setRawLevelsSource( rawlevels::SourceUser );
    // Key with new rawBlack/rawWhite must not match the stale 19000/15000 entry even before invalidation.
    LookAssistAnalysisCacheEntry hit;
    ASSERT_FALSE( cache.lookup( makeKeyFor( &receipt, 0 ), &hit ) );
    cache.invalidateReceipt( &receipt );
    ASSERT_EQ( 0, cache.size() );

    // 3. Drive production applyCachedRawLevels with user-owned levels: must preserve 21000/15500.
    const rawlevels::LevelsOwnership owned = rawlevels::levelsOwnership( &receipt );
    ASSERT_TRUE( owned.black );
    ASSERT_TRUE( owned.white );
    int nextBlack = receipt.rawBlack();
    int nextWhite = receipt.rawWhite();
    int nextSource = receipt.rawLevelsSource();
    int nextSliderBlack = -1;
    int nextSliderWhite = -1;
    applyCachedRawLevels( entry, owned.black, owned.white,
                          receipt.rawBlack(), receipt.rawWhite(), receipt.rawLevelsSource(),
                          &nextBlack, &nextWhite, &nextSource, &nextSliderBlack, &nextSliderWhite );
    ASSERT_EQ( 21000, nextBlack );
    ASSERT_EQ( 15500, nextWhite );
    ASSERT_EQ( static_cast<int>( rawlevels::SourceUser ), nextSource );
    ASSERT_EQ( -1, nextSliderBlack );
    ASSERT_EQ( -1, nextSliderWhite );

    // Pin MainWindow.cpp wiring for G3.
    const QString window = readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") );
    const int invStart = window.indexOf( QStringLiteral("void MainWindow::invalidateLookAssistAsyncOnManualEdit(") );
    const int invEnd = window.indexOf( QStringLiteral("\nvoid MainWindow::markManualRawLevelsUserOwned("), invStart );
    ASSERT_TRUE( invStart > 0 && invEnd > invStart );
    const QString invBody = window.mid( invStart, invEnd - invStart );
    const int rawInvalidateAt = invBody.indexOf( QStringLiteral("m_lookAssistAnalysisCache.invalidateReceipt( ACTIVE_RECEIPT );") );
    const int asyncGuardAt = invBody.indexOf( QStringLiteral("shouldInvalidateAsyncOnManualEdit(") );
    ASSERT_TRUE( rawInvalidateAt > 0 && asyncGuardAt > rawInvalidateAt );
    ASSERT_TRUE( invBody.contains( QStringLiteral("\"raw_black\"") ) );
    ASSERT_TRUE( invBody.contains( QStringLiteral("\"raw_white\"") ) );

    const int keyStart = window.indexOf( QStringLiteral("MainWindow::buildLookAssistAnalysisCacheKey(") );
    const int keyEnd = window.indexOf( QStringLiteral("\nvoid MainWindow::storeLookAssistAnalysisCache("), keyStart );
    ASSERT_TRUE( keyStart > 0 && keyEnd > keyStart );
    const QString keyBody = window.mid( keyStart, keyEnd - keyStart );
    ASSERT_TRUE( keyBody.contains( QStringLiteral("resolveAnalysisCacheKeyRawLevels(") ) );

    const int applyStart = window.indexOf( QStringLiteral("bool MainWindow::tryApplyCachedLookAssist(") );
    const int applyEnd = window.indexOf( QStringLiteral("\nvoid MainWindow::applyLookAssistFromFrameReady("), applyStart );
    ASSERT_TRUE( applyStart > 0 && applyEnd > applyStart );
    const QString applyBody = window.mid( applyStart, applyEnd - applyStart );
    ASSERT_TRUE( applyBody.contains( QStringLiteral("rawlevels::levelsOwnership( receipt )") ) );
    ASSERT_TRUE( applyBody.contains( QStringLiteral("lookassist::applyCachedRawLevels(") ) );
    ASSERT_TRUE( applyBody.contains( QStringLiteral("if( !owned.black ) receipt->setRawBlack( nextRawBlack );") ) );
    ASSERT_TRUE( applyBody.contains( QStringLiteral("if( !owned.white ) receipt->setRawWhite( nextRawWhite );") ) );
    ASSERT_TRUE( applyBody.contains( QStringLiteral("if( !owned.black && !owned.white ) receipt->setRawLevelsSource( nextRawSource );") ) );
}

// G4: Cache key stores and looks up the caller-requested frame (before representative-frame selection),
// while preserving the chosen representative frame on the entry for dynamic anchor sampling.
TEST(LookAssistScene, AnalysisCacheKeysByRequestedFrameWhenRepresentativeFrameDiffers)
{
    LookAssistAnalysisCache cache;
    int receiptId = 1;
    const int requestedFrame = 0;
    const int representativeFrame = 42;

    LookAssistAnalysisCacheEntry entry;
    entry.key.receiptIdentity = &receiptId;
    entry.key.clipFileName = QStringLiteral("DARK_HEAD.MLV");
    entry.key.analysisFrame = requestedFrame;
    entry.representativeFrame = representativeFrame;
    entry.exposure = 185;
    cache.insert( entry );

    LookAssistAnalysisCacheKey lookupRequested = entry.key;
    lookupRequested.analysisFrame = requestedFrame;
    LookAssistAnalysisCacheEntry hit;
    ASSERT_TRUE( cache.lookup( lookupRequested, &hit ) );
    ASSERT_EQ( 185, hit.exposure );
    ASSERT_EQ( representativeFrame, hit.representativeFrame );

    LookAssistAnalysisCacheKey lookupRep = entry.key;
    lookupRep.analysisFrame = representativeFrame;
    ASSERT_FALSE( cache.lookup( lookupRep, &hit ) );

    // Pin MainWindow.cpp wiring: storeLookAssistAnalysisCache receives requestedFrame and representativeFrame.
    const QString window = readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") );
    ASSERT_TRUE( window.contains( QStringLiteral("storeLookAssistAnalysisCache( activeReceipt, r.requestedFrame, r.analysisFrame,") ) );
    ASSERT_TRUE( window.contains( QStringLiteral("storeLookAssistAnalysisCache( receipt, requestedFrame, analysisFrame,") ) );
    ASSERT_TRUE( window.contains( QStringLiteral("cached.representativeFrame >= 0 ? cached.representativeFrame : analysisFrame") ) );
}

// Dot G11: Pin MainWindow.cpp auto_session_smoke source_frames reporting and non-zero exit on 0-frame play.
TEST(LookAssistScene, AutoSessionSmokeLogsAndEnforcesSourceFramesConsumed)
{
    const QString window = readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") );
    ASSERT_TRUE( window.contains( QStringLiteral("m_autoSessionSmokeClipAdvance = playback_frame_range::SourceFrameAdvanceCounter();") ) );
    ASSERT_TRUE( window.contains( QStringLiteral("m_autoSessionSmokeClipAdvance.begin( ui->horizontalSliderPosition->value() );") ) );
    ASSERT_TRUE( window.contains( QStringLiteral("if( m_autoSessionSmokeClipAdvance.armed ) m_autoSessionSmokeClipAdvance.noteEngineTick(") ) );
    ASSERT_TRUE( window.contains( QStringLiteral("st->snapSourceFrames = static_cast<qint64>( m_autoSessionSmokeClipAdvance.forwardSteps );") ) );
    ASSERT_TRUE( window.contains( QStringLiteral("autoSessionSmokeClipConsumedSourceFrames( sourceCheck )") ) );
    ASSERT_TRUE( window.contains( QStringLiteral("source_frames=%16") ) );
    ASSERT_TRUE( window.contains( QStringLiteral("zero_source_frames=%7") ) );
    ASSERT_TRUE( window.contains( QStringLiteral("autoSessionSmokeSummaryExitCode( st->zeroSourceFrameCount )") ) );
}

// What the user edited by hand is never replaced by opening, switching, renaming or exporting. The window cannot run here: the rules
// are called, a file goes through the reader of batch, and the last test pins where the window asks.
namespace
{

struct EditedGradeControl
{
    const char *name;
    int baseline, graded, edited;
    std::function<int( ReceiptSettings & )> get;
    std::function<void( ReceiptSettings &, int )> set;
    std::function<void( ReceiptSettings &, int )> setBaseline;
};

#define EDITED_GRADE_CONTROL( label, baseline, graded, edited, getter, Setter ) \
    { label, baseline, graded, edited, \
      []( ReceiptSettings &r ) { return static_cast<int>( r.getter() ); }, \
      []( ReceiptSettings &r, int v ) { r.set##Setter( v ); }, \
      []( ReceiptSettings &r, int v ) { r.setLookAssistBaseline##Setter( v ); } }

const std::vector<EditedGradeControl> &editedGradeControls()
{
    static const std::vector<EditedGradeControl> controls = {
        EDITED_GRADE_CONTROL( "exposure", 31, 140, 90, exposure, Exposure ),
        EDITED_GRADE_CONTROL( "contrast", 5, 22, 13, contrast, Contrast ),
        EDITED_GRADE_CONTROL( "pivot", 61, 70, 55, pivot, Pivot ),
        EDITED_GRADE_CONTROL( "temperature", 5400, 5900, 4300, temperature, Temperature ),
        EDITED_GRADE_CONTROL( "tint", 3, -6, 12, tint, Tint ),
        EDITED_GRADE_CONTROL( "vibrance", 7, 25, 18, vibrance, Vibrance ),
        EDITED_GRADE_CONTROL( "shadows", 11, 40, 27, shadows, Shadows ),
        EDITED_GRADE_CONTROL( "highlights", -9, -35, -20, highlights, Highlights ),
        EDITED_GRADE_CONTROL( "chroma_smooth", 1, 2, 3, chromaSmooth, ChromaSmooth ) };
    return controls;
}

#undef EDITED_GRADE_CONTROL

// Look Assist is on and has a baseline. The sliders are the baseline, or a grade that landed on it.
ReceiptSettings receiptWithBaseline( bool dynamic, bool graded )
{
    ReceiptSettings r;
    for( const EditedGradeControl &c : editedGradeControls() )
    {
        c.setBaseline( r, c.baseline );
        c.set( r, graded ? c.graded : c.baseline );
    }
    r.setRawBlack( 20480 );   r.setLookAssistBaselineRawBlack( 20480 );
    r.setRawWhite( 15000 );   r.setLookAssistBaselineRawWhite( 15000 );
    r.setLookAssistEnabled( true );
    r.setLookAssistFlavor( QStringLiteral("cinematic") );
    r.setLookAssistDynamic( dynamic );
    look_assist_lifecycle::baselineCaptured( r );
    r.setLookAssistGradeLanded( graded );
    return r;
}

// The elements of a session file that matter here, by the rules of the window's writers (pinned below). An older app writes no mark.
QString sessionClipXml( ReceiptSettings r, bool withMark = true )
{
    ReceiptSettings saved = look_assist_lifecycle::sessionReceipt( r, rawlevels::levelsOwnership( &r ) );
    QString xml = QStringLiteral("<receipt version=\"4\">\n");
    const auto add = [&]( const char *name, int value ) {
        xml += QStringLiteral("<%1>%2</%1>\n").arg( QString::fromLatin1( name ) ).arg( value );
    };
    add( "exposure", saved.exposure() );
    add( "contrast", saved.contrast() );
    add( "pivot", saved.pivot() );
    add( "temperature", saved.temperature() );
    add( "tint", saved.tint() );
    add( "vibrance", saved.vibrance() );
    add( "shadows", saved.shadows() );
    add( "highlights", saved.highlights() );
    add( "lookAssistEnabled", saved.lookAssistEnabled() );
    xml += QStringLiteral("<lookAssistFlavor>%1</lookAssistFlavor>\n").arg( saved.lookAssistFlavor() );
    if( saved.lookAssistDynamic() ) add( "lookAssistDynamic", 1 );
    add( "lookAssistBaselineValid", saved.lookAssistBaselineValid() );
    add( "lookAssistBaselineExposure", saved.lookAssistBaselineExposure() );
    add( "lookAssistBaselineContrast", saved.lookAssistBaselineContrast() );
    add( "lookAssistBaselinePivot", saved.lookAssistBaselinePivot() );
    add( "lookAssistBaselineTemperature", saved.lookAssistBaselineTemperature() );
    add( "lookAssistBaselineTint", saved.lookAssistBaselineTint() );
    add( "lookAssistBaselineVibrance", saved.lookAssistBaselineVibrance() );
    add( "lookAssistBaselineShadows", saved.lookAssistBaselineShadows() );
    add( "lookAssistBaselineHighlights", saved.lookAssistBaselineHighlights() );
    add( "lookAssistBaselineChromaSmooth", saved.lookAssistBaselineChromaSmooth() );
    add( "chromaSmooth", saved.chromaSmooth() );
    add( "rawBlack", saved.rawBlack() );
    add( "rawWhite", saved.rawWhite() );
    if( withMark && saved.lookAssistEnabled() && saved.lookAssistBaselineValid() )
        add( "lookAssistManualEdit", QByteArray( look_assist_lifecycle::sessionManualEdit( saved ) ).toInt() );
    return xml + QStringLiteral("</receipt>\n");
}

ReceiptSettings readByLoader( const QString &xml )
{
    QTemporaryDir dir;
    ASSERT_TRUE( dir.isValid() );
    const QString path = dir.filePath( QStringLiteral("clip.marxml") );
    QFile file( path );
    ASSERT_TRUE( file.open( QIODevice::WriteOnly ) );
    file.write( xml.toUtf8() );
    file.close();
    ReceiptSettings read;
    QString error;
    ASSERT_TRUE( ReceiptLoader::loadFromFile( path, &read, &error ) );
    return read;
}

// The window opening that clip: its reader (the mark is unknown until the element says it), then the rule for a file without it.
ReceiptSettings openedFromSession( const QString &xml )
{
    ReceiptSettings read = readByLoader( xml );
    read.setLookAssistManualEdit( -1 );
    QXmlStreamReader reader( xml );
    while( !reader.atEnd() )
    {
        if( reader.readNext() != QXmlStreamReader::StartElement ) continue;
        if( !reader.namespaceUri().isEmpty() ) reader.skipCurrentElement();
        else if( reader.name() == QStringLiteral("lookAssistManualEdit") )
            read.setLookAssistManualEdit( look_assist_lifecycle::sessionManualEditValue( reader.readElementText() ) );
    }
    ASSERT_FALSE( reader.hasError() );
    read.setLookAssistGradeLanded( read.lookAssistEnabled() && read.lookAssistBaselineValid() );
    look_assist_lifecycle::resolveSessionManualEdit( read );
    return read;
}

} // namespace

TEST(LookAssistScene, AnEditedGradeIsKeptWhenItsSessionIsOpenedAgain)
{
    for( const bool dynamic : { false, true } )
    {
        for( const EditedGradeControl &edited : editedGradeControls() )
        {
            ReceiptSettings r = receiptWithBaseline( dynamic, true );
            edited.set( r, edited.edited );
            r.setLookAssistManualEdit( 1 );
            ReceiptSettings back = openedFromSession( sessionClipXml( r ) );
            ASSERT_TRUE( look_assist_lifecycle::keepsEditedGrade( back ) );
            for( const EditedGradeControl &c : editedGradeControls() )
                ASSERT_EQ( &c == &edited ? c.edited : c.graded, c.get( back ) );
            ASSERT_EQ( dynamic, back.lookAssistDynamic() );
            ASSERT_TRUE( back.lookAssistBaselineValid() );   // switching Look Assist off still goes back to it
        }
        ReceiptSettings untouched = openedFromSession( sessionClipXml( receiptWithBaseline( dynamic, true ) ) );
        ASSERT_FALSE( look_assist_lifecycle::keepsEditedGrade( untouched ) );
        ASSERT_TRUE( untouched.lookAssistBaselineValid() );
    }
}

// An edit while the grade is still being made stops that grade. It is kept too, also when it ends where the baseline is.
TEST(LookAssistScene, AnEditBeforeTheGradeLandedIsKeptInTheSession)
{
    ReceiptSettings r = receiptWithBaseline( true, false );
    ASSERT_TRUE( r.lookAssistRegradePending() );
    ASSERT_FALSE( openedFromSession( sessionClipXml( r ) ).lookAssistBaselineValid() );   // nothing edited: not graded yet
    r.setLookAssistManualEdit( 1 );
    ReceiptSettings back = openedFromSession( sessionClipXml( r ) );
    ASSERT_TRUE( look_assist_lifecycle::keepsEditedGrade( back ) );
    for( const EditedGradeControl &c : editedGradeControls() ) ASSERT_EQ( c.baseline, c.get( back ) );

    // No grade landed, so the file does not say that one did: switching Look Assist off leaves the edit alone.
    r.setExposure( 90 );
    back = openedFromSession( sessionClipXml( r ) );
    ASSERT_TRUE( look_assist_lifecycle::keepsEditedGrade( back ) );
    ASSERT_FALSE( back.lookAssistGradeLanded() );
    ASSERT_FALSE( look_assist_lifecycle::shouldRestoreBaselineOnToggleOff( back.lookAssistBaselineValid(), back.lookAssistGradeLanded() ) );
    ASSERT_TRUE( sessionClipXml( back ) == sessionClipXml( r ) );   // saved again, it says the same
    r.setLookAssistGradeLanded( true );
    ASSERT_TRUE( openedFromSession( sessionClipXml( r ) ).lookAssistGradeLanded() );
    // The window counts a grade that fell back to the baseline as landed. The file says that it fell back, because the label names
    // it and a click on Dynamic does not sample it. All else is as in the visit of the fallback: switching off, and an export.
    const QString mark = QStringLiteral("<lookAssistManualEdit>%1</lookAssistManualEdit>");
    r.setLookAssistFellBack( true );
    const QString fellBack = sessionClipXml( r );
    ASSERT_TRUE( fellBack.contains( mark.arg( 3 ) ) );
    back = openedFromSession( fellBack );
    ASSERT_TRUE( look_assist_lifecycle::keepsEditedGrade( back ) );
    ASSERT_TRUE( back.lookAssistFellBack() );
    ASSERT_TRUE( sessionClipXml( back ) == fellBack );
    for( ReceiptSettings *visit : { &r, &back } )
    {
        ASSERT_TRUE( look_assist_lifecycle::shouldRestoreBaselineOnToggleOff( visit->lookAssistBaselineValid(), visit->lookAssistGradeLanded() ) );
        ASSERT_TRUE( export_receipt::shouldFreezeLookAssistWithDynamicReadiness(
            export_receipt::shouldFreezeLookAssistForExport( visit->lookAssistEnabled(), visit->lookAssistGradeLanded(), false ),
            visit->lookAssistEnabled(), visit->lookAssistDynamic(), visit->lookAssistKeyframes(), visit->lookAssistFellBack() ) );
    }
    r.setLookAssistManualEdit( 0 );
    ASSERT_TRUE( sessionClipXml( r ).contains( mark.arg( 0 ) ) );   // a fallback that nobody edited is graded again
    ASSERT_FALSE( openedFromSession( sessionClipXml( r ) ).lookAssistFellBack() );
    // The clip is visited again: the baseline is back and the next grade has not landed. An edit made now lies over no grade, also if
    // the last one fell back, so switching off after a reopen must leave it alone.
    r.setLookAssistManualEdit( 1 );
    r.setLookAssistGradeLanded( false );
    ASSERT_TRUE( r.lookAssistFellBack() );
    ASSERT_TRUE( sessionClipXml( r ).contains( mark.arg( 2 ) ) );
    back = openedFromSession( sessionClipXml( r ) );
    ASSERT_EQ( 90, back.exposure() );
    ASSERT_FALSE( look_assist_lifecycle::shouldRestoreBaselineOnToggleOff( back.lookAssistBaselineValid(), back.lookAssistGradeLanded() ) );
    r.setLookAssistFellBack( false );
    ASSERT_TRUE( sessionClipXml( r ).contains( mark.arg( 2 ) ) );
}

// The window drops the curve of a grade that falls back. A file that has both anyway must not start a curve that nothing checks.
TEST(LookAssistScene, AFallbackInASessionFileHasNoCurve)
{
    for( const int said : { 0, 1, 2, 3 } )
    {
        ReceiptSettings r = receiptWithBaseline( true, false );
        r.setLookAssistGradeLanded( true );
        r.setLookAssistKeyframes( QStringLiteral("0:20:5400:0;100:200:5500:0") );
        r.setLookAssistFellBack( said != 3 );   // what the receipt held before the file was read says nothing
        r.setLookAssistManualEdit( said );
        look_assist_lifecycle::resolveSessionManualEdit( r );
        ASSERT_EQ( said == 3, r.lookAssistFellBack() );
        ASSERT_EQ( said != 0, look_assist_lifecycle::keepsEditedGrade( r ) );
        ASSERT_EQ( said != 2, r.lookAssistGradeLanded() );
        ASSERT_EQ( said == 3, r.lookAssistKeyframes().isEmpty() );
    }
}

// An older file does not say whether a grade had landed before the edit. A look moves contrast, pivot, shadows and highlights
// together, so one of them alone, or none, is an edit with no look under it.
TEST(LookAssistScene, AnOldFileCallsAnEditALandedGradeOnlyIfALookIsThere)
{
    const auto opened = []( ReceiptSettings r ) {
        r.setLookAssistRegradePending( false );   // as in a file: the baseline is stored
        return openedFromSession( sessionClipXml( r, false ) );
    };
    for( const EditedGradeControl &c : editedGradeControls() )
    {
        ReceiptSettings before = receiptWithBaseline( false, false );
        c.set( before, c.edited );
        ReceiptSettings back = opened( before );
        ASSERT_TRUE( look_assist_lifecycle::keepsEditedGrade( back ) );
        ASSERT_FALSE( back.lookAssistGradeLanded() );
        ReceiptSettings after = receiptWithBaseline( false, true );
        c.set( after, c.edited );
        back = opened( after );
        ASSERT_TRUE( look_assist_lifecycle::keepsEditedGrade( back ) );
        ASSERT_TRUE( back.lookAssistGradeLanded() );
        // Also when the user put that control back to the baseline.
        after = receiptWithBaseline( false, true );
        c.set( after, c.baseline );
        ASSERT_TRUE( opened( after ).lookAssistGradeLanded() );
    }
    // A saved curve or a curve that a grade replaced is there only after a landing.
    ReceiptSettings r = receiptWithBaseline( true, false );
    r.setExposure( 90 );
    r.setLookAssistRegradePending( false );
    for( const bool keys : { false, true } )
    {
        ReceiptSettings file = r;
        if( keys ) file.setLookAssistKeyframes( QStringLiteral("0:31:5400:3;40:60:5400:3") );
        else file.setLookAssistBaselineGradationCurve( QStringLiteral("0;0;1;1") );
        file.setLookAssistGradeLanded( true );
        file.setLookAssistManualEdit( -1 );
        look_assist_lifecycle::resolveSessionManualEdit( file );
        ASSERT_TRUE( look_assist_lifecycle::keepsEditedGrade( file ) );
        ASSERT_TRUE( file.lookAssistGradeLanded() );
    }
    // Every look of every flavor moves at least two of the four, whatever the picture measures.
    const ReceiptSettings neutral;
    for( const LookAssistFlavor flavor : lookAssistFlavors() )
        for( const LookAssistScene scene : { LookAssistScene::Night, LookAssistScene::ArtificialLights, LookAssistScene::Shade, LookAssistScene::BrightSun } )
            for( const double median : { 2.0, 18.0, 60.0, 120.0, 210.0 } )
                for( const double range : { 40.0, 110.0, 150.0, 220.0 } )
                    for( const bool dynamic : { false, true } )
                    {
                        LookAssistStats stats = fixtureRawStats();
                        stats.median = median;
                        stats.p05 = median / 4.0;
                        stats.p95 = qMin( 255.0, stats.p05 + range );
                        stats.p99 = qMin( 255.0, stats.p95 + 10.0 );
                        stats.dynamicRange = range;
                        const LookAssistPreset p = presetForLookAssistScene( scene, stats, nullptr, nullptr, flavor, dynamic );
                        ReceiptSettings graded = neutral;
                        graded.setLookAssistEnabled( true );
                        graded.setLookAssistBaselineValid( true );
                        graded.setLookAssistGradeLanded( true );
                        graded.setLookAssistManualEdit( -1 );
                        graded.setContrast( p.contrast );
                        graded.setPivot( p.pivot );
                        graded.setShadows( p.shadows );
                        graded.setHighlights( p.highlights );
                        look_assist_lifecycle::resolveSessionManualEdit( graded );
                        ASSERT_TRUE( look_assist_lifecycle::keepsEditedGrade( graded ) );
                        ASSERT_TRUE( graded.lookAssistGradeLanded() );
                    }
}

// Keys past the end of the clip belong to another one: every frame would get the first of them. That is no complete reading, so an
// automated start is refused at once.
TEST(LookAssistScene, AKeptCurveOfALongerClipIsNoCompleteReading)
{
    LookAssistKeyframeCurve curve;
    ASSERT_TRUE( LookAssistKeyframeCurve::parse( QStringLiteral("2600:200:5500:0;2700:300:5500:0"), &curve ) );
    for( const int frame : { 0, 1200, 2399 } ) ASSERT_EQ( 200, curve.evaluate( frame ).exposure );
    ASSERT_FALSE( look_assist_lifecycle::savedCurveFitsClip( curve, 2400 ) );
    ASSERT_FALSE( look_assist_lifecycle::savedCurveFitsClip( curve, 2700 ) );   // the last key is the first frame past the end
    ASSERT_TRUE( look_assist_lifecycle::savedCurveFitsClip( curve, 2701 ) );
    ASSERT_TRUE( LookAssistKeyframeCurve::parse( QStringLiteral("0:200:5500:0;10:300:5500:0"), &curve ) );
    ASSERT_TRUE( look_assist_lifecycle::savedCurveFitsClip( curve, 100 ) );     // the keys of this clip, although they end early
    ASSERT_TRUE( LookAssistKeyframeCurve::parse( QStringLiteral("2400:200:5500:0"), &curve ) );
    ASSERT_FALSE( look_assist_lifecycle::savedCurveFitsClip( curve, 2400 ) );

    // The same for the cut: a curve that ends before it or starts after it shapes none of the frames that play.
    const auto serves = []( const char *keys, qint64 frames, qint64 cutIn, qint64 cutOut ) {
        LookAssistKeyframeCurve own;
        ASSERT_TRUE( LookAssistKeyframeCurve::parse( QString::fromLatin1( keys ), &own ) );
        return look_assist_lifecycle::keptCurveServesCut( own, frames, cutIn - 1, cutOut - 1 );
    };
    ASSERT_FALSE( serves( "0:200:5500:0;10:300:5500:0", 100, 41, 80 ) );
    ASSERT_FALSE( serves( "0:200:5500:0;10:300:5500:0", 100, 11, 80 ) );   // the last key is the first frame of the cut
    ASSERT_TRUE( serves( "0:200:5500:0;10:300:5500:0", 100, 10, 80 ) );
    ASSERT_FALSE( serves( "90:200:5500:0;95:300:5500:0", 100, 41, 80 ) );
    ASSERT_TRUE( serves( "0:200:5500:0;99:300:5500:0", 100, 41, 80 ) );    // no key inside, but a ramp over all of it
    ASSERT_TRUE( serves( "0:200:5500:0;10:300:5500:0", 100, 1, 100 ) );
    ASSERT_TRUE( serves( "0:200:5500:0;10:300:5500:0", 100, 41, 41 ) );
    ASSERT_TRUE( serves( "0:200:5500:0", 100, 41, 80 ) );
    ASSERT_FALSE( serves( "2600:200:5500:0;2700:300:5500:0", 2400, 1, 2400 ) );

    look_assist_lifecycle::AutomatedLook look;
    look.enabled = look.gradeLanded = look.needsCurve = look.gradeChanged = true;
    look.setDynamicWork( false, false, 0, 1 );
    ASSERT_FALSE( look.ready() );
    ASSERT_EQ( std::string( "LOOK_ASSIST_FAILED" ), std::string( look.refusal( true, 0, false ) ) );
    // The rule above is worth nothing if the window does not ask it for a kept grade.
    ASSERT_TRUE( readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") ).simplified().contains( QStringLiteral(
        "return look_assist_lifecycle::keptCurveServesCut( own, frames, cut.cutIn - 1, cut.cutOut - 1 ); }; "
        "look.needsCurve = receipt->lookAssistDynamic() && getMlvFrames( m_pMlvObject ) > 1 && !keptComplete();") ) );
}

// Pasting single values changes a kept grade, but not what lies under it. Only the look of another receipt does that.
TEST(LookAssistScene, APasteOfSingleValuesLeavesTheLookUnderAKeptGrade)
{
    ReceiptSettings r = receiptWithBaseline( false, true );
    r.setExposure( 90 );
    r.setLookAssistManualEdit( 1 );
    export_receipt::LookAssistPasteMask blackOnly;
    blackOnly.rawBlackLevel = true;
    r.setLookAssistGradeLanded( export_receipt::lookAssistGradeLandedAfterPaste(
        r.lookAssistGradeLanded(), false, false, !look_assist_lifecycle::keepsEditedGrade( r ), blackOnly ) );
    ASSERT_TRUE( sessionClipXml( r ).contains( QStringLiteral("<lookAssistManualEdit>1</lookAssistManualEdit>") ) );
    r.setLookAssistManualEdit( 0 );   // an untouched grade is made again
    ASSERT_FALSE( export_receipt::lookAssistGradeLandedAfterPaste(
        r.lookAssistGradeLanded(), false, false, !look_assist_lifecycle::keepsEditedGrade( r ), blackOnly ) );
    // The rule is the window's: it asks the target after the look of another receipt has cleared the mark, for both facts under a grade.
    const QString window = readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") ).simplified();
    const int cleared = window.indexOf( QStringLiteral("kept_grade::takePastedLook( receiptTarget, receiptSource, m_lookAssistApplied );") );
    const int asked = window.indexOf( QStringLiteral("const bool pasteUnderGrade = paste && !look_assist_lifecycle::keepsEditedGrade( *receiptTarget );") );
    ASSERT_TRUE( cleared > 0 && asked > cleared );
    ASSERT_TRUE( window.indexOf( QStringLiteral("receiptTarget == receiptSource, pasteUnderGrade, lookAssistPasteMask ) );"), asked ) > asked );
    ASSERT_TRUE( window.indexOf( QStringLiteral("if( pasteUnderGrade ) receiptTarget->setLookAssistFellBack( false );"), asked ) > asked );
}

// Opening a kept grade marks its receipt as analysed, so that no frame starts an analysis. A pasted look asks for one: with the mark
// left, the clip had its baseline and neither the look nor the edit. The steps are the window's (KeptGradeSteps.h). The analysis is
// counted here; the pipeline test KeptGradeSteps runs the real one.
TEST(LookAssistScene, AnEnabledLookPastedOntoAKeptGradeIsAnalysed)
{
    int otherClip = 0;
    for( const bool landed : { false, true } )
    {
        ReceiptSettings r = receiptWithBaseline( false, landed );
        r.setExposure( 90 );
        r.setLookAssistManualEdit( 1 );
        const QString file = sessionClipXml( r );
        ASSERT_TRUE( file.contains( QStringLiteral("<lookAssistManualEdit>%1</lookAssistManualEdit>").arg( landed ? 1 : 2 ) ) );
        ReceiptSettings clip = openedFromSession( file );
        lookassist::LookAssistAppliedMarker applied;
        int analyses = 0, landings = 0;
        bool finishes = true;
        const auto show = [&]() {   // setSliders, then the frame that it may wait for
            const kept_grade::SliderLook look = kept_grade::sliderLook( true, &clip, &clip );
            if( look.keep ) applied.markApplied( &clip );   // keepEditedLookGrade
            if( look.onFrame )
                kept_grade::gradeOnFrame( applied, [&]() { return &clip; }, [&]() { ++analyses; return finishes; }, [&]() { ++landings; } );
        };
        ASSERT_TRUE( look_assist_lifecycle::keepsEditedGrade( clip ) );
        show();                                         // the reopen keeps the edit
        clip.setContrast( 40 );
        show();                                         // so does a paste of single values
        ASSERT_EQ( 0, analyses );

        ReceiptSettings copied = receiptWithBaseline( true, true );
        copied.setLookAssistFlavor( QStringLiteral("film") );
        kept_grade::takePastedLook( &clip, &copied, applied );
        ASSERT_EQ( std::string("film"), clip.lookAssistFlavor().toStdString() );
        ASSERT_TRUE( clip.lookAssistDynamic() && !look_assist_lifecycle::keepsEditedGrade( clip ) );
        finishes = false;
        show();                                         // an analysis that was stopped leaves the clip owed
        ASSERT_EQ( 1, analyses );
        ASSERT_EQ( 0, landings );
        finishes = true;
        show();
        ASSERT_EQ( 2, analyses );
        ASSERT_EQ( 1, landings );
        show();                                         // a grade that landed is not made again
        ASSERT_EQ( 2, analyses );

        applied.markApplied( &otherClip );              // a paste onto a clip that is not open leaves the open one alone
        kept_grade::takePastedLook( &clip, &copied, applied );
        ASSERT_TRUE( applied.isApplied( &otherClip ) );
    }
}

// A session is opened while something works on the clip. The ordinary icon has the slider values and not the saved curve, so a kept
// grade gets none then: its icon comes when the clip is shown. The steps are the window's (KeptGradeSteps.h), the picture is only named
// here; the pipeline test KeptGradeSteps draws the real one.
TEST(LookAssistScene, ABusySessionOpenLeavesTheIconOfAKeptGradeOwed)
{
    ReceiptSettings r = receiptWithBaseline( true, true );
    r.setLookAssistManualEdit( 1 );
    ReceiptSettings clip = openedFromSession( sessionClipXml( r ) );
    const bool kept = look_assist_lifecycle::keepsEditedGrade( clip );
    ASSERT_TRUE( kept );

    enum Busy { Preparing, PreparationQueued, RendererHeld, RendererWorking };
    for( const Busy busy : { Preparing, PreparationQueued, RendererHeld, RendererWorking } )
    {
        std::mutex prepMutex;
        PlaybackPrepInFlightGate prep;
        bool prepPending = false, working = false;
        QMutex rendererMutex;
        const auto mayBeDrawn = [&]() {
            return kept_grade::clipIsIdle( prepMutex, prep, prepPending, [&]() {
                return resize_still_drawing_wait::probeIdleWithoutWaiting( rendererMutex, [&]() { return !working; } );
            } );
        };
        std::string icon = "none";
        std::function<void()> later;                    // what the window's timer runs
        std::function<void()> drawOwed;
        const look_assist_lifecycle::LookTarget visit{ 1, &clip, true, true };
        kept_grade::OwedIcon owed;
        drawOwed = [&]() {
            kept_grade::owedIcon( owed, visit, mayBeDrawn, [&]() { icon = "graded"; return kept_grade::IconDraw::Installed; },
                                  []() { return false; }, [&]() { later = drawOwed; } );
        };
        const auto showClip = [&]() { owed.visit = visit; drawOwed(); };
        const auto first = [&]( bool keptGrade ) {      // openSession; its text is pinned in TheWindowAsksWhetherAGradeWasEdited
            icon = keptGrade ? "none" : "ordinary";
            if( keptGrade ) showClip();
        };
        const auto timer = [&]() {
            const std::function<void()> asked = later;
            later = nullptr;
            if( asked ) asked();
        };
        first( kept );
        ASSERT_EQ( std::string("graded"), icon );       // nothing works on the clip

        if( busy == Preparing ) prep.beginLocked( 1 );
        if( busy == PreparationQueued ) prepPending = true;
        if( busy == RendererHeld ) rendererMutex.lock();
        if( busy == RendererWorking ) working = true;
        first( false );
        ASSERT_EQ( std::string("ordinary"), icon );     // a clip that keeps nothing waits for nothing
        first( kept );
        ASSERT_EQ( std::string("none"), icon );
        showClip();
        timer();
        ASSERT_EQ( std::string("none"), icon );         // still busy: still owed

        if( busy == Preparing ) prep.endLocked();
        if( busy == RendererHeld ) rendererMutex.unlock();
        prepPending = working = false;
        timer();                                        // nobody shows the clip again
        ASSERT_EQ( std::string("graded"), icon );
        ASSERT_TRUE( !later );
    }

    // In the window the last clip is shown once the session is read, and showing a clip draws the icon that it is owed.
    QString window = readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") );
    window.remove( QRegularExpression( QStringLiteral("//[^\\n]*") ) );
    window = window.simplified();
    ASSERT_TRUE( window.contains( QStringLiteral("openSession( fileName ); showFileInEditor( SESSION_CLIP_COUNT - 1 );") ) );
    ASSERT_TRUE( window.contains( QStringLiteral("setSliders( GET_RECEIPT( row ), false ); refreshKeptGradeThumbnail();") ) );
}

namespace
{

// The window around an icon that is owed: the visit on screen, a timer that is run by hand, and draws that can fail. The picture is only
// named; the pipeline test KeptGradeSteps draws the real one. The steps are the window's.
struct OwedIconWindow
{
    using Visit = look_assist_lifecycle::LookTarget;
    kept_grade::OwedIcon owed;
    Visit shown;
    std::function<bool()> mayBeDrawn = []() { return true; };
    std::function<void()> whileDrawing = []() {};
    int failing = 0;            // so many of the next draws fail
    int withoutPicture = 0;     // so many of the next pixels that were drawn become no picture
    bool unreadable = false;    // the frame is known to be bad
    std::vector<quint64> draws; // the visit of each draw
    int counted = 0;
    std::string icon = "none";
    std::string picture = "graded";   // what a draw shows now
    bool asked = false;         // the timer is pending
    bool keepsEdit = true;      // the receipt keeps an edited grade
    bool rowLoaded = true;      // the active row is the clip that is loaded

    // The draw of the icon of the clip on screen: for the debt, or because a grade landed. One that draws nothing leaves other pixels.
    kept_grade::IconDraw draw()
    {
        return kept_grade::activeIcon( owed, shown, keepsEdit, [this]( bool kept ) {
            draws.push_back( shown.generation );
            whileDrawing();
            const int drawn = failing > 0 ? 0 : 1;
            if( failing > 0 ) --failing;
            return kept_grade::iconDrawn( kept, drawn, unreadable, [this, drawn]() {
                if( withoutPicture-- > 0 ) return false;
                icon = drawn ? picture : "stale";
                return true;
            }, [this]() { ++counted; } );
        } );
    }
    void step()
    {
        kept_grade::owedIcon( owed, shown, mayBeDrawn, [this]() { return draw(); },
                              [this]() { return unreadable; }, [this]() { asked = true; } );
    }
    void show( const Visit &visit )
    {
        shown = visit;
        owed.visit = visit;
        step();
    }
    bool timer()
    {
        const bool ran = asked;
        asked = false;
        if( ran && owed.waits && rowLoaded ) step();
        return ran;
    }
    // How often the timer ran until it was not asked for again; the limit is far above every bound.
    int runTimer( int limit = 1000 )
    {
        int runs = 0;
        while( runs < limit && timer() ) ++runs;
        return runs;
    }
    int drawsOf( quint64 generation ) const { return static_cast<int>( std::count( draws.begin(), draws.end(), generation ) ); }
};

} // namespace

// The clip is idle, but the draw fails (no memory, for one). No timer repeats it: the icon stays owed, and the next action on the clip
// brings it.
TEST(LookAssistScene, AFailedDrawOfAnOwedIconIsTriedAgain)
{
    const int receipt = 0;
    OwedIconWindow window;
    window.failing = 1;
    window.show( { 1, &receipt, true, true } );
    ASSERT_EQ( std::string("none"), window.icon );
    ASSERT_EQ( 0, window.counted );
    ASSERT_EQ( 0, window.runTimer() );
    ASSERT_EQ( 1, window.drawsOf( 1 ) );
    window.step();
    ASSERT_EQ( std::string("graded"), window.icon );
    ASSERT_EQ( 1, window.counted );
    ASSERT_EQ( 2, window.drawsOf( 1 ) );
    ASSERT_EQ( 0, window.runTimer() );   // the icon is there, so nothing asks for it again
    ASSERT_EQ( 1, window.counted );

    // The clip was busy when the session was opened. It is shown while that timer is still pending, and the draw fails: the timer that
    // waited for the busy clip does not repeat it either.
    OwedIconWindow pending;
    bool busy = true;
    pending.mayBeDrawn = [&]() { return !busy; };
    pending.show( { 1, &receipt, true, true } );
    ASSERT_TRUE( pending.asked );
    busy = false;
    pending.failing = 1;
    pending.show( { 1, &receipt, true, true } );
    pending.runTimer();
    ASSERT_EQ( 1, pending.drawsOf( 1 ) );
    pending.step();
    ASSERT_EQ( std::string("graded"), pending.icon );
    ASSERT_EQ( 2, pending.drawsOf( 1 ) );
}

// The pixels are drawn, but no picture for the list can be made of them (no memory again). That is a failed draw too: one for each action,
// until one of them brings the icon.
TEST(LookAssistScene, AnOwedIconThatBecameNoPictureIsTriedAgain)
{
    const int receipt = 0;
    for( int lost = 0; lost <= 6; ++lost )
    {
        OwedIconWindow window;
        window.withoutPicture = lost;
        for( int action = 0; action <= lost + 1; ++action )
        {
            if( action == 0 ) window.show( { 1, &receipt, true, true } );
            else window.step();
            ASSERT_EQ( 0, window.runTimer() );
            ASSERT_EQ( std::string( action >= lost ? "graded" : "none" ), window.icon );
            ASSERT_EQ( action >= lost ? 1 : 0, window.counted );
            const int tries = std::min( action, lost ) + 1;
            ASSERT_EQ( tries, window.drawsOf( 1 ) );
        }
    }
}

// The draw at the session open failed, and the next clip of the session cannot be opened, so the kept clip is on screen again without
// an open. Its icon arrives in every case in which it is still loaded: it is opened again, or the icon that is still owed is asked for.
TEST(LookAssistScene, AFailedFirstIconArrivesThoughTheNextClipCannotBeOpened)
{
    const int receipt = 0;
    for( const int openResult : { int( MLV_ERR_CORRUPTED ), kClipOpenAbortedPrepBusy, kClipOpenAbortedPrepBusyAfterFree } )
        for( const int selected : { 0, 1, 3 } )
            for( const bool neverLoaded : { true, false } )       // a clip that only the session open has loaded counts as never loaded
                for( const bool detached : { true, false } )
                    for( const bool stillLoaded : { true, false } )
                    {
                        OwedIconWindow window;
                        window.failing = 1;
                        window.show( { 1, &receipt, true, true } );   // the session open
                        ASSERT_EQ( std::string("none"), window.icon );

                        const ShowFileOpenFailurePlan plan = showFileOpenFailurePlan( openResult, 1, 0, selected, 2, neverLoaded, stillLoaded, detached );
                        const bool onScreen = stillLoaded && openResult != kClipOpenAbortedPrepBusyAfterFree;
                        ASSERT_EQ( onScreen && !plan.reopenOld, plan.oweKeptIcon );   // never both, and not for another clip that is loaded
                        if( !plan.reopenOld && !plan.oweKeptIcon ) continue;
                        if( plan.reopenOld ) window.show( { 2, &receipt, true, true } );
                        if( plan.oweKeptIcon ) window.step();
                        window.runTimer();
                        ASSERT_EQ( std::string("graded"), window.icon );
                        ASSERT_EQ( 1, window.counted );
                    }
}

// Each action tries once. Every number of failures, with the clip busy for 0 to 3 turns before each draw: the timer waits out the busy
// turns and never repeats a draw. A frame that is known to be unreadable stays so: it is tried once at most, and not at all if that was
// known before.
TEST(LookAssistScene, AnOwedIconThatCannotBeDrawnIsGivenUp)
{
    const int receipt = 0;
    for( int failing = 0; failing <= 15; ++failing )
        for( int busyTurns = 0; busyTurns <= 3; ++busyTurns )
        {
            OwedIconWindow window;
            int busy = busyTurns;
            window.failing = failing;
            window.mayBeDrawn = [&]() { return busy-- <= 0; };
            window.whileDrawing = [&]() { busy = busyTurns; };
            for( int action = 0; action <= failing + 1; ++action )
            {
                if( action == 0 ) window.show( { 1, &receipt, true, true } );
                else window.step();
                const int runs = window.runTimer();
                const int tries = std::min( action, failing ) + 1;
                ASSERT_EQ( tries, window.drawsOf( 1 ) );
                ASSERT_EQ( action >= failing ? 1 : 0, window.counted );
                ASSERT_EQ( std::string( action >= failing ? "graded" : "none" ), window.icon );
                ASSERT_EQ( action <= failing ? busyTurns : 0, runs );
            }
        }

    for( const bool knownBefore : { false, true } )
    {
        OwedIconWindow bad;
        bad.unreadable = knownBefore;
        bad.whileDrawing = [&]() { bad.unreadable = true; };
        bad.show( { 1, &receipt, true, true } );
        ASSERT_EQ( 0, bad.runTimer() );
        bad.step();
        ASSERT_EQ( knownBefore ? 0 : 1, bad.drawsOf( 1 ) );
        ASSERT_EQ( 0, bad.counted );
        ASSERT_EQ( std::string("none"), bad.icon );
    }
}

// The debt belongs to one visit of a clip with its receipt. What was owed there draws nothing on what is shown next, neither by the timer
// nor by an action.
TEST(LookAssistScene, AnOwedIconBelongsToOneVisitOfAClip)
{
    const int receipts[2] = { 0, 0 };
    using Visit = OwedIconWindow::Visit;
    const Visit first{ 1, &receipts[0], true, true };
    const Visit others[] = { { 2, &receipts[1], true, true },     // another clip
                             { 2, &receipts[0], true, true } };   // the same one, opened again
    for( const Visit &next : others )
        for( const bool failed : { false, true } )
        {
            const auto left = [&]( OwedIconWindow &window ) {   // the icon of the first visit is still owed
                bool busy = !failed;
                window.mayBeDrawn = [&]() { return !busy; };
                window.failing = failed ? 2 : 0;
                window.show( first );
                window.failing = 0;
                window.mayBeDrawn = []() { return true; };
                ASSERT_EQ( 0, window.counted );
            };
            OwedIconWindow window;
            left( window );
            window.shown = next;                 // something else is on screen when the timer comes
            window.runTimer();
            window.step();
            ASSERT_EQ( 0, window.drawsOf( next.generation ) );
            ASSERT_EQ( 0, window.counted );

            OwedIconWindow shown;
            left( shown );
            shown.show( next );                  // its own icon is drawn once, not once more for the old debt
            shown.runTimer();
            ASSERT_EQ( 1, shown.drawsOf( next.generation ) );
            ASSERT_EQ( 1, shown.counted );

            OwedIconWindow failing;
            left( failing );
            failing.failing = 1000;
            failing.show( next );
            failing.runTimer();
            ASSERT_EQ( 1, failing.drawsOf( next.generation ) );
        }
    // The same visit with another receipt, and a visit that keeps nothing.
    for( const Visit &next : { Visit{ 1, &receipts[1], true, true }, Visit() } )
    {
        OwedIconWindow window;
        window.failing = 1;
        window.show( first );
        window.shown = next;
        window.runTimer();
        window.step();
        ASSERT_EQ( 1, static_cast<int>( window.draws.size() ) );
        ASSERT_EQ( 0, window.counted );
    }
}

// Auto Play Next opens a kept clip that is ready, and has little time left to start it. Reading a frame for the icon can take longer than
// that, so the icon waits until the start is decided. Play is admitted exactly when there is time left, whatever the icon would take.
TEST(LookAssistScene, AnOwedIconNeverCostsAutoPlayNextItsStart)
{
    using look_assist_lifecycle::NextClipAdmission;
    using Ms = std::chrono::milliseconds;
    const int receipt = 0;
    for( const bool ready : { true, false } )
        for( const int drawMs : { 1, 25, 60, 500, 2000 } )
            for( const int leftMs : { 0, 1, 24, 25, 26, 59, 60, 61, 499, 500, 501, 1999, 2000, 2001, 60000 } )
            {
                NextClipAdmission::Clock::time_point now{};
                NextClipAdmission admission( [&]() { return now; } );
                look_assist_pump::AnalysisPump pump;
                bool playing = false;
                int plays = 0, refusals = 0;
                OwedIconWindow window;
                window.mayBeDrawn = [&]() { return !playing && kept_grade::iconMayBeDrawn( admission, false, 0, []() { return true; } ); };
                window.whileDrawing = [&]() { now += Ms( drawMs ); };

                const quint64 ticket = admission.begin();
                now += Ms( look_assist_lifecycle::automatedLookTimeoutMs - leftMs );
                window.show( { 1, &receipt, true, true } );
                window.timer();
                admission.complete( pump, ticket, [&]() { return ready; }, [&]() { ++plays; playing = true; }, [&]() { ++refusals; } );
                ASSERT_EQ( ready && leftMs > 0 ? 1 : 0, plays );
                ASSERT_EQ( 1, plays + refusals );
                ASSERT_EQ( 0, window.drawsOf( 1 ) );

                if( playing )
                {
                    for( int turn = 0; turn < 3; ++turn ) window.timer();
                    ASSERT_EQ( 0, window.drawsOf( 1 ) );   // nor between two frames of the playback
                    playing = false;
                }
                window.runTimer();
                ASSERT_EQ( std::string("graded"), window.icon );
                ASSERT_EQ( 1, window.counted );
                ASSERT_EQ( 1, window.drawsOf( 1 ) );
            }
}

// The first icon of a session open fails, and the next clip of the session cannot be opened, twice. Each of these steps draws once, and
// nothing draws in between. Once the frame is known to be bad, no step draws it again in this visit, and neither does a paste.
TEST(LookAssistScene, AFailedIconIsDrawnOnceForEachStepAndABadFrameNeverAgain)
{
    const int receipt = 0;
    const OwedIconWindow::Visit kept{ 1, &receipt, true, true };
    const ShowFileOpenFailurePlan switchFailed = showFileOpenFailurePlan( MLV_ERR_CORRUPTED, 1, 0, 1, 2, true );
    ASSERT_TRUE( switchFailed.oweKeptIcon && !switchFailed.reopenOld );
    for( const int badAt : { 0, 1, 2, 3 } )   // the draw that finds the frame bad; 0: none does
    {
        OwedIconWindow window;
        window.failing = 1000;
        window.whileDrawing = [&]() { if( window.drawsOf( 1 ) == badAt ) window.unreadable = true; };
        const auto drawn = [&]( int steps ) { return badAt ? std::min( steps, badAt ) : steps; };
        window.show( kept );
        ASSERT_EQ( 0, window.runTimer() );
        ASSERT_EQ( drawn( 1 ), window.drawsOf( 1 ) );
        for( int failedSwitch = 1; failedSwitch <= 2; ++failedSwitch )
        {
            window.step();
            ASSERT_EQ( 0, window.runTimer() );
            ASSERT_EQ( drawn( 1 + failedSwitch ), window.drawsOf( 1 ) );
        }
        window.show( kept );                     // a paste of single values: the same visit
        ASSERT_EQ( 0, window.runTimer() );
        ASSERT_EQ( drawn( 4 ), window.drawsOf( 1 ) );
        ASSERT_EQ( std::string("none"), window.icon );
        ASSERT_EQ( 0, window.counted );

        window.failing = 0;                      // the next action draws it, once
        for( int action = 0; action < 2; ++action ) window.step();
        ASSERT_EQ( badAt ? badAt : 5, window.drawsOf( 1 ) );
        ASSERT_EQ( std::string( badAt ? "none" : "graded" ), window.icon );
        ASSERT_EQ( badAt ? 0 : 1, window.counted );
    }
}

// The icon waits for a busy clip, and an import is refused because playback still prepares a frame. While the row of the new clip is
// active, the timer finds another clip than the loaded one, and its turn is gone. Then the earlier clip is active again.
TEST(LookAssistScene, ARefusedImportAsksForTheOwedIconAgain)
{
    const int receipt = 0;
    for( const int refused : { kClipOpenAbortedPrepBusy, kClipOpenAbortedPrepBusyAfterFree } )
        for( const bool loaded : { true, false } )
            for( const bool timerInside : { true, false } )
            {
                OwedIconWindow window;
                bool busy = true;
                window.mayBeDrawn = [&]() { return !busy; };
                window.show( { 1, &receipt, true, true } );
                window.rowLoaded = false;
                if( timerInside ) window.timer();
                const bool stays = refused == kClipOpenAbortedPrepBusy && loaded;
                const RefusedImportPlan plan = refusedImportPlan( refused, loaded );
                ASSERT_EQ( !stays, plan.detachSliders );
                window.rowLoaded = stays;
                if( plan.oweKeptIcon ) window.step();
                ASSERT_EQ( 0, window.drawsOf( 1 ) );
                busy = false;
                window.runTimer();               // no other action of the user
                ASSERT_EQ( std::string( stays ? "graded" : "none" ), window.icon );   // a clip that was freed is opened again, and that asks
                ASSERT_EQ( stays ? 1 : 0, window.counted );
            }
}

// The icon waits for a busy clip while a switch goes off that keeps the edit: Dynamic, or Look Assist before a grade has landed. The icon
// still comes and shows the sliders that remain. A draw that fails leaves the old icon in the list and is not counted, whatever the mode.
static void owedIconAfterAModeWentOff( bool dynamicOff )
{
    for( const bool fails : { false, true } )
    {
        ReceiptSettings r = receiptWithBaseline( true, dynamicOff );
        r.setExposure( 90 );
        r.setLookAssistManualEdit( 1 );
        OwedIconWindow window;
        bool busy = true;
        window.icon = "old";
        window.mayBeDrawn = [&]() { return !busy && !kept_grade::gradeIsComing( r, true ); };
        window.show( { 1, &r, true, true } );
        ASSERT_EQ( std::string("old"), window.icon );

        if( dynamicOff ) window.shown.dynamic = false;
        else
        {
            r.setLookAssistEnabled( false );
            window.shown.enabled = false;
        }
        window.keepsEdit = look_assist_lifecycle::keepsEditedGrade( r );
        ASSERT_EQ( dynamicOff, window.keepsEdit );
        window.picture = "edited sliders";
        window.failing = fails ? 1 : 0;
        busy = false;
        window.runTimer();
        ASSERT_EQ( std::string( fails ? "old" : "edited sliders" ), window.icon );
        ASSERT_EQ( fails ? 0 : 1, window.counted );
        ASSERT_EQ( 1, window.drawsOf( 1 ) );
        window.step();                       // the next action on the clip
        ASSERT_EQ( std::string("edited sliders"), window.icon );
        ASSERT_EQ( 1, window.counted );
        ASSERT_EQ( fails ? 2 : 1, window.drawsOf( 1 ) );
    }
}

TEST(LookAssistScene, AnOwedIconComesAfterDynamicWentOff)
{
    owedIconAfterAModeWentOff( true );
}

TEST(LookAssistScene, AnOwedIconComesAfterLookAssistWentOffBeforeAGradeLanded)
{
    owedIconAfterAModeWentOff( false );
}

// The icon waits for a busy clip when the user asks for another look. The new grade draws the icon when it lands. If the click is refused,
// if the grade fails, or if it lands and its icon does not, the icon is still owed.
TEST(LookAssistScene, AnOwedIconIsLeftToANewGradeAndOwedStillIfThatFails)
{
    enum End { Lands, LandsWithoutAnIcon, FallsBackWithoutAnIcon, Fails, Refused };
    for( const End end : { Lands, LandsWithoutAnIcon, FallsBackWithoutAnIcon, Fails, Refused } )
    {
        ReceiptSettings r = receiptWithBaseline( true, true );
        r.setLookAssistManualEdit( 1 );
        OwedIconWindow window;
        bool busy = true, analysed = true;       // a kept receipt counts as analysed
        window.icon = "old";
        window.mayBeDrawn = [&]() { return !busy && !kept_grade::gradeIsComing( r, analysed ); };
        window.show( { 1, &r, true, true } );
        if( end != Refused )
        {
            r.setLookAssistManualEdit( 0 );      // restoreLookAssistBaseline
            r.setLookAssistGradeLanded( false );
            window.keepsEdit = look_assist_lifecycle::keepsEditedGrade( r );
            window.picture = "baseline";
            analysed = false;
        }
        busy = false;
        for( int turn = 0; turn < 3; ++turn ) window.timer();
        ASSERT_EQ( std::string( end == Refused ? "graded" : "old" ), window.icon );
        ASSERT_EQ( end == Refused ? 1 : 0, window.drawsOf( 1 ) );

        analysed = true;
        if( end == Lands || end == LandsWithoutAnIcon || end == FallsBackWithoutAnIcon ) r.setLookAssistGradeLanded( true );
        if( end == Lands || end == LandsWithoutAnIcon ) window.picture = "new grade";
        if( end == LandsWithoutAnIcon ) window.failing = 1;
        if( end == Lands || end == LandsWithoutAnIcon )
        {
            window.draw();
            ASSERT_EQ( std::string( end == Lands ? "new grade" : "old" ), window.icon );
            window.runTimer();                   // the timer that waited for the clip does not repeat the draw of the landing
            ASSERT_EQ( 1, window.drawsOf( 1 ) );
            window.step();                       // the next action on the clip
        }
        window.runTimer();
        ASSERT_EQ( std::string( end == Refused ? "graded" : end == Lands || end == LandsWithoutAnIcon ? "new grade" : "baseline" ), window.icon );
        ASSERT_EQ( end == LandsWithoutAnIcon ? 2 : 1, window.drawsOf( 1 ) );
        window.step();
        ASSERT_EQ( end == LandsWithoutAnIcon ? 2 : 1, window.drawsOf( 1 ) );
    }
}

// The user asks for another look while the icon is owed, and the result of that analysis is dropped: nothing lands, and the receipt does
// not count as analysed. Then no grade is coming any more, so the icon comes. While the request has not been analysed yet, while its
// analysis runs, and when another request follows the drop, the icon waits.
TEST(LookAssistScene, AnOwedIconComesAfterANewGradeWasDropped)
{
    for( const bool failedBefore : { false, true } )
        for( const int requests : { 1, 2, 3 } )
        {
            ReceiptSettings r = receiptWithBaseline( true, true );
            r.setLookAssistManualEdit( 1 );
            OwedIconWindow window;
            bool busy = !failedBefore, running = false;
            quint64 asked = 7;                       // the number of the last request
            window.failing = failedBefore ? 1 : 0;
            window.icon = "old";
            window.mayBeDrawn = [&]() {
                return !busy && !kept_grade::gradeIsComing( r, kept_grade::analysisEnded( window.owed, asked, running ) ); };
            window.show( { 1, &r, true, true } );
            const int before = window.drawsOf( 1 );
            ASSERT_EQ( failedBefore ? 1 : 0, before );

            r.setLookAssistManualEdit( 0 );          // restoreLookAssistBaseline
            r.setLookAssistGradeLanded( false );
            window.keepsEdit = false;
            window.picture = "baseline";
            busy = false;
            for( int request = 1; request <= requests; ++request )
            {
                ++asked;
                if( request == 1 ) window.step();    // the click asks for the icon
                for( int turn = 0; turn < 3; ++turn ) ASSERT_TRUE( window.timer() );
                window.owed.tried = asked;           // the analysis starts
                running = true;
                for( int turn = 0; turn < 3; ++turn ) ASSERT_TRUE( window.timer() );
                running = false;                     // dropped
                ASSERT_EQ( before, window.drawsOf( 1 ) );
                ASSERT_EQ( std::string("old"), window.icon );
            }
            window.runTimer();
            ASSERT_EQ( std::string("baseline"), window.icon );
            ASSERT_EQ( before + 1, window.drawsOf( 1 ) );
            ASSERT_EQ( 1, window.counted );
        }
}

// The app was started with an automatic playback, which is refused at its limit. The first draw of the icon has just failed. Every time
// that can be left then, against draws of every length: no thumbnail work follows by itself, so the start keeps the time it had.
TEST(LookAssistScene, AFailedDrawBeforeTheLimitOfAnAutomaticStartIsFollowedByNoOther)
{
    const int receipt = 0;
    const int limit = look_assist_lifecycle::automatedLookTimeoutMs;
    for( const int drawTakes : { 1, 25, 250, 500, 2000 } )
        for( const int left : { 1, 100, 249, 250, 251, 400, 499, 500, 501, 750, 2000, 60000 } )
        {
            OwedIconWindow window;
            window.failing = 1000;
            window.show( { 1, &receipt, true, true } );
            int now = limit - left;
            window.whileDrawing = [&]() { now += drawTakes; };
            for( int turn = 0; turn < 10 && window.asked; ++turn )
            {
                now += 250;
                window.timer();
            }
            ASSERT_EQ( limit - left, now );
            ASSERT_EQ( 1, window.drawsOf( 1 ) );
        }
}

// The icon of a busy clip waits, and the clip becomes idle before the automatic start is decided. Reading the frame can take longer than
// the time that is left, so the icon waits for that decision too, whatever it is, and comes after the playback.
TEST(LookAssistScene, AnOwedIconWaitsUntilAnAutomaticStartIsDecided)
{
    const int receipt = 0;
    const int limit = look_assist_lifecycle::automatedLookTimeoutMs;
    const look_assist_lifecycle::NextClipAdmission noNextClip;
    for( const int drawTakes : { 1, 25, 500, 2000 } )
        for( const int left : { 1, 24, 25, 26, 499, 500, 501, 1999, 2000, 2001, 60000 } )
        {
            OwedIconWindow window;
            bool startOpen = true, playing = false, idle = false;
            int now = limit - left;
            window.mayBeDrawn = [&]() { return !playing && kept_grade::iconMayBeDrawn( noNextClip, startOpen, 0, [&]() { return idle; } ); };
            window.whileDrawing = [&]() { now += drawTakes; };
            window.show( { 1, &receipt, true, true } );
            idle = true;
            for( int turn = 0; turn < 3; ++turn ) window.timer();
            ASSERT_EQ( limit - left, now );
            ASSERT_EQ( 0, window.drawsOf( 1 ) );

            startOpen = false;                   // decided: the playback starts
            playing = true;
            for( int turn = 0; turn < 3; ++turn ) window.timer();
            ASSERT_EQ( 0, window.drawsOf( 1 ) );
            playing = false;
            window.runTimer();
            ASSERT_EQ( std::string("graded"), window.icon );
            ASSERT_EQ( 1, window.drawsOf( 1 ) );
        }
}

// A pasted exposure or white balance is an edit like a move of the slider, so the saved curve moves by the same amount.
TEST(LookAssistScene, APastedValueMovesTheSavedCurveOfAKeptGrade)
{
    const QString keys = QStringLiteral("0:20:5400:0;1199:40:5600:0");
    ReceiptSettings before = receiptWithBaseline( true, true );
    before.setExposure( 20 );
    before.setTemperature( 5400 );
    before.setTint( 0 );
    before.setLookAssistKeyframes( keys );
    before.setLookAssistManualEdit( 1 );
    const auto pasted = [&]( int exposure, int temperature, int tint ) {
        ReceiptSettings r = before;
        r.setExposure( exposure );
        r.setTemperature( temperature );
        r.setTint( tint );
        export_receipt::moveKeptCurveWithPaste( &r, before );
        return r.lookAssistKeyframes().toStdString();
    };
    ASSERT_EQ( std::string( "0:120:5400:0;1199:140:5600:0" ), pasted( 120, 5400, 0 ) );
    ASSERT_EQ( std::string( "0:20:6000:12;1199:40:6200:12" ), pasted( 20, 6000, 12 ) );
    ASSERT_EQ( std::string( "0:20:6000:0;1199:40:6200:0" ), pasted( 20, -1, 0 ) );   // not resolved yet: 6000 K, as for a trim
    ASSERT_EQ( keys.toStdString(), pasted( 20, 5400, 0 ) );
    // The slider stops at its limit, so the curve moves by what the slider moved. No value of a file overflows.
    ASSERT_EQ( std::string( "0:400:10000:100;1199:400:10000:100" ), pasted( 2147483647, 2147483647, 2147483647 ) );
    ASSERT_EQ( std::string( "0:-400:2000:-100;1199:-380:2200:-100" ), pasted( -2147483647, 0, -2147483647 ) );
    before.setExposure( 100 );
    before.setLookAssistKeyframes( QStringLiteral("0:-300:5400:0;1199:-200:5600:0") );
    ASSERT_EQ( std::string( "0:0:5400:0;1199:100:5600:0" ), pasted( 500, 5400, 0 ) );
    // A sweep against the sliders themselves: the shift of a key is that of the limited values.
    for( const int from : { -400, -1, 0, 399, 400, 2000 } )
        for( const int to : { -2147483647, -401, -400, 0, 7, 400, 401, 2147483647 } )
        {
            before.setExposure( from );
            before.setLookAssistKeyframes( QStringLiteral("0:0:5400:0") );
            const int slider = qBound( -400, to, 400 ) - qBound( -400, from, 400 );
            ASSERT_EQ( QStringLiteral("0:%1:5400:0").arg( qBound( -400, slider, 400 ) ).toStdString(), pasted( to, 5400, 0 ) );
        }
    before.setExposure( 20 );
    before.setLookAssistKeyframes( keys );
    // White balance as shot, 5200 K with tint 4 in the clip: once the clip is opened, the curve has moved by what the slider moved.
    ReceiptSettings asShot = before;
    asShot.setTemperature( -1 );
    export_receipt::moveKeptCurveWithPaste( &asShot, before );
    ReceiptSettings unresolved = asShot;
    asShot.setTemperature( 5200 );
    asShot.setTint( 4 );
    export_receipt::moveKeptCurveWithPaste( &asShot, unresolved );
    ASSERT_EQ( std::string( "0:20:5200:4;1199:40:5400:4" ), asShot.lookAssistKeyframes().toStdString() );
    ASSERT_TRUE( readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") ).simplified().contains( QStringLiteral(
        "ReceiptSettings unresolved = *receipt; setWhiteBalanceFromMlv( receipt ); export_receipt::moveKeptCurveWithPaste( receipt, unresolved );") ) );
    // A grade that nobody edited is made again, and one without a curve has none to move.
    ReceiptSettings r = before;
    r.setLookAssistManualEdit( 0 );
    r.setExposure( 120 );
    export_receipt::moveKeptCurveWithPaste( &r, before );
    ASSERT_EQ( keys.toStdString(), r.lookAssistKeyframes().toStdString() );
    r.setLookAssistManualEdit( 1 );
    r.setLookAssistKeyframes( QString() );
    export_receipt::moveKeptCurveWithPaste( &r, before );
    ASSERT_TRUE( r.lookAssistKeyframes().isEmpty() );
}

// An export makes no new curve for a kept grade: it shows what the window shows.
TEST(LookAssistScene, AKeptGradeWithoutACurveIsExportedWithFixedValues)
{
    ReceiptSettings r = receiptWithBaseline( true, true );
    ASSERT_FALSE( look_assist_lifecycle::exportsFixedGrade( r, false, false ) );   // not edited: sampled as before
    r.setExposure( 90 );
    r.setLookAssistManualEdit( 1 );
    ASSERT_TRUE( look_assist_lifecycle::exportsFixedGrade( r, false, false ) );
    ASSERT_FALSE( look_assist_lifecycle::exportsFixedGrade( r, true, false ) );    // its own curve goes with it
    ASSERT_FALSE( look_assist_lifecycle::exportsFixedGrade( r, false, true ) );    // the running visit still waits for its curve
}

TEST(LookAssistScene, ASessionFileWithoutTheMarkKeepsValuesThatDifferFromTheBaseline)
{
    const auto kept = []( ReceiptSettings r ) {
        r.setLookAssistRegradePending( false );   // as in a file: the baseline is stored
        ReceiptSettings back = openedFromSession( sessionClipXml( r, false ) );
        ASSERT_TRUE( back.lookAssistManualEdit() != -1 );
        return look_assist_lifecycle::keepsEditedGrade( back );
    };
    const ReceiptSettings same = receiptWithBaseline( true, false );
    ASSERT_FALSE( kept( same ) );
    for( const EditedGradeControl &c : editedGradeControls() )
    {
        ReceiptSettings r = same;
        c.set( r, c.edited );
        ASSERT_TRUE( kept( r ) );
        ReceiptSettings off = r;
        off.setLookAssistEnabled( false );
        ASSERT_FALSE( kept( off ) );
        ReceiptSettings noBaseline = r;
        noBaseline.setLookAssistBaselineValid( false );
        ASSERT_FALSE( kept( noBaseline ) );
        // A baseline white balance that is not resolved yet is no value to differ from.
        ReceiptSettings unresolved = r;
        unresolved.setLookAssistBaselineTemperature( -1 );
        const bool whiteBalance = c.name == std::string( "temperature" ) || c.name == std::string( "tint" );
        ASSERT_EQ( !whiteBalance, kept( unresolved ) );
    }
    // The RAW levels have an owner of their own.
    ReceiptSettings raw = same;
    raw.setRawBlack( 20490 );
    raw.setRawWhite( 15001 );
    ASSERT_FALSE( kept( raw ) );
    // The stored baseline of chroma smoothing is clamped where it is put back, so it is clamped here too.
    ReceiptSettings chroma = same;
    chroma.setChromaSmooth( 3 );
    chroma.setLookAssistBaselineChromaSmooth( 9 );
    ASSERT_FALSE( kept( chroma ) );
}

TEST(LookAssistScene, TheMarkInASessionFileDecidesAlone)
{
    ReceiptSettings graded = receiptWithBaseline( true, true );
    graded.setLookAssistManualEdit( 0 );
    ReceiptSettings back = openedFromSession( sessionClipXml( graded ) );
    ASSERT_TRUE( look_assist_lifecycle::differsFromBaseline( back ) );
    ASSERT_FALSE( look_assist_lifecycle::keepsEditedGrade( back ) );

    ReceiptSettings equal = receiptWithBaseline( true, false );
    equal.setLookAssistGradeLanded( true );
    equal.setLookAssistManualEdit( 1 );
    back = openedFromSession( sessionClipXml( equal ) );
    ASSERT_FALSE( look_assist_lifecycle::differsFromBaseline( back ) );
    ASSERT_TRUE( look_assist_lifecycle::keepsEditedGrade( back ) );

    // An element of an extension with the same name, or one in a comment, says nothing.
    const QString own = QStringLiteral("<lookAssistManualEdit>%1</lookAssistManualEdit>");
    const QString foreign = QStringLiteral("<ext:lookAssistManualEdit xmlns:ext=\"urn:receipt-extension\">0</ext:lookAssistManualEdit>");
    QString file = sessionClipXml( equal );
    ASSERT_TRUE( file.contains( own.arg( 1 ) ) );
    file.replace( own.arg( 1 ), own.arg( 1 ) + foreign );
    back = openedFromSession( file );
    ASSERT_TRUE( look_assist_lifecycle::keepsEditedGrade( back ) );
    file = sessionClipXml( equal );
    file.replace( own.arg( 1 ), own.arg( 1 ) + QStringLiteral("<ext:box xmlns:ext=\"urn:receipt-extension\">") + own.arg( 0 ) + QStringLiteral("</ext:box>") );
    back = openedFromSession( file );
    ASSERT_TRUE( look_assist_lifecycle::keepsEditedGrade( back ) );
    file = sessionClipXml( graded );
    ASSERT_TRUE( file.contains( own.arg( 0 ) ) );
    file.replace( own.arg( 0 ), QStringLiteral("<!-- <lookAssistManualEdit>1</lookAssistManualEdit> -->") + own.arg( 0 ) );
    back = openedFromSession( file );
    ASSERT_FALSE( look_assist_lifecycle::keepsEditedGrade( back ) );

    // Spaces around the value do not matter. Another text is no decision, so the values decide.
    file = sessionClipXml( equal );
    file.replace( own.arg( 1 ), own.arg( QStringLiteral(" 1 ") ) );
    back = openedFromSession( file );
    ASSERT_TRUE( look_assist_lifecycle::keepsEditedGrade( back ) );
    for( const char *text : { "", "yes", "4" } )
    {
        file = sessionClipXml( graded );
        file.replace( own.arg( 0 ), own.arg( QString::fromLatin1( text ) ) );
        back = openedFromSession( file );
        ASSERT_TRUE( look_assist_lifecycle::keepsEditedGrade( back ) );
        ASSERT_TRUE( back.lookAssistGradeLanded() );
    }
}

TEST(LookAssistScene, ANewBaselineClearsTheMarkAndAnExportCloneTakesItOver)
{
    ReceiptSettings r = receiptWithBaseline( true, true );
    ASSERT_EQ( 0, r.lookAssistManualEdit() );
    r.setExposure( 90 );
    r.setLookAssistManualEdit( 1 );
    for( const bool frozen : { false, true } )
    {
        ReceiptSettings clone;
        clone.setExposure( r.exposure() );
        export_receipt::copyLookAssistAndRawLevelsForExport( &clone, &r, frozen );
        ASSERT_EQ( frozen, clone.isExportSnapshot() );
        ASSERT_TRUE( look_assist_lifecycle::keepsEditedGrade( clone ) );
        ASSERT_EQ( !frozen, export_receipt::shouldRunLookAssistInSetSliders( true, &clone ) );
        ASSERT_TRUE( clone.lookAssistGradeLanded() );   // so the export names the look that the window names
        ASSERT_FALSE( clone.lookAssistFellBack() );
        ReceiptSettings fallback = r, fallbackClone;
        fallback.setLookAssistFellBack( true );
        export_receipt::copyLookAssistAndRawLevelsForExport( &fallbackClone, &fallback, frozen );
        ASSERT_TRUE( fallbackClone.lookAssistFellBack() );   // or the baseline that it shows
        ReceiptSettings early = r, earlyClone, untouched = r, untouchedClone;
        early.setLookAssistGradeLanded( false );
        export_receipt::copyLookAssistAndRawLevelsForExport( &earlyClone, &early, frozen );
        ASSERT_FALSE( earlyClone.lookAssistGradeLanded() );
        untouched.setLookAssistManualEdit( 0 );
        export_receipt::copyLookAssistAndRawLevelsForExport( &untouchedClone, &untouched, frozen );
        ASSERT_FALSE( untouchedClone.lookAssistGradeLanded() );   // that clone is graded again, as before
    }
    look_assist_lifecycle::baselineCaptured( r );
    ASSERT_EQ( 0, r.lookAssistManualEdit() );
    ASSERT_FALSE( look_assist_lifecycle::keepsEditedGrade( r ) );
    ASSERT_EQ( 0, ReceiptSettings().lookAssistManualEdit() );
}

// The reader of batch does not know the element, like every older version of the window.
TEST(LookAssistScene, AReaderThatDoesNotKnowTheMarkReadsTheSameValues)
{
    ReceiptSettings r = receiptWithBaseline( true, true );
    r.setExposure( 90 );
    r.setLookAssistManualEdit( 1 );
    const QString with = sessionClipXml( r );
    const QString without = sessionClipXml( r, false );
    ASSERT_TRUE( with != without );
    ReceiptSettings a = readByLoader( with );
    ReceiptSettings b = readByLoader( without );
    ASSERT_TRUE( sessionClipXml( a, false ) == sessionClipXml( b, false ) );
    ASSERT_TRUE( sessionClipXml( a, false ) == without );
    ASSERT_EQ( b.lookAssistManualEdit(), a.lookAssistManualEdit() );
}

TEST(LookAssistScene, OnlyTheControlsOfAGradeMakeItTheUsers)
{
    const QString src = readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") );
    for( const EditedGradeControl &c : editedGradeControls() )
    {
        ASSERT_TRUE( look_assist_lifecycle::isGradeControl( c.name ) );
        // and that is the name that the window gives it
        ASSERT_TRUE( src.contains( QStringLiteral("invalidateLookAssistAsyncOnManualEdit( \"%1\" );").arg( QString::fromLatin1( c.name ) ) ) );
    }
    ASSERT_FALSE( look_assist_lifecycle::isGradeControl( "raw_black" ) );
    ASSERT_FALSE( look_assist_lifecycle::isGradeControl( "raw_white" ) );
    ASSERT_FALSE( look_assist_lifecycle::isGradeControl( nullptr ) );
}

// Read only, because the window cannot be run here. Every rule that is missing is named.
TEST(LookAssistScene, TheWindowAsksWhetherAGradeWasEdited)
{
    QString src = readRepoFile( QStringLiteral("platform/qt/MainWindow.cpp") );
    src.remove( QRegularExpression( QStringLiteral("//[^\\n]*") ) );
    src = src.simplified();
    const auto body = [&]( const char *from, const char *to ) {
        const int begin = src.indexOf( QString::fromLatin1( from ) );
        const int end = src.indexOf( QString::fromLatin1( to ), begin + 1 );
        return begin > 0 && end > begin ? src.mid( begin, end - begin ) : QString();
    };
    // The steps that the window calls. The rows above and the pipeline test KeptGradeSteps run them.
    QString steps = readRepoFile( QStringLiteral("platform/qt/KeptGradeSteps.h") );
    steps.remove( QRegularExpression( QStringLiteral("//[^\\n]*") ) );
    steps = steps.simplified();
    QStringList missing;
    const auto rule = [&]( const char *name, bool holds ) { if( !holds ) missing << QString::fromLatin1( name ); };
    // Every text is there, each after the one before it.
    const auto inOrder = []( const QString &text, const std::vector<const char *> &parts ) {
        int at = 0;
        for( const char *part : parts )
        {
            at = text.indexOf( QString::fromLatin1( part ), at );
            if( at < 0 ) return false;
            at += static_cast<int>( qstrlen( part ) );
        }
        return true;
    };

    const QString set = body( "void MainWindow::setSliders(ReceiptSettings *receipt, bool paste)", "void MainWindow::captureLookAssistBaseline(" );
    rule( "setSliders asks before the defer and before the restore", inOrder( set, {
        "= kept_grade::sliderLook( m_fileLoaded, receipt, activeReceiptAtLoad );", "const bool keepEdited = sliderLook.keep;",
        "const bool deferLookAssistUntilBaselineFrame = sliderLook.onFrame;",
        "if( keepEdited ) keepEditedLookGrade( receipt ); else if( export_receipt::shouldRunLookAssistInSetSliders( m_fileLoaded, receipt ) ) { if( receipt->lookAssistBaselineValid() ) { restoreLookAssistBaseline( receipt ); }" } ) );
    rule( "setSliders forgets the kept receipt once it is not skipped", inOrder( set, {
        "if( m_slidersDetachedFromReceipt )", "return;", "m_setSliders = true; m_keptEditedGradeReceipt = nullptr;", "keepEditedLookGrade( receipt );" } ) );

    rule( "the frame that a grade waited for asks the marker, and only a finished analysis is landed", inOrder( set, {
        "kept_grade::gradeOnFrame( m_lookAssistApplied, [this]() { return ACTIVE_RECEIPT; },",
        "applyLookAssistFromFrameReady( ACTIVE_RECEIPT, analysisFrame ); return !m_lastLookAssistFrameReadyAborted; }",
        "syncLookAssistDerivedUiToReceipt( ACTIVE_RECEIPT ); setReceipt( ACTIVE_RECEIPT ); requestFrameRefresh( true, \"look-assist-baseline-frame-ready\" ); } );" } ) );

    const QString open = body( "void MainWindow::openSession(QString fileNameSession)", "void MainWindow::saveSession(QString fileName)" );
    rule( "openSession resolves between the read and the sliders", inOrder( open, {
        "readXmlElementsFromFile( &Rxml, SESSION_LAST_CLIP, versionMasxml );",
        "look_assist_lifecycle::resolveSessionManualEdit( *SESSION_LAST_CLIP );", "setSliders( SESSION_LAST_CLIP, false );" } ) );
    rule( "openSession knows again that a grade fell back, before the sliders", inOrder( open, {
        "look_assist_lifecycle::resolveSessionManualEdit( *SESSION_LAST_CLIP );", "setSliders( SESSION_LAST_CLIP, false );" } ) );
    rule( "that a grade fell back is known in one place, the receipt",
        !src.contains( QStringLiteral("SafetyFallbackReceipts") ) && src.count( QStringLiteral("->setLookAssistFellBack( true );") ) == 3
        && !readRepoFile( QStringLiteral("platform/qt/MainWindow.h") ).contains( QStringLiteral("SafetyFallbackReceipts") ) );
    rule( "openSession owes a kept grade its first icon, and draws the ordinary one for every other clip", open.contains( QStringLiteral(
        "if( plan.takeThumbnail && look_assist_lifecycle::keepsEditedGrade( *SESSION_LAST_CLIP ) ) "
        "{ m_owedKeptIcon.visit = automatedLookTarget(); drawOwedKeptIcon(); } "
        "else if( plan.takeThumbnail ) previewPicture( SESSION_CLIP_COUNT - 1 );") )
        && open.count( QStringLiteral("previewPicture(") ) == 1 );
    const QString picture = body( "kept_grade::IconDraw MainWindow::previewPicture(", "int MainWindow::activeIconFrame() const" );
    rule( "the icon of a kept Dynamic grade has the values of its frame", inOrder( picture, {
        "= keptRule && row >= 0 && row < SESSION_CLIP_COUNT ? GET_RECEIPT( row ) : nullptr;",
        "= kept_grade::drawIcon( m_pMlvObject, kept, keepRawFix, safeFrame, downscaled_factor, QThread::idealThreadCount(), m_pRawImage );" } )
        && inOrder( steps, {
        "inline int drawIcon(", "keepRawFix ? processingCloneForAnalysis( video->processing ) : nullptr;", "if( !clone ) { if( kept ) return 0;",
        "if( kept && kept->lookAssistDynamic() && !export_receipt::isLookAssistDisabledByEnv() && lookassist::LookAssistKeyframeCurve::parse( kept->lookAssistKeyframes(), &own ) && own.isDynamic() )",
        "own.evaluate( frame );", "processingSetExposureStops( clone, receipt_grade::exposureStops( key.exposure ) );",
        "processingSetWhiteBalance( clone, key.temperature, receipt_grade::tint( key.tint ) );",
        "const int drawn = get_area_average_downscale_thumnail_with_processing(", "return drawn;" } ) );
    rule( "a kept icon of a frame that could not be decoded is not shown and does not count as graded", inOrder( picture, {
        "const int drawn = kept_grade::drawIcon(", "m_pMlvObject->processing->gradient_enable = gren;",
        "const kept_grade::IconDraw result = kept_grade::iconDrawn( kept != nullptr, drawn, "
        "mlvFrameIsKnownBad( m_pMlvObject, static_cast<uint64_t>( safeFrame ) ) != 0, [&]() { QImage img( m_pRawImage,",
        "if( kept && pic.isNull() ) return false;", "Qt::DecorationRole );",
        "return true; }, [this, row]() { m_preGradedThumbnailClips.insert( reinterpret_cast<quintptr>( GET_CLIP( row ) ) ); } ); "
        "setPreviewMode(); return result; }" } )
        && picture.count( QStringLiteral("m_preGradedThumbnailClips") ) == 1 && picture.count( QStringLiteral("return ") ) == 3 );
    rule( "no other reader resolves",src.count( QStringLiteral("resolveSessionManualEdit(") ) == 1 );
    const QString save = body( "void MainWindow::saveSession(QString fileName)", "void MainWindow::resetReceiptWithDefault(" );
    rule( "saveSession writes the mark after the shared writer", save.contains( QStringLiteral(
        "writeXmlElementsToFile( &xmlWriter, &saved ); if( saved.lookAssistEnabled() && saved.lookAssistBaselineValid() ) "
        "xmlWriter.writeTextElement( \"lookAssistManualEdit\", look_assist_lifecycle::sessionManualEdit( saved ) ); xmlWriter.writeEndElement();") ) );
    const QString read = body( "void MainWindow::readXmlElementsFromFile(", "QByteArray MainWindow::lookAssistSamplerReceiptXml(" );
    rule( "the reader does not know the mark until the element says it", inOrder( read, {
        "receipt->setLookAssistManualEdit( -1 );", "while(",
        "Rxml->isStartElement() && Rxml->namespaceUri().isEmpty() && Rxml->name() == QString( \"lookAssistManualEdit\" ) ) {",
        "receipt->setLookAssistManualEdit( look_assist_lifecycle::sessionManualEditValue( Rxml->readElementText() ) );" } ) );
    rule( "a receipt file is a template", src.contains( QStringLiteral("*receipt = loaded; receipt->setLookAssistManualEdit( 0 );") )
        && src.contains( QStringLiteral("imported.setLookAssistManualEdit( 0 ); *m_pReceiptClipboard = imported;") ) );

    const QString mark = body( "bool MainWindow::markLookAssistManualEdit(", "void MainWindow::invalidateLookAssistAsyncOnManualEdit(" );
    rule( "only a change by hand on the loaded clip marks", inOrder( mark, {
        "if( m_setSliders || m_lookAssistProgrammaticSliderUpdateDepth > 0 ) return false;", "!m_fileLoaded", "!ACTIVE_RECEIPT ) return false;",
        "if( !look_assist_lifecycle::isGradeControl( control ) || !ACTIVE_RECEIPT->lookAssistEnabled() || !receiptOwnedByLoadedClip( ", "return false;",
        "ACTIVE_RECEIPT->setLookAssistManualEdit( 1 ); return true;" } ) && src.count( QStringLiteral("setLookAssistManualEdit( 1 )") ) == 1 );
    const QString edit = body( "void MainWindow::invalidateLookAssistAsyncOnManualEdit(", "void MainWindow::markManualRawLevelsUserOwned(" );
    rule( "a slider edit marks after its guards", inOrder( edit, {
        "if( m_setSliders || m_lookAssistProgrammaticSliderUpdateDepth > 0 ) return;", "!ACTIVE_RECEIPT ) return;",
        "markLookAssistManualEdit( control );", "shouldInvalidateAsyncOnManualEdit(" } ) );
    rule( "a chroma smoothing edit marks, and stops a grade that has not landed", src.contains( QStringLiteral(
        "void MainWindow::toolButtonChromaSmoothChanged( void ) { if( markLookAssistManualEdit( \"chroma_smooth\" ) && !ACTIVE_RECEIPT->lookAssistGradeLanded() ) "
        "invalidateLookAssistAsyncOnManualEdit( \"chroma_smooth\" ); if( m_fileLoaded") ) );
    rule( "a new thumbnail grade never replaces a kept one", src.contains( QStringLiteral(
        "clipReceipt->lookAssistGradeLanded() || look_assist_lifecycle::keepsEditedGrade( *clipReceipt ) ) { return; }") )
        && src.contains( QStringLiteral("if( targetReceipt->lookAssistGradeLanded() || look_assist_lifecycle::keepsEditedGrade( *targetReceipt ) ) return;") ) );

    const QString capture = body( "void MainWindow::captureLookAssistBaseline(", "void MainWindow::restoreLookAssistBaseline(" );
    rule( "a new baseline forgets the kept receipt", capture.contains( QStringLiteral("m_keptEditedGradeReceipt = nullptr;") ) );
    const QString restore = body( "void MainWindow::restoreLookAssistBaseline(", "void MainWindow::restoreLookAssistBaselineGradationCurve(" );
    rule( "a restored baseline clears the mark", restore.contains( QStringLiteral("receipt->setLookAssistManualEdit( 0 );") )
                                              && restore.contains( QStringLiteral("m_keptEditedGradeReceipt = nullptr;") ) );
    const QString paste = body( "void MainWindow::replaceReceipt(", "int MainWindow::showFileInEditor(" );
    rule( "the look of another receipt clears the mark", inOrder( paste, {
        "if( paste && cdui->checkBoxRawCorrectEnable->isChecked() ) { receiptTarget->setLookAssistEnabled(",
        "kept_grade::takePastedLook( receiptTarget, receiptSource, m_lookAssistApplied );",
        "if( look_assist_lifecycle::shouldCopyClipLocalBaselineOnPaste( receiptTarget, receiptSource, m_pReceiptClipboard ) ) {" } )
        && inOrder( steps, { "inline void takePastedLook(", "if( target != source ) target->setLookAssistManualEdit( 0 );", "applied.clearIf( target );",
                             "target->setLookAssistFlavor(" } )
        && paste.count( QStringLiteral("anualEdit(") ) == 0 && steps.count( QStringLiteral("anualEdit(") ) == 1 );
    // Keeping marks the receipt as analysed, so whatever asks for another grade on it takes that mark back first.
    rule( "every other grade that the user asks for forgets the analysis of the kept one",
        inOrder( body( "void MainWindow::on_actionResetReceipt_triggered()", "void MainWindow::on_actionCopyRecept_triggered()" ),
                 { "m_lookAssistApplied.clearIf( ACTIVE_RECEIPT );", "setSliders( ACTIVE_RECEIPT, false );" } )
        && inOrder( body( "void MainWindow::on_comboBoxLookAssistFlavor_currentIndexChanged(", "void MainWindow::on_comboBoxLookAssistFlavor_activated(" ),
                    { "if( m_lookAssistApplied.flavorChanged( ACTIVE_RECEIPT, ", "on_checkBoxLookAssistEnable_clicked( true );" } )
        && body( "void MainWindow::on_checkBoxLookAssistEnable_clicked(", "void MainWindow::on_checkBoxLookAssistDynamic_clicked(" )
               .contains( QStringLiteral("m_lookAssistApplied.clearIf( ACTIVE_RECEIPT );") )
        && inOrder( body( "void MainWindow::on_checkBoxLookAssistDynamic_clicked(", "void MainWindow::on_checkBoxLutEnable_clicked(" ),
                    { "m_lookAssistApplied.flavorChanged( ACTIVE_RECEIPT, true );", "on_checkBoxLookAssistEnable_clicked( true );" } )
        && inOrder( body( "void MainWindow::on_spinBoxCutIn_valueChanged(", "void MainWindow::on_spinBoxCutOut_valueChanged(" ),
                    { "m_lookAssistApplied.clearIf( ACTIVE_RECEIPT );", "on_checkBoxLookAssistEnable_clicked( true );" } ) );
    rule( "a paste of single values leaves the look under a kept grade", inOrder( paste, {
        "kept_grade::takePastedLook( receiptTarget,",
        "const bool pasteUnderGrade = paste && !look_assist_lifecycle::keepsEditedGrade( *receiptTarget );",
        "receiptTarget->setLookAssistGradeLanded( export_receipt::lookAssistGradeLandedAfterPaste( receiptTarget->lookAssistGradeLanded(), "
        "receiptSource->lookAssistGradeLanded(), receiptTarget == receiptSource, pasteUnderGrade, lookAssistPasteMask ) );",
        "if( pasteUnderGrade ) receiptTarget->setLookAssistFellBack( false );", "m_lookAssistAnalysisCache.invalidateReceipt( receiptTarget );" } )
        && paste.count( QStringLiteral("FellBack") ) == 1 );
    rule( "a pasted exposure or white balance moves the saved curve of a kept grade", inOrder( paste, {
        "ReceiptSettings beforePaste = *receiptTarget;", "receiptTarget->setExposure( receiptSource->exposure() );",
        "kept_grade::takePastedLook( receiptTarget,", "if( paste ) export_receipt::moveKeptCurveWithPaste( receiptTarget, beforePaste );",
        "const bool pasteUnderGrade = " } ) );
    // The eyedropper calls both handlers itself, also when it found no neutral patch and nothing changed.
    const QString temperature = body( "void MainWindow::on_horizontalSliderTemperature_valueChanged(int position)", "void MainWindow::on_horizontalSliderTint_valueChanged(" );
    const QString tint = body( "void MainWindow::on_horizontalSliderTint_valueChanged(int position)", "void MainWindow::on_horizontalSliderClarity_valueChanged(" );
    rule( "a white balance that did not change is no edit",
        temperature.contains( QStringLiteral("{ const int dTemp = position - m_lastSliderTemperatureValue; if( dTemp != 0 ) invalidateLookAssistAsyncOnManualEdit( \"temperature\" ); m_lastSliderTemperatureValue = position;") )
        && tint.contains( QStringLiteral("{ const int dTint = position - m_lastSliderTintValue; if( dTint != 0 ) invalidateLookAssistAsyncOnManualEdit( \"tint\" ); m_lastSliderTintValue = position;") ) );
    // No grade lands for a kept receipt, so nothing else draws its icon with the edit.
    const QString icon = body( "void MainWindow::refreshKeptGradeThumbnail()", "void MainWindow::enqueueSessionThumbnailLookAssist(" );
    rule( "a clip that is shown owes its icon to that visit", icon.contains( QStringLiteral(
        "void MainWindow::refreshKeptGradeThumbnail() { "
        "if( keptGradeIsActive() ) m_owedKeptIcon.visit = automatedLookTarget(); drawOwedKeptIcon(); }") ) );
    rule( "the icon that is owed to the visit is drawn on an idle core, whatever the modes are, and left to a grade that is coming", icon.contains( QStringLiteral(
        "{ kept_grade::owedIcon( m_owedKeptIcon, automatedLookTarget(), "
        "[this]() { return !ui->actionPlay->isChecked() && !kept_grade::gradeIsComing( *ACTIVE_RECEIPT, "
        "( m_lookAssistApplied.isApplied( ACTIVE_RECEIPT ) && m_lookAssistAsyncTarget != ACTIVE_RECEIPT ) "
        "|| kept_grade::analysisEnded( m_owedKeptIcon, m_lookAssistDeferredGeneration, "
        "m_lookAssistPump.sessionOpen() || m_lookAssistAsyncTarget == ACTIVE_RECEIPT ) ) && keptIconMayBeDrawn(); }, "
        "[this]() { return refreshActiveClipLookAssistThumbnail( ACTIVE_RECEIPT ); }, "
        "[this]() { return mlvFrameIsKnownBad( m_pMlvObject, static_cast<uint64_t>( activeIconFrame() ) ) != 0; }, "
        "[this]() { if( m_keptIconAskedAgain ) return; m_keptIconAskedAgain = true; "
        "QTimer::singleShot( 250, this, [this]() { m_keptIconAskedAgain = false; if( m_owedKeptIcon.waits && loadedClipIsRow( SESSION_ACTIVE_CLIP_ROW ) ) drawOwedKeptIcon(); } ); } ); }") ) );
    rule( "the draw of the active icon says what came of it", src.contains( QStringLiteral(
        "return kept_grade::activeIcon( m_owedKeptIcon, automatedLookTarget(), look_assist_lifecycle::keepsEditedGrade( *targetReceipt ), "
        "[this]( bool keptRule ) { return previewPicture( SESSION_ACTIVE_CLIP_ROW, activeIconFrame(), true, keptRule ); } ); }") )
        && src.count( QStringLiteral("return IconDraw::Failed;") ) == 3 );
    const QString idle = body( "bool MainWindow::keptIconMayBeDrawn()", "void MainWindow::refreshKeptGradeThumbnail()" );
    rule( "it asks for the start of the next clip, an automatic start, the workers, the preparation and the renderer", inOrder( idle, {
        "return kept_grade::iconMayBeDrawn( m_nextClipAdmission, currentLookTimer().isValid(), m_lookAssistWorkersInFlight.load( std::memory_order_acquire ), [this]()",
        "return kept_grade::clipIsIdle( m_playbackPrepMutex, m_playbackPrepInFlight, m_playbackPrepPendingValid, [this]()",
        "m_pRenderThread->isIdleNoWaitWithWarms( &warmQueued ) && !warmQueued" } )
        && inOrder( steps, { "inline bool clipIsIdle(", "std::unique_lock<std::mutex> lk( prepMutex, std::try_to_lock );",
        "if( !lk.owns_lock() || prep.inFlightLocked() || prepPending ) return false;", "return rendererIdle();" } ) );
    for( const QString &text : { icon, idle, steps } )
        for( const char *waits : { "drain", "waitFor", "msleep", "->lock()", "lock_guard", "processEvents" } )
            rule( "it waits for nothing", !text.isEmpty() && !text.contains( QString::fromLatin1( waits ) ) );
    // A kept grade has no diagnostics, because nothing was analysed. Automation that asks for them must not grade it again.
    rule( "a kept grade is active only on the active row", src.contains( QStringLiteral(
        "bool MainWindow::keptGradeIsActive() const { return SESSION_CLIP_COUNT > 0 && SESSION_ACTIVE_CLIP_ROW >= 0 && ACTIVE_RECEIPT "
        "&& m_keptEditedGradeReceipt == ACTIVE_RECEIPT; }") ) );
    const QString wait = body( "bool MainWindow::waitForAutomatedLookAssist(", "int MainWindow::runGuiPlaybackSmoke(" );
    rule( "the smoke does not grade a kept grade again", wait.contains( QStringLiteral(
        "if( refreshDiagnostics && !keptGradeIsActive() && !initial.failed && !m_lastLookAssistDiagnosticsValid && !initial.busy") ) );
    rule( "the smoke plays a kept grade without diagnostics", src.contains( QStringLiteral(
        "!smokeTarget.matches( automatedLookTarget() ) || ( !m_lastLookAssistDiagnosticsValid && !keptGradeIsActive() ) )") ) );
    rule( "the profile run does not wait for the diagnostics of a kept grade",
        src.contains( QStringLiteral("&& !keptGradeIsActive() && !m_lastLookAssistDiagnosticsValid && playback_frame_range::lookAssistSettleNeedsOwnPlay(") )
        && src.contains( QStringLiteral("&& !m_lastLookAssistDiagnosticsValid && !keptGradeIsActive() ) { if( !profileReady(") )
        && src.contains( QStringLiteral("|| m_lastLookAssistDiagnosticsValid || keptGradeIsActive();") ) );
    rule( "both reports of a run name the look of a kept grade", src.contains( QStringLiteral(
        "QString MainWindow::lookFlavorForReport() const { const bool shown = keptGradeIsActive() "
        "? ACTIVE_RECEIPT->lookAssistGradeLanded() && !ACTIVE_RECEIPT->lookAssistFellBack() "
        ": m_lastLookAssistDiagnosticsValid && !m_lastLookAssistSafetyFallback; "
        "return shown && !m_lookAssistFlavorOutcome.appliedName().isEmpty() ? m_lookAssistFlavorOutcome.appliedName() : QStringLiteral(\"none\"); }") )
        && src.contains( QStringLiteral("identity.lookAssistFlavor = lookFlavorForReport();") )
        && src.contains( QStringLiteral(".arg( gpuPreviewProcessingRejectReason ) .arg( lookFlavorForReport() ) );") ) );
    const QString next = body( "bool MainWindow::nextClipLookMayBecomeReady()", "bool MainWindow::hasNextVisibleClipInSession(" );
    rule( "Auto Next does not wait for a kept grade that cannot become ready", inOrder( next, {
        "const auto look = automatedLookState(); return !look.ready() && !( look.failed && keptGradeIsActive() ) && m_nextClipAdmission.remainingMs() > 0; }",
        "void MainWindow::scheduleAutoPlayNextClip( void )", "if( nextClipLookMayBecomeReady() )",
        "scheduleAutoPlayNextSafetyTimeout( pendingReceipt, ticket );", "maybeResumeAutoPlayNextAfterLookAssist( pendingReceipt );" } ) );
    rule( "a switch, one that failed, a refused import, a rename, a paste and the end of an export ask for it",
        src.contains( QStringLiteral("if( plan.reopenOld ) showFileInEditor( oldActive ); if( plan.oweKeptIcon ) drawOwedKeptIcon(); return 1;") )
        && src.contains( QStringLiteral(
            "const RefusedImportPlan plan = refusedImportPlan( ret, loadedClipIsRow( previousRow ) ); "
            "if( plan.detachSliders ) m_slidersDetachedFromReceipt = true; if( plan.oweKeptIcon ) drawOwedKeptIcon(); "
            "if( m_slidersDetachedFromReceipt && SESSION_CLIP_COUNT > 0 ) retryClipReopenAfterPrepAbort( SESSION_ACTIVE_CLIP_ROW );") )
        && src.contains( QStringLiteral("setSliders( GET_RECEIPT( row ), false ); refreshKeptGradeThumbnail();") )
        && src.contains( QStringLiteral("if( !clipOpenAbortedForPrep( reopenResult ) ) { setSliders( ACTIVE_RECEIPT, false ); refreshKeptGradeThumbnail(); }") )
        && src.contains( QStringLiteral("setSliders( GET_RECEIPT(row), true ); refreshKeptGradeThumbnail();") )
        && src.contains( QStringLiteral("SET_ACTIVE_CLIP_IDX( m_lastClipBeforeExport ); if( !reopenResult ) refreshKeptGradeThumbnail();") )
        && src.count( QStringLiteral("refreshKeptGradeThumbnail();") ) == 4 && src.count( QStringLiteral("drawOwedKeptIcon();") ) == 7 );
    const QString reset = body( "void MainWindow::on_actionResetReceipt_triggered()", "void MainWindow::on_actionCopyRecept_triggered()" );
    rule( "Reset Receipt clears the mark", inOrder( reset, {
        "ACTIVE_RECEIPT->setLookAssistManualEdit( 0 );", "setSliders( ACTIVE_RECEIPT, false );" } ) );

    const QString look = body( "look_assist_lifecycle::AutomatedLook MainWindow::automatedLookState()", "bool MainWindow::automatedLookBudgetAvailable(" );
    rule( "a kept grade is ready, landed or not", look.contains( QStringLiteral(
        "look.gradeLanded = receipt->lookAssistGradeLanded() || m_keptEditedGradeReceipt == receipt;") ) );
    const QString keep = body( "void MainWindow::keepEditedLookGrade(", "QString MainWindow::applyLookAssistFilmGrade(" );
    rule( "only a grade that landed is called one, and a fallback stays a fallback", keep.contains( QStringLiteral(
        "if( receipt->lookAssistGradeLanded() ) m_lookAssistFlavorOutcome.landed( receipt, flavor, receipt->lookAssistFellBack() ); "
        "else m_lookAssistFlavorOutcome.baselineRestored( receipt ); m_lookAssistApplied.markApplied( receipt );") )
        && !keep.contains( QStringLiteral("setLookAssistGradeLanded(") ) );
    rule( "the frame that another clip was measured on is not used for a kept grade",
        keep.contains( QStringLiteral("m_lastLookAssistAnalysisFrame = -1;") ) );
    rule( "a kept grade needs no measured curve, unless its own lies outside the clip or the cut", inOrder( look, {
        "if( m_keptEditedGradeReceipt != receipt ) return false;",
        "if( !lookassist::LookAssistKeyframeCurve::parse( receipt->lookAssistKeyframes(), &own ) ) return true;",
        "playback_frame_range::engineCutRangeForPlay( ui->spinBoxCutIn->value(), ui->spinBoxCutOut->value(), frames, !f3CutRangeRepairDisabledByEnvironment() );",
        "return look_assist_lifecycle::keptCurveServesCut( own, frames, cut.cutIn - 1, cut.cutOut - 1 );",
        "look.needsCurve = receipt->lookAssistDynamic() && getMlvFrames( m_pMlvObject ) > 1 && !keptComplete();",
        "look.gradeChanged = !look.curveApplied && ( m_keptEditedGradeReceipt == receipt || ( m_activeDynamicLookReceipt == receipt && ",
        "look.setDynamicWork(" } ) );
    const QString click = body( "void MainWindow::on_checkBoxLookAssistDynamic_clicked(", "void MainWindow::on_checkBoxLutEnable_clicked(" );
    rule( "a click on Dynamic ends that", click.contains( QStringLiteral(
        "ACTIVE_RECEIPT->setLookAssistDynamic( checked ); m_keptEditedGradeReceipt = nullptr;") ) );
    const char *const later = "QTimer::singleShot( 0, this, [this]() { if( loadedClipIsRow( SESSION_ACTIVE_CLIP_ROW ) ) drawOwedKeptIcon(); } );";
    rule( "a click on Dynamic asks for the owed icon once the click is done, on and off", inOrder( click, {
        "const auto change = [this, checked]() {", "ACTIVE_RECEIPT->setLookAssistDynamic( checked );", later, "if( checked ) return;" } ) );
    rule( "a click on Look Assist, or a new flavor, asks for it too, on and off", inOrder(
        body( "void MainWindow::on_checkBoxLookAssistEnable_clicked(", "void MainWindow::on_checkBoxLookAssistDynamic_clicked(" ), {
        "ACTIVE_RECEIPT->setLookAssistEnabled( checked );", "++m_lookAssistDeferredGeneration;", later, "if( checked ) {" } ) );
    rule( "an analysis counts as started once nothing has put it off", inOrder(
        body( "void MainWindow::applyLookAssistFromFrameReady(", "void MainWindow::applyLookAssistToReceipt(" ), {
        "recordSuppressedLookAssistResume(", "return; }", "scheduleLookAssistAfterPlay(", "return; }",
        "m_owedKeptIcon.tried = m_lookAssistDeferredGeneration;", "captureBaselineAdmission();" } ) );
    const QString queue = body( "bool MainWindow::addClipToExportQueue(", "kept_grade::IconDraw MainWindow::previewPicture(" );
    rule( "a kept grade with its own curve is exported with it", queue.contains( QStringLiteral(
        "*rowReceipt, !lookassist::canonicalizeLookAssistKeyframes( rowReceipt->lookAssistKeyframes() ).isEmpty(),") ) );
    rule( "a kept grade without a curve is exported with fixed values", queue.contains( QStringLiteral(
        "rowReceipt == ACTIVE_RECEIPT && m_keptEditedGradeReceipt != rowReceipt "
        "&& ( m_dynamicPendingTrimReceipt == rowReceipt || isDynamicAutoCalibrationWaitActive() ) ) ) receipt->setLookAssistDynamic( false );") ) );
    rule( "a pending trim is not added to an edited grade", inOrder( queue, {
        "m_dynamicPendingTrimReceipt == rowReceipt && !look_assist_lifecycle::keepsEditedGrade( *rowReceipt ) )", "m_exportPendingDynamicTrims.insert(" } ) );
    ASSERT_EQ( std::string(), missing.join( QStringLiteral("; ") ).toStdString() );

    // An edit in the running visit keeps the gate of a measured curve.
    ASSERT_FALSE( look.contains( QStringLiteral("keepsEditedGrade") ) );
    // The shared writer also makes the .marxml export and the grade that a sample is bound to.
    const QString write = body( "void MainWindow::writeXmlElementsToFile(", "void MainWindow::deleteSession()" );
    ASSERT_TRUE( write.contains( QStringLiteral("lookAssistBaselineValid") ) && !write.contains( QStringLiteral("anualEdit") ) );
    // Keeping changes no control and starts nothing.
    for( const char *never : { "setValue(", "setToolButton", "requestFrameRefresh(", "applyLookAssist", "QTimer", "startDynamic", "drain" } )
        ASSERT_FALSE( keep.contains( QString::fromLatin1( never ) ) );
}
