// LOOK-ASSIST-REOPEN-KEEPS-MANUAL-EDIT-1 r14: a kept grade (one that the user edited) after its session is opened again, on the
// tracked tiny dual-ISO clip.
//  (a) A look with the RAW mask is pasted onto it: once the frame is ready, the new analysis runs and its grade is on the picture.
//  (b) The renderer is busy while the session is opened: no ordinary icon takes the place of the graded one, and the graded one
//      arrives when the busy state has ended.
//  (c) The clip is idle, but the first draw of the owed icon fails: the graded one arrives without another action, and is counted once.
//  (d) Dynamic is switched off while the icon is owed: it still comes, and shows the edited sliders.
// The steps are the ones that MainWindow.cpp calls (KeptGradeSteps.h), over the real receipt reader, marker, analysis, processing and
// thumbnail code. The window itself cannot be linked here. In its place this file has the reader of the mark, the mark that
// keepEditedLookGrade sets, the headless analysis instead of the window's own, and the moment at which the clip is shown.
#include "../common/minitest.h"
#include "../common/repo_paths.h"
#include "mlv_pipeline_fixture.h"

#include "../../platform/qt/KeptGradeSteps.h"
#include "../../platform/qt/PlaybackPrepInFlightGate.h"
#include "../../platform/qt/ResizeStillDrawingWait.h"
#include "../../src/batch/ReceiptApplier.h"
#include "../../src/batch/ReceiptLoader.h"

#include <QFile>
#include <QMutex>
#include <QTemporaryDir>
#include <QXmlStreamReader>

#include <cstdint>
#include <functional>
#include <mutex>
#include <vector>

namespace
{

bool openTiny( MlvPipelineFixture &fixture, const ReceiptSettings &receipt )
{
    QString error;
    if( !fixture.openClipFile( repo_file_path( QStringLiteral("tests/fixtures/clips/tiny_dual_iso.mlv") ), &error ) ) return false;
    fixture.receipt() = receipt;
    return fixture.applyReceipt( &error );
}

std::vector<uint8_t> shownFrame( MlvPipelineFixture &fixture )
{
    ReceiptApplier::applyLookAssistGradeToProcessing( &fixture.receipt(), fixture.processing() );
    resetMlvCache( fixture.video() );
    resetMlvCachedFrame( fixture.video() );
    return fixture.renderFrame8( 0 );
}

// The receipt goes into a session file and comes back as the window opens it.
bool openedAgain( ReceiptSettings r, ReceiptSettings *opened )
{
    QString xml = QStringLiteral("<receipt version=\"4\">\n");
    const auto add = [&]( const char *name, const QString &value ) {
        xml += QStringLiteral("<%1>%2</%1>\n").arg( QString::fromLatin1( name ), value );
    };
    const auto number = [&]( const char *name, int value ) { add( name, QString::number( value ) ); };
    number( "exposure", r.exposure() );
    number( "contrast", r.contrast() );
    number( "pivot", r.pivot() );
    number( "temperature", r.temperature() );
    number( "tint", r.tint() );
    number( "vibrance", r.vibrance() );
    number( "shadows", r.shadows() );
    number( "highlights", r.highlights() );
    number( "lookAssistEnabled", r.lookAssistEnabled() );
    add( "lookAssistFlavor", r.lookAssistFlavor() );
    if( r.lookAssistDynamic() ) number( "lookAssistDynamic", 1 );
    if( !r.lookAssistKeyframes().isEmpty() ) add( "lookAssistKeyframes", r.lookAssistKeyframes() );
    number( "lookAssistBaselineValid", r.lookAssistBaselineValid() );
    number( "lookAssistBaselineExposure", r.lookAssistBaselineExposure() );
    number( "lookAssistBaselineContrast", r.lookAssistBaselineContrast() );
    number( "lookAssistBaselinePivot", r.lookAssistBaselinePivot() );
    number( "lookAssistBaselineTemperature", r.lookAssistBaselineTemperature() );
    number( "lookAssistBaselineTint", r.lookAssistBaselineTint() );
    number( "lookAssistBaselineVibrance", r.lookAssistBaselineVibrance() );
    number( "lookAssistBaselineShadows", r.lookAssistBaselineShadows() );
    number( "lookAssistBaselineHighlights", r.lookAssistBaselineHighlights() );
    add( "lookAssistManualEdit", QString::fromLatin1( look_assist_lifecycle::sessionManualEdit( r ) ) );
    xml += QStringLiteral("</receipt>\n");

    QTemporaryDir dir;
    QFile file( dir.filePath( QStringLiteral("clip.marxml") ) );
    if( !dir.isValid() || !file.open( QIODevice::WriteOnly ) ) return false;
    file.write( xml.toUtf8() );
    file.close();
    QString error;
    if( !ReceiptLoader::loadFromFile( file.fileName(), opened, &error ) ) return false;
    opened->setLookAssistManualEdit( -1 );
    QXmlStreamReader reader( xml );
    while( !reader.atEnd() )
        if( reader.readNext() == QXmlStreamReader::StartElement && reader.name() == QStringLiteral("lookAssistManualEdit") )
            opened->setLookAssistManualEdit( look_assist_lifecycle::sessionManualEditValue( reader.readElementText() ) );
    opened->setLookAssistGradeLanded( opened->lookAssistEnabled() && opened->lookAssistBaselineValid() );
    look_assist_lifecycle::resolveSessionManualEdit( *opened );
    return !reader.hasError();
}

// setSliders on the clip on screen, then the frame that it may wait for.
struct ShownClip
{
    MlvPipelineFixture &clip;
    lookassist::LookAssistAppliedMarker applied;
    int analyses = 0;

