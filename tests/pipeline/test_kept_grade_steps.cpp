// LOOK-ASSIST-REOPEN-KEEPS-MANUAL-EDIT-1 r14: a kept grade (one that the user edited) after its session is opened again, on the
// tracked tiny dual-ISO clip. A look with the RAW mask is pasted onto it: once the frame is ready, the new analysis runs and its grade
// is on the picture.
// The steps are the ones that MainWindow.cpp calls (KeptGradeSteps.h), over the real receipt reader, marker, analysis and processing
// code. The window itself cannot be linked here. In its place this file has the reader of the mark, the mark that
// keepEditedLookGrade sets, the headless analysis instead of the window's own, and the moment at which the clip is shown.
#include "../common/minitest.h"
#include "../common/repo_paths.h"
#include "mlv_pipeline_fixture.h"

#include "../../platform/qt/KeptGradeSteps.h"
#include "../../src/batch/ReceiptApplier.h"
#include "../../src/batch/ReceiptLoader.h"

#include <QFile>
#include <QTemporaryDir>
#include <QXmlStreamReader>

#include <cstdint>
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

} // namespace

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