    std::vector<uint8_t> show()
    {
        ReceiptSettings *const receipt = &clip.receipt();
        const kept_grade::SliderLook look = kept_grade::sliderLook( true, receipt, receipt );
        if( look.keep ) applied.markApplied( receipt );   // keepEditedLookGrade
        std::vector<uint8_t> frame = shownFrame( clip );
        if( !look.onFrame ) return frame;
        kept_grade::gradeOnFrame( applied, [&]() { return receipt; },
            [&]() { ++analyses; return ReceiptApplier::applyHeadlessLookAssist( receipt, clip.video(), clip.processing(), 0 ); },
            [&]() { receipt->setLookAssistGradeLanded( true ); frame = shownFrame( clip ); } );
        return frame;
    }
};

// The renderer as the window asks it: its mutex and the frame that it draws.
struct Renderer
{
    QMutex mutex;
    bool working = false;
    bool idle() { return resize_still_drawing_wait::probeIdleWithoutWaiting( mutex, [this]() { return !working; } ); }
};

const int kDownscale = 4;

// previewPicture without the window: an empty icon is one that nobody has drawn. The thumbnail code refuses a scale of 0.
std::vector<uint8_t> icon( MlvPipelineFixture &fixture, bool kept, int scale = kDownscale )
{
    mlvObject_t *const video = fixture.video();
    if( !kept ) video->llrawproc->fix_raw = 0;
    std::vector<uint8_t> picture( static_cast<size_t>( video->RAWI.xRes / kDownscale ) * ( video->RAWI.yRes / kDownscale ) * 3u );
    const ReceiptSettings *const receipt = kept ? &fixture.receipt() : nullptr;
    if( !kept_grade::drawIcon( video, receipt, kept, 0, scale, 1, picture.data() ) ) picture.clear();
    return picture;
}

// An edited Dynamic grade out of a session file. The slider is at 0 and the saved curve has 100 at the first frame, so an icon that
// leaves the curve out looks different.
ReceiptSettings openedDynamicEdit()
{
    ReceiptSettings edited;
    edited.setLookAssistEnabled( true );
    edited.setLookAssistFlavor( QStringLiteral("cinematic") );
    edited.setLookAssistDynamic( true );
    look_assist_lifecycle::baselineCaptured( edited );
    edited.setLookAssistGradeLanded( true );
    edited.setExposure( 0 );
    edited.setTemperature( 5400 );
    edited.setTint( 0 );
    edited.setLookAssistKeyframes( QStringLiteral("0:100:5400:0;40:60:5400:0") );
    edited.setLookAssistManualEdit( 1 );
    ReceiptSettings opened;
    ASSERT_TRUE( openedAgain( edited, &opened ) );
    ASSERT_TRUE( look_assist_lifecycle::keepsEditedGrade( opened ) );
    return opened;
}

// Its graded icon, made without a curve: the slider itself stands at the value of the first frame.
std::vector<uint8_t> gradedIconOf( const ReceiptSettings &opened )
{
    MlvPipelineFixture gradedClip;
    ReceiptSettings fixedValue = opened;
    fixedValue.setLookAssistDynamic( false );
    fixedValue.setLookAssistKeyframes( QString() );
    fixedValue.setExposure( 100 );
    ASSERT_TRUE( openTiny( gradedClip, fixedValue ) );
    shownFrame( gradedClip );
    processingSetWhiteBalance( gradedClip.processing(), 5400, 0.0 );
    const std::vector<uint8_t> graded = icon( gradedClip, true );
    ASSERT_FALSE( graded.empty() );
    return graded;
}

} // namespace

// (a)
TEST(KeptGradeSteps, ALookPastedOntoAReopenedKeptEditIsAnalysedAndApplied)
{
    // A grade lands, the user moves two sliders, and the session is saved and opened again.
    ReceiptSettings settings;
    settings.setLookAssistEnabled( true );
    settings.setLookAssistFlavor( QStringLiteral("classic") );
    MlvPipelineFixture first;
    ASSERT_TRUE( openTiny( first, settings ) );
    ASSERT_TRUE( ReceiptApplier::applyHeadlessLookAssist( &first.receipt(), first.video(), first.processing(), 0 ) );
    ReceiptSettings edited = first.receipt();
    edited.setLookAssistGradeLanded( true );
    edited.setExposure( edited.exposure() > 0 ? edited.exposure() - 90 : edited.exposure() + 90 );
    edited.setContrast( 77 );
    edited.setLookAssistManualEdit( 1 );
    ReceiptSettings opened;
    ASSERT_TRUE( openedAgain( edited, &opened ) );
    ASSERT_TRUE( look_assist_lifecycle::keepsEditedGrade( opened ) );

    MlvPipelineFixture reopened;
    ASSERT_TRUE( openTiny( reopened, opened ) );
    ShownClip window{ reopened };
    const std::vector<uint8_t> keptFrame = window.show();
    ASSERT_FALSE( keptFrame.empty() );
    ASSERT_EQ( 0, window.analyses );
    ASSERT_EQ( edited.exposure(), reopened.receipt().exposure() );
    ASSERT_EQ( 77, reopened.receipt().contrast() );

    // The look of another clip, which was graded there.
    ReceiptSettings copied;
    copied.setLookAssistEnabled( true );
    copied.setLookAssistFlavor( QStringLiteral("cinematic") );
    copied.setLookAssistBaselineValid( true );
    copied.setLookAssistGradeLanded( true );
    kept_grade::takePastedLook( &reopened.receipt(), &copied, window.applied );
    const std::vector<uint8_t> pastedFrame = window.show();
    ASSERT_EQ( 1, window.analyses );

    // What the same clip gets from that look when nothing was ever kept on it.
    MlvPipelineFixture plain;
    ASSERT_TRUE( openTiny( plain, opened ) );
    ASSERT_EQ( keptFrame.size(), shownFrame( plain ).size() );
    plain.receipt().setLookAssistManualEdit( 0 );
    plain.receipt().setLookAssistFlavor( QStringLiteral("cinematic") );
    ASSERT_TRUE( ReceiptApplier::applyHeadlessLookAssist( &plain.receipt(), plain.video(), plain.processing(), 0 ) );
    ASSERT_EQ( plain.receipt().exposure(), reopened.receipt().exposure() );
    ASSERT_EQ( plain.receipt().contrast(), reopened.receipt().contrast() );
    ASSERT_EQ( plain.receipt().temperature(), reopened.receipt().temperature() );
    ASSERT_NE( 77, reopened.receipt().contrast() );
    ASSERT_TRUE( pastedFrame == shownFrame( plain ) );
    ASSERT_TRUE( pastedFrame != keptFrame );

    // The grade has landed, so the next frame starts nothing.
    window.show();
    ASSERT_EQ( 1, window.analyses );
}

// (b)
TEST(KeptGradeSteps, ABusySessionOpenOwesTheGradedIconAndItArrivesAfterwards)
{
    const ReceiptSettings opened = openedDynamicEdit();
    MlvPipelineFixture ordinaryClip;
    ASSERT_TRUE( openTiny( ordinaryClip, opened ) );
    shownFrame( ordinaryClip );
    const std::vector<uint8_t> ordinary = icon( ordinaryClip, false );
    const std::vector<uint8_t> graded = gradedIconOf( opened );
    ASSERT_TRUE( ordinary != graded );

    MlvPipelineFixture clip;
    ASSERT_TRUE( openTiny( clip, opened ) );
    shownFrame( clip );
    std::mutex prepMutex;
    PlaybackPrepInFlightGate prep;
    const bool prepPending = false;
    Renderer renderer;
    std::vector<uint8_t> shown;
    const auto mayBeDrawn = [&]() { return kept_grade::clipIsIdle( prepMutex, prep, prepPending, [&]() { return renderer.idle(); } ); };
    const auto draw = [&]( bool kept ) { shown = icon( clip, kept ); };

    renderer.working = true;
    kept_grade::firstIcon( true, look_assist_lifecycle::keepsEditedGrade( clip.receipt() ), mayBeDrawn, draw );
    ASSERT_TRUE( shown != ordinary );
    ASSERT_TRUE( shown.empty() );

    // The clip is shown while the renderer still works: the icon stays owed, and the step asks to be run again. later is what the
    // window's timer runs.
    std::function<void()> later;
    std::function<void()> drawOwed;
    kept_grade::OwedIcon owed;
    owed.visit = { 1, &clip.receipt(), true, true };
    const look_assist_lifecycle::LookTarget visit = owed.visit;
    drawOwed = [&]() {
        kept_grade::owedIcon( owed, visit, mayBeDrawn, [&]() { draw( true ); return kept_grade::iconDrawn( true, !shown.empty(), false, []() { return true; }, []() {} ); },
                              []() { return false; }, [&]() { later = drawOwed; } );
    };
    drawOwed();
    ASSERT_TRUE( shown.empty() );

    // Nobody shows the clip again once the renderer is idle: the timer alone brings the icon.
    renderer.working = false;
    const std::function<void()> asked = later;
    later = nullptr;
    if( asked ) asked();
    ASSERT_TRUE( shown == graded );
    ASSERT_TRUE( !later );
}

// (c)
TEST(KeptGradeSteps, AFailedDrawOfTheOwedIconIsTriedAgainAndTheGradedIconArrives)
{
    const ReceiptSettings opened = openedDynamicEdit();
    const std::vector<uint8_t> graded = gradedIconOf( opened );
    MlvPipelineFixture clip;
    ASSERT_TRUE( openTiny( clip, opened ) );
    shownFrame( clip );

    const look_assist_lifecycle::LookTarget visit{ 1, &clip.receipt(), true, true };
    kept_grade::OwedIcon owed;
    owed.visit = visit;
    std::vector<uint8_t> shown;
    int scale = 0, draws = 0, counted = 0;
    bool asked = false;
    const auto unreadable = [&]() { return mlvFrameIsKnownBad( clip.video(), 0 ) != 0; };
    const auto drawOwed = [&]() {
        kept_grade::owedIcon( owed, visit, []() { return true; }, [&]() {
            ++draws;
            const std::vector<uint8_t> picture = icon( clip, true, scale );
            return kept_grade::iconDrawn( true, !picture.empty(), unreadable(), [&]() { shown = picture; return true; }, [&]() { ++counted; } );
        }, unreadable, [&]() { asked = true; } );
    };
    drawOwed();
    ASSERT_EQ( 1, draws );
    ASSERT_TRUE( shown.empty() );
    ASSERT_EQ( 0, counted );

    scale = kDownscale;
    for( int turn = 0; turn < 10 && asked; ++turn )   // the timer; nobody shows the clip again
    {
        asked = false;
        drawOwed();
    }
    ASSERT_TRUE( shown == graded );
    ASSERT_EQ( 2, draws );
    ASSERT_EQ( 1, counted );
    ASSERT_FALSE( asked );
}

// (d)
TEST(KeptGradeSteps, AnIconOwedWhileDynamicWentOffShowsTheEditedSliders)
{
    // What the click leaves: no curve, and the processing at the values of the sliders.
    const auto dynamicOff = []( MlvPipelineFixture &fixture ) {
        ReceiptSettings &r = fixture.receipt();
        r.setLookAssistDynamic( false );
        r.setLookAssistKeyframes( QString() );
        processingSetExposureStops( fixture.processing(), receipt_grade::exposureStops( r.exposure() ) );
        processingSetWhiteBalance( fixture.processing(), r.temperature(), receipt_grade::tint( r.tint() ) );
    };
    const ReceiptSettings opened = openedDynamicEdit();
    MlvPipelineFixture fixedClip;
    ASSERT_TRUE( openTiny( fixedClip, opened ) );
    shownFrame( fixedClip );
    dynamicOff( fixedClip );
    const std::vector<uint8_t> sliders = icon( fixedClip, true );
    ASSERT_FALSE( sliders.empty() );
    ASSERT_TRUE( sliders != gradedIconOf( opened ) );

    MlvPipelineFixture clip;
    ASSERT_TRUE( openTiny( clip, opened ) );
    shownFrame( clip );
    look_assist_lifecycle::LookTarget visit{ 1, &clip.receipt(), true, true };
    kept_grade::OwedIcon owed;
    owed.visit = visit;
    const std::vector<uint8_t> old( 3, 7 );
    std::vector<uint8_t> shown = old;
    int scale = 0, counted = 0;
    bool busy = true, asked = false;
    const auto unreadable = [&]() { return mlvFrameIsKnownBad( clip.video(), 0 ) != 0; };
    const auto drawOwed = [&]() {
        asked = false;
        kept_grade::owedIcon( owed, visit, [&]() { return !busy; }, [&]() {
            return kept_grade::activeIcon( owed, visit, look_assist_lifecycle::keepsEditedGrade( clip.receipt() ), [&]( bool kept ) {
                const std::vector<uint8_t> picture = icon( clip, kept, scale );
                return kept_grade::iconDrawn( kept, !picture.empty(), unreadable(), [&]() { shown = picture; return true; }, [&]() { ++counted; } );
            } );
        }, unreadable, [&]() { asked = true; } );
    };
    drawOwed();
    ASSERT_TRUE( asked );

    dynamicOff( clip );
    visit.dynamic = false;
    busy = false;
    drawOwed();                 // the timer, and the draw fails
    ASSERT_TRUE( shown == old );
    ASSERT_EQ( 0, counted );
    ASSERT_FALSE( asked );

    scale = kDownscale;
    drawOwed();                 // the next action on the clip
    ASSERT_TRUE( shown == sliders );
    ASSERT_EQ( 1, counted );
    ASSERT_FALSE( asked );
}
