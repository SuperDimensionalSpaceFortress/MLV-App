// RAW-LEVELS-AUTO-DETECT-1: the RAW black / white validate-and-fix step (src/batch/RawLevelsValidator), on synthetic Bayer
// frames fed through the reader seam with a fake clock. No clip is opened.
#include "../common/minitest.h"
#include "../common/repo_paths.h"

#include "../../platform/qt/ReceiptSettings.h"
#include "../../src/batch/BatchResume.h"
#include "../../src/batch/RawLevelsReceiptXml.h"
#include "../../src/batch/RawLevelsValidator.h"
#include "../../src/batch/ReceiptLoader.h"
#include "../../src/batch/ReceiptSafety.h"
#include "../../src/batch/ReceiptXmlWalk.h"

#include <QBuffer>
#include <QDateTime>
#include <QFile>
#include <QRegularExpression>
#include <QTemporaryDir>
#include <QTextStream>
#include <QXmlStreamReader>
#include <QXmlStreamWriter>

#include <cstdio>
#include <cstdlib>
#include <functional>
#include <limits>
#include <memory>
#include <new>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

namespace
{

constexpr int kW = 128;
constexpr int kH = 96;

struct Scene
{
    int black = 2048;
    double sigma = 6.0;
    int signalMin = 0;           // signal above black for the non-shadow pixels
    int signalMax = 2500;
    double shadowFraction = 0.3; // pixels with signal 0..20
    int clipValue = -1;          // -1 = no clipping patch
    int clipSpread = 2;          // clip value +- spread
    double clipFraction = 0.05;
    std::vector<uint32_t> clipFrames; // empty = every frame
    int humpMean = -1;           // a Gaussian hump instead of the uniform signal
    double humpSigma = 80.0;
    int hotPixels = 0;           // pixels at the top code, spread across the sites
    int bpp = 14;
};

std::vector<uint16_t> makeFrame( const Scene &scene, uint32_t frame )
{
    std::mt19937 rng( 1234u + frame * 7919u );
    std::normal_distribution<double> noise( 0.0, scene.sigma );
    std::uniform_real_distribution<double> unit( 0.0, 1.0 );
    const int maxCode = ( 1 << scene.bpp ) - 1;
    const bool clipHere = scene.clipValue >= 0
        && ( scene.clipFrames.empty()
             || std::find( scene.clipFrames.begin(), scene.clipFrames.end(), frame ) != scene.clipFrames.end() );
    std::vector<uint16_t> px( static_cast<size_t>( kW ) * kH );
    for( size_t i = 0; i < px.size(); ++i )
    {
        double v;
        const double u = unit( rng );
        if( clipHere && u < scene.clipFraction )
        {
            const int spread = scene.clipSpread > 0
                             ? static_cast<int>( rng() % ( 2 * scene.clipSpread + 1 ) ) - scene.clipSpread : 0;
            v = scene.clipValue + spread;
        }
        else if( scene.humpMean >= 0 )
        {
            std::normal_distribution<double> hump( scene.humpMean, scene.humpSigma );
            v = ( u < scene.shadowFraction ) ? scene.black + noise( rng ) : hump( rng );
        }
        else if( u < scene.shadowFraction )
            v = scene.black + unit( rng ) * 20.0 + noise( rng );
        else
            v = scene.black + scene.signalMin + unit( rng ) * ( scene.signalMax - scene.signalMin ) + noise( rng );
        px[i] = static_cast<uint16_t>( std::max( 0.0, std::min<double>( maxCode, std::lround( v ) ) ) );
    }
    for( int k = 0; k < scene.hotPixels; ++k )
    {
        const int y = ( k * 13 ) % kH;
        const int x = ( k * 29 + ( k & 1 ) ) % kW;
        px[static_cast<size_t>( y ) * kW + x] = static_cast<uint16_t>( maxCode );
    }
    return px;
}

struct Harness
{
    Scene scene;
    int calls = 0;
    std::vector<uint32_t> unreadable;
    rawlevels::FrameReader reader()
    {
        return [this]( uint32_t frame, uint16_t *buf ) -> bool
        {
            ++calls;
            if( std::find( unreadable.begin(), unreadable.end(), frame ) != unreadable.end() ) return false;
            const std::vector<uint16_t> px = makeFrame( scene, frame );
            std::copy( px.begin(), px.end(), buf );
            return true;
        };
    }
};

rawlevels::Clock fakeClock( double stepMs = 1.0 )
{
    auto t = std::make_shared<double>( 0.0 );
    return [t, stepMs]() { *t += stepMs; return *t; };
}

rawlevels::Input input( int headerBlack, int headerWhite, bool lj92, uint32_t frames = 5, int bpp = 14 )
{
    rawlevels::Input in;
    in.headerBlack = headerBlack;
    in.headerWhite = headerWhite;
    in.bpp = bpp;
    in.cameraModel = 0x80000285; // 5D3
    in.isLj92 = lj92;
    in.frameCount = frames;
    in.width = kW;
    in.height = kH;
    return in;
}

Scene fieldScene()
{
    Scene s;
    s.clipValue = 6000;
    s.clipFrames = { 0, 2, 4 };
    return s;
}

}

using rawlevels::Decision;

TEST(RawLevelsValidator, C1_FieldHeader2174_16200IsCorrectedTo2048AndTheClipEdge)
{
    Harness h;
    h.scene = fieldScene();
    const rawlevels::Verdict v = rawlevels::validate( input( 2174, 16200, true ), h.reader(), fakeClock() );
    ASSERT_TRUE( v.black == Decision::Corrected );
    ASSERT_EQ( 2048, v.blackToApply );
    ASSERT_TRUE( v.white == Decision::Corrected );
    ASSERT_TRUE( v.whiteToApply >= 5990 && v.whiteToApply <= 6000 );
    ASSERT_EQ( 5, v.framesUsed );
}

TEST(RawLevelsValidator, C2_CorrectHeader2047_6000Agrees)
{
    Harness h;
    h.scene = fieldScene();
    const rawlevels::Verdict v = rawlevels::validate( input( 2047, 6000, true ), h.reader(), fakeClock() );
    ASSERT_TRUE( v.black == Decision::Agrees );
    ASSERT_TRUE( v.white == Decision::Agrees );
    ASSERT_EQ( 2047, v.blackToApply );
    ASSERT_EQ( 6000, v.whiteToApply );
}

TEST(RawLevelsValidator, C3_Header16200ClippingAt16200IsUntouched)
{
    Harness h;
    h.scene = fieldScene();
    h.scene.clipValue = 16200;
    const rawlevels::Verdict v = rawlevels::validate( input( 2047, 16200, true ), h.reader(), fakeClock() );
    ASSERT_TRUE( v.black == Decision::Agrees );
    ASSERT_TRUE( v.white == Decision::Agrees );
    ASSERT_EQ( 2047, v.blackToApply );
    ASSERT_EQ( 16200, v.whiteToApply );
}

TEST(RawLevelsValidator, C4_DarkClipNeverGetsAGuessedWhite)
{
    Harness h;
    h.scene.signalMax = 1950; // max ~4000
    const rawlevels::Verdict v = rawlevels::validate( input( 2047, 16200, true ), h.reader(), fakeClock() );
    ASSERT_TRUE( v.white == Decision::Abstain );
    ASSERT_TRUE( v.whiteReason == QStringLiteral( "no_clipped_highlights" ) );
    ASSERT_EQ( 16200, v.whiteToApply );
}

TEST(RawLevelsValidator, C5_FlatBrightHumpIsNotAClip)
{
    Harness h;
    h.scene.humpMean = 14000;
    h.scene.humpSigma = 80.0;
    h.scene.shadowFraction = 0.2;
    const rawlevels::Verdict v = rawlevels::validate( input( 2047, 16200, false ), h.reader(), fakeClock() );
    ASSERT_TRUE( v.white != Decision::Corrected );
    ASSERT_EQ( 16200, v.whiteToApply );
}

TEST(RawLevelsValidator, C6_TwentyHotPixelsAreNotAClip)
{
    Harness h;
    h.scene.hotPixels = 20;
    const rawlevels::Verdict v = rawlevels::validate( input( 2047, 16200, false ), h.reader(), fakeClock() );
    ASSERT_TRUE( v.white != Decision::Corrected );
    ASSERT_EQ( 16200, v.whiteToApply );
}

TEST(RawLevelsValidator, C7_Lj92HighEdgeIsAmbiguousUncompressedIsCorrected)
{
    Harness h;
    h.scene = fieldScene();
    h.scene.clipValue = 12900;
    h.scene.clipSpread = 0;
    const rawlevels::Verdict lj92 = rawlevels::validate( input( 2047, 16200, true ), h.reader(), fakeClock() );
    ASSERT_TRUE( lj92.white == Decision::Abstain );
    ASSERT_TRUE( lj92.whiteReason == QStringLiteral( "ambiguous_restricted_or_fractional_iso" ) );
    ASSERT_EQ( 16200, lj92.whiteToApply );
    const rawlevels::Verdict raw = rawlevels::validate( input( 2047, 16200, false ), h.reader(), fakeClock() );
    ASSERT_TRUE( raw.white == Decision::Corrected );
    ASSERT_EQ( 12900, raw.whiteToApply );
}

TEST(RawLevelsValidator, C8_BrightSceneWithNothingBelowHeaderBlackAbstains)
{
    Harness h;
    h.scene.shadowFraction = 0.0;
    h.scene.signalMin = 300;
    const rawlevels::Verdict v = rawlevels::validate( input( 2174, 16200, true ), h.reader(), fakeClock() );
    ASSERT_TRUE( v.black == Decision::Abstain );
    ASSERT_TRUE( v.blackReason == QStringLiteral( "black_unconfirmed" ) );
    ASSERT_EQ( 2174, v.blackToApply );
}

TEST(RawLevelsValidator, C9_TwelveBitUnitsAreScaled)
{
    Harness h;
    h.scene.bpp = 12;
    h.scene.black = 512;
    h.scene.sigma = 1.5;
    h.scene.signalMax = 600;
    h.scene.clipValue = 3000;
    h.scene.clipSpread = 0;
    ASSERT_EQ( 512, rawlevels::canonicalBlack( 0x80000285, 12 ) );
    ASSERT_EQ( 128, rawlevels::canonicalBlack( 0x80000285, 10 ) );
    ASSERT_EQ( 1792, rawlevels::canonicalBlack( 0x80000218, 14 ) );
    const rawlevels::Verdict v = rawlevels::validate( input( 600, 4000, false, 5, 12 ), h.reader(), fakeClock() );
    ASSERT_TRUE( v.black == Decision::Corrected );
    ASSERT_EQ( 512, v.blackToApply );
    ASSERT_TRUE( v.white == Decision::Corrected );
    ASSERT_EQ( 3000, v.whiteToApply );
}

TEST(RawLevelsValidator, C10_FrameSelectionUnreadableFramesAndBudget)
{
    ASSERT_TRUE( rawlevels::sampleFrames( 1 ) == std::vector<uint32_t>( { 0 } ) );
    ASSERT_TRUE( rawlevels::sampleFrames( 3 ) == std::vector<uint32_t>( { 0, 1, 2 } ) );
    ASSERT_TRUE( rawlevels::sampleFrames( 815 ) == std::vector<uint32_t>( { 81, 244, 407, 570, 733 } ) );
    ASSERT_TRUE( rawlevels::sampleFrames( 815 ) == rawlevels::sampleFrames( 815 ) );
    ASSERT_TRUE( rawlevels::sampleFrames( 0 ).empty() );

    Harness skip;
    skip.scene = fieldScene();
    skip.unreadable = { 1 };
    const rawlevels::Verdict skipped = rawlevels::validate( input( 2174, 16200, true ), skip.reader(), fakeClock() );
    ASSERT_EQ( 4, skipped.framesUsed );
    ASSERT_TRUE( skipped.black == Decision::Corrected );

    Harness few;
    few.scene = fieldScene();
    few.unreadable = { 0, 1, 2, 3 };
    const rawlevels::Verdict tooFew = rawlevels::validate( input( 2174, 16200, true ), few.reader(), fakeClock() );
    ASSERT_TRUE( tooFew.black == Decision::Abstain && tooFew.white == Decision::Abstain );
    ASSERT_TRUE( tooFew.blackReason == QStringLiteral( "frames" ) );
    ASSERT_EQ( 2174, tooFew.blackToApply );
    ASSERT_EQ( 16200, tooFew.whiteToApply );

    Harness slow;
    slow.scene = fieldScene();
    const rawlevels::Verdict budget = rawlevels::validate( input( 2174, 16200, true ), slow.reader(), fakeClock( 700.0 ) );
    ASSERT_TRUE( budget.black == Decision::Abstain && budget.white == Decision::Abstain );
    ASSERT_TRUE( budget.whiteReason == QStringLiteral( "budget" ) );
    ASSERT_EQ( 16200, budget.whiteToApply );
}

// ---- resolver (precedence), on a seeded clip object --------------------------------------------------------------

namespace
{

struct Clip
{
    mlvObject_t video{};
    llrawprocObject_t llrawproc{};
    Clip( int headerBlack, int headerWhite )
    {
        video.llrawproc = &llrawproc;
        video.RAWI.raw_info.bits_per_pixel = 14;
        video.RAWI.raw_info.black_level = headerBlack;
        video.RAWI.raw_info.white_level = headerWhite;
        video.RAWI.xRes = kW;
        video.RAWI.yRes = kH;
        video.original_black_level = headerBlack;
        video.original_white_level = headerWhite;
        video.IDNT.cameraModel = 0x80000285;
        video.MLVI.videoClass = 1 | MLV_VIDEO_CLASS_FLAG_LJ92;
        video.frames = 5;
        video.rawi_block_count = 2;
        video.rawi_first_black = 2047;
        video.rawi_first_white = 6000;
        video.rawi_last_black = headerBlack;
        video.rawi_last_white = headerWhite;
    }
};

rawlevels::Resolution resolve( ReceiptSettings *r, Clip &clip, Harness &h, bool enabled = true, bool force = false )
{
    return rawlevels::resolveReceiptRawLevels( r, &clip.video, rawlevels::importPolicy( enabled, force ), h.reader(), fakeClock() );
}

}

TEST(RawLevelsValidator, C11_PrecedenceTable)
{
    Harness h;
    h.scene = fieldScene();

    // 0 legacy with -1 levels -> validated (source 1), corrected
    {
        Clip clip( 2174, 16200 );
        ReceiptSettings r;
        const rawlevels::Resolution res = resolve( &r, clip, h );
        ASSERT_TRUE( res.measured );
        ASSERT_EQ( 1, r.rawLevelsSource() );
        ASSERT_EQ( 20480, r.rawBlack() );
        ASSERT_TRUE( r.rawWhite() >= 5990 && r.rawWhite() <= 6000 );
        ASSERT_EQ( 2174, r.rawLevelsHeaderBlack() );
        ASSERT_EQ( 16200, r.rawLevelsHeaderWhite() );
        ASSERT_EQ( rawlevels::kValidatorVersion, r.rawLevelsValidatorVersion() );
        ASSERT_TRUE( r.rawLevelsVerdict() == QStringLiteral( "b=corrected w=corrected" ) );
        // 1 auto, same version and header -> reused without a single reader call
        h.calls = 0;
        const rawlevels::Resolution again = resolve( &r, clip, h );
        ASSERT_EQ( 0, h.calls );
        ASSERT_FALSE( again.measured );
        ASSERT_TRUE( again.action == QStringLiteral( "reuse" ) );
        ASSERT_EQ( 20480, r.rawBlack() );
        // 1 auto with a changed version -> re-measured
        r.setRawLevelsValidatorVersion( rawlevels::kValidatorVersion + 1 );
        h.calls = 0;
        resolve( &r, clip, h );
        ASSERT_TRUE( h.calls > 0 );
        ASSERT_EQ( rawlevels::kValidatorVersion, r.rawLevelsValidatorVersion() );
        // 1 auto with a changed header -> re-measured
        r.setRawLevelsHeaderWhite( 15000 );
        h.calls = 0;
        resolve( &r, clip, h );
        ASSERT_TRUE( h.calls > 0 );
        ASSERT_EQ( 16200, r.rawLevelsHeaderWhite() );
        // 1 auto with validation switched off and a changed stamp -> kept, no measurement
        r.setRawLevelsValidatorVersion( 0 );
        h.calls = 0;
        resolve( &r, clip, h, false );
        ASSERT_EQ( 0, h.calls );
        ASSERT_EQ( 1, r.rawLevelsSource() );
    }
    // 0 legacy with values == header -> validated
    {
        Clip clip( 2174, 16200 );
        ReceiptSettings r;
        r.setRawBlack( 21740 );
        r.setRawWhite( 16200 );
        resolve( &r, clip, h );
        ASSERT_EQ( 1, r.rawLevelsSource() );
        ASSERT_EQ( 20480, r.rawBlack() );
    }
    // 0 legacy with values != header -> kept and measured for the record, but unowned (r15, fable r14 B2: source stays 0,
    // so Look Assist re-derives the levels as fork/master did; this row asserted source 2 before r15)
    {
        Clip clip( 2174, 16200 );
        ReceiptSettings r;
        r.setRawBlack( 20480 );
        r.setRawWhite( 7000 );
        h.calls = 0;
        const rawlevels::Resolution res = resolve( &r, clip, h );
        ASSERT_TRUE( res.action == QStringLiteral( "legacy_user" ) );
        ASSERT_EQ( 0, r.rawLevelsSource() );
        ASSERT_FALSE( rawlevels::levelsOwnership( &r ).black );
        ASSERT_FALSE( rawlevels::levelsOwnership( &r ).white );
        ASSERT_EQ( 20480, r.rawBlack() );
        ASSERT_EQ( 7000, r.rawWhite() );
        ASSERT_TRUE( h.calls > 0 );
        // legacy, stamp current -> kept, no measurement
        h.calls = 0;
        resolve( &r, clip, h );
        ASSERT_EQ( 0, h.calls );
        ASSERT_EQ( 7000, r.rawWhite() );
        // forceRemeasure overrides user
        resolve( &r, clip, h, true, true );
        ASSERT_EQ( 1, r.rawLevelsSource() );
        ASSERT_TRUE( r.rawWhite() >= 5990 && r.rawWhite() <= 6000 );
        ASSERT_TRUE( rawlevels::tooltipText( &r ).startsWith( QStringLiteral( "levels corrected: header 2174/16200 -> 2048/" ) ) );
    }
    // 3 header pinned -> header, no measurement
    {
        Clip clip( 2174, 16200 );
        ReceiptSettings r;
        r.setRawLevelsSource( 3 );
        r.setRawBlack( 20480 );
        r.setRawWhite( 6000 );
        h.calls = 0;
        resolve( &r, clip, h );
        ASSERT_EQ( 0, h.calls );
        ASSERT_EQ( 21740, r.rawBlack() );
        ASSERT_EQ( 16200, r.rawWhite() );
        ASSERT_EQ( 3, r.rawLevelsSource() );
        // forceRemeasure overrides pinned
        resolve( &r, clip, h, true, true );
        ASSERT_EQ( 1, r.rawLevelsSource() );
        ASSERT_EQ( 20480, r.rawBlack() );
    }
    // 4 pasted + CORRECTED -> applied (source 1); 4 pasted + AGREES -> pasted values kept
    {
        Clip clip( 2174, 16200 );
        ReceiptSettings r;
        r.setRawLevelsSource( 4 );
        r.setRawBlack( 21000 );
        r.setRawWhite( 9000 );
        resolve( &r, clip, h );
        ASSERT_EQ( 1, r.rawLevelsSource() );
        ASSERT_EQ( 20480, r.rawBlack() );
        ASSERT_TRUE( r.rawWhite() >= 5990 && r.rawWhite() <= 6000 );
    }
    {
        Clip clip( 2047, 6000 );
        ReceiptSettings r;
        r.setRawLevelsSource( 4 );
        r.setRawBlack( 20500 );
        r.setRawWhite( 5900 );
        resolve( &r, clip, h );
        ASSERT_EQ( 4, r.rawLevelsSource() );
        ASSERT_EQ( 20500, r.rawBlack() );
        ASSERT_EQ( 5900, r.rawWhite() );
    }
    // switch off: a legacy receipt is stamped source 5 with no reader call; 5 stays off while enabled; force overrides
    {
        Clip clip( 2174, 16200 );
        ReceiptSettings r;
        h.calls = 0;
        const rawlevels::Resolution off = resolve( &r, clip, h, false );
        ASSERT_EQ( 0, h.calls );
        ASSERT_EQ( 5, r.rawLevelsSource() );
        ASSERT_EQ( -1, r.rawBlack() );
        ASSERT_EQ( -1, r.rawWhite() );
        ASSERT_FALSE( off.measured );
        resolve( &r, clip, h, true );
        ASSERT_EQ( 0, h.calls );
        ASSERT_EQ( 5, r.rawLevelsSource() );
        resolve( &r, clip, h, true, true );
        ASSERT_EQ( 1, r.rawLevelsSource() );
        ASSERT_EQ( 20480, r.rawBlack() );
    }
    // the Look Assist baseline follows a level change when it is valid
    {
        Clip clip( 2174, 16200 );
        ReceiptSettings r;
        r.setLookAssistBaselineValid( true );
        r.setLookAssistBaselineRawBlack( 21740 );
        r.setLookAssistBaselineRawWhite( 16200 );
        resolve( &r, clip, h );
        ASSERT_EQ( 20480, r.lookAssistBaselineRawBlack() );
        ASSERT_EQ( r.rawWhite(), r.lookAssistBaselineRawWhite() );
    }
    // the log field string carries the provenance and the RAWI trace
    {
        Clip clip( 2174, 16200 );
        ReceiptSettings r;
        const QString fields = rawlevels::formatRawLevelsFields( resolve( &r, clip, h ) );
        ASSERT_TRUE( fields.contains( QStringLiteral( "action=validated source=0->1 header=2174/16200" ) ) );
        ASSERT_TRUE( fields.contains( QStringLiteral( "rawi_blocks=2 first=2047/6000 last=2174/16200" ) ) );
        ASSERT_TRUE( fields.contains( QStringLiteral( "verdict=\"b=corrected w=corrected\"" ) ) );
    }
}

TEST(RawLevelsValidator, C12_ReceiptXmlRoundTripAndOldReceiptsReadAsLegacy)
{
    ReceiptSettings written;
    written.setRawLevelsSource( 1 );
    written.setRawLevelsHeaderBlack( 2174 );
    written.setRawLevelsHeaderWhite( 16200 );
    written.setRawLevelsMeasuredBlack( 2048 );
    written.setRawLevelsMeasuredWhite( 5998 );
    written.setRawLevelsVerdict( QStringLiteral( "b=corrected w=corrected" ) );
    written.setRawLevelsValidatorVersion( rawlevels::kValidatorVersion );

    QByteArray elements;
    {
        QXmlStreamWriter writer( &elements );
        writer.setAutoFormatting( true ); // as MainWindow's receipt / session writers do
        writer.writeStartElement( "x" );
        rawlevels::writeReceiptXml( &writer, &written );
        writer.writeEndElement();
    }
    ASSERT_TRUE( elements.contains( "<rawLevelsSource>1</rawLevelsSource>" ) );
    const int open = elements.indexOf( "<x>" ) + 3;
    const int close = elements.lastIndexOf( "</x>" );
    const QByteArray inner = elements.mid( open, close - open );

    // a receipt that never met the validator writes none of them
    {
        QByteArray none;
        QXmlStreamWriter writer( &none );
        ReceiptSettings untouched;
        rawlevels::writeReceiptXml( &writer, &untouched );
        ASSERT_TRUE( none.isEmpty() );
    }

    QFile base( repo_file_path( QStringLiteral( "receipts/FastProxy.marxml" ) ) );
    ASSERT_TRUE( base.open( QIODevice::ReadOnly ) );
    const QByteArray oldReceipt = base.readAll();
    QByteArray newReceipt = oldReceipt;
    newReceipt.replace( "</receipt>", inner + "\n</receipt>" );

    QTemporaryDir dir;
    const QString oldPath = dir.filePath( QStringLiteral( "old.marxml" ) );
    const QString newPath = dir.filePath( QStringLiteral( "new.marxml" ) );
    {
        QFile f( oldPath );
        ASSERT_TRUE( f.open( QIODevice::WriteOnly ) );
        f.write( oldReceipt );
    }
    {
        QFile f( newPath );
        ASSERT_TRUE( f.open( QIODevice::WriteOnly ) );
        f.write( newReceipt );
    }
    QString error;
    ReceiptSettings oldRead;
    ASSERT_TRUE( ReceiptLoader::loadFromFile( oldPath, &oldRead, &error ) );
    ASSERT_EQ( 0, oldRead.rawLevelsSource() );
    ASSERT_EQ( 0, oldRead.rawLevelsValidatorVersion() );
    ASSERT_EQ( -1, oldRead.rawLevelsMeasuredWhite() );

    ReceiptSettings newRead;
    ASSERT_TRUE( ReceiptLoader::loadFromFile( newPath, &newRead, &error ) );
    ASSERT_EQ( 1, newRead.rawLevelsSource() );
    ASSERT_EQ( 2174, newRead.rawLevelsHeaderBlack() );
    ASSERT_EQ( 16200, newRead.rawLevelsHeaderWhite() );
    ASSERT_EQ( 2048, newRead.rawLevelsMeasuredBlack() );
    ASSERT_EQ( 5998, newRead.rawLevelsMeasuredWhite() );
    ASSERT_TRUE( newRead.rawLevelsVerdict() == QStringLiteral( "b=corrected w=corrected" ) );
    ASSERT_EQ( rawlevels::kValidatorVersion, newRead.rawLevelsValidatorVersion() );
    // the other receipt fields still read as before
    ASSERT_EQ( oldRead.rawWhite(), newRead.rawWhite() );
    ASSERT_EQ( oldRead.rawBlack(), newRead.rawBlack() );
}

TEST(RawLevelsValidator, C13_SanitizerKeepsLevelsWithAProvenanceOnDualIsoClips)
{
    for( int source = 0; source <= 5; ++source )
    {
        Clip clip( 2174, 16200 );
        clip.llrawproc.diso_validity = DISO_VALID;
        ReceiptSettings r;
        r.setRawLevelsSource( source );
        r.setRawBlack( 20480 );
        r.setRawWhite( 6000 );
        receiptSanitizeClipLocalDualIsoState( &r, &clip.video );
        if( source >= 1 && source <= 4 )
        {
            ASSERT_EQ( 20480, r.rawBlack() );
            ASSERT_EQ( 6000, r.rawWhite() );
        }
        else
        {
            ASSERT_EQ( 21740, r.rawBlack() );
            ASSERT_EQ( 16200, r.rawWhite() );
        }
    }
}

// ---- adversary pass e490bb98: one RED row per finding, fed its own input ----------------------------------------

namespace
{

/* value( frame, site, k ): the k-th sample (0..3071) of a Bayer site in a 128x96 frame. */
using SiteSpec = std::function<uint16_t( uint32_t frame, int site, int k )>;

rawlevels::FrameReader siteReader( SiteSpec spec, int *calls = nullptr )
{
    return [spec, calls]( uint32_t frame, uint16_t *buf ) -> bool
    {
        if( calls ) ++*calls;
        int k[4] = { 0, 0, 0, 0 };
        for( int y = 0; y < kH; ++y )
            for( int x = 0; x < kW; ++x )
            {
                const int site = ( y & 1 ) * 2 + ( x & 1 );
                buf[static_cast<size_t>( y ) * kW + x] = spec( frame, site, k[site]++ );
            }
        return true;
    };
}

rawlevels::Clock scriptedClock( std::vector<double> times )
{
    auto state = std::make_shared<std::pair<std::vector<double>, size_t>>( std::move( times ), 0 );
    return [state]() -> double
    {
        const double t = state->first[std::min( state->second, state->first.size() - 1 )];
        ++state->second;
        return t;
    };
}

}

TEST(RawLevelsValidator, A1_SamplesAboveTheEdgeDisproveIt)
{
    const rawlevels::Verdict v = rawlevels::validate( input( 2048, 16200, false, 2 ),
        siteReader( []( uint32_t, int, int k ) -> uint16_t { return k < 2993 ? 3000 : ( k < 3057 ? 6000 : 9000 ); } ),
        fakeClock() );
    ASSERT_TRUE( v.white != Decision::Corrected );
    ASSERT_EQ( 16200, v.whiteToApply );
}

TEST(RawLevelsValidator, A2_TheChosenEdgeMustBeCorroborated)
{
    const rawlevels::Verdict v = rawlevels::validate( input( 2048, 16200, false, 3 ),
        siteReader( []( uint32_t f, int site, int k ) -> uint16_t
        {
            if( site == 3 ) return static_cast<uint16_t>( 3000 + k );
            if( site == 0 && f == 0 && k < 64 ) return 6000;
            if( ( site == 1 || site == 2 ) && f >= 1 && k < 64 ) return 12000;
            return 3000;
        } ),
        fakeClock() );
    ASSERT_TRUE( !( v.white == Decision::Corrected && v.whiteToApply == 6000 ) );
}

TEST(RawLevelsValidator, A3_OneFrameNeverCorrectsWhite)
{
    const rawlevels::Verdict v = rawlevels::validate( input( 2048, 16200, false, 1 ),
        siteReader( []( uint32_t, int, int k ) -> uint16_t { return k < 64 ? 6000 : 2048; } ), fakeClock() );
    ASSERT_TRUE( v.white != Decision::Corrected );
    ASSERT_EQ( 16200, v.whiteToApply );
}

TEST(RawLevelsValidator, A5_TwelveBitLj92FullRangeIsAmbiguousLikeFourteenBit)
{
    const rawlevels::Verdict v = rawlevels::validate( input( 512, 4050, true, 2, 12 ),
        siteReader( []( uint32_t, int, int k ) -> uint16_t { return k < 64 ? 3225 : 512; } ), fakeClock() );
    ASSERT_TRUE( v.white == Decision::Abstain );
    ASSERT_TRUE( v.whiteReason == QStringLiteral( "ambiguous_restricted_or_fractional_iso" ) );
    ASSERT_EQ( 4050, v.whiteToApply );
}

TEST(RawLevelsValidator, A6_CanonicalBlackNeedsATailAtThePedestal)
{
    rawlevels::Input in = input( 0, 16200, false, 2 );
    in.cameraModel = 0;
    const rawlevels::Verdict bright = rawlevels::validate( in,
        siteReader( []( uint32_t, int, int k ) -> uint16_t { return static_cast<uint16_t>( 5000 + k ); } ), fakeClock() );
    ASSERT_TRUE( bright.black != Decision::Corrected );
    ASSERT_EQ( 0, bright.blackToApply );
    const rawlevels::Verdict zeros = rawlevels::validate( input( 2048, 16200, false, 2 ),
        siteReader( []( uint32_t, int, int ) -> uint16_t { return 0; } ), fakeClock() );
    ASSERT_EQ( -1, zeros.measuredBlack );
}

TEST(RawLevelsValidator, A7_AStampFromAnotherClipOrAPartialReceiptIsNotReused)
{
    Harness h;
    h.scene = fieldScene();
    char nameA[] = "clip_a";
    char nameB[] = "clip_b";
    Clip first( 2174, 16200 );
    first.video.path = nameA;
    ReceiptSettings r;
    resolve( &r, first, h );
    ASSERT_EQ( 1, r.rawLevelsSource() );
    Clip second( 2174, 16200 );
    second.video.path = nameB;
    h.calls = 0;
    resolve( &r, second, h );
    ASSERT_TRUE( h.calls > 0 );
    // a well-formed stamp with the levels omitted is not a result
    ReceiptSettings partial = r;
    partial.setRawBlack( -1 );
    partial.setRawWhite( -1 );
    h.calls = 0;
    resolve( &partial, second, h );
    ASSERT_TRUE( h.calls > 0 );
}

TEST(RawLevelsValidator, A8_AFailedMeasurementIsNotReusedOnReopen)
{
    Harness h;
    h.scene = fieldScene();
    h.unreadable = { 0, 1, 2, 3, 4 };
    Clip clip( 2174, 16200 );
    ReceiptSettings r;
    resolve( &r, clip, h );
    ASSERT_TRUE( r.rawLevelsValidatorVersion() != rawlevels::kValidatorVersion );
    h.unreadable.clear();
    h.calls = 0;
    resolve( &r, clip, h );
    ASSERT_TRUE( h.calls > 0 );
    ASSERT_EQ( 20480, r.rawBlack() );
    ASSERT_EQ( rawlevels::kValidatorVersion, r.rawLevelsValidatorVersion() );
}

TEST(RawLevelsValidator, A9_TheBudgetHoldsAt2000AndAfterClassification)
{
    Harness h;
    h.scene = fieldScene();
    const rawlevels::Verdict v = rawlevels::validate( input( 2174, 16200, true, 2 ), h.reader(),
                                                      scriptedClock( { 0, 1998, 2000, 2000, 2001 } ) );
    ASSERT_TRUE( v.black == Decision::Abstain && v.white == Decision::Abstain );
    ASSERT_TRUE( v.whiteReason == QStringLiteral( "budget" ) );
    ASSERT_EQ( 2174, v.blackToApply );
    ASSERT_EQ( 16200, v.whiteToApply );
}

TEST(RawLevelsValidator, A11_AQueuedAutoFixIsForcedOnTheNextOpen)
{
    Harness h;
    h.scene = fieldScene();
    Clip clip( 2174, 16200 );
    ReceiptSettings r;
    r.setRawLevelsSource( rawlevels::SourceUser );
    r.setRawBlack( 21740 );
    r.setRawWhite( 9000 );
    r.setRawLevelsValidatorVersion( rawlevels::kForcePendingVersion );
    rawlevels::Policy gui = rawlevels::importPolicy( false );
    gui.honourQueuedWhenDisabled = true; // the GUI that queued it (MainWindow::rawLevelsImportPolicy)
    rawlevels::resolveReceiptRawLevels( &r, &clip.video, gui, h.reader(), fakeClock() );
    ASSERT_EQ( 1, r.rawLevelsSource() );
    ASSERT_TRUE( r.rawWhite() >= 5990 && r.rawWhite() <= 6000 );
}

// ---- r1 adversary pass 2 (a054d98f): RED rows, fed each finding's input -----------------------------------------

TEST(RawLevelsValidator, P2A1_AnotherRecordingWithTheSameNameIsNotReused)
{
    Harness h;
    h.scene = fieldScene();
    char name[] = "clip%2";
    Clip first( 2174, 16200 );
    first.video.path = name;
    first.video.MLVI.fileGuid = 0x1111;
    ReceiptSettings r;
    resolve( &r, first, h );
    Clip second( 2174, 16200 );
    second.video.path = name;
    second.video.MLVI.fileGuid = 0x2222;
    h.calls = 0;
    resolve( &r, second, h );
    ASSERT_TRUE( h.calls > 0 );
    ASSERT_TRUE( rawlevels::clipKey( &second.video ).contains( QStringLiteral( "clip%2" ) ) );
}

TEST(RawLevelsValidator, P2A2_AMalformedOrInconsistentStampIsRemeasured)
{
    Harness h;
    h.scene = fieldScene();
    Clip clip( 2174, 16200 );
    ReceiptSettings r;
    resolve( &r, clip, h );
    ReceiptSettings spaced = r;
    spaced.setRawLevelsVerdict( QStringLiteral( " " ) );
    h.calls = 0;
    resolve( &spaced, clip, h );
    ASSERT_TRUE( h.calls > 0 );
    ReceiptSettings unmeasured = r;
    unmeasured.setRawLevelsMeasuredWhite( -1 );
    unmeasured.setRawWhite( 12000 );
    h.calls = 0;
    resolve( &unmeasured, clip, h );
    ASSERT_TRUE( h.calls > 0 );
    ASSERT_TRUE( unmeasured.rawWhite() >= 5990 && unmeasured.rawWhite() <= 6000 );
}

TEST(RawLevelsValidator, P2A3_BrighterSamplesInTheVotingFramesDisproveTheEdge)
{
    const rawlevels::Verdict v = rawlevels::validate( input( 2048, 16200, false, 2 ),
        siteReader( []( uint32_t, int, int k ) -> uint16_t { return k < 64 ? 6000 : ( k < 66 ? 6040 : 3000 ); } ),
        fakeClock() );
    ASSERT_TRUE( v.white != Decision::Corrected );
}

TEST(RawLevelsValidator, P2A4_TwoClustersDoNotInventAMidpointBlack)
{
    const rawlevels::Verdict v = rawlevels::validate( input( 2600, 16200, false, 2 ),
        siteReader( []( uint32_t, int site, int k ) -> uint16_t
        {
            if( k >= 3000 ) return 4000;
            return site < 2 ? 1800 : 2296;
        } ),
        fakeClock() );
    ASSERT_TRUE( v.black != Decision::Corrected );
    ASSERT_EQ( 2600, v.blackToApply );
}

TEST(RawLevelsValidator, P2A5_NeverWritesAnInvertedPair)
{
    // a black correction over a header white below it
    const rawlevels::Verdict v = rawlevels::validate( input( 1500, 1900, false, 2 ),
        siteReader( []( uint32_t, int, int k ) -> uint16_t { return k < 100 ? 2040 : 2048; } ), fakeClock() );
    ASSERT_TRUE( v.whiteToApply - v.blackToApply > 0 );
    // a kept pasted black over a corrected white
    Harness h;
    h.scene = fieldScene();
    Clip clip( 2048, 16200 );
    ReceiptSettings r;
    r.setRawLevelsSource( rawlevels::SourcePasted );
    r.setRawBlack( 70000 );
    r.setRawWhite( 16200 );
    resolve( &r, clip, h );
    ASSERT_TRUE( r.rawWhite() > r.rawBlack() / 10 );
}

TEST(RawLevelsValidator, P2A6_AnIncompleteMeasurementNeverRewritesPastedLevels)
{
    Harness h;
    h.scene = fieldScene();
    h.unreadable = { 1 }; // 4 of 5 frames: incomplete
    Clip clip( 2048, 16200 );
    ReceiptSettings r;
    r.setRawLevelsSource( rawlevels::SourcePasted );
    r.setRawBlack( 22000 );
    r.setRawWhite( 16200 );
    resolve( &r, clip, h );
    ASSERT_EQ( 22000, r.rawBlack() );
    ASSERT_EQ( 4, r.rawLevelsSource() );
    resolve( &r, clip, h );
    ASSERT_EQ( 22000, r.rawBlack() );
}

TEST(RawLevelsValidator, P2A12_BatchOptOutIgnoresAQueuedMarker)
{
    Harness h;
    h.scene = fieldScene();
    Clip clip( 2174, 16200 );
    ReceiptSettings r;
    r.setRawLevelsValidatorVersion( rawlevels::kForcePendingVersion );
    h.calls = 0;
    resolve( &r, clip, h, false ); // importPolicy( false ): what --no-raw-levels-validate builds
    ASSERT_EQ( 0, h.calls );
    ASSERT_EQ( -1, r.rawWhite() );
}

TEST(RawLevelsValidator, P2A13_SampleIndicesRoundExactly)
{
    ASSERT_TRUE( rawlevels::sampleFrames( 46 ) == std::vector<uint32_t>( { 5, 14, 23, 32, 41 } ) );
}

TEST(RawLevelsValidator, A16_RawFixOffMeasuresAndWritesNothing)
{
    Harness h;
    h.scene = fieldScene();
    Clip clip( 2174, 16200 );
    ReceiptSettings r;
    r.setRawFixesEnabled( false );
    h.calls = 0;
    resolve( &r, clip, h );
    ASSERT_EQ( 0, h.calls );
    ASSERT_EQ( -1, r.rawBlack() );
    ASSERT_EQ( -1, r.rawWhite() );
    ASSERT_EQ( 0, r.rawLevelsSource() );
}

TEST(RawLevelsValidator, A20_NeverAnInvertedPair)
{
    const rawlevels::Verdict v = rawlevels::validate( input( 6000, 16200, false, 2 ),
        siteReader( []( uint32_t, int, int k ) -> uint16_t { return k < 4 ? 1800 : ( k < 2972 ? 3000 : 5000 ); } ),
        fakeClock() );
    ASSERT_TRUE( v.whiteToApply > v.blackToApply );
}

TEST(RawLevelsValidator, A17_A19_TooltipTokensAndLargeFrameCounts)
{
    ReceiptSettings r;
    r.setRawLevelsSource( rawlevels::SourceAuto );
    r.setRawLevelsHeaderBlack( 2174 );
    r.setRawLevelsHeaderWhite( 16200 );
    r.setRawBlack( 21740 );
    r.setRawWhite( 16200 );
    r.setRawLevelsVerdict( QStringLiteral( "b=uncorrected w=corrected-ext" ) );
    ASSERT_FALSE( rawlevels::tooltipText( &r ).startsWith( QStringLiteral( "levels corrected" ) ) );
    const std::vector<uint32_t> big = rawlevels::sampleFrames( 4294967295u );
    ASSERT_EQ( static_cast<size_t>( 5 ), big.size() );
    ASSERT_EQ( 3865470565u, big[4] ); // round( 0.9 * 4294967294 )
}

// ---- r2: adversary pass a054d98f ---------------------------------------------------------------------------------

// A9: clip A's hand-set white 9000 saved into a default receipt never reaches clip B (header 2174/16200, a proven 6000
// edge): the default route drops the levels AND the provenance, so B validates and is corrected.
TEST(RawLevelsValidator, R2A9_ADefaultReceiptCarriesNoOtherClipsLevelsOrOwnership)
{
    ReceiptSettings fromA;
    fromA.setRawLevelsSource( rawlevels::SourceUser );
    fromA.setRawBlack( 20480 );
    fromA.setRawWhite( 9000 );
    fromA.setRawLevelsHeaderBlack( 2047 );
    fromA.setRawLevelsHeaderWhite( 6000 );
    fromA.setRawLevelsMeasuredBlack( 2048 );
    fromA.setRawLevelsMeasuredWhite( 6000 );
    fromA.setRawLevelsVerdict( QStringLiteral( "b=agrees w=agrees" ) );
    fromA.setRawLevelsValidatorVersion( rawlevels::kValidatorVersion );
    fromA.setRawLevelsClipKey( QStringLiteral( "a|A.MLV|5|128x96" ) );
    rawlevels::clearClipLocalRawLevels( &fromA );
    ReceiptSettings fresh;
    ASSERT_EQ( fresh.rawLevelsSource(), fromA.rawLevelsSource() );
    ASSERT_EQ( -1, fromA.rawBlack() );
    ASSERT_EQ( -1, fromA.rawWhite() );
    ASSERT_EQ( -1, fromA.rawLevelsHeaderBlack() );
    ASSERT_EQ( -1, fromA.rawLevelsHeaderWhite() );
    ASSERT_EQ( -1, fromA.rawLevelsMeasuredBlack() );
    ASSERT_EQ( -1, fromA.rawLevelsMeasuredWhite() );
    ASSERT_TRUE( fromA.rawLevelsVerdict().isEmpty() );
    ASSERT_EQ( 0, fromA.rawLevelsValidatorVersion() );
    ASSERT_TRUE( fromA.rawLevelsClipKey().isEmpty() );

    Harness h;
    h.scene = fieldScene();
    Clip clipB( 2174, 16200 );
    const rawlevels::Resolution res = resolve( &fromA, clipB, h );
    ASSERT_TRUE( res.action == QStringLiteral( "validated" ) );
    ASSERT_EQ( rawlevels::SourceAuto, fromA.rawLevelsSource() );
    ASSERT_EQ( 20480, fromA.rawBlack() );
    ASSERT_TRUE( fromA.rawWhite() >= 5990 && fromA.rawWhite() <= 6000 );
}

// A15: the badge names only a correction or disagreement a measurement supports.
TEST(RawLevelsValidator, R2A15_TheBadgeClaimsOnlyWhatAMeasurementSupports)
{
    // a duplicated b= token never overrides the real one (and applied == header shows no correction)
    {
        ReceiptSettings r;
        r.setRawLevelsSource( rawlevels::SourceAuto );
        r.setRawLevelsHeaderBlack( 2048 );
        r.setRawLevelsHeaderWhite( 16200 );
        r.setRawBlack( 20480 );
        r.setRawWhite( 16200 );
        r.setRawLevelsMeasuredBlack( 2048 );
        r.setRawLevelsVerdict( QStringLiteral( "b=uncorrected w=corrected-ext b=corrected" ) );
        ASSERT_TRUE( rawlevels::tooltipText( &r ).isEmpty() );
        r.setRawLevelsVerdict( QStringLiteral( "b=corrected w=agrees" ) ); // well-formed, but applied == header
        ASSERT_FALSE( rawlevels::tooltipText( &r ).startsWith( QStringLiteral( "levels corrected" ) ) );
    }
    // a white abstention is never replaced by the header as a "data suggests" value
    {
        // r12 (sol r9 B5): the badge needs a stamp this process measured, so the receipt is resolved here first (a hand-set
        // 20480/8000 over a 2048/16200 clip that clips at exactly 6000: b=agrees w=corrected, measured 2048/6000)
        Harness h;
        h.scene = fieldScene();
        h.scene.clipSpread = 0;
        Clip clip( 2048, 16200 );
        ReceiptSettings r;
        r.setRawBlack( 20480 );
        r.setRawWhite( 8000 );
        resolve( &r, clip, h );
        std::printf( "[R2A15] setup verdict=%s measured=%d/%d\n", r.rawLevelsVerdict().toLatin1().constData(),
                     r.rawLevelsMeasuredBlack(), r.rawLevelsMeasuredWhite() );
        r.setRawLevelsSource( rawlevels::SourceUser );
        r.setRawLevelsHeaderBlack( 2048 );
        r.setRawLevelsHeaderWhite( 16200 );
        r.setRawBlack( 20480 );
        r.setRawWhite( 8000 );
        r.setRawLevelsVerdict( QStringLiteral( "b=agrees w=abstain:no_clipped_highlights" ) );
        ASSERT_FALSE( rawlevels::tooltipText( &r ).contains( QStringLiteral( "data suggests" ) ) );
        // with a measured white correction on record the suggestion is the measurement
        r.setRawLevelsVerdict( QStringLiteral( "b=agrees w=corrected" ) );
        r.setRawLevelsMeasuredWhite( 6000 );
        // r3: validate records the measurement of an "agrees" too, and the badge needs it (adversary f89f0590 A2)
        r.setRawLevelsMeasuredBlack( 2048 );
        ASSERT_TRUE( rawlevels::tooltipText( &r ) == QStringLiteral( "hand-set; data suggests 2048/6000" ) );
        // a "corrected" with no measurement on record suggests nothing
        r.setRawLevelsMeasuredWhite( -1 );
        ASSERT_TRUE( rawlevels::tooltipText( &r ).isEmpty() );
    }
}

TEST(RawLevelsValidator, A21_RevertPinsTheHeaderOnEveryClip)
{
    Harness h;
    Clip clip( 1024, 15000 );
    clip.video.MLVI.videoClass |= MLV_VIDEO_CLASS_FLAG_DNGSEQ; // a CinemaDNG folder: not validatable
    ReceiptSettings r;
    r.setRawLevelsSource( rawlevels::SourceHeaderPinned );
    r.setRawBlack( 10000 );
    r.setRawWhite( 12000 );
    resolve( &r, clip, h );
    ASSERT_EQ( 10240, r.rawBlack() );
    ASSERT_EQ( 15000, r.rawWhite() );
}

// ---- r3: adversary pass 3 (f89f0590): RED rows for the r2 fix iteration, fed each finding's input ----------------------

// A1: two Bayer sites clip at 6000 and two at 10000 (128 samples per site per frame): the brighter data disproves 6000.
TEST(RawLevelsValidator, R3A1_ABrighterEdgeOnAnotherSiteDisprovesTheChosenOne)
{
    const rawlevels::Verdict v = rawlevels::validate( input( 2048, 16200, false, 2 ),
        siteReader( []( uint32_t, int site, int k ) -> uint16_t
        {
            if( site < 2 && k < 64 ) return 6000;
            if( site >= 2 && k < 128 ) return 10000;
            return 3000;
        } ),
        fakeClock() );
    ASSERT_TRUE( v.white == Decision::Abstain );
    ASSERT_TRUE( v.whiteReason == QStringLiteral( "brighter_than_edge" ) );
    ASSERT_EQ( 16200, v.whiteToApply );
    ASSERT_EQ( -1, v.measuredWhite );
}

// A2: a stored verdict that records an incomplete measurement, or an "agrees" with no measurement on record, is never
// reused under a current version; and the User badge never infers a measurement from the decision words alone.
TEST(RawLevelsValidator, R3A2_AnIncompleteOrUnmeasuredStampIsNeverReused)
{
    Harness h;
    h.scene = fieldScene();
    Clip clip( 2174, 16200 );
    ReceiptSettings r;
    resolve( &r, clip, h );
    ASSERT_EQ( rawlevels::kValidatorVersion, r.rawLevelsValidatorVersion() );
    const QString reasons[3] = { QStringLiteral( "budget" ), QStringLiteral( "frames" ), QStringLiteral( "error" ) };
    for( const QString &reason : reasons )
    {
        ReceiptSettings incomplete = r;
        incomplete.setRawLevelsVerdict( QStringLiteral( "b=abstain:%1 w=abstain:%1" ).arg( reason ) );
        incomplete.setRawLevelsMeasuredBlack( -1 );
        incomplete.setRawLevelsMeasuredWhite( -1 );
        incomplete.setRawBlack( 21740 );
        incomplete.setRawWhite( 16200 );
        h.calls = 0;
        const rawlevels::Resolution res = resolve( &incomplete, clip, h );
        ASSERT_TRUE( h.calls > 0 );
        ASSERT_TRUE( res.action == QStringLiteral( "remeasured" ) );
        ASSERT_EQ( 20480, incomplete.rawBlack() );
        ASSERT_TRUE( incomplete.rawWhite() >= 5990 && incomplete.rawWhite() <= 6000 );
    }

    Clip agreeing( 2047, 6000 );
    ReceiptSettings agrees;
    resolve( &agrees, agreeing, h );
    ASSERT_TRUE( agrees.rawLevelsVerdict() == QStringLiteral( "b=agrees w=agrees" ) );
    h.calls = 0;
    resolve( &agrees, agreeing, h );
    ASSERT_EQ( 0, h.calls ); // control: a measured "agrees" stamp is reused
    agrees.setRawLevelsMeasuredBlack( -1 );
    agrees.setRawLevelsMeasuredWhite( -1 );
    h.calls = 0;
    resolve( &agrees, agreeing, h );
    ASSERT_TRUE( h.calls > 0 );

    // r12 (sol r9 B5): the badge needs a stamp this process measured, so the User receipt is resolved here first (a
    // hand-set 20480/8000 over a 2048/16200 clip that clips at exactly 16200: b=agrees w=agrees, measured 2048/16200),
    // then its measurement is taken off the record for the first check
    Harness atHeader;
    atHeader.scene = fieldScene();
    atHeader.scene.clipValue = 16200;
    atHeader.scene.clipSpread = 0;
    Clip userClip( 2048, 16200 );
    ReceiptSettings user;
    user.setRawBlack( 20480 );
    user.setRawWhite( 8000 );
    resolve( &user, userClip, atHeader );
    std::printf( "[R3A2] setup verdict=%s measured=%d/%d\n", user.rawLevelsVerdict().toLatin1().constData(),
                 user.rawLevelsMeasuredBlack(), user.rawLevelsMeasuredWhite() );
    user.setRawLevelsMeasuredBlack( -1 );
    user.setRawLevelsMeasuredWhite( -1 );
    user.setRawLevelsSource( rawlevels::SourceUser );
    user.setRawLevelsHeaderBlack( 2048 );
    user.setRawLevelsHeaderWhite( 16200 );
    user.setRawBlack( 20480 );
    user.setRawWhite( 8000 );
    user.setRawLevelsVerdict( QStringLiteral( "b=agrees w=agrees" ) );
    ASSERT_TRUE( rawlevels::tooltipText( &user ).isEmpty() );
    user.setRawLevelsMeasuredBlack( 2048 );
    user.setRawLevelsMeasuredWhite( 16200 );
    ASSERT_TRUE( rawlevels::tooltipText( &user ) == QStringLiteral( "hand-set; data suggests 2048/16200" ) );
}

// A5: a default receipt built from clip A carries no Look Assist baseline RAW pair either (-1 = the header).
TEST(RawLevelsValidator, R3A5_ADefaultReceiptCarriesNoLookAssistBaselineRawPair)
{
    ReceiptSettings fromA;
    fromA.setLookAssistBaselineValid( true );
    fromA.setLookAssistBaselineRawBlack( 21000 );
    fromA.setLookAssistBaselineRawWhite( 6000 );
    rawlevels::clearClipLocalRawLevels( &fromA );
    ASSERT_EQ( -1, fromA.lookAssistBaselineRawBlack() );
    ASSERT_EQ( -1, fromA.lookAssistBaselineRawWhite() );
}

// A7: Revert on a clip whose own header pair is 2048/2200 (a 152-code gap) pins exactly that pair, on every open.
TEST(RawLevelsValidator, R3A7_TheHeaderPairIsNeverRefused)
{
    Harness h;
    Clip clip( 2048, 2200 );
    ReceiptSettings r;
    r.setRawLevelsSource( rawlevels::SourceHeaderPinned );
    r.setRawBlack( 20480 );
    r.setRawWhite( 6000 );
    for( int open = 0; open < 2; ++open )
    {
        const rawlevels::Resolution res = resolve( &r, clip, h );
        ASSERT_EQ( 20480, r.rawBlack() );
        ASSERT_EQ( 2200, r.rawWhite() );
        ASSERT_EQ( rawlevels::SourceHeaderPinned, r.rawLevelsSource() );
        ASSERT_FALSE( res.action.contains( QStringLiteral( "inverted_pair_refused" ) ) );
    }
}

// A7 (fractional black; exactness, so a generated sweep against an exact rational oracle): a pasted black of B tenths
// under a measured white correction to 6000 keeps that correction iff the exact gap 6000 - B/10 is at least 256 codes.
TEST(RawLevelsValidator, R3A7_TheGapIsComparedExactlyInTenths)
{
    struct Fraction
    {
        long long num;
        long long den;
        bool operator<( const Fraction &o ) const { return num * o.den < o.num * den; } // den > 0
    };
    const Fraction minGap{ 256, 1 };
    int refusedCount = 0;
    int keptCount = 0;
    for( int blackX10 = 57400; blackX10 <= 57500; ++blackX10 )
    {
        Clip clip( 2048, 16200 );
        ReceiptSettings pasted;
        pasted.setRawLevelsSource( rawlevels::SourcePasted );
        pasted.setRawBlack( blackX10 );
        pasted.setRawWhite( 16200 );
        const rawlevels::Resolution res = rawlevels::resolveReceiptRawLevels(
            &pasted, &clip.video, rawlevels::importPolicy( true ),
            siteReader( []( uint32_t, int, int k ) -> uint16_t { return k < 64 ? 6000 : 3000; } ), fakeClock() );
        // r12 (sol r9 B1): the pasted pair is judged as the claim, so the white edge is range-checked against the PASTED
        // black in effect (rounded to whole codes) inside the validator; finish() still refuses the rest exactly in tenths.
        const int claimBlack = static_cast<int>( std::lround( blackX10 / 10.0 ) );
        const bool validatorRefuses = 6000 - claimBlack < 256;
        ASSERT_TRUE( res.verdict.white == ( validatorRefuses ? Decision::Abstain : Decision::Corrected ) );
        ASSERT_EQ( validatorRefuses ? 16200 : 6000, res.verdict.whiteToApply );
        ASSERT_TRUE( !validatorRefuses || res.verdict.whiteReason == QStringLiteral( "range" ) );
        const Fraction gap{ 6000LL * 10 - blackX10, 10 };
        const bool oracleRefuses = gap < minGap;
        ASSERT_TRUE( !validatorRefuses || oracleRefuses ); // the rounding never refuses a pair the exact oracle keeps
        ASSERT_EQ( blackX10, pasted.rawBlack() );
        ASSERT_EQ( oracleRefuses ? 16200 : 6000, pasted.rawWhite() );
        ASSERT_EQ( oracleRefuses && !validatorRefuses, res.action.contains( QStringLiteral( "inverted_pair_refused" ) ) );
        if( oracleRefuses ) ++refusedCount; else ++keptCount;
    }
    ASSERT_EQ( 60, refusedCount );   // 57441 .. 57500
    ASSERT_EQ( 41, keptCount );      // 57400 .. 57440 (57440 is exactly 256.0)
}

// A11 (advisory): no Unicode line break or control character survives into the one-line verdict log field.
TEST(RawLevelsValidator, R3A11_TheVerdictLogFieldCarriesNoLineBreakOfAnyKind)
{
    const ushort breaks[] = { 0x0B, 0x0C, 0x1C, 0x1D, 0x1E, 0x85, 0x2028, 0x2029, 0x0A, 0x0D, 0x01, 0x7F };
    rawlevels::Resolution r;
    QString verdict = QStringLiteral( "b=agrees" );
    for( const ushort code : breaks ) verdict += QChar( code );
    verdict += QStringLiteral( " w=agrees" );
    r.verdictText = verdict;
    const QString fields = rawlevels::formatRawLevelsFields( r );
    for( const ushort code : breaks ) ASSERT_FALSE( fields.contains( QChar( code ) ) );
    ASSERT_TRUE( fields.contains( QStringLiteral( "verdict=\"b=agrees" ) ) );
    ASSERT_TRUE( fields.contains( QStringLiteral( " w=agrees\"" ) ) );
}

// A13: a measurement that cannot allocate (or whose reader throws) abstains with reason "error"; nothing escapes the import.
TEST(RawLevelsValidator, R3A13_AThrowingMeasurementAbstainsInsteadOfEscaping)
{
    const int kinds = 2;
    for( int kind = 0; kind < kinds; ++kind )
    {
        Clip clip( 2174, 16200 );
        ReceiptSettings r;
        bool escaped = false;
        rawlevels::Resolution res;
        const rawlevels::FrameReader throwing = [kind]( uint32_t, uint16_t * ) -> bool
        {
            if( kind == 0 ) throw std::bad_alloc();
            throw std::runtime_error( "reader failed" );
        };
        try
        {
            res = rawlevels::resolveReceiptRawLevels( &r, &clip.video, rawlevels::importPolicy( true ), throwing, fakeClock() );
        }
        catch( ... )
        {
            escaped = true;
        }
        ASSERT_FALSE( escaped );
        ASSERT_TRUE( res.verdict.blackReason == QStringLiteral( "error" ) );
        ASSERT_TRUE( res.verdict.whiteReason == QStringLiteral( "error" ) );
        ASSERT_EQ( 21740, r.rawBlack() );
        ASSERT_EQ( 16200, r.rawWhite() );
        ASSERT_TRUE( r.rawLevelsValidatorVersion() != rawlevels::kValidatorVersion ); // re-measured on the next open
        Harness h;
        h.scene = fieldScene();
        h.calls = 0;
        resolve( &r, clip, h );
        ASSERT_TRUE( h.calls > 0 );
        ASSERT_EQ( 20480, r.rawBlack() );
    }
}

// ---- r4/r5: Grok G4-G6 and adversary pass 6 (877fb79e) A1/A2/A4: RED rows, fed each finding's input -------------------

namespace
{

bool writeBytes( const QString &path, const QByteArray &bytes )
{
    QFile f( path );
    if( !f.open( QIODevice::WriteOnly ) ) return false;
    return f.write( bytes ) == bytes.size();
}

}

// G5 / A1: a recording split over several files reads frames from every chunk; the key covers each chunk's size and
// mtime, so a chunk replaced in place is re-measured instead of reusing a stale auto stamp. The key derives the chunk
// names from the path's last two characters (as load_all_chunks does), so the synthetic main file here is "take.Mxx"
// and its chunks are "take.M00" and "take.M01".
TEST(RawLevelsValidator, R4G5_ReplacingAChunkChangesTheKeyAndRemeasures)
{
    QTemporaryDir dir;
    ASSERT_TRUE( dir.isValid() );
    const QString mainFile = dir.filePath( QStringLiteral( "take.Mxx" ) );
    const QString chunk0 = dir.filePath( QStringLiteral( "take.M00" ) );
    const QString chunk1 = dir.filePath( QStringLiteral( "take.M01" ) );
    ASSERT_TRUE( writeBytes( mainFile, QByteArray( 64, 'm' ) ) );
    ASSERT_TRUE( writeBytes( chunk0, QByteArray( 32, 'a' ) ) );
    ASSERT_TRUE( writeBytes( chunk1, QByteArray( 32, 'b' ) ) );
    QByteArray path = mainFile.toLocal8Bit();

    Harness h;
    h.scene = fieldScene();
    Clip clip( 2174, 16200 );
    clip.video.path = path.data();
    clip.video.filenum = 3;
    const QString before = rawlevels::clipKey( &clip.video );
    ReceiptSettings r;
    resolve( &r, clip, h );
    ASSERT_EQ( rawlevels::SourceAuto, r.rawLevelsSource() );
    h.calls = 0;
    resolve( &r, clip, h );
    ASSERT_EQ( 0, h.calls ); // control: an unchanged recording reuses its stamp

    // a different size of the second chunk
    ASSERT_TRUE( writeBytes( chunk1, QByteArray( 48, 'c' ) ) );
    const QString resized = rawlevels::clipKey( &clip.video );
    ASSERT_TRUE( resized != before );
    h.calls = 0;
    resolve( &r, clip, h );
    ASSERT_TRUE( h.calls > 0 );

    // the same size, another modification time, in the first chunk
    {
        QFile f( chunk0 );
        ASSERT_TRUE( f.open( QIODevice::ReadWrite ) );
        ASSERT_TRUE( f.setFileTime( QDateTime::fromMSecsSinceEpoch( 1500000000000LL ), QFileDevice::FileModificationTime ) );
    }
    const QString touched = rawlevels::clipKey( &clip.video );
    ASSERT_TRUE( touched != resized );
    h.calls = 0;
    resolve( &r, clip, h );
    ASSERT_TRUE( h.calls > 0 );

    // a single-file clip's key names no chunk (unchanged by the fix)
    clip.video.filenum = 1;
    ASSERT_FALSE( rawlevels::clipKey( &clip.video ).contains( QStringLiteral( "|c" ) ) );
}

// A2: a stored verdict token with anything after a known decision or reason is not a result, so it is re-measured.
TEST(RawLevelsValidator, R4A2_AVerdictTokenWithASuffixIsNotReused)
{
    Harness h;
    h.scene = fieldScene();
    Clip clip( 2174, 16200 );
    ReceiptSettings r;
    resolve( &r, clip, h );
    ASSERT_TRUE( r.rawLevelsVerdict() == QStringLiteral( "b=corrected w=corrected" ) );
    h.calls = 0;
    resolve( &r, clip, h );
    ASSERT_EQ( 0, h.calls ); // control: the exact stored tokens are reused
    const QString malformed[] = { QStringLiteral( "b=corrected:x w=corrected" ),
                                  QStringLiteral( "b=corrected w=corrected:x" ),
                                  QStringLiteral( "b=corrected w=abstain:budget:x" ),
                                  QStringLiteral( "b=corrected w=abstain:no_such_reason" ) };
    for( const QString &verdict : malformed )
    {
        ReceiptSettings stored = r;
        stored.setRawLevelsVerdict( verdict );
        h.calls = 0;
        resolve( &stored, clip, h );
        ASSERT_TRUE( h.calls > 0 );
        ASSERT_TRUE( stored.rawLevelsVerdict() == QStringLiteral( "b=corrected w=corrected" ) );
    }
}

// A2: a stored pair finish() would refuse to write (white within 256 codes of black, not the header pair) is not a
// reusable result.
TEST(RawLevelsValidator, R4A2_AStoredInvertedPairIsRemeasured)
{
    Harness h;
    h.scene = fieldScene();
    Clip clip( 2174, 16200 );
    ReceiptSettings r;
    resolve( &r, clip, h );
    ReceiptSettings inverted = r;
    inverted.setRawBlack( 20480 );
    inverted.setRawWhite( 2100 );
    h.calls = 0;
    resolve( &inverted, clip, h );
    ASSERT_TRUE( h.calls > 0 );
    ASSERT_EQ( 20480, inverted.rawBlack() );
    ASSERT_TRUE( inverted.rawWhite() >= 5990 && inverted.rawWhite() <= 6000 );
}

// A2 (a parser, so a generated sweep against an exact oracle): strictReceiptInt accepts exactly what writeReceiptXml
// writes, an optional '-' and 1..9 ASCII digits, and maps everything else to the field's not-on-record value.
TEST(RawLevelsValidator, R4A2_StrictReceiptIntMatchesAnExactOracle)
{
    auto oracle = []( const std::string &s, int notOnRecord ) -> long long
    {
        size_t i = ( !s.empty() && s[0] == '-' ) ? 1 : 0;
        const size_t digits = s.size() - i;
        if( digits < 1 || digits > 9 ) return notOnRecord;
        long long v = 0;
        for( ; i < s.size(); ++i )
        {
            if( s[i] < '0' || s[i] > '9' ) return notOnRecord;
            v = v * 10 + ( s[i] - '0' );
        }
        return s[0] == '-' ? -v : v;
    };
    const char alphabet[] = { '0', '1', '5', '9', '-', '+', ' ', 'a', '.', 'x' };
    std::mt19937 rng( 20261205u );
    int accepted = 0;
    int refused = 0;
    for( int n = 0; n < 20000; ++n )
    {
        const int len = static_cast<int>( rng() % 12 );
        std::string s;
        for( int k = 0; k < len; ++k ) s += alphabet[rng() % sizeof( alphabet )];
        const int notOnRecord = ( n & 1 ) ? -1 : 0;
        const long long expect = oracle( s, notOnRecord );
        ASSERT_EQ( expect, static_cast<long long>( rawlevels::strictReceiptInt( QString::fromStdString( s ), notOnRecord ) ) );
        if( expect == notOnRecord ) ++refused; else ++accepted;
    }
    ASSERT_TRUE( accepted > 100 );
    ASSERT_TRUE( refused > 100 );
    // every value the writer can produce reads back exactly
    std::uniform_int_distribution<int> any( -999999999, 999999999 );
    for( int n = 0; n < 5000; ++n )
    {
        const int v = any( rng );
        ASSERT_EQ( v, rawlevels::strictReceiptInt( QString::number( v ), -1 ) );
    }
    ASSERT_EQ( -1, rawlevels::strictReceiptInt( QString(), -1 ) );
    ASSERT_EQ( -1, rawlevels::strictReceiptInt( QStringLiteral( " 6000" ), -1 ) );
    ASSERT_EQ( -1, rawlevels::strictReceiptInt( QStringLiteral( "+6000" ), -1 ) );
    ASSERT_EQ( -1, rawlevels::strictReceiptInt( QStringLiteral( "1234567890" ), -1 ) );
    ASSERT_EQ( 0, rawlevels::strictReceiptInt( QStringLiteral( "0" ), -1 ) );
}

// A2: through the XML reader, an empty or non-numeric measurement is "not on record" (-1), never a measured 0.
TEST(RawLevelsValidator, R4A2_AnEmptyReceiptNumberIsNotOnRecord)
{
    const QByteArray xml = "<x><rawLevelsMeasuredWhite></rawLevelsMeasuredWhite><rawLevelsMeasuredBlack>2048x"
                           "</rawLevelsMeasuredBlack><rawLevelsHeaderWhite>16200</rawLevelsHeaderWhite>"
                           "<rawLevelsSource> 1</rawLevelsSource></x>";
    QXmlStreamReader reader( xml );
    ReceiptSettings r;
    r.setRawLevelsMeasuredWhite( 77 );
    r.setRawLevelsMeasuredBlack( 77 );
    r.setRawLevelsSource( 3 );
    while( !reader.atEnd() )
    {
        reader.readNext();
        rawlevels::readReceiptXmlElement( &reader, &r );
    }
    ASSERT_EQ( -1, r.rawLevelsMeasuredWhite() );
    ASSERT_EQ( -1, r.rawLevelsMeasuredBlack() );
    ASSERT_EQ( 16200, r.rawLevelsHeaderWhite() );
    ASSERT_EQ( 0, r.rawLevelsSource() );
}

// G4 / A4: --resume credits frames only when the attempt that wrote them recorded exactly this attempt's levels: the
// 2174/16200 credited prefix is not continued under a 2048/6000 resolution, nor without a record.
TEST(RawLevelsValidator, R4G4_ResumeCreditsAPrefixOnlyUnderTheSameLevels)
{
    const std::string wrote = batch_resume::rawLevelsRecord( 2174, 16200, rawlevels::SourceAuto, true );
    const std::string now = batch_resume::rawLevelsRecord( 2048, 6000, rawlevels::SourceAuto, true );
    ASSERT_TRUE( wrote != now );
    ASSERT_EQ( 0u, batch_resume::resumeCutInForLevels( 40, 0, wrote, now ) );
    ASSERT_EQ( 10u, batch_resume::resumeCutInForLevels( 40, 10, std::string(), now ) );
    ASSERT_EQ( 40u, batch_resume::resumeCutInForLevels( 40, 0, now, now ) );
    // the provenance and the Raw Fix switch are part of the record
    ASSERT_TRUE( batch_resume::rawLevelsRecord( 2048, 6000, rawlevels::SourceUser, true ) != now );
    ASSERT_TRUE( batch_resume::rawLevelsRecord( 2048, 6000, rawlevels::SourceAuto, false ) != now );
    ASSERT_EQ( 0u, batch_resume::resumeCutInForLevels( 40, 0,
                   batch_resume::rawLevelsRecord( 2048, 6000, rawlevels::SourceAuto, false ), now ) );
    // nothing credited: the cut-in stands
    ASSERT_EQ( 5u, batch_resume::resumeCutInForLevels( 5, 5, wrote, now ) );
}

// ---- r6: pass 6 (877fb79e) A3, A7, A8, one RED row each on the adversary's input -----------------------------------

// pass 6 A7: sites 0 and 1 have a low tail at 2048 (64 samples per frame, the rest 3000), sites 2 and 3 are all zero.
// Two sites are not every site: the black neither corrects a 2174 header nor agrees with a 2048 one.
TEST(RawLevelsValidator, R6A7_TwoAllZeroSitesNeverCorroborateTheBlack)
{
    const auto spec = []( uint32_t, int site, int k ) -> uint16_t
    {
        if( site >= 2 ) return 0;
        return k < 64 ? 2048 : 3000;
    };
    const rawlevels::Verdict wrongHeader = rawlevels::validate( input( 2174, 16200, false, 2 ), siteReader( spec ), fakeClock() );
    std::printf( "[R6A7] header 2174: black=%s measured=%d apply=%d\n", rawlevels::decisionName( wrongHeader.black ),
                 wrongHeader.measuredBlack, wrongHeader.blackToApply );
    ASSERT_TRUE( wrongHeader.black == Decision::Abstain );
    ASSERT_TRUE( wrongHeader.blackReason == QStringLiteral( "black_unconfirmed" ) );
    ASSERT_EQ( 2174, wrongHeader.blackToApply );
    const rawlevels::Verdict rightHeader = rawlevels::validate( input( 2048, 16200, false, 2 ), siteReader( spec ), fakeClock() );
    std::printf( "[R6A7] header 2048: black=%s\n", rawlevels::decisionName( rightHeader.black ) );
    ASSERT_TRUE( rightHeader.black == Decision::Abstain );
    ASSERT_EQ( 2048, rightHeader.blackToApply );
    // control: the same low tail on all four sites corrects / agrees as before
    const auto every = []( uint32_t, int, int k ) -> uint16_t { return k < 64 ? 2048 : 3000; };
    ASSERT_TRUE( rawlevels::validate( input( 2174, 16200, false, 2 ), siteReader( every ), fakeClock() ).black
                 == Decision::Corrected );
    ASSERT_TRUE( rawlevels::validate( input( 2048, 16200, false, 2 ), siteReader( every ), fakeClock() ).black
                 == Decision::Agrees );
}

// pass 6 A8: an edge at 6000 in frames 0-3 (128 samples per site, the rest 3000); frame 4 has no edge and a small brighter
// patch on every site (6500). Scaled to this harness's 3072 samples per site per frame: ONE bright sample per site in
// frame 4 is above the one-frame limit (1e-4 x 3072 = 0.31) and below the aggregate one (1e-4 x 5 x 3072 = 1.54).
TEST(RawLevelsValidator, R6A8_ABrighterPatchInOneSampledFrameDisprovesTheEdge)
{
    auto spec = []( int brightInFrame4 )
    {
        return [brightInFrame4]( uint32_t frame, int, int k ) -> uint16_t
        {
            if( frame == 4 ) return k < brightInFrame4 ? 6500 : 3000;
            return k < 128 ? 6000 : 3000;
        };
    };
    const rawlevels::Verdict patched = rawlevels::validate( input( 2048, 16200, false, 5 ), siteReader( spec( 1 ) ), fakeClock() );
    std::printf( "[R6A8] patched: white=%s reason=%s measured=%d apply=%d\n", rawlevels::decisionName( patched.white ),
                 patched.whiteReason.toLatin1().constData(), patched.measuredWhite, patched.whiteToApply );
    ASSERT_TRUE( patched.white == Decision::Abstain );
    ASSERT_TRUE( patched.whiteReason == QStringLiteral( "brighter_than_edge" ) );
    ASSERT_EQ( 16200, patched.whiteToApply );
    // control: without the patch the same edge is corrected to 6000
    const rawlevels::Verdict clean = rawlevels::validate( input( 2048, 16200, false, 5 ), siteReader( spec( 0 ) ), fakeClock() );
    std::printf( "[R6A8] clean: white=%s apply=%d\n", rawlevels::decisionName( clean.white ), clean.whiteToApply );
    ASSERT_TRUE( clean.white == Decision::Corrected );
    ASSERT_EQ( 6000, clean.whiteToApply );
}

// pass 6 A3: with "Validate on import" off, an Auto-fix queued for a row that was not loaded meets a Fast Open one-frame
// preview first (session restore). That measurement is incomplete, so the queue must survive it, and the next full open
// still runs the Auto-fix (it used to stamp version 0, drop the queue and keep the uncorrected white 16200 as Auto).
TEST(RawLevelsValidator, R6A3_AQueuedAutoFixSurvivesAOneFrameFastOpenPreview)
{
    Harness h;
    h.scene = fieldScene();
    Clip clip( 2174, 16200 );
    ReceiptSettings r;
    r.setRawLevelsValidatorVersion( rawlevels::kForcePendingVersion );   // autoFixRawLevelsForRows on an unloaded row
    rawlevels::Policy gui = rawlevels::importPolicy( false );
    gui.honourQueuedWhenDisabled = true;                                  // MainWindow::rawLevelsImportPolicy

    clip.video.frames = 1;   // the Fast Open preview: a one-frame view
    const rawlevels::Resolution preview = rawlevels::resolveReceiptRawLevels( &r, &clip.video, gui, h.reader(), fakeClock() );
    std::printf( "[R6A3] preview action=%s version=%d white=%d\n", preview.action.toLatin1().constData(),
                 r.rawLevelsValidatorVersion(), r.rawWhite() );
    ASSERT_TRUE( preview.measured );
    ASSERT_EQ( rawlevels::kForcePendingVersion, r.rawLevelsValidatorVersion() );

    clip.video.frames = 5;   // the full open
    const rawlevels::Resolution full = rawlevels::resolveReceiptRawLevels( &r, &clip.video, gui, h.reader(), fakeClock() );
    std::printf( "[R6A3] full action=%s version=%d pair=%d/%d\n", full.action.toLatin1().constData(),
                 r.rawLevelsValidatorVersion(), r.rawBlack(), r.rawWhite() );
    ASSERT_TRUE( full.measured );
    ASSERT_EQ( rawlevels::SourceAuto, r.rawLevelsSource() );
    ASSERT_TRUE( r.rawWhite() >= 5990 && r.rawWhite() <= 6000 );
    ASSERT_EQ( rawlevels::kValidatorVersion, r.rawLevelsValidatorVersion() );
    // a complete open consumed the queue: the next open reuses, it does not re-measure
    h.calls = 0;
    rawlevels::resolveReceiptRawLevels( &r, &clip.video, gui, h.reader(), fakeClock() );
    ASSERT_EQ( 0, h.calls );
}

// r6 pass 7 (b6d19a48) A6: a deliberate User / Pasted pair with a narrow gap (20480 / 2100 over a 2048/6000 header) is
// measured ONCE; the complete stamp then holds, so later opens read no frame and the pair stays as it is.
TEST(RawLevelsValidator, R6P7A6_ADeliberatePairIsMeasuredOncePerCompleteStamp)
{
    const auto spec = []( uint32_t, int, int k ) -> uint16_t { return k < 64 ? 6000 : 2048; };
    for( const int source : { rawlevels::SourceUser, rawlevels::SourcePasted } )
    {
        Clip clip( 2048, 6000 );
        ReceiptSettings r;
        r.setRawLevelsSource( source );
        r.setRawBlack( 20480 );
        r.setRawWhite( 2100 );
        int calls = 0;
        const rawlevels::Resolution first = rawlevels::resolveReceiptRawLevels( &r, &clip.video, rawlevels::importPolicy( true ),
                                                                              siteReader( spec, &calls ), fakeClock() );
        std::printf( "[R6P7A6] source=%d first action=%s calls=%d version=%d\n", source, first.action.toLatin1().constData(),
                     calls, r.rawLevelsValidatorVersion() );
        ASSERT_TRUE( calls > 0 );
        ASSERT_EQ( rawlevels::kValidatorVersion, r.rawLevelsValidatorVersion() );
        calls = 0;
        const rawlevels::Resolution second = rawlevels::resolveReceiptRawLevels( &r, &clip.video, rawlevels::importPolicy( true ),
                                                                               siteReader( spec, &calls ), fakeClock() );
        std::printf( "[R6P7A6] source=%d second action=%s calls=%d\n", source, second.action.toLatin1().constData(), calls );
        ASSERT_EQ( 0, calls );
        ASSERT_EQ( 20480, r.rawBlack() );
        ASSERT_EQ( 2100, r.rawWhite() );
        ASSERT_EQ( source, r.rawLevelsSource() );
    }
}

// ---- r8: adversary pass 7 (b6d19a48) A5: the clip key covers the sampled frames' payload bytes ----------------------
// The synthetic main file is "take.Mxx" (as in R4G5): clipKey derives chunk names from the path's last two characters.

namespace
{

/* five frames of 16 payload bytes each, laid out after a 32-byte header; frame i at offset 32 + 16 * i */
void indexFivePayloads( std::vector<frame_index_t> *index, uint16_t chunk )
{
    index->assign( 5, frame_index_t{} );
    for( uint32_t i = 0; i < 5; ++i )
    {
        ( *index )[i].frame_type = 1;
        ( *index )[i].chunk_num = chunk;
        ( *index )[i].frame_number = i;
        ( *index )[i].frame_size = 16;
        ( *index )[i].frame_offset = 32 + 16ull * i;
    }
}

QByteArray fivePayloads( char fill )
{
    return QByteArray( 32, 'h' ) + QByteArray( 5 * 16, fill );
}

bool setMtime( const QString &path, qint64 ms )
{
    QFile f( path );
    if( !f.open( QIODevice::ReadWrite ) ) return false;
    return f.setFileTime( QDateTime::fromMSecsSinceEpoch( ms ), QFileDevice::FileModificationTime );
}

}

// A5: a replacement with the same name, GUID, frames, size and modification time but other highlight samples is
// re-measured; before r8 the metadata-only key matched and the old Auto result was reused with zero reads.
TEST(RawLevelsValidator, R8P7A5_ASamePayloadSizeAndTimeReplacementIsRemeasured)
{
    QTemporaryDir dir;
    ASSERT_TRUE( dir.isValid() );
    const QString mainFile = dir.filePath( QStringLiteral( "take.Mxx" ) );
    ASSERT_TRUE( writeBytes( mainFile, fivePayloads( 'a' ) ) );
    ASSERT_TRUE( setMtime( mainFile, 1500000000000LL ) );
    QByteArray path = mainFile.toLocal8Bit();
    std::vector<frame_index_t> index;
    indexFivePayloads( &index, 0 );

    Harness h;
    h.scene = fieldScene();
    Clip clip( 2174, 16200 );
    clip.video.path = path.data();
    clip.video.filenum = 1;
    clip.video.MLVI.fileGuid = 0x1234;
    clip.video.video_index = index.data();
    const QString before = rawlevels::clipKey( &clip.video );
    ReceiptSettings r;
    resolve( &r, clip, h );
    ASSERT_EQ( rawlevels::SourceAuto, r.rawLevelsSource() );
    h.calls = 0;
    resolve( &r, clip, h );
    ASSERT_EQ( 0, h.calls ); // control: an unchanged recording reuses its stamp

    // the main file's payloads replaced in place: same length, same mtime
    ASSERT_TRUE( writeBytes( mainFile, fivePayloads( 'b' ) ) );
    ASSERT_TRUE( setMtime( mainFile, 1500000000000LL ) );
    const QString replaced = rawlevels::clipKey( &clip.video );
    std::printf( "[R8P7A5] main key changed=%d\n", replaced != before ? 1 : 0 );
    ASSERT_TRUE( replaced != before );
    h.calls = 0;
    resolve( &r, clip, h );
    ASSERT_TRUE( h.calls > 0 );

    // sibling (RawLevelsValidator.cpp chunk identity): a chunk replaced in place with the same size and time
    const QString chunk0 = dir.filePath( QStringLiteral( "take.M00" ) );
    ASSERT_TRUE( writeBytes( chunk0, fivePayloads( 'c' ) ) );
    ASSERT_TRUE( setMtime( chunk0, 1500000000000LL ) );
    clip.video.filenum = 2;
    indexFivePayloads( &index, 1 );
    clip.video.video_index = index.data();
    const QString chunkBefore = rawlevels::clipKey( &clip.video );
    resolve( &r, clip, h );
    h.calls = 0;
    resolve( &r, clip, h );
    ASSERT_EQ( 0, h.calls ); // control
    ASSERT_TRUE( writeBytes( chunk0, fivePayloads( 'd' ) ) );
    ASSERT_TRUE( setMtime( chunk0, 1500000000000LL ) );
    const QString chunkAfter = rawlevels::clipKey( &clip.video );
    std::printf( "[R8P7A5] chunk key changed=%d\n", chunkAfter != chunkBefore ? 1 : 0 );
    ASSERT_TRUE( chunkAfter != chunkBefore );
    h.calls = 0;
    resolve( &r, clip, h );
    ASSERT_TRUE( h.calls > 0 );
}

// A5: a payload the key cannot read (an offset past the end of the file) never vouches for a stamp.
TEST(RawLevelsValidator, R8P7A5_AnUnreadablePayloadNeverReusesTheStamp)
{
    QTemporaryDir dir;
    ASSERT_TRUE( dir.isValid() );
    const QString mainFile = dir.filePath( QStringLiteral( "take.Mxx" ) );
    ASSERT_TRUE( writeBytes( mainFile, fivePayloads( 'a' ) ) );
    QByteArray path = mainFile.toLocal8Bit();
    std::vector<frame_index_t> index;
    indexFivePayloads( &index, 0 );
    index[4].frame_offset = 1u << 20; // past the end of the file

    Harness h;
    h.scene = fieldScene();
    Clip clip( 2174, 16200 );
    clip.video.path = path.data();
    clip.video.filenum = 1;
    clip.video.video_index = index.data();
    ReceiptSettings r;
    resolve( &r, clip, h );
    h.calls = 0;
    resolve( &r, clip, h );
    std::printf( "[R8P7A5] unreadable second calls=%d\n", h.calls );
    ASSERT_TRUE( h.calls > 0 );
}

// ---- r10: sol r9 key blockers 2, 4 (batch reader) and 7 ------------------------------------------------------------

// sol r9 blocker 2: a material patch at the TOP code (16383 on a 14-bit clip) in one sampled frame disproves a lower
// edge, as the same patch one code lower already does. 64 photosites (16 per Bayer site, far above 1e-4 of a site) at
// the top code in frame 1. On 2c0434e8 every brighter-sample check stopped at bins - 2, so the patch was invisible and
// the white was "corrected" from 16383 to the 6000 scene peak.
TEST(RawLevelsValidator, R10S2_APatchAtTheTopCodeDisprovesALowerEdge)
{
    for( const int patchCode : { 16382, 16383 } )
    {
        Harness h;
        h.scene = fieldScene();
        const rawlevels::FrameReader base = h.reader();
        const rawlevels::FrameReader reader = [base, patchCode]( uint32_t frame, uint16_t *buf ) -> bool
        {
            if( !base( frame, buf ) ) return false;
            if( frame == 1 )
                for( int k = 0; k < 64; ++k ) buf[static_cast<size_t>( 10 + k / 8 ) * kW + 20 + k % 8] = static_cast<uint16_t>( patchCode );
            return true;
        };
        const rawlevels::Verdict v = rawlevels::validate( input( 2048, 16383, true ), reader, fakeClock() );
        std::printf( "[R10S2] patch=%d white=%s apply=%d reason=%s\n", patchCode,
                     v.white == Decision::Corrected ? "corrected" : v.white == Decision::Agrees ? "agrees" : "abstain",
                     v.whiteToApply, v.whiteReason.toLatin1().constData() );
        ASSERT_TRUE( v.white != Decision::Corrected );
        ASSERT_EQ( 16383, v.whiteToApply );
    }
    // control: without the patch the same scene IS corrected to its edge, so the rows above are not vacuous
    Harness h;
    h.scene = fieldScene();
    const rawlevels::Verdict control = rawlevels::validate( input( 2048, 16383, true ), h.reader(), fakeClock() );
    ASSERT_TRUE( control.white == Decision::Corrected );
    ASSERT_TRUE( control.whiteToApply >= 5990 && control.whiteToApply <= 6000 );
}

// sol r9 blocker 7: the clip key's payload digest covers every byte the decoder reads. An uncompressed 8x8 14-bit frame
// unpacks 112 packed bytes from its offset even when the index says 96, so a change in bytes 96..111 changes what is
// measured. On 2c0434e8 the digest hashed the 96 indexed bytes only and the key did not change.
TEST(RawLevelsValidator, R10S7_TheDigestCoversTheBytesTheDecoderReads)
{
    QTemporaryDir dir;
    ASSERT_TRUE( dir.isValid() );
    const QString mainFile = dir.filePath( QStringLiteral( "take.Mxx" ) );
    QByteArray bytes = QByteArray( 32, 'h' ) + QByteArray( 5 * 112, 'a' );
    ASSERT_TRUE( writeBytes( mainFile, bytes ) );
    QByteArray path = mainFile.toLocal8Bit();
    std::vector<frame_index_t> index( 5, frame_index_t{} );
    for( uint32_t i = 0; i < 5; ++i )
    {
        index[i].frame_type = 1;
        index[i].frame_number = i;
        index[i].frame_size = 96;
        index[i].frame_offset = 32 + 112ull * i;
    }
    Clip clip( 2048, 16383 );
    clip.video.MLVI.videoClass = 1; // uncompressed
    clip.video.RAWI.xRes = 8;
    clip.video.RAWI.yRes = 8;
    clip.video.path = path.data();
    clip.video.filenum = 1;
    clip.video.video_index = index.data();
    const QString before = rawlevels::clipKey( &clip.video );
    bytes[32 + 100] = 'z'; // inside frame 0's packed extent, past its indexed 96 bytes
    ASSERT_TRUE( writeBytes( mainFile, bytes ) );
    const QString after = rawlevels::clipKey( &clip.video );
    std::printf( "[R10S7] key changed=%d unreadable=%d\n", after != before ? 1 : 0, after.endsWith( QStringLiteral( "|h!" ) ) ? 1 : 0 );
    ASSERT_TRUE( !before.endsWith( QStringLiteral( "|h!" ) ) );
    ASSERT_TRUE( after != before );
}

namespace
{
QString writeReceiptWith( const QTemporaryDir &dir, const QString &leaf, const QByteArray &inner )
{
    QFile base( repo_file_path( QStringLiteral( "receipts/FastProxy.marxml" ) ) );
    if( !base.open( QIODevice::ReadOnly ) ) return QString();
    QByteArray text = base.readAll();
    text.replace( "</receipt>", inner + "\n</receipt>" );
    const QString path = dir.filePath( leaf );
    return writeBytes( path, text ) ? path : QString();
}
}

// sol r9 blocker 4 (batch reader; f89f0590 A14): an element written directly after a RAW level element (no whitespace
// between them) is read, and a RAW level that is not a number refuses the receipt instead of becoming 0. On 2c0434e8 the
// loader's readNext() after </rawWhite> stepped onto <rawLevelsSource> and the loop's own readNext() skipped it, so the
// pin was lost; and "oops" loaded as white 0.
TEST(RawLevelsValidator, R10S4_TheBatchReaderKeepsAdjacentElementsAndRefusesNonNumericLevels)
{
    QTemporaryDir dir;
    ASSERT_TRUE( dir.isValid() );
    QString error;
    const QString adjacent = writeReceiptWith( dir, QStringLiteral( "adjacent.marxml" ),
                                               "<rawWhite>16200</rawWhite><rawLevelsSource>3</rawLevelsSource>" );
    ASSERT_TRUE( !adjacent.isEmpty() );
    ReceiptSettings read;
    ASSERT_TRUE( ReceiptLoader::loadFromFile( adjacent, &read, &error ) );
    std::printf( "[R10S4] adjacent white=%d source=%d\n", read.rawWhite(), read.rawLevelsSource() );
    ASSERT_EQ( 16200, read.rawWhite() );
    ASSERT_EQ( 3, read.rawLevelsSource() );
    // sibling: a chain of three adjacent provenance elements, then an ordinary element
    const QString chain = writeReceiptWith( dir, QStringLiteral( "chain.marxml" ),
        "<rawLevelsHeaderBlack>2174</rawLevelsHeaderBlack><rawLevelsHeaderWhite>16200</rawLevelsHeaderWhite>"
        "<rawLevelsMeasuredWhite>5998</rawLevelsMeasuredWhite><rawBlack>20480</rawBlack>" );
    ReceiptSettings chained;
    ASSERT_TRUE( ReceiptLoader::loadFromFile( chain, &chained, &error ) );
    ASSERT_EQ( 2174, chained.rawLevelsHeaderBlack() );
    ASSERT_EQ( 16200, chained.rawLevelsHeaderWhite() );
    ASSERT_EQ( 5998, chained.rawLevelsMeasuredWhite() );
    ASSERT_EQ( 20480, chained.rawBlack() );
    for( const QByteArray &bad : { QByteArray( "<rawWhite>oops</rawWhite>" ), QByteArray( "<rawBlack>20x</rawBlack>" ),
                                   QByteArray( "<rawWhite></rawWhite>" ) } )
    {
        const QString path = writeReceiptWith( dir, QStringLiteral( "bad.marxml" ), bad );
        ReceiptSettings refused;
        error.clear();
        const bool ok = ReceiptLoader::loadFromFile( path, &refused, &error );
        std::printf( "[R10S4] %s ok=%d error=%s\n", bad.constData(), ok ? 1 : 0, error.toLatin1().constData() );
        ASSERT_FALSE( ok );
    }
}

// ---- r12: sol r9 B1 (batch half) and B5, RED rows fed each repro's input ---------------------------------------------

// sol r9 B1: a pasted pair (rawLevelsSource 4, which a batch --receipt carries in through ReceiptLoader and
// ReceiptApplier::applyToMlv) is judged as the CLAIM it is, not through the header's verdict. Header 2047/6000 with a
// pasted 16200 over a proven 6000 edge: the data contradicts the pasted white, so it is corrected to the edge (on 039f36ef
// the header "agreed" and 16200 stayed). Header 16200 with a pasted 6010 over the same edge: the data supports the pasted
// white, so 6010 stays (on 039f36ef the header's verdict rewrote it to the edge). Either way the stamp keeps the clip's
// real header pair.
TEST(RawLevelsValidator, R12B1_APastedWhiteTheDataContradictsIsCorrected)
{
    Harness h;
    h.scene = fieldScene();
    {
        Clip clip( 2047, 6000 );
        ReceiptSettings r;
        r.setRawLevelsSource( rawlevels::SourcePasted );
        r.setRawBlack( 20470 );
        r.setRawWhite( 16200 );
        const rawlevels::Resolution res = resolve( &r, clip, h );
        std::printf( "[R12B1] paste 2047/16200 over header 2047/6000: %s\n",
                     rawlevels::formatRawLevelsFields( res ).toLatin1().constData() );
        ASSERT_TRUE( res.action == QStringLiteral( "pasted_corrected" ) );
        ASSERT_TRUE( r.rawWhite() >= 5990 && r.rawWhite() <= 6000 );
        ASSERT_EQ( 20470, r.rawBlack() );
        ASSERT_EQ( 2047, r.rawLevelsHeaderBlack() );
        ASSERT_EQ( 6000, r.rawLevelsHeaderWhite() );
    }
}

TEST(RawLevelsValidator, R12B1_APastedWhiteTheDataSupportsIsKept)
{
    Harness h;
    h.scene = fieldScene();
    {
        Clip clip( 2047, 16200 );
        ReceiptSettings r;
        r.setRawLevelsSource( rawlevels::SourcePasted );
        r.setRawBlack( 20470 );
        r.setRawWhite( 6010 );
        const rawlevels::Resolution res = resolve( &r, clip, h );
        std::printf( "[R12B1] paste 2047/6010 over header 2047/16200: %s\n",
                     rawlevels::formatRawLevelsFields( res ).toLatin1().constData() );
        ASSERT_EQ( 6010, r.rawWhite() );
        ASSERT_EQ( 20470, r.rawBlack() );
        ASSERT_EQ( rawlevels::SourcePasted, r.rawLevelsSource() );
        ASSERT_EQ( 2047, r.rawLevelsHeaderBlack() );
        ASSERT_EQ( 16200, r.rawLevelsHeaderWhite() );
    }
}

// sol r9 B5: a stamp is reused only when THIS process measured it. Each repro starts from a real in-process resolve, then
// forges one field the way a hand-edited or foreign receipt carries it, under the clip's real key. On 039f36ef both
// forgeries were reused with zero reads.
TEST(RawLevelsValidator, R12B5_AForgedCorrectedWhiteIsNeverReused)
{
    Harness h;
    h.scene = fieldScene();
    // rawWhite 12000 with measuredWhite 12000 and w=corrected
    {
        Clip clip( 2174, 16200 );
        ReceiptSettings r;
        resolve( &r, clip, h );
        ASSERT_TRUE( r.rawLevelsVerdict() == QStringLiteral( "b=corrected w=corrected" ) );
        h.calls = 0;
        resolve( &r, clip, h );
        ASSERT_EQ( 0, h.calls ); // control: the stamp this process measured is reused
        r.setRawWhite( 12000 );
        r.setRawLevelsMeasuredWhite( 12000 );
        h.calls = 0;
        const rawlevels::Resolution res = resolve( &r, clip, h );
        std::printf( "[R12B5] forged white: calls=%d %s\n", h.calls,
                     rawlevels::formatRawLevelsFields( res ).toLatin1().constData() );
        ASSERT_TRUE( h.calls > 0 );
        ASSERT_TRUE( res.action == QStringLiteral( "remeasured" ) );
        ASSERT_TRUE( r.rawWhite() >= 5990 && r.rawWhite() <= 6000 );
    }
}

TEST(RawLevelsValidator, R12B5_AForgedAgreeingBlackMeasurementIsNeverReused)
{
    Harness h;
    h.scene = fieldScene();
    // b=agrees with measured black 3000 over header 2048
    {
        Clip clip( 2048, 16200 );
        ReceiptSettings r;
        resolve( &r, clip, h );
        ASSERT_TRUE( r.rawLevelsVerdict().startsWith( QStringLiteral( "b=agrees " ) ) );
        r.setRawLevelsMeasuredBlack( 3000 );
        h.calls = 0;
        const rawlevels::Resolution res = resolve( &r, clip, h );
        std::printf( "[R12B5] forged black: calls=%d %s\n", h.calls,
                     rawlevels::formatRawLevelsFields( res ).toLatin1().constData() );
        ASSERT_TRUE( h.calls > 0 );
        ASSERT_TRUE( r.rawLevelsMeasuredBlack() != 3000 );
    }
}

// sol r9 B5 sibling (tooltipText): the badge states a correction or a "data suggests" value only for a stamp this process
// measured. On 039f36ef the forged Auto receipt read "levels corrected: header 2174/16200 -> 2048/6000" and the forged
// User receipt "hand-set; data suggests 2048/6000".
TEST(RawLevelsValidator, R12B5_TheBadgeShowsOnlyAMeasurementThisProcessMade)
{
    ReceiptSettings forged;
    forged.setRawLevelsSource( rawlevels::SourceAuto );
    forged.setRawLevelsHeaderBlack( 2174 );
    forged.setRawLevelsHeaderWhite( 16200 );
    forged.setRawBlack( 20480 );
    forged.setRawWhite( 6000 );
    forged.setRawLevelsMeasuredBlack( 2048 );
    forged.setRawLevelsMeasuredWhite( 6000 );
    forged.setRawLevelsVerdict( QStringLiteral( "b=corrected w=corrected" ) );
    forged.setRawLevelsValidatorVersion( rawlevels::kValidatorVersion );
    forged.setRawLevelsClipKey( QStringLiteral( "forged|take.MLV|5|128x96" ) );
    ReceiptSettings user = forged;
    user.setRawLevelsSource( rawlevels::SourceUser );
    user.setRawWhite( 8000 );
    std::printf( "[R12B5] forged auto badge=\"%s\"\n", rawlevels::tooltipText( &forged ).toLatin1().constData() );
    std::printf( "[R12B5] forged user badge=\"%s\"\n", rawlevels::tooltipText( &user ).toLatin1().constData() );
    ASSERT_TRUE( rawlevels::tooltipText( &forged ).isEmpty() );
    ASSERT_TRUE( rawlevels::tooltipText( &user ).isEmpty() );
    // control: the same claim measured in this process is badged
    Harness h;
    h.scene = fieldScene();
    Clip clip( 2174, 16200 );
    ReceiptSettings measured;
    resolve( &measured, clip, h );
    ASSERT_TRUE( rawlevels::tooltipText( &measured ).startsWith( QStringLiteral( "levels corrected: header 2174/16200 -> 2048/" ) ) );
}

// r13 (fable / opus key3 r12 B1): a level is owned only when it was DECIDED. Every source (0..5, plus an unknown 9) times
// every stored black and white token the verdict text can carry (decided, abstained with a complete reason, abstained with
// an incomplete reason, malformed), checked against an independent oracle written from the contract text: user / header
// pinned / pasted own both; auto owns a level whose token is "agrees" or "corrected" when neither token names an incomplete
// measurement (frames, budget, error) and the text is well formed; nothing else owns anything.
TEST(RawLevelsValidator, R13B1_OwnershipIsPerDecidedLevel)
{
    const QStringList blackTokens = { QStringLiteral( "corrected" ), QStringLiteral( "agrees" ),
                                      QStringLiteral( "abstain:black_unconfirmed" ), QStringLiteral( "abstain:budget" ),
                                      QStringLiteral( "abstain:frames" ), QStringLiteral( "abstain:error" ),
                                      QStringLiteral( "abstain" ), QStringLiteral( "uncorrected" ) };
    const QStringList whiteTokens = { QStringLiteral( "corrected" ), QStringLiteral( "agrees" ),
                                      QStringLiteral( "abstain:no_clipped_highlights" ), QStringLiteral( "abstain:budget" ),
                                      QStringLiteral( "abstain:error" ), QStringLiteral( "abstain:range" ),
                                      QStringLiteral( "corrected:x" ) };
    const int sources[] = { 0, 1, 2, 3, 4, 5, 9 };
    auto decided = []( const QString &t ) { return t == QLatin1String( "corrected" ) || t == QLatin1String( "agrees" ); };
    auto incomplete = []( const QString &t )
    {
        return t == QLatin1String( "abstain:budget" ) || t == QLatin1String( "abstain:frames" ) || t == QLatin1String( "abstain:error" );
    };
    auto known = [&]( const QString &t )
    {
        return decided( t ) || t == QLatin1String( "abstain" ) || t.startsWith( QLatin1String( "abstain:" ) );
    };
    int rows = 0;
    int ownedBlackRows = 0;
    int ownedWhiteRows = 0;
    for( const int source : sources )
    {
        for( const QString &b : blackTokens )
        {
            for( const QString &w : whiteTokens )
            {
                ReceiptSettings r;
                r.setRawLevelsSource( source );
                r.setRawLevelsVerdict( QStringLiteral( "b=%1 w=%2" ).arg( b, w ) );
                r.setRawLevelsMeasuredBlack( 2048 );
                r.setRawLevelsMeasuredWhite( 6000 );
                r.setRawBlack( 20480 );
                r.setRawWhite( 6000 );
                const bool deliberate = source == 2 || source == 3 || source == 4;
                const bool wellFormed = known( b ) && known( w );
                const bool complete = wellFormed && !incomplete( b ) && !incomplete( w );
                const bool expectBlack = deliberate || ( source == 1 && complete && decided( b ) );
                const bool expectWhite = deliberate || ( source == 1 && complete && decided( w ) );
                const rawlevels::LevelsOwnership owned = rawlevels::levelsOwnership( &r );
                if( owned.black != expectBlack || owned.white != expectWhite )
                    std::printf( "[R13B1] mismatch source=%d verdict=\"b=%s w=%s\" owned=%d/%d expected=%d/%d\n", source,
                                 b.toLatin1().constData(), w.toLatin1().constData(), owned.black ? 1 : 0,
                                 owned.white ? 1 : 0, expectBlack ? 1 : 0, expectWhite ? 1 : 0 );
                ASSERT_EQ( expectBlack, owned.black );
                ASSERT_EQ( expectWhite, owned.white );
                ++rows;
                if( owned.black ) ++ownedBlackRows;
                if( owned.white ) ++ownedWhiteRows;
            }
        }
    }
    std::printf( "[R13B1] ownership rows=%d ownedBlack=%d ownedWhite=%d\n", rows, ownedBlackRows, ownedWhiteRows );
    ASSERT_EQ( 7 * 8 * 7, rows );
    // non-vacuous: auto rows decide some levels and abstain on others, so both answers occur for auto
    ASSERT_TRUE( ownedBlackRows > 3 * 8 * 7 && ownedBlackRows < 4 * 8 * 7 );
    ASSERT_TRUE( ownedWhiteRows > 3 * 8 * 7 && ownedWhiteRows < 4 * 8 * 7 );
    // a decided level with no measurement on record is no result either
    ReceiptSettings unmeasured;
    unmeasured.setRawLevelsSource( rawlevels::SourceAuto );
    unmeasured.setRawLevelsVerdict( QStringLiteral( "b=corrected w=abstain:no_clipped_highlights" ) );
    unmeasured.setRawLevelsMeasuredBlack( -1 );
    ASSERT_FALSE( rawlevels::levelsOwnership( &unmeasured ).black );
}

// r13 (B1): the resolver takes the levels (source auto) only for a verdict that decided a level. A full abstention (a
// bright scene: nothing at the pedestal, no clipped edge) and an incomplete measurement (every sampled frame unreadable,
// which abstains both) leave source 0 with the header pair, so Look Assist keeps fork/master's correction;
// the badge still says the levels are unverified. A decided verdict on the same clip takes source 1.
TEST(RawLevelsValidator, R13B1_AnAbstentionOrAnIncompleteMeasurementTakesNoOwnership)
{
    {
        Harness h;
        h.scene = fieldScene();
        h.unreadable = { 0, 1, 2, 3, 4 };
        Clip clip( 2300, 16200 );
        ReceiptSettings r;
        const rawlevels::Resolution res = resolve( &r, clip, h );
        std::printf( "[R13B1] unreadable %s\n", rawlevels::formatRawLevelsFields( res ).toLatin1().constData() );
        ASSERT_EQ( rawlevels::SourceLegacy, r.rawLevelsSource() );
        ASSERT_EQ( 23000, r.rawBlack() );
        ASSERT_EQ( 16200, r.rawWhite() );
        ASSERT_FALSE( rawlevels::levelsOwnership( &r ).black );
        ASSERT_FALSE( rawlevels::levelsOwnership( &r ).white );
        ASSERT_TRUE( rawlevels::tooltipText( &r ).startsWith( QStringLiteral( "levels unverified: " ) ) );
        // the forced (explicit Auto-fix) branch obeys the same rule
        ReceiptSettings forced;
        forced.setRawLevelsSource( rawlevels::SourceUser );
        forced.setRawBlack( 20000 );
        forced.setRawWhite( 9000 );
        resolve( &forced, clip, h, true, true );
        ASSERT_EQ( rawlevels::SourceLegacy, forced.rawLevelsSource() );
        ASSERT_EQ( 23000, forced.rawBlack() );
    }
    {
        Harness h;
        h.scene = fieldScene();
        Clip clip( 2300, 16200 );
        const rawlevels::Input in = input( 2300, 16200, false, 5 );
        const rawlevels::Verdict v = rawlevels::validate( in,
            siteReader( []( uint32_t, int, int k ) -> uint16_t { return static_cast<uint16_t>( 5000 + k ); } ), fakeClock() );
        ASSERT_TRUE( v.black == Decision::Abstain && v.white == Decision::Abstain );
        ReceiptSettings r;
        const rawlevels::Resolution res = rawlevels::resolveReceiptRawLevels( &r, &clip.video, rawlevels::importPolicy( true ),
            siteReader( []( uint32_t, int, int k ) -> uint16_t { return static_cast<uint16_t>( 5000 + k ); } ), fakeClock() );
        std::printf( "[R13B1] bright %s\n", rawlevels::formatRawLevelsFields( res ).toLatin1().constData() );
        ASSERT_TRUE( r.rawLevelsVerdict().startsWith( QStringLiteral( "b=abstain:" ) ) );
        ASSERT_TRUE( r.rawLevelsVerdict().contains( QStringLiteral( " w=abstain:" ) ) );
        ASSERT_EQ( rawlevels::SourceLegacy, r.rawLevelsSource() );
        ASSERT_EQ( 23000, r.rawBlack() );
        // control: the same header over a scene the validator can read is decided and owned
        ReceiptSettings decided;
        resolve( &decided, clip, h );
        ASSERT_EQ( rawlevels::SourceAuto, decided.rawLevelsSource() );
        ASSERT_TRUE( rawlevels::levelsOwnership( &decided ).black );
    }
}

// r15 (sol r14 B4): a stamp vouches only for the pasted claim it judged. A pasted 2047/6010 on a clip whose data clips at
// 6000 is judged and kept; the same stamp then met a pasted 2047/16200 and kept it with zero reads (kept_pasted). The
// changed claim must be measured and corrected to the edge.
TEST(RawLevelsValidator, R15B4_AStampJudgedForOnePastedClaimNeverKeepsAnother)
{
    Harness h;
    h.scene = fieldScene();
    Clip clip( 2047, 16200 );
    ReceiptSettings r;
    r.setRawLevelsSource( rawlevels::SourcePasted );
    r.setRawBlack( 20470 );
    r.setRawWhite( 6010 );
    resolve( &r, clip, h );
    ASSERT_EQ( 6010, r.rawWhite() );
    ASSERT_EQ( rawlevels::kValidatorVersion, r.rawLevelsValidatorVersion() );
    // control: the same claim is not measured again
    h.calls = 0;
    const rawlevels::Resolution same = resolve( &r, clip, h );
    ASSERT_EQ( 0, h.calls );
    ASSERT_TRUE( same.action == QStringLiteral( "kept_pasted" ) );
    // the changed claim under the same stamp
    r.setRawWhite( 16200 );
    h.calls = 0;
    const rawlevels::Resolution changed = resolve( &r, clip, h );
    std::printf( "[R15B4] changed claim: calls=%d %s\n", h.calls,
                 rawlevels::formatRawLevelsFields( changed ).toLatin1().constData() );
    ASSERT_TRUE( h.calls > 0 );
    ASSERT_TRUE( changed.action == QStringLiteral( "pasted_corrected" ) );
    ASSERT_TRUE( r.rawWhite() >= 5990 && r.rawWhite() <= 6000 );
    // the corrected pair is what that judgement left, so the next open keeps it without reading
    h.calls = 0;
    resolve( &r, clip, h );
    ASSERT_EQ( 0, h.calls );
}

// r15 (sol r14 B5): the clip key covers the CURV table the decoder maps every sample through. Measured with an identity
// table, then CURV[6000] -> 7000 with nothing else changed: the stamp was reused (0 reads) and kept the 6000 edge.
TEST(RawLevelsValidator, R15B5_TheClipKeyCoversTheCurvTable)
{
    Harness h;
    h.scene = fieldScene();
    Clip clip( 2174, 16200 );
    const QString noTable = rawlevels::clipKey( &clip.video );
    ASSERT_FALSE( noTable.contains( QStringLiteral( "|v" ) ) ); // a clip without CURV keeps its key
    std::vector<uint16_t> lut( MLV_LINEARISE_LUT_ENTRIES );
    for( size_t i = 0; i < lut.size(); ++i ) lut[i] = static_cast<uint16_t>( i );
    clip.video.linearise_lut = lut.data();
    ReceiptSettings r;
    resolve( &r, clip, h );
    ASSERT_EQ( rawlevels::SourceAuto, r.rawLevelsSource() );
    h.calls = 0;
    resolve( &r, clip, h );
    ASSERT_EQ( 0, h.calls ); // control: unchanged table, stamp reused
    const QString before = rawlevels::clipKey( &clip.video );
    lut[6000] = 7000;
    const QString after = rawlevels::clipKey( &clip.video );
    h.calls = 0;
    const rawlevels::Resolution res = resolve( &r, clip, h );
    std::printf( "[R15B5] key changed=%d calls=%d action=%s\n", after != before ? 1 : 0, h.calls,
                 res.action.toLatin1().constData() );
    clip.video.linearise_lut = nullptr;
    ASSERT_TRUE( after != before );
    ASSERT_TRUE( h.calls > 0 );
    ASSERT_TRUE( res.action == QStringLiteral( "remeasured" ) );
    // sibling: the bit depth and the video class the decoder unpacks with are identity too
    const QString fourteen = rawlevels::clipKey( &clip.video );
    clip.video.RAWI.raw_info.bits_per_pixel = 12;
    const QString twelve = rawlevels::clipKey( &clip.video );
    clip.video.RAWI.raw_info.bits_per_pixel = 14;
    clip.video.MLVI.videoClass = 1;
    const QString uncompressed = rawlevels::clipKey( &clip.video );
    clip.video.MLVI.videoClass = 1 | MLV_VIDEO_CLASS_FLAG_LJ92;
    ASSERT_TRUE( twelve != fourteen );
    ASSERT_TRUE( uncompressed != fourteen );
    ASSERT_TRUE( rawlevels::clipKey( &clip.video ) == fourteen );
}

// r15 (fable r14 B2): a receipt pair with no provenance (a GUI receipt saved on another clip: both levels, no rawLevels*
// elements) never owns the levels, so Look Assist re-derives them from this clip as fork/master did. The same pair with
// source User (a real hand-set) still owns both and is badged. Rows: the fable repro (2047/16200 over a 2047/6000 clip),
// its two siblings (2047/6000 over 2047/16200; a 14-bit black over a 12-bit clip), each with validation on and off.
TEST(RawLevelsValidator, R15F2_ALegacyPairWithNoProvenanceOwnsNothing)
{
    struct Row { int headerBlack; int headerWhite; int bpp; int blackX10; int white; };
    const Row rows[] = { { 2047, 6000, 14, 20470, 16200 }, { 2047, 16200, 14, 20470, 6000 }, { 512, 4000, 12, 20470, 4000 } };
    for( const Row &row : rows )
    {
        for( const bool enabled : { true, false } )
        {
            Harness h;
            h.scene = fieldScene();
            Clip clip( row.headerBlack, row.headerWhite );
            clip.video.RAWI.raw_info.bits_per_pixel = row.bpp;
            ReceiptSettings r;
            r.setRawBlack( row.blackX10 );
            r.setRawWhite( row.white );
            const rawlevels::Resolution res = resolve( &r, clip, h, enabled );
            const rawlevels::LevelsOwnership owned = rawlevels::levelsOwnership( &r );
            std::printf( "[R15F2] header=%d/%d bpp=%d pair=%d/%d enabled=%d action=%s source=%d owned=%d/%d\n",
                         row.headerBlack, row.headerWhite, row.bpp, row.blackX10, row.white, enabled ? 1 : 0,
                         res.action.toLatin1().constData(), r.rawLevelsSource(), owned.black ? 1 : 0, owned.white ? 1 : 0 );
            ASSERT_TRUE( res.action == QStringLiteral( "legacy_user" ) );
            ASSERT_EQ( rawlevels::SourceLegacy, r.rawLevelsSource() );
            ASSERT_FALSE( owned.black );
            ASSERT_FALSE( owned.white );
            ASSERT_EQ( row.blackX10, r.rawBlack() ); // kept: with Look Assist off the receipt pair applies, as on master
            ASSERT_EQ( row.white, r.rawWhite() );
        }
    }
    // control: a hand-set pair (source User) owns both and is badged with what the data suggests
    Harness h;
    h.scene = fieldScene();
    Clip clip( 2174, 16200 );
    ReceiptSettings user;
    user.setRawLevelsSource( rawlevels::SourceUser );
    user.setRawBlack( 20480 );
    user.setRawWhite( 7000 );
    resolve( &user, clip, h );
    ASSERT_EQ( rawlevels::SourceUser, user.rawLevelsSource() );
    ASSERT_TRUE( rawlevels::levelsOwnership( &user ).black );
    ASSERT_TRUE( rawlevels::levelsOwnership( &user ).white );
    ASSERT_TRUE( rawlevels::tooltipText( &user ).startsWith( QStringLiteral( "hand-set; data suggests 2048/" ) ) );
}

// r15 (sol r14 B1 / B3): the removal plan of an attempt without a matching levels record. Only frames it rewrites go; a
// frame outside its range stays and then no record is published; a folder that could not be listed publishes none either.
// Checked exhaustively over every subset of a five-frame folder against every contiguous range, against an independent
// oracle written from the contract text.
TEST(RawLevelsValidator, R15B1B3_TheRemovalPlanKeepsFramesOutsideTheRangeAndWithholdsTheRecord)
{
    const std::vector<std::string> all = { "c_000001.dng", "c_000002.dng", "c_000003.dng", "c_000004.dng", "c_000005.dng" };
    int rows = 0;
    int withheld = 0;
    for( unsigned mask = 0; mask < 32u; ++mask )
    {
        std::vector<std::string> present;
        for( size_t i = 0; i < all.size(); ++i ) if( mask & ( 1u << i ) ) present.push_back( all[i] );
        for( size_t from = 0; from < all.size(); ++from )
        {
            for( size_t to = from; to < all.size(); ++to )
            {
                const std::set<std::string> range( all.begin() + static_cast<long>( from ), all.begin() + static_cast<long>( to ) + 1 );
                for( const bool listed : { true, false } )
                {
                    const batch_resume::FrameRemovalPlan plan = batch_resume::planUnvouchedFrameRemoval( listed, present, range );
                    size_t expectRemove = 0;
                    size_t expectKept = 0;
                    for( const std::string &f : present ) ( range.count( f ) ? expectRemove : expectKept ) += 1;
                    if( !listed ) { expectRemove = 0; expectKept = 0; }
                    const bool expectPublish = listed && expectKept == 0;
                    ASSERT_EQ( expectRemove, plan.remove.size() );
                    ASSERT_EQ( expectKept, plan.keptOutsideRange );
                    ASSERT_EQ( expectPublish, plan.publishRecord );
                    for( const size_t i : plan.remove ) ASSERT_TRUE( range.count( present[i] ) == 1 );
                    ++rows;
                    if( !plan.publishRecord ) ++withheld;
                }
            }
        }
    }
    std::printf( "[R15B1B3] plan rows=%d withheld=%d\n", rows, withheld );
    ASSERT_EQ( 32 * 15 * 2, rows );
    ASSERT_TRUE( withheld > 32 * 15 && withheld < 32 * 15 * 2 ); // non-vacuous: both answers occur with a listing
}

// r15 (sol r14 B2): the levels record names every input that changes the levels the DNG writer publishes, so changing any
// one of them (dual ISO mode, codec profile, DNG properties file) never matches the old record; the four-field form (an
// older build's record) never matches the full one.
TEST(RawLevelsValidator, R15B2_TheLevelsRecordNamesEveryInputOfThePublishedLevels)
{
    const std::string base = batch_resume::rawLevelsRecord( 2048, 6000, rawlevels::SourceUser, true, 2, 5, std::string() );
    ASSERT_TRUE( base.find( " props=none" ) != std::string::npos );
    ASSERT_TRUE( base != batch_resume::rawLevelsRecord( 2048, 6000, rawlevels::SourceUser, true ) );
    ASSERT_TRUE( base != batch_resume::rawLevelsRecord( 2048, 6000, rawlevels::SourceUser, true, 1, 5, std::string() ) );
    ASSERT_TRUE( base != batch_resume::rawLevelsRecord( 2048, 6000, rawlevels::SourceUser, true, 0, 5, std::string() ) );
    ASSERT_TRUE( base != batch_resume::rawLevelsRecord( 2048, 6000, rawlevels::SourceUser, true, 2, 6, std::string() ) );
    ASSERT_TRUE( base != batch_resume::rawLevelsRecord( 2048, 6000, rawlevels::SourceUser, true, 2, 5, std::string( "ab12" ) ) );
    ASSERT_TRUE( base == batch_resume::rawLevelsRecord( 2048, 6000, rawlevels::SourceUser, true, 2, 5, std::string() ) );
    ASSERT_EQ( batch_resume::resumeCutIn( 0, 1, 2 ), batch_resume::resumeCutInForLevels( 0, 1,
        batch_resume::rawLevelsRecord( 2048, 6000, rawlevels::SourceUser, true ), base ) );
    ASSERT_EQ( 1u, batch_resume::resumeCutInForLevels( 2, 1,
        batch_resume::rawLevelsRecord( 2048, 6000, rawlevels::SourceUser, true, 1, 5, std::string() ), base ) );
}

// ---- r16: adversary pass dcdaa39e (r15b) A1-A6, one RED row per finding fed its own input -----------------------------

// r16 A1: a pasted claim that a complete measurement contradicted stays corrected when it comes back. A pasted 2048/16200
// on a 2048/16200 clip whose data clips at 6000 is corrected to the edge; the same receipt then came back with the same
// pasted 16200 (a second job entry carrying the same pasted receipt) and was kept with zero reads (kept_pasted), because
// the judgement had recorded the claim it rejected as judged.
TEST(RawLevelsValidator, R16A1_AContradictedPastedClaimIsNeverKeptOnReuse)
{
    Harness h;
    h.scene = fieldScene();
    Clip clip( 2048, 16200 );
    ReceiptSettings r;
    r.setRawLevelsSource( rawlevels::SourcePasted );
    r.setRawBlack( 20480 );
    r.setRawWhite( 16200 );
    const rawlevels::Resolution first = resolve( &r, clip, h );
    ASSERT_TRUE( first.action == QStringLiteral( "pasted_corrected" ) );
    ASSERT_TRUE( r.rawWhite() >= 5990 && r.rawWhite() <= 6000 );
    ASSERT_EQ( rawlevels::kValidatorVersion, r.rawLevelsValidatorVersion() );
    // the stamp stays; the receipt comes back with the same pasted claim
    r.setRawLevelsSource( rawlevels::SourcePasted );
    r.setRawWhite( 16200 );
    h.calls = 0;
    const rawlevels::Resolution again = resolve( &r, clip, h );
    std::printf( "[R16A1] contradicted claim again: calls=%d %s\n", h.calls,
                 rawlevels::formatRawLevelsFields( again ).toLatin1().constData() );
    ASSERT_TRUE( again.action != QStringLiteral( "kept_pasted" ) );
    ASSERT_TRUE( r.rawWhite() >= 5990 && r.rawWhite() <= 6000 );
    // control: the pair that judgement left standing, pasted, is kept with zero reads
    r.setRawLevelsSource( rawlevels::SourcePasted );
    h.calls = 0;
    const rawlevels::Resolution kept = resolve( &r, clip, h );
    ASSERT_EQ( 0, h.calls );
    ASSERT_TRUE( kept.action == QStringLiteral( "kept_pasted" ) );
}

// r16 A2: a stamp authorizes only what its verdict judged. A pasted 2048/6010 on a 2048/16200 clip whose data clips at
// 6000 is judged AGAINST THE CLAIM (b=agrees w=agrees: the data supports 6010), but the stamp records the real header
// 16200, so an Auto replay receipt with the header pair read "agrees" as "the data supports the header 16200" and reused
// it with zero reads. Sibling (the User path and its badge): the same stamp kept a hand-set pair unmeasured and badged
// "data suggests 2048/16200".
TEST(RawLevelsValidator, R16A2_AStampJudgedForAPastedPairNeverVouchesForTheHeader)
{
    Harness h;
    h.scene = fieldScene();
    Clip clip( 2048, 16200 );
    {
        ReceiptSettings r;
        r.setRawLevelsSource( rawlevels::SourcePasted );
        r.setRawBlack( 20480 );
        r.setRawWhite( 6010 );
        resolve( &r, clip, h );
        ASSERT_EQ( 6010, r.rawWhite() ); // the data supports the claim: kept
        ASSERT_EQ( rawlevels::kValidatorVersion, r.rawLevelsValidatorVersion() );
        r.setRawLevelsSource( rawlevels::SourceAuto );
        r.setRawWhite( 16200 );
        h.calls = 0;
        const rawlevels::Resolution replay = resolve( &r, clip, h );
        std::printf( "[R16A2] auto replay: calls=%d %s\n", h.calls,
                     rawlevels::formatRawLevelsFields( replay ).toLatin1().constData() );
        ASSERT_TRUE( h.calls > 0 );
        ASSERT_TRUE( replay.action == QStringLiteral( "remeasured" ) );
        ASSERT_TRUE( r.rawWhite() >= 5990 && r.rawWhite() <= 6000 );
    }
    {
        ReceiptSettings u;
        u.setRawLevelsSource( rawlevels::SourcePasted );
        u.setRawBlack( 20480 );
        u.setRawWhite( 6010 );
        resolve( &u, clip, h );
        ASSERT_EQ( 6010, u.rawWhite() );
        u.setRawLevelsSource( rawlevels::SourceUser );
        u.setRawWhite( 7000 );
        h.calls = 0;
        const rawlevels::Resolution user = resolve( &u, clip, h );
        const QString badge = rawlevels::tooltipText( &u );
        std::printf( "[R16A2] user: calls=%d action=%s badge=\"%s\"\n", h.calls, user.action.toLatin1().constData(),
                     badge.toLatin1().constData() );
        ASSERT_TRUE( h.calls > 0 );
        ASSERT_TRUE( badge.startsWith( QStringLiteral( "hand-set; data suggests 2048/" ) ) );
        ASSERT_FALSE( badge.contains( QStringLiteral( "16200" ) ) );
        ASSERT_EQ( 7000, u.rawWhite() );
    }
}

// r16 A3: the clip key binds every input of the measurement, and the camera model picks the canonical black (1792 for
// 0x80000218, 2048 for 0x80000285). Measured as a 5D3, then only IDNT.cameraModel changed: the stamp was reused (0 reads)
// and kept black 2048. Oracle: a fresh receipt resolved on the changed clip.
TEST(RawLevelsValidator, R16A3_TheClipKeyCoversTheCameraModel)
{
    Harness h;
    h.scene = fieldScene();
    Clip clip( 2174, 16200 );
    ReceiptSettings r;
    resolve( &r, clip, h );
    ASSERT_EQ( rawlevels::SourceAuto, r.rawLevelsSource() );
    ASSERT_EQ( 20480, r.rawBlack() );
    h.calls = 0;
    resolve( &r, clip, h );
    ASSERT_EQ( 0, h.calls ); // control: nothing changed, stamp reused
    const QString before = rawlevels::clipKey( &clip.video );
    clip.video.IDNT.cameraModel = 0x80000218;
    const QString after = rawlevels::clipKey( &clip.video );
    h.calls = 0;
    const rawlevels::Resolution res = resolve( &r, clip, h );
    std::printf( "[R16A3] key changed=%d calls=%d %s\n", after != before ? 1 : 0, h.calls,
                 rawlevels::formatRawLevelsFields( res ).toLatin1().constData() );
    ASSERT_TRUE( after != before );
    ASSERT_TRUE( h.calls > 0 );
    ReceiptSettings fresh;
    resolve( &fresh, clip, h );
    ASSERT_EQ( fresh.rawBlack(), r.rawBlack() );
    ASSERT_EQ( fresh.rawWhite(), r.rawWhite() );
    ASSERT_EQ( fresh.rawLevelsSource(), r.rawLevelsSource() );
}

// r16 A4: an incomplete measurement leaves the header pair unowned. A read failure on one of the five sampled frames
// still decided 2048/6000 from the other four; the stamp was version 0 (incomplete) but the receipt turned source Auto,
// so levelsOwnership owned both levels and headless Look Assist skipped them. Sibling: the forced (Auto-fix) path.
TEST(RawLevelsValidator, R16A4_AnIncompleteMeasurementOwnsNoLevel)
{
    Harness h;
    h.scene = fieldScene();
    h.unreadable = { 1 };
    Clip clip( 2174, 16200 );
    ReceiptSettings r;
    const rawlevels::Resolution res = resolve( &r, clip, h );
    rawlevels::LevelsOwnership owned = rawlevels::levelsOwnership( &r );
    std::printf( "[R16A4] partial read: source=%d owned=%d/%d %s\n", r.rawLevelsSource(), owned.black ? 1 : 0,
                 owned.white ? 1 : 0, rawlevels::formatRawLevelsFields( res ).toLatin1().constData() );
    ASSERT_TRUE( res.measured );
    ASSERT_EQ( 0, r.rawLevelsValidatorVersion() );
    ASSERT_TRUE( r.rawLevelsSource() != rawlevels::SourceAuto );
    ASSERT_FALSE( owned.black );
    ASSERT_FALSE( owned.white );
    ASSERT_TRUE( r.rawBlack() == -1 || r.rawBlack() == 21740 );
    ASSERT_TRUE( r.rawWhite() == -1 || r.rawWhite() == 16200 );
    // the next complete open measures and takes the levels
    h.unreadable.clear();
    h.calls = 0;
    resolve( &r, clip, h );
    ASSERT_TRUE( h.calls > 0 );
    ASSERT_EQ( rawlevels::SourceAuto, r.rawLevelsSource() );
    ASSERT_EQ( 20480, r.rawBlack() );
    ASSERT_TRUE( rawlevels::levelsOwnership( &r ).black && rawlevels::levelsOwnership( &r ).white );
    // sibling: a forced Auto-fix over a hand-set pair, with the same partial read
    Harness f;
    f.scene = fieldScene();
    f.unreadable = { 1 };
    ReceiptSettings user;
    user.setRawLevelsSource( rawlevels::SourceUser );
    user.setRawBlack( 20480 );
    user.setRawWhite( 7000 );
    resolve( &user, clip, f, true, true );
    owned = rawlevels::levelsOwnership( &user );
    std::printf( "[R16A4] forced partial: source=%d owned=%d/%d\n", user.rawLevelsSource(), owned.black ? 1 : 0,
                 owned.white ? 1 : 0 );
    ASSERT_TRUE( user.rawLevelsSource() != rawlevels::SourceAuto );
    ASSERT_FALSE( owned.black );
    ASSERT_FALSE( owned.white );
}

// r16 A5: only a clip folder lock this attempt actually holds admits it as the folder's writer. The export ignored every
// lock failure except LockFailedError, so with a lock refused for PermissionError (an output root that denies file
// creation but lets the existing clip folder be written) two attempts wrote one folder. Every QLockFile::LockError value
// (0 NoError, 1 LockFailedError, 2 PermissionError, 3 UnknownError) with the lock not taken refuses.
TEST(RawLevelsValidator, R16A5_OnlyATakenClipFolderLockAdmitsAWriter)
{
    for( int error = 0; error <= 3; ++error )
    {
        std::printf( "[R16A5] locked=0 error=%d admits=%d\n", error, batch_resume::clipFolderLockAdmits( false, error ) ? 1 : 0 );
        ASSERT_FALSE( batch_resume::clipFolderLockAdmits( false, error ) );
    }
    ASSERT_TRUE( batch_resume::clipFolderLockAdmits( true, 0 ) );
}

// r16 A6: the properties digest in the levels record describes the properties of EVERY published frame. dng_fill_header
// re-reads <Documents>/mlv-dng-params.txt for each frame, so a file changed during the export (6000 for frame 0, 5000 for
// frame 1) left the record's digest over mixed frames, and once restored a resume reported already_complete. The record
// stands only when the digest after the export equals the one it was published with.
TEST(RawLevelsValidator, R16A6_ARecordStandsOnlyWhenThePropertiesFileHeldStill)
{
    ASSERT_TRUE( batch_resume::propertiesDigestStood( std::string(), std::string() ) ); // no file before or after
    ASSERT_TRUE( batch_resume::propertiesDigestStood( "ab12", "ab12" ) );
    ASSERT_FALSE( batch_resume::propertiesDigestStood( "ab12", "cd34" ) );          // changed during the export
    ASSERT_FALSE( batch_resume::propertiesDigestStood( std::string(), "ab12" ) );   // created during the export
    ASSERT_FALSE( batch_resume::propertiesDigestStood( "ab12", std::string() ) );   // removed during the export
    ASSERT_FALSE( batch_resume::propertiesDigestStood( "unreadable", "unreadable" ) ); // never known
}

// ---- r17: adversary pass 25011b28 (r16) A1-A13, one RED row per finding this round fixes, fed its own input -----------

// r17 A1: the DNG writer re-reads the properties file for EVERY frame (dng.c), so no digest taken around the export can
// prove which levels each frame got: 6000 for frame 0, 5000 for frame 1, 6000 restored before the endpoint digest, gave equal
// digests and a record that credited both mixed files (and a stop before the endpoint compare kept the record too). A record
// may vouch for a folder only when no properties file was present when it was published; with one present, no record is
// published and a --resume rewrites the range.
TEST(RawLevelsValidator, R17A1_NoRecordVouchesWhileAPropertiesFileIsPresent)
{
    const std::string present = "9f2c";   // a digest of the bytes "BlackLevel: 2048\nWhiteLevel: 6000\n"
    std::printf( "[R17A1] mayVouch(absent)=%d mayVouch(present)=%d mayVouch(unreadable)=%d\n",
                 batch_resume::levelsRecordMayVouch( std::string() ) ? 1 : 0,
                 batch_resume::levelsRecordMayVouch( present ) ? 1 : 0,
                 batch_resume::levelsRecordMayVouch( "unreadable" ) ? 1 : 0 );
    ASSERT_TRUE( batch_resume::levelsRecordMayVouch( std::string() ) );
    ASSERT_FALSE( batch_resume::levelsRecordMayVouch( present ) );
    ASSERT_FALSE( batch_resume::levelsRecordMayVouch( "unreadable" ) );
}

// r17 A2: a withdrawal is only claimed when the record is really gone. On Windows a reader holding <clip>.rawlevels open
// without FILE_SHARE_DELETE made QFile::remove fail; the return was ignored, the error said "withdrawn", and the surviving
// record credited the mixed files once the properties were restored. When the record stays, the first frame of the range
// is removed instead (a later --resume then restarts at cut-in and rewrites every frame); when that fails too, the
// withdrawal is held and said so.
TEST(RawLevelsValidator, R17A2_AWithdrawalIsClaimedOnlyWhenTheRecordIsGone)
{
    const batch_resume::RecordWithdrawal held = batch_resume::levelsRecordWithdrawal( false, false );
    std::printf( "[R17A2] record held, first frame held: outcome=%d (0 withdrawn, 1 first frame removed, 2 held)\n",
                 static_cast<int>( held ) );
    ASSERT_TRUE( batch_resume::levelsRecordWithdrawal( true, false ) == batch_resume::RecordWithdrawal::Withdrawn );
    ASSERT_TRUE( batch_resume::levelsRecordWithdrawal( true, true ) == batch_resume::RecordWithdrawal::Withdrawn );
    ASSERT_TRUE( batch_resume::levelsRecordWithdrawal( false, true ) == batch_resume::RecordWithdrawal::FirstFrameRemoved );
    ASSERT_TRUE( held == batch_resume::RecordWithdrawal::Held );
}

// r17 A3: the record names whether headless Look Assist applied. With --no-raw-levels-validate, Raw Fix on and a properties
// file 2047/5000, the Look Assist off export wrote white 5000, while an on export writes llrawproc's 6000 over the property;
// both resolved the same pair, source, Raw Fix, Dual ISO, codec and properties digest, so the on resume credited the 5000
// files (or kept a 5000 prefix under a 6000 tail).
TEST(RawLevelsValidator, R17A3_TheRecordNamesWhetherLookAssistApplied)
{
    const std::string off = batch_resume::rawLevelsRecord( 2047, 6000, rawlevels::SourceValidationOff, true, 0, 5, "ab12", false );
    const std::string on = batch_resume::rawLevelsRecord( 2047, 6000, rawlevels::SourceValidationOff, true, 0, 5, "ab12", true );
    std::printf( "[R17A3] off=\"%s\" on=\"%s\"\n", off.c_str(), on.c_str() );
    ASSERT_TRUE( off != on );
    ASSERT_TRUE( off == batch_resume::rawLevelsRecord( 2047, 6000, rawlevels::SourceValidationOff, true, 0, 5, "ab12", false ) );
    ASSERT_EQ( 1u, batch_resume::resumeCutInForLevels( 2, 1, off, on ) );   // the prefix written with it off is not credited
    ASSERT_EQ( 2u, batch_resume::resumeCutInForLevels( 2, 1, on, on ) );
    // an r16 record (no Look Assist field) never matches
    ASSERT_TRUE( on != batch_resume::rawLevelsRecord( 2047, 6000, rawlevels::SourceValidationOff, true, 0, 5, "ab12" ) );
    ASSERT_TRUE( off != batch_resume::rawLevelsRecord( 2047, 6000, rawlevels::SourceValidationOff, true, 0, 5, "ab12" ) );
}

// r17 A6: the lock leaf fits the 255-byte leaf limit whenever the clip's own files do. A stem of 242 'a' has a 246-byte
// source leaf, a 253-byte DNG leaf and a 252-byte record leaf, but the lock leaf was 257 bytes and the clip failed. A long
// leaf is shortened to a prefix plus a digest of the whole leaf, so every path to one folder still takes one lock, two
// different long leaves take different locks, and a multi-byte UTF-8 character is never cut.
TEST(RawLevelsValidator, R17A6_TheLockLeafFitsTheLeafLimit)
{
    const std::string stem( 242, 'a' );
    const std::string leaf = batch_resume::clipFolderLockLeaf( stem );
    std::printf( "[R17A6] stem=%zu lock leaf=%zu bytes\n", stem.size(), leaf.size() );
    ASSERT_TRUE( leaf.size() <= 255 );
    ASSERT_TRUE( leaf.size() >= 15 && leaf.compare( leaf.size() - 15, 15, ".rawlevels.lock" ) == 0 );
    ASSERT_TRUE( leaf == batch_resume::clipFolderLockLeaf( stem ) );                         // deterministic
    ASSERT_TRUE( leaf != batch_resume::clipFolderLockLeaf( std::string( 241, 'a' ) + "b" ) ); // another folder, another lock
    ASSERT_TRUE( batch_resume::clipFolderLockLeaf( "levels" ) == "levels.rawlevels.lock" );   // a short leaf is unchanged
    // every length from 1 to 400 bytes, ASCII and a 3-byte character (U+20AC): within 255, no cut character
    for( size_t n = 1; n <= 400; ++n )
    {
        std::string euro;
        while( euro.size() + 3 <= n ) euro += "\xE2\x82\xAC";
        for( const std::string &s : { std::string( n, 'q' ), euro } )
        {
            if( s.empty() ) continue;
            const std::string l = batch_resume::clipFolderLockLeaf( s );
            ASSERT_TRUE( l.size() <= 255 );
            if( s.size() + 15 <= 255 ) ASSERT_TRUE( l == s + ".rawlevels.lock" );
            size_t i = 0;
            while( i < l.size() )
            {
                const unsigned char c = static_cast<unsigned char>( l[i] );
                const size_t len = c < 0x80 ? 1 : ( c >> 5 ) == 0x6 ? 2 : ( c >> 4 ) == 0xE ? 3 : ( c >> 3 ) == 0x1E ? 4 : 0;
                ASSERT_TRUE( len > 0 && i + len <= l.size() );
                for( size_t k = 1; k < len; ++k ) ASSERT_TRUE( ( static_cast<unsigned char>( l[i + k] ) & 0xC0 ) == 0x80 );
                i += len;
            }
        }
    }
}

// r17 A10: a receipt's RAW levels elements are the receipt's own, never an extension namespace's. With
// xmlns:x="urn:extension", <rawLevelsSource>3</rawLevelsSource> (a header pin) followed by <x:rawLevelsSource>2
// </x:rawLevelsSource> read as source User, and the resolver kept a pasted white 5000 instead of the header. Sibling: the
// pair reader (rawBlack / rawWhite) matched the local name too.
TEST(RawLevelsValidator, R17A10_ANamespacedElementIsNotAReceiptElement)
{
    const QByteArray xml = "<receipt xmlns:x=\"urn:extension\" xmlns:y=\"urn:other\">\n<rawLevelsSource>3</rawLevelsSource>\n"
                           "<x:rawLevelsSource>2</x:rawLevelsSource>\n<y:rawLevelsHeaderWhite>9</y:rawLevelsHeaderWhite>\n"
                           "<rawLevelsHeaderWhite xmlns=\"urn:default\">7</rawLevelsHeaderWhite>\n</receipt>";
    QXmlStreamReader reader( xml );
    ReceiptSettings r;
    while( !reader.atEnd() )
    {
        reader.readNext();
        rawlevels::readReceiptXmlElement( &reader, &r );
    }
    std::printf( "[R17A10] source=%d headerWhite=%d\n", r.rawLevelsSource(), r.rawLevelsHeaderWhite() );
    ASSERT_EQ( rawlevels::SourceHeaderPinned, r.rawLevelsSource() );
    ASSERT_EQ( -1, r.rawLevelsHeaderWhite() );
    // sibling, through the receipt loader: a namespaced rawWhite / rawBlack leaves the receipt's own pair
    QFile base( repo_file_path( QStringLiteral( "receipts/FastProxy.marxml" ) ) );
    ASSERT_TRUE( base.open( QIODevice::ReadOnly ) );
    QByteArray receipt = base.readAll();
    receipt.replace( "<receipt version=\"4\"", "<receipt xmlns:x=\"urn:extension\" version=\"4\"" );
    receipt.replace( "</receipt>", "<x:rawWhite>5000</x:rawWhite>\n<x:rawBlack>30000</x:rawBlack>\n</receipt>" );
    QTemporaryDir dir;
    ASSERT_TRUE( dir.isValid() );
    const QString path = dir.filePath( QStringLiteral( "ns.marxml" ) );
    {
        QFile f( path );
        ASSERT_TRUE( f.open( QIODevice::WriteOnly ) );
        f.write( receipt );
    }
    ReceiptSettings loaded;
    QString error;
    ASSERT_TRUE( ReceiptLoader::loadFromFile( path, &loaded, &error ) );
    std::printf( "[R17A10] loader pair=%d/%d\n", loaded.rawBlack(), loaded.rawWhite() );
    ASSERT_EQ( 20470, loaded.rawBlack() );
    ASSERT_EQ( 2840, loaded.rawWhite() );
}

// r17 A11: --no-raw-levels-validate reads no calibration payload. Before any disabled branch, the resolver computed the clip
// key, which reads and hashes five sampled frame extents (about 17 s for a 1080p clip on a 1 MiB/s share) even for a fresh
// receipt or one already source "validation off"; the decode counter stayed 0, which is why P7 missed it. A stamped Auto
// receipt and a pasted one under the opt-out are kept with no key either.
TEST(RawLevelsValidator, R17A11_TheValidationOptOutComputesNoClipKey)
{
    Harness h;
    h.scene = fieldScene();
    Clip clip( 2174, 16200 );
    ReceiptSettings stamped;
    resolve( &stamped, clip, h ); // a complete Auto stamp, made with validation on
    ASSERT_EQ( rawlevels::SourceAuto, stamped.rawLevelsSource() );
    const int stampedWhite = stamped.rawWhite();
    ReceiptSettings fresh;
    ReceiptSettings off;
    off.setRawLevelsSource( rawlevels::SourceValidationOff );
    ReceiptSettings pasted;
    pasted.setRawLevelsSource( rawlevels::SourcePasted );
    pasted.setRawBlack( 20480 );
    pasted.setRawWhite( 7000 );
    ReceiptSettings user;
    user.setRawLevelsSource( rawlevels::SourceUser );
    user.setRawBlack( 20480 );
    user.setRawWhite( 7000 );
    for( ReceiptSettings *r : { &fresh, &off, &stamped, &pasted, &user } )
    {
        rawlevels::resetClipKeyCountForTesting();
        h.calls = 0;
        const rawlevels::Resolution res = resolve( r, clip, h, false );
        std::printf( "[R17A11] source=%d action=%s keys=%d reads=%d\n", r->rawLevelsSource(), res.action.toLatin1().constData(),
                     rawlevels::clipKeyCountForTesting(), h.calls );
        ASSERT_EQ( 0, rawlevels::clipKeyCountForTesting() );
        ASSERT_EQ( 0, h.calls );
    }
    ASSERT_EQ( stampedWhite, stamped.rawWhite() );
    ASSERT_EQ( 7000, pasted.rawWhite() );
    ASSERT_EQ( 7000, user.rawWhite() );
    // control: with validation on, the same stamped receipt computes its key and is reused without reading a frame
    rawlevels::resetClipKeyCountForTesting();
    h.calls = 0;
    const rawlevels::Resolution reuse = resolve( &stamped, clip, h );
    ASSERT_TRUE( rawlevels::clipKeyCountForTesting() > 0 );
    ASSERT_EQ( 0, h.calls );
    ASSERT_TRUE( reuse.action == QStringLiteral( "reuse" ) );
}

// r17 A13: a paste correction changes only the contradicted component and keeps the pasted ownership of the one the data
// left standing. A pasted black equal to the header (21740 on a 2174 header) over data with nothing near black (black
// abstains) and a pasted white 7000 over a 6000 clip edge (white corrected): the receipt was promoted to Auto because
// autoLevelsMatchStamp reads an abstained black as the header, and Auto owns only decided levels, so headless Look Assist
// could then replace the intentional black. Control: when both components are decided, the promotion to Auto stands.
TEST(RawLevelsValidator, R17A13_APasteCorrectionKeepsTheOwnershipOfTheComponentLeftStanding)
{
    Harness h;
    h.scene = fieldScene();
    h.scene.shadowFraction = 0.0;
    h.scene.signalMin = 300;
    Clip clip( 2174, 16200 );
    ReceiptSettings r;
    r.setRawLevelsSource( rawlevels::SourcePasted );
    r.setRawBlack( 21740 );
    r.setRawWhite( 7000 );
    const rawlevels::Resolution res = resolve( &r, clip, h );
    const rawlevels::LevelsOwnership owned = rawlevels::levelsOwnership( &r );
    std::printf( "[R17A13] action=%s source=%d pair=%d/%d owned=%d/%d %s\n", res.action.toLatin1().constData(),
                 r.rawLevelsSource(), r.rawBlack(), r.rawWhite(), owned.black ? 1 : 0, owned.white ? 1 : 0,
                 rawlevels::formatRawLevelsFields( res ).toLatin1().constData() );
    ASSERT_TRUE( res.action == QStringLiteral( "pasted_corrected" ) );
    ASSERT_TRUE( r.rawLevelsVerdict().startsWith( QStringLiteral( "b=abstain" ) ) );
    ASSERT_EQ( 21740, r.rawBlack() );
    ASSERT_TRUE( r.rawWhite() >= 5990 && r.rawWhite() <= 6000 );
    ASSERT_EQ( rawlevels::SourcePasted, r.rawLevelsSource() );
    ASSERT_TRUE( owned.black );
    ASSERT_TRUE( owned.white );
    // control: both components decided (a 2174 header black corrected to 2048, white to the edge) -> Auto
    Harness d;
    d.scene = fieldScene();
    ReceiptSettings both;
    both.setRawLevelsSource( rawlevels::SourcePasted );
    both.setRawBlack( 21740 );
    both.setRawWhite( 7000 );
    resolve( &both, clip, d );
    std::printf( "[R17A13] control source=%d pair=%d/%d verdict=%s\n", both.rawLevelsSource(), both.rawBlack(), both.rawWhite(),
                 both.rawLevelsVerdict().toLatin1().constData() );
    ASSERT_EQ( 20480, both.rawBlack() );
    ASSERT_EQ( rawlevels::SourceAuto, both.rawLevelsSource() );
}

// ---- r17b: adversary pass 9d33bd0c (r17) A1-A5, RED rows fed each finding's input ---------------------------------

// r17b A3: a short stem carrying "~<16-hex>" collided with a long stem shortened to that prefix + "~" + FNV-1a digest.
// Exact adversary input: 242*'a' vs 223*'a' + "~fed07d703261acf5".
TEST(RawLevelsValidator, R17bA3_ClipFolderLockLeafNeverCollidesOnTildeOrSuffix)
{
    const std::string longStem( 242, 'a' );
    const std::string craftedShort = std::string( 223, 'a' ) + "~fed07d703261acf5";
    const std::string longLeaf = batch_resume::clipFolderLockLeaf( longStem );
    const std::string craftedLeaf = batch_resume::clipFolderLockLeaf( craftedShort );
    std::printf( "[R17bA3] long=\"%s\" crafted=\"%s\" equal=%d\n",
                 longLeaf.c_str(), craftedLeaf.c_str(), longLeaf == craftedLeaf ? 1 : 0 );
    ASSERT_TRUE( longLeaf.size() <= 255 );
    ASSERT_TRUE( craftedLeaf.size() <= 255 );
    ASSERT_TRUE( longLeaf != craftedLeaf );
    ASSERT_TRUE( batch_resume::clipFolderLockLeaf( "levels.rawlevels.lock" ) != batch_resume::clipFolderLockLeaf( "levels" ) );
}

// r17b A4: an extension element immediately followed by a plain RAW levels element with no whitespace between them
// (<x:rawLevelsSource>2</x:rawLevelsSource><rawLevelsSource>3</rawLevelsSource>) must still read the plain element so a
// header pin is honoured (and not skipped by the outer loop's readNext).
TEST(RawLevelsValidator, R17bA4_AnExtensionElementNeverHidesAnAdjacentPlainRawField)
{
    QTemporaryDir dir;
    ASSERT_TRUE( dir.isValid() );
    const QString path = dir.filePath( QStringLiteral( "ext_pin.marxml" ) );
    {
        QFile f( path );
        ASSERT_TRUE( f.open( QIODevice::WriteOnly ) );
        f.write( "<receipt version=\"4\" xmlns:x=\"urn:extension\">\n"
                 "<rawBlack>20480</rawBlack>\n"
                 "<rawWhite>5000</rawWhite>\n"
                 "<rawLevelsSource>2</rawLevelsSource>\n"
                 "<x:rawLevelsSource>2</x:rawLevelsSource><rawLevelsSource>3</rawLevelsSource>\n"
                 "</receipt>\n" );
    }
    ReceiptSettings loaded;
    QString error;
    ASSERT_TRUE( ReceiptLoader::loadFromFile( path, &loaded, &error ) );
    std::printf( "[R17bA4] ext-adjacent source=%d black=%d white=%d\n",
                 loaded.rawLevelsSource(), loaded.rawBlack(), loaded.rawWhite() );
    ASSERT_EQ( rawlevels::SourceHeaderPinned, loaded.rawLevelsSource() );
    Harness h;
    h.scene = fieldScene();
    Clip clip( 2048, 16200 );
    const rawlevels::Resolution res = resolve( &loaded, clip, h );
    ASSERT_EQ( 16200, res.appliedWhite );

    // sibling: a known plain tag immediately before <rawLevelsSource>3</rawLevelsSource> with no whitespace
    const QString adjPath = dir.filePath( QStringLiteral( "adj_pin.marxml" ) );
    {
        QFile f( adjPath );
        ASSERT_TRUE( f.open( QIODevice::WriteOnly ) );
        f.write( "<receipt version=\"4\">\n"
                 "<rawBlack>20480</rawBlack>\n"
                 "<rawWhite>5000</rawWhite>\n"
                 "<rawLevelsSource>2</rawLevelsSource>\n"
                 "<exposure>0</exposure><rawLevelsSource>3</rawLevelsSource>\n"
                 "</receipt>\n" );
    }
    ReceiptSettings adjLoaded;
    ASSERT_TRUE( ReceiptLoader::loadFromFile( adjPath, &adjLoaded, &error ) );
    ASSERT_EQ( rawlevels::SourceHeaderPinned, adjLoaded.rawLevelsSource() );

    // control: a nested element inside an extension reached by stepping past is NOT a direct child of <receipt>
    const QString nestedPath = dir.filePath( QStringLiteral( "nested_ext.marxml" ) );
    {
        QFile f( nestedPath );
        ASSERT_TRUE( f.open( QIODevice::WriteOnly ) );
        f.write( "<receipt version=\"4\" xmlns:x=\"urn:extension\">\n"
                 "<rawBlack>20480</rawBlack>\n"
                 "<rawWhite>5000</rawWhite>\n"
                 "<rawLevelsSource>2</rawLevelsSource>\n"
                 "<exposure>0</exposure><x:ext><rawLevelsSource>3</rawLevelsSource></x:ext>\n"
                 "</receipt>\n" );
    }
    ReceiptSettings nestedLoaded;
    ASSERT_TRUE( ReceiptLoader::loadFromFile( nestedPath, &nestedLoaded, &error ) );
    ASSERT_EQ( rawlevels::SourceUser, nestedLoaded.rawLevelsSource() );
}

// r17b A5: a payload replaced during or right after validate() before the key is taken must never bind the old 6000
// measurement to the new 7000 payload key and register it as reusable.
TEST(RawLevelsValidator, R17bA5_AReusableStampNeverBindsAPayloadChangedAfterMeasure)
{
    QTemporaryDir dir;
    ASSERT_TRUE( dir.isValid() );
    const QString mainFile = dir.filePath( QStringLiteral( "mutated.mlv" ) );
    const int frameBytes = kW * kH * 14 / 8; // 21504 bytes (uncompressed 14-bit 128x96)
    auto writeTwoPayloads = [&]( char fill )
    {
        return writeBytes( mainFile, QByteArray( 32, 'h' ) + QByteArray( 2 * frameBytes, fill ) )
            && setMtime( mainFile, 1500000000000LL );
    };
    ASSERT_TRUE( writeTwoPayloads( 'a' ) );
    QByteArray path = mainFile.toLocal8Bit();
    std::vector<frame_index_t> index( 2 );
    for( uint32_t i = 0; i < 2; ++i )
    {
        index[i].frame_type = 1;
        index[i].chunk_num = 0;
        index[i].frame_number = i;
        index[i].frame_size = static_cast<uint32_t>( frameBytes );
        index[i].frame_offset = 32ull + static_cast<uint64_t>( i ) * static_cast<uint64_t>( frameBytes );
    }

    Harness h6000;
    h6000.scene = fieldScene();
    h6000.scene.clipFrames.clear();
    h6000.scene.clipValue = 6000;
    Clip clip( 2048, 16200 );
    clip.video.path = path.data();
    clip.video.filenum = 1;
    clip.video.MLVI.fileGuid = 0x5678;
    clip.video.MLVI.videoClass = 1; // uncompressed 14-bit
    clip.video.frames = 2;
    clip.video.video_index = index.data();

    const rawlevels::FrameReader baseReader = h6000.reader();
    bool mutated = false;
    const rawlevels::FrameReader mutatingReader = [&]( uint32_t frame, uint16_t *buf ) -> bool
    {
        if( !baseReader( frame, buf ) ) return false;
        if( frame == 1 && !mutated )
        {
            mutated = true;
            if( !writeTwoPayloads( 'b' ) ) return false;
        }
        return true;
    };

    ReceiptSettings r;
    const rawlevels::Resolution first =
        rawlevels::resolveReceiptRawLevels( &r, &clip.video, rawlevels::importPolicy( true ), mutatingReader, fakeClock() );
    std::printf( "[R17bA5] first action=%s source=%d white=%d version=%d\n",
                 first.action.toLatin1().constData(), r.rawLevelsSource(), r.rawWhite(), r.rawLevelsValidatorVersion() );
    ASSERT_TRUE( mutated );

    // Next resolution on the unchanged 'b' (7000) payload in the same process must NOT reuse the stale 6000 stamp.
    Harness h7000;
    h7000.scene = fieldScene();
    h7000.scene.clipFrames.clear();
    h7000.scene.clipValue = 7000;
    const rawlevels::Resolution second = resolve( &r, clip, h7000 );
    std::printf( "[R17bA5] second action=%s calls=%d white=%d\n",
                 second.action.toLatin1().constData(), h7000.calls, second.appliedWhite );
    ASSERT_TRUE( second.action != QStringLiteral( "reuse" ) );
    ASSERT_TRUE( h7000.calls > 0 );
    ASSERT_TRUE( second.appliedWhite >= 6990 && second.appliedWhite <= 7000 );
}

// ---- r18: Codex K6 blocker 2 (signed integer overflow on out-of-range receipt values) -------------------------------

// r18 K2: pre-v4 <rawBlack>INT_MAX</rawBlack> / INT_MIN must widen to int64_t and clamp safely before * 10, and v4
// pasted/validate headerWhite=INT_MAX on 10-/12-bit LJ92 clips must widen before * levelScale so it enters the
// ambiguous_restricted_or_fractional_iso abstention instead of wrapping negative.
TEST(RawLevelsValidator, R18K2_OutOfRangeReceiptLevelsNeverOverflowSignedInt)
{
    QTemporaryDir dir;
    ASSERT_TRUE( dir.isValid() );
    const int kIntMax = std::numeric_limits<int>::max();
    const int kIntMin = std::numeric_limits<int>::min();

    // 1) Pre-v4 ReceiptLoader <rawBlack> scaling with INT_MAX / INT_MIN
    auto loadV3Black = [&]( const QString &name, int black ) -> int
    {
        const QString p = dir.filePath( name );
        QFile f( p );
        if( !f.open( QIODevice::WriteOnly ) ) return 0;
        f.write( QByteArrayLiteral( "<receipt version=\"3\">\n  <rawBlack>" )
                 + QByteArray::number( black )
                 + QByteArrayLiteral( "</rawBlack>\n  <rawWhite>6000</rawWhite>\n</receipt>\n" ) );
        f.close();
        ReceiptSettings r;
        QString err;
        if( !ReceiptLoader::loadFromFile( p, &r, &err ) ) return 0;
        return r.rawBlack();
    };
    const int loadedMax = loadV3Black( QStringLiteral( "v3_max.marxml" ), kIntMax );
    const int loadedMin = loadV3Black( QStringLiteral( "v3_min.marxml" ), kIntMin );
    std::printf( "[R18K2] v3 rawBlack max=%d min=%d\n", loadedMax, loadedMin );
    ASSERT_EQ( kIntMax, loadedMax );
    ASSERT_EQ( kIntMin, loadedMin );

    // 2) RawLevelsValidator::validate on 12-bit LJ92 clip with headerWhite = INT_MAX (s = 4; INT_MAX * 4 > 15000)
    // and headerBlack = INT_MIN
    Harness h12;
    h12.scene = fieldScene();
    h12.scene.bpp = 12;
    h12.scene.black = 512;
    h12.scene.signalMax = 600;
    h12.scene.clipValue = 2000; // p - c = 2000 - 512 = 1488 > 4200 / 4 = 1050
    h12.scene.clipFrames.clear();
    rawlevels::Input in12 = input( kIntMin, kIntMax, true, 5, 12 );
    const rawlevels::Verdict v12 = rawlevels::validate( in12, h12.reader(), fakeClock() );
    std::printf( "[R18K2] 12-bit lj92 INT_MAX white decision=%d reason=%s\n",
                 static_cast<int>( v12.white ), v12.whiteReason.toLatin1().constData() );
    ASSERT_TRUE( v12.white == Decision::Abstain );
    ASSERT_TRUE( v12.whiteReason == QStringLiteral( "ambiguous_restricted_or_fractional_iso" ) );

    // 3) Resolver pasted receipt with rawWhite = INT_MAX and rawBlack = INT_MIN on 12-bit LJ92 clip
    Clip clip12( 512, 4095 );
    clip12.video.RAWI.raw_info.bits_per_pixel = 12;
    ReceiptSettings pasted;
    pasted.setRawLevelsSource( rawlevels::SourcePasted );
    pasted.setRawBlack( kIntMin );
    pasted.setRawWhite( kIntMax );
    const rawlevels::Resolution res = resolve( &pasted, clip12, h12 );
    std::printf( "[R18K2] pasted INT_MIN/INT_MAX action=%s verdict=%s\n",
                 res.action.toLatin1().constData(), pasted.rawLevelsVerdict().toLatin1().constData() );
    ASSERT_TRUE( pasted.rawLevelsVerdict().contains( QStringLiteral( "w=abstain:ambiguous_restricted_or_fractional_iso" ) ) );
    ASSERT_EQ( kIntMax, pasted.rawWhite() );
}

// ---- r19: Codex K6 delta (headerWhite - blackInEffect signed overflow + frozen Look Assist post-export check) -------

// r19: when black abstains with a negative headerBlack (or INT_MIN) and large positive headerWhite, computing
// input.headerWhite - blackInEffect as signed int overflows and collapses tolW to 64 / s instead of ~0.02 * diff.
TEST(RawLevelsValidator, R19_HeaderWhiteMinusNegativeBlackNeverOverflows)
{
    Harness h;
    h.scene = fieldScene();
    h.scene.bpp = 14;
    h.scene.black = 800;      // off canonical 2048 -> black abstains, leaving blackInEffect = headerBlack
    h.scene.clipValue = 6000;
    h.scene.clipFrames.clear();

    const rawlevels::Input in = input( -2147480000, 20000, false, 5, 14 );
    const rawlevels::Verdict v = rawlevels::validate( in, h.reader(), fakeClock() );
    std::printf( "[R19] negative-black white decision=%d reason=%s measuredWhite=%d\n",
                 static_cast<int>( v.white ), v.whiteReason.toLatin1().constData(), v.measuredWhite );
    ASSERT_TRUE( v.black == Decision::Abstain );
    ASSERT_TRUE( v.white == Decision::Agrees );

    // Boundary case: INT_MAX headerWhite with negative blackInEffect (-1) also stays free of signed overflow
    const int kIntMax = std::numeric_limits<int>::max();
    const rawlevels::Input inMax = input( -1, kIntMax, false, 5, 14 );
    const rawlevels::Verdict vMax = rawlevels::validate( inMax, h.reader(), fakeClock() );
    std::printf( "[R19] negative-black INT_MAX white decision=%d measuredWhite=%d\n",
                 static_cast<int>( vMax.white ), vMax.measuredWhite );
    ASSERT_TRUE( vMax.black == Decision::Abstain );
    ASSERT_TRUE( vMax.white == Decision::Corrected );
    ASSERT_TRUE( vMax.whiteToApply >= 5990 && vMax.whiteToApply <= 6000 );
}

// ---- RAW-LEVELS-AUTO-DETECT-GUI-1: GUI clip-open wiring, env opt-out, XML parity & export record hygiene -------------

namespace
{
QString guiWiringReadRepoFile( const QString &relativePath )
{
    const QString path = repo_file_path( relativePath );
    if( path.isEmpty() ) return QString();
    QFile f( path );
    if( !f.open( QIODevice::ReadOnly | QIODevice::Text ) ) return QString();
    return QTextStream( &f ).readAll();
}

QString guiWiringStripComments( QString text )
{
    text.remove( QRegularExpression( QStringLiteral( "\\\\[ \\t]*\\n" ) ) );
    text.remove( QRegularExpression( QStringLiteral( "/\\*.*?\\*/" ), QRegularExpression::DotMatchesEverythingOption ) );
    text.remove( QRegularExpression( QStringLiteral( "//[^\\n]*" ) ) );
    return text;
}

QString guiWiringFunctionBody( const QString &source, const QString &signature )
{
    const int start = source.indexOf( signature );
    if( start < 0 ) return QString();
    const int open = source.indexOf( QLatin1Char( '{' ), start );
    if( open < 0 ) return QString();
    int depth = 0;
    for( int i = open; i < source.size(); ++i )
    {
        if( source.at( i ) == QLatin1Char( '{' ) ) ++depth;
        else if( source.at( i ) == QLatin1Char( '}' ) && --depth == 0 ) return source.mid( open, i - open + 1 );
    }
    return QString();
}
}

TEST(RawLevelsValidator, GuiWiring_SetSlidersResolvesBeforeLevelSlidersAndLookAssist)
{
    const QString mwCpp = guiWiringStripComments( guiWiringReadRepoFile( QStringLiteral( "platform/qt/MainWindow.cpp" ) ) );
    const QString mwH = guiWiringStripComments( guiWiringReadRepoFile( QStringLiteral( "platform/qt/MainWindow.h" ) ) );
    ASSERT_TRUE( !mwCpp.isEmpty() && !mwH.isEmpty() );

    const QString setSliders = guiWiringFunctionBody( mwCpp, QStringLiteral( "void MainWindow::setSliders(ReceiptSettings *receipt, bool paste)" ) );
    ASSERT_TRUE( !setSliders.isEmpty() );
    const int sanitizer = setSliders.indexOf( QStringLiteral( "receiptSanitizeClipLocalDualIsoState( receipt, m_pMlvObject );" ) );
    const int resolveCall = setSliders.indexOf( QStringLiteral( "resolveRawLevelsForReceipt( receipt, false );" ) );
    const int slidersCall = setSliders.indexOf( QStringLiteral( "setRawLevelSliders(" ) );
    const int deferLookAssist = setSliders.indexOf( QStringLiteral( "deferLookAssistUntilBaselineFrame" ) );
    const int syncLookAssist = setSliders.indexOf( QStringLiteral( "applyLookAssistToReceipt( receipt );" ) );
    std::printf( "[GUI-1] setSliders order: sanitizer=%d resolve=%d sliders=%d deferLA=%d syncLA=%d\n",
                 sanitizer, resolveCall, slidersCall, deferLookAssist, syncLookAssist );
    ASSERT_TRUE( sanitizer >= 0 );
    ASSERT_TRUE( resolveCall > sanitizer );
    ASSERT_TRUE( slidersCall > resolveCall );
    ASSERT_TRUE( deferLookAssist > slidersCall );
    ASSERT_TRUE( syncLookAssist > slidersCall );

    const QString applyLA = guiWiringFunctionBody( mwCpp, QStringLiteral( "void MainWindow::applyLookAssistToReceipt(" ) );
    const QString applyAutoFix = guiWiringFunctionBody( mwCpp, QStringLiteral( "void MainWindow::applyRawLevelsAutoFix( ReceiptSettings *graded )" ) );
    const QString restoreBaseline = guiWiringFunctionBody( mwCpp, QStringLiteral( "void MainWindow::restoreLookAssistBaseline( ReceiptSettings *receipt )" ) );
    ASSERT_TRUE( applyLA.contains( QStringLiteral( "applyRawLevelsAutoFix( receipt );" ) ) );
    ASSERT_TRUE( !applyLA.contains( QStringLiteral( "applyRawLevelsAutoFix();" ) ) );
    ASSERT_TRUE( applyAutoFix.contains( QStringLiteral( "rawlevels::levelsOwnership( graded )" ) ) );
    ASSERT_TRUE( restoreBaseline.contains( QStringLiteral( "rawlevels::levelsOwnership( receipt )" ) ) );
    ASSERT_TRUE( applyLA.contains( QStringLiteral( "rawlevels::levelsOwnership( targetReceipt )" ) ) );
    ASSERT_TRUE( mwCpp.contains( QStringLiteral( "resolveRawLevelsForReceipt(" ) ) );
    ASSERT_TRUE( mwH.contains( QStringLiteral( "void resolveRawLevelsForReceipt( ReceiptSettings *receipt, bool forceRemeasure );" ) ) );
}

TEST(RawLevelsValidator, GuiWiring_PolicyHonoursOptOutEnvVarAndImportSetting)
{
    const QString mwCpp = guiWiringStripComments( guiWiringReadRepoFile( QStringLiteral( "platform/qt/MainWindow.cpp" ) ) );
    const QString importPolicyFn = guiWiringFunctionBody( mwCpp, QStringLiteral( "rawlevels::Policy MainWindow::rawLevelsImportPolicy( bool forceRemeasure )" ) );
    std::printf( "[GUI-1] rawLevelsImportPolicy found=%d\n", importPolicyFn.isEmpty() ? 0 : 1 );
    ASSERT_TRUE( !importPolicyFn.isEmpty() );
    ASSERT_TRUE( importPolicyFn.contains( QStringLiteral( "MLVAPP_NO_RAW_LEVELS_VALIDATE" ) ) );
    ASSERT_TRUE( importPolicyFn.contains( QStringLiteral( "\"rawLevelsValidateOnImport\"" ) ) );
    ASSERT_TRUE( importPolicyFn.contains( QStringLiteral( "rawlevels::importPolicy(" ) ) );

    // Runtime cache / user provenance / opt-out guarantees:
    // 1) Bogus header on fresh clip (2174/16200) validates once -> caches stamp -> second open reads 0 frames.
    // 2) Explicit SourceUser never overridden (0 reads).
    // 3) Disabled import policy (MLVAPP_NO_RAW_LEVELS_VALIDATE=1 equivalent) reads 0 frames and leaves header.
    Harness h;
    h.scene = fieldScene();
    Clip freshClip( 2174, 16200 );
    ReceiptSettings fresh;
    const rawlevels::Resolution r1 = resolve( &fresh, freshClip, h, true, false );
    const int callsAfterFirst = h.calls;
    const rawlevels::Resolution r2 = resolve( &fresh, freshClip, h, true, false );
    std::printf( "[GUI-1] cache replay: callsFirst=%d callsSecond=%d source=%d pair=%d/%d\n",
                 callsAfterFirst, h.calls, fresh.rawLevelsSource(), fresh.rawBlack(), fresh.rawWhite() );
    ASSERT_TRUE( r1.measured && callsAfterFirst > 0 );
    ASSERT_TRUE( !r2.measured && h.calls == callsAfterFirst );
    ASSERT_EQ( rawlevels::SourceAuto, fresh.rawLevelsSource() );
    ASSERT_EQ( 20480, fresh.rawBlack() );
    ASSERT_TRUE( fresh.rawWhite() >= 5990 && fresh.rawWhite() <= 6000 );

    Clip userClip( 2174, 16200 );
    ReceiptSettings user;
    user.setRawLevelsSource( rawlevels::SourceUser );
    user.setRawBlack( 21000 );
    user.setRawWhite( 5800 );
    const rawlevels::Resolution rUser = resolve( &user, userClip, h, true, false );
    const int callsAfterUserFirst = h.calls;
    const rawlevels::Resolution rUserReplay = resolve( &user, userClip, h, true, false );
    ASSERT_TRUE( !rUserReplay.measured );
    ASSERT_EQ( callsAfterUserFirst, h.calls );
    ASSERT_EQ( rawlevels::SourceUser, user.rawLevelsSource() );
    ASSERT_EQ( 21000, user.rawBlack() );
    ASSERT_EQ( 5800, user.rawWhite() );
    (void)rUser;

    Clip optOutClip( 2174, 16200 );
    ReceiptSettings optOut;
    const rawlevels::Resolution rOptOut = resolve( &optOut, optOutClip, h, false, false );
    ASSERT_EQ( callsAfterUserFirst, h.calls );
    ASSERT_TRUE( !rOptOut.measured );
    ASSERT_EQ( rawlevels::SourceValidationOff, optOut.rawLevelsSource() );
    ASSERT_EQ( -1, optOut.rawBlack() );
    ASSERT_EQ( -1, optOut.rawWhite() );
}

TEST(RawLevelsValidator, GuiWiring_XmlActionsBadgeAndExportRecordHygiene)
{
    const QString mwCpp = guiWiringStripComments( guiWiringReadRepoFile( QStringLiteral( "platform/qt/MainWindow.cpp" ) ) );
    const QString smCpp = guiWiringStripComments( guiWiringReadRepoFile( QStringLiteral( "platform/qt/SessionModel.cpp" ) ) );
    const QString sfeCpp = guiWiringStripComments( guiWiringReadRepoFile( QStringLiteral( "platform/qt/SingleFrameExportDialog.cpp" ) ) );
    const QString rlH = guiWiringStripComments( guiWiringReadRepoFile( QStringLiteral( "src/batch/ReceiptLoader.h" ) ) );
    ASSERT_TRUE( !mwCpp.isEmpty() && !smCpp.isEmpty() && !sfeCpp.isEmpty() && !rlH.isEmpty() );

    const QString readXmlFn = guiWiringFunctionBody( mwCpp, QStringLiteral( "void MainWindow::readXmlElementsFromFile(" ) );
    const QString startCdngFn = guiWiringFunctionBody( mwCpp, QStringLiteral( "void MainWindow::startExportCdng(" ) );
    std::printf( "[GUI-1] readXmlFn=%d startCdngFn=%d rlH=%d\n",
                 readXmlFn.isEmpty() ? 0 : 1, startCdngFn.isEmpty() ? 0 : 1,
                 rlH.contains( QStringLiteral( "readXmlRawLevelsElement(" ) ) ? 1 : 0 );
    ASSERT_TRUE( rlH.contains( QStringLiteral( "readXmlRawLevelsElement(" ) ) );
    ASSERT_TRUE( readXmlFn.contains( QStringLiteral( "ReceiptLoader::readXmlRawLevelsElement(" ) ) );
    ASSERT_TRUE( mwCpp.contains( QStringLiteral( "rawlevels::writeReceiptXml(" ) ) );
    ASSERT_TRUE( mwCpp.contains( QStringLiteral( "rawlevels::copyRawLevels(" ) ) );
    ASSERT_TRUE( mwCpp.contains( QStringLiteral( "rawlevels::clearClipLocalRawLevels(" ) ) );
    ASSERT_TRUE( smCpp.contains( QStringLiteral( "rawlevels::tooltipText(" ) ) );
    ASSERT_TRUE( startCdngFn.contains( QStringLiteral( "clipFolderLockPathForFolder(" ) ) );
    ASSERT_TRUE( startCdngFn.contains( QStringLiteral( "exportOutDir," ) ) );
    ASSERT_TRUE( startCdngFn.contains( QStringLiteral( "exportBaseName," ) ) );
    ASSERT_TRUE( startCdngFn.contains( QStringLiteral( ".rawlevels" ) ) );
    ASSERT_TRUE( sfeCpp.contains( QStringLiteral( ".rawlevels" ) ) );
    ASSERT_TRUE( readXmlFn.contains( QStringLiteral( "ReceiptXmlWalk::Advance advance;" ) ) );
    ASSERT_TRUE( readXmlFn.contains( QStringLiteral( "advance.skipUnknown( Rxml );" ) ) );
    ASSERT_TRUE( readXmlFn.contains( QStringLiteral( "advance.afterPass( Rxml );" ) ) );
    ASSERT_TRUE( mwCpp.contains( QStringLiteral( "ReceiptXmlWalk::walkSessionClips(" ) ) );
    ASSERT_TRUE( mwCpp.contains( QStringLiteral( "Rxml.skipCurrentElement();" ) ) );

    // K6 #1 & #2: export locks canonicalize the folder, release before modal warnings / exportReady(), and abort fail-closed.
    const int warnIdx = startCdngFn.indexOf( QStringLiteral( "Could not clear stale RAW levels record" ) );
    const int resetBeforeWarn = startCdngFn.lastIndexOf( QStringLiteral( "folderLock.reset();" ), warnIdx );
    const int exportEnd = startCdngFn.indexOf( QStringLiteral( "llrpSetChromaSmoothMode(" ) );
    const int resetBeforeReady = startCdngFn.indexOf( QStringLiteral( "folderLock.reset();" ), exportEnd );
    const int emitReady = startCdngFn.indexOf( QStringLiteral( "emit exportReady();" ), exportEnd );
    ASSERT_TRUE( startCdngFn.contains( QStringLiteral( "canonicalFilePath()" ) ) );
    ASSERT_TRUE( resetBeforeWarn >= 0 && resetBeforeWarn < warnIdx );
    ASSERT_TRUE( resetBeforeReady > exportEnd && resetBeforeReady < emitReady );

    const QString exportDngFn = guiWiringFunctionBody( sfeCpp, QStringLiteral( "void SingleFrameExportDialog::exportDng()" ) );
    const int lockCall = exportDngFn.indexOf( QStringLiteral( "clipFolderLockPathForFolder(" ) );
    const int saveCall = exportDngFn.indexOf( QStringLiteral( "saveDngFrame(" ) );
    ASSERT_TRUE( lockCall >= 0 && lockCall < saveCall );
    ASSERT_TRUE( exportDngFn.contains( QStringLiteral( "exportFileName" ) ) );
    ASSERT_TRUE( exportDngFn.contains( QStringLiteral( "tryLock( 0 )" ) ) );
    ASSERT_TRUE( exportDngFn.contains( QStringLiteral( "Could not clear stale RAW levels record" ) ) );

    // K6 #6: Import Receipt parses via walkReceiptDocument into a fresh temporary ReceiptSettings before mutating clipboard.
    const QString importFn = guiWiringFunctionBody( mwCpp, QStringLiteral( "void MainWindow::on_actionImportReceipt_triggered()" ) );
    const int tempParse = importFn.indexOf( QStringLiteral( "readXmlElementsFromFile( &Rxml, &imported" ) );
    const int errorGate = importFn.indexOf( QStringLiteral( "if( document.error || !document.found )" ) );
    const int commitClip = importFn.indexOf( QStringLiteral( "*m_pReceiptClipboard = imported;" ) );
    ASSERT_TRUE( importFn.contains( QStringLiteral( "ReceiptXmlWalk::walkReceiptDocument(" ) ) );
    ASSERT_TRUE( importFn.contains( QStringLiteral( "ReceiptSettings imported;" ) ) );
    ASSERT_TRUE( !importFn.contains( QStringLiteral( "ReceiptSettings imported = *m_pReceiptClipboard;" ) ) );
    ASSERT_TRUE( tempParse >= 0 && errorGate > tempParse && commitClip > errorGate );

    // Runtime check of shared ReceiptLoader::readXmlRawLevelsElement (clamps pre-v4 black, rejects foreign namespace).
    {
        QXmlStreamReader xr( QByteArrayLiteral( "<receipt><rawBlack>2147483647</rawBlack></receipt>" ) );
        ReceiptSettings r;
        ASSERT_TRUE( xr.readNextStartElement() );
        ASSERT_TRUE( xr.readNextStartElement() );
        ASSERT_TRUE( ReceiptLoader::readXmlRawLevelsElement( &xr, &r, 3 ) );
        ASSERT_EQ( std::numeric_limits<int>::max(), r.rawBlack() );
    }
    {
        QXmlStreamReader xr( QByteArrayLiteral( "<receipt xmlns:ext=\"urn:test\"><ext:rawBlack>999</ext:rawBlack></receipt>" ) );
        ReceiptSettings r;
        ASSERT_TRUE( xr.readNextStartElement() );
        ASSERT_TRUE( xr.readNextStartElement() );
        ASSERT_FALSE( ReceiptLoader::readXmlRawLevelsElement( &xr, &r, 4 ) );
        ASSERT_EQ( -1, r.rawBlack() );
    }
}

TEST(RawLevelsValidator, GuiK6_CompactXmlRescanFastOpenDeferPartialCacheAndMalformedImport)
{
    // K6 #3: compact XML without whitespace after an intervening sibling retains all direct-child RAW levels tags.
    {
        QTemporaryDir dir;
        ASSERT_TRUE( dir.isValid() );
        const QString path = dir.filePath( QStringLiteral( "compact.marxml" ) );
        QFile f( path );
        ASSERT_TRUE( f.open( QIODevice::WriteOnly ) );
        f.write( "<receipt version=\"4\"><darkFrameEnabled>0</darkFrameEnabled>"
                 "<rawBlack>20480</rawBlack><rawWhite>5532</rawWhite><rawLevelsSource>3</rawLevelsSource></receipt>" );
        f.close();
        ReceiptSettings r;
        QString err;
        ASSERT_TRUE( ReceiptLoader::loadFromFile( path, &r, &err ) );
        ASSERT_EQ( 20480, r.rawBlack() );
        ASSERT_EQ( 5532, r.rawWhite() );
        ASSERT_EQ( rawlevels::SourceHeaderPinned, r.rawLevelsSource() );
    }

    // K6 #4: MLV_OPEN_PREVIEW (is_preview_open == 1) defers validation and keeps saved Auto levels & stamp intact.
    {
        Harness h;
        h.scene = fieldScene();
        Clip fullClip( 2174, 16200 );
        ReceiptSettings r;
        const rawlevels::Resolution fullRes = resolve( &r, fullClip, h );
        ASSERT_TRUE( fullRes.measured );
        ASSERT_EQ( rawlevels::SourceAuto, r.rawLevelsSource() );
        const int savedBlack = r.rawBlack();
        const int savedWhite = r.rawWhite();
        const QString savedKey = r.rawLevelsClipKey();
        const int savedVer = r.rawLevelsValidatorVersion();

        Clip previewClip( 2174, 16200 );
        previewClip.video.frames = 1;
        previewClip.video.is_preview_open = 1;
        h.calls = 0;
        const rawlevels::Resolution previewRes = resolve( &r, previewClip, h );
        ASSERT_TRUE( previewRes.action == QStringLiteral( "deferred_preview" ) );
        ASSERT_FALSE( previewRes.measured );
        ASSERT_EQ( 0, h.calls );
        ASSERT_EQ( rawlevels::SourceAuto, r.rawLevelsSource() );
        ASSERT_EQ( savedBlack, r.rawBlack() );
        ASSERT_EQ( savedWhite, r.rawWhite() );
        ASSERT_EQ( savedVer, r.rawLevelsValidatorVersion() );
        ASSERT_TRUE( r.rawLevelsClipKey() == savedKey );

        // Later opening the full clip still reuses the intact stamp cleanly.
        const rawlevels::Resolution reopenRes = resolve( &r, fullClip, h );
        ASSERT_TRUE( reopenRes.action == QStringLiteral( "reuse" ) );
        ASSERT_EQ( 0, h.calls );

        // K6 r3 #3: Revert RAW levels to header (SourceHeaderPinned) restores header levels immediately even during MLV_OPEN_PREVIEW.
        r.setRawLevelsSource( rawlevels::SourceHeaderPinned );
        h.calls = 0;
        const rawlevels::Resolution revertPreviewRes = resolve( &r, previewClip, h );
        ASSERT_TRUE( revertPreviewRes.action == QStringLiteral( "header_pinned" ) );
        ASSERT_EQ( 0, h.calls );
        ASSERT_EQ( 21740, r.rawBlack() );
        ASSERT_EQ( 16200, r.rawWhite() );
    }

    // K6 r3 #2 + #1027: compact 2-clip session XML using ReceiptXmlWalk::walkSessionClips + Advance keeps both clips intact.
    auto parseCompactClip = []( QXmlStreamReader &xr, ReceiptSettings *rec )
    {
        ReceiptXmlWalk::Advance advance;
        while( !xr.atEnd() && !xr.isEndElement() )
        {
            advance.step( &xr );
            if( xr.isStartElement() && xr.name() == QStringLiteral( "darkFrameEnabled" ) )
            {
                rec->setDarkFrameEnabled( xr.readElementText().toInt() );
                xr.readNext();
            }
            else if( ReceiptLoader::readXmlRawLevelsElement( &xr, rec, 4 ) )
            {
                xr.readNext();
            }
            else if( xr.isStartElement() && !xr.namespaceUri().isEmpty() )
            {
                advance.skipUnknown( &xr );
            }
            else if( xr.isStartElement() )
            {
                xr.readElementText();
                xr.readNext();
            }
            advance.afterPass( &xr );
        }
    };
    {
        QByteArray sessionXml = QByteArrayLiteral(
            "<mlv_files version=\"4\">"
            "<clip file=\"a.mlv\"><darkFrameEnabled>0</darkFrameEnabled><rawBlack>20480</rawBlack><rawWhite>5532</rawWhite><rawLevelsSource>3</rawLevelsSource></clip>"
            "<clip file=\"b.mlv\"><darkFrameEnabled>0</darkFrameEnabled><rawBlack>10240</rawBlack><rawWhite>6000</rawWhite><rawLevelsSource>2</rawLevelsSource></clip>"
            "</mlv_files>" );
        QBuffer sessionBuf( &sessionXml );
        ASSERT_TRUE( sessionBuf.open( QIODevice::ReadOnly ) );
        QXmlStreamReader xr( &sessionBuf );
        QList<ReceiptSettings> clips;
        while( !xr.atEnd() )
        {
            xr.readNext();
            if( xr.isStartElement() && xr.name() == QStringLiteral( "mlv_files" ) )
            {
                ReceiptXmlWalk::walkSessionClips( &xr, [&]()
                {
                    ReceiptSettings rec;
                    parseCompactClip( xr, &rec );
                    ASSERT_TRUE( xr.isEndElement() && xr.name() == QStringLiteral( "clip" ) );
                    clips.append( rec );
                } );
            }
        }
        ASSERT_FALSE( xr.hasError() );
        ASSERT_EQ( 2, clips.size() );
        ASSERT_EQ( 20480, clips[0].rawBlack() );
        ASSERT_EQ( 5532, clips[0].rawWhite() );
        ASSERT_EQ( rawlevels::SourceHeaderPinned, clips[0].rawLevelsSource() );
        ASSERT_EQ( 10240, clips[1].rawBlack() );
        ASSERT_EQ( 6000, clips[1].rawWhite() );
        ASSERT_EQ( rawlevels::SourceUser, clips[1].rawLevelsSource() );
    }

    // K6 r4: skipping a missing first <clip> via skipCurrentElement() advances cleanly to adjacent second <clip>.
    {
        QByteArray sessionXml = QByteArrayLiteral(
            "<mlv_files version=\"4\">"
            "<clip file=\"missing.mlv\"><darkFrameEnabled>0</darkFrameEnabled><rawBlack>20480</rawBlack><rawWhite>5532</rawWhite></clip>"
            "<clip file=\"present.mlv\"><darkFrameEnabled>0</darkFrameEnabled><rawBlack>10240</rawBlack><rawWhite>6000</rawWhite><rawLevelsSource>2</rawLevelsSource></clip>"
            "</mlv_files>" );
        QBuffer sessionBuf( &sessionXml );
        ASSERT_TRUE( sessionBuf.open( QIODevice::ReadOnly ) );
        QXmlStreamReader xr( &sessionBuf );
        QList<ReceiptSettings> clips;
        while( !xr.atEnd() )
        {
            xr.readNext();
            if( xr.isStartElement() && xr.name() == QStringLiteral( "mlv_files" ) )
            {
                ReceiptXmlWalk::walkSessionClips( &xr, [&]()
                {
                    if( xr.attributes().value( QStringLiteral( "file" ) ) == QStringLiteral( "missing.mlv" ) )
                    {
                        xr.skipCurrentElement();
                        ASSERT_TRUE( xr.isEndElement() && xr.name() == QStringLiteral( "clip" ) );
                        return;
                    }
                    ReceiptSettings rec;
                    parseCompactClip( xr, &rec );
                    clips.append( rec );
                } );
            }
        }
        ASSERT_FALSE( xr.hasError() );
        ASSERT_EQ( 1, clips.size() );
        ASSERT_EQ( 10240, clips[0].rawBlack() );
        ASSERT_EQ( 6000, clips[0].rawWhite() );
        ASSERT_EQ( rawlevels::SourceUser, clips[0].rawLevelsSource() );
    }

    // K6 #5: Partial Auto verdict (black abstains, white decided) + Look Assist adjusting black still reuses stamp.
    {
        Harness h;
        h.scene = fieldScene();
        h.scene.black = 800; // off canonical -> black abstains; white still corrects 16200 -> ~6000
        Clip clip( 2174, 16200 );
        ReceiptSettings r;
        const rawlevels::Resolution first = resolve( &r, clip, h );
        ASSERT_TRUE( first.measured );
        ASSERT_EQ( rawlevels::SourceAuto, r.rawLevelsSource() );
        const rawlevels::LevelsOwnership owned = rawlevels::levelsOwnership( &r );
        ASSERT_FALSE( owned.black );
        ASSERT_TRUE( owned.white );

        // Look Assist adjusts the abstained black component without dropping SourceAuto.
        r.setRawBlack( 20480 );
        h.calls = 0;
        const rawlevels::Resolution afterLookAssist = resolve( &r, clip, h );
        ASSERT_TRUE( afterLookAssist.action == QStringLiteral( "reuse" ) );
        ASSERT_EQ( 0, h.calls );
        ASSERT_EQ( 20480, r.rawBlack() );

        // Mutating the OWNED white component still forces re-measurement.
        r.setRawWhite( 9000 );
        const rawlevels::Resolution afterOwnedChange = resolve( &r, clip, h );
        ASSERT_TRUE( afterOwnedChange.measured );
        ASSERT_TRUE( h.calls > 0 );
    }

    // K6 #6 + merge-delta check: omitted fields in an imported partial receipt reset to default rather than inheriting stale clipboard values.
    {
        ReceiptSettings clipboard;
        clipboard.setExposure( 123 );
        QTemporaryDir dir;
        ASSERT_TRUE( dir.isValid() );
        const QString path = dir.filePath( QStringLiteral( "partial.marxml" ) );
        QFile f( path );
        ASSERT_TRUE( f.open( QIODevice::WriteOnly ) );
        f.write( "<receipt version=\"4\"><rawWhite>5532</rawWhite></receipt>" );
        f.close();
        ReceiptSettings imported;
        QString err;
        ASSERT_TRUE( ReceiptLoader::loadFromFile( path, &imported, &err ) );
        clipboard = imported;
        ASSERT_EQ( ReceiptSettings().exposure(), clipboard.exposure() );
        ASSERT_EQ( 5532, clipboard.rawWhite() );
    }

    // K6 #6 runtime check: malformed <rawWhite> raises XML error so a temp-parsed import aborts before clipboard copy.
    {
        QTemporaryDir dir;
        ASSERT_TRUE( dir.isValid() );
        const QString path = dir.filePath( QStringLiteral( "bad.marxml" ) );
        QFile f( path );
        ASSERT_TRUE( f.open( QIODevice::WriteOnly ) );
        f.write( "<receipt version=\"4\"><rawBlack>20480</rawBlack><rawWhite>bad</rawWhite></receipt>" );
        f.close();
        ReceiptSettings tmp;
        QString err;
        ASSERT_FALSE( ReceiptLoader::loadFromFile( path, &tmp, &err ) );
        ASSERT_TRUE( err.contains( QStringLiteral( "XML parse error" ) ) );
    }
}

// GUI-CLIP-LOAD-IO-OFF-THREAD-1: the key provider seam. The GUI resolves a clip a worker already keyed and read, so both
// clipKey calls (the key before validate and the key after it) come from the provider, and the r17b stability check still
// judges what the provider returns.
TEST(RawLevelsValidator, R1_KeyProviderReplacesBothClipKeyCalls)
{
    Harness h;
    h.scene = fieldScene();
    {
        Clip clip( 2174, 16200 );
        ReceiptSettings r;
        r.setRawLevelsValidatorVersion( rawlevels::kForcePendingVersion );
        int calls = 0;
        rawlevels::resetClipKeyCountForTesting();
        const rawlevels::Resolution res = rawlevels::resolveReceiptRawLevels(
            &r, &clip.video, rawlevels::importPolicy( true ), h.reader(), fakeClock(),
            [&calls]() { ++calls; return QStringLiteral( "K1" ); } );
        ASSERT_TRUE( res.measured );
        ASSERT_EQ( 0, rawlevels::clipKeyCountForTesting() );
        ASSERT_EQ( 2, calls );
        ASSERT_EQ( rawlevels::kValidatorVersion, r.rawLevelsValidatorVersion() );
        ASSERT_TRUE( r.rawLevelsClipKey() == QStringLiteral( "K1" ) );
    }
    {
        // an explicit Auto-fix (forceRemeasure) on a fresh receipt; a queued one stays queued (-1) when it is not stable
        Clip clip( 2174, 16200 );
        ReceiptSettings r;
        int calls = 0;
        rawlevels::resetClipKeyCountForTesting();
        const rawlevels::Resolution res = rawlevels::resolveReceiptRawLevels(
            &r, &clip.video, rawlevels::importPolicy( true, true ), h.reader(), fakeClock(),
            [&calls]() { return ++calls == 1 ? QStringLiteral( "K1" ) : QStringLiteral( "K2" ); } );
        ASSERT_TRUE( res.measured );
        ASSERT_EQ( 0, rawlevels::clipKeyCountForTesting() );
        ASSERT_EQ( 2, calls );
        ASSERT_EQ( 0, r.rawLevelsValidatorVersion() );   // the payload changed during the measurement: no reusable stamp
    }
}

TEST(RawLevelsValidator, R2_DefaultKeyProviderIsBitIdentical)
{
    Harness h;
    h.scene = fieldScene();
    std::vector<ReceiptSettings> receipts( 3 );
    std::vector<rawlevels::Resolution> results;
    std::vector<int> keyCalls;
    for( size_t i = 0; i < receipts.size(); ++i )
    {
        Clip clip( 2174, 16200 );
        receipts[i].setRawLevelsValidatorVersion( rawlevels::kForcePendingVersion );
        rawlevels::resetClipKeyCountForTesting();
        mlvObject_t *video = &clip.video;
        if( i == 0 )
            results.push_back( rawlevels::resolveReceiptRawLevels( &receipts[i], video, rawlevels::importPolicy( true ),
                                                                   h.reader(), fakeClock() ) );
        else if( i == 1 )
            results.push_back( rawlevels::resolveReceiptRawLevels( &receipts[i], video, rawlevels::importPolicy( true ),
                                                                   h.reader(), fakeClock(), rawlevels::KeyProvider() ) );
        else
            results.push_back( rawlevels::resolveReceiptRawLevels( &receipts[i], video, rawlevels::importPolicy( true ),
                                                                   h.reader(), fakeClock(),
                                                                   [video]() { return rawlevels::clipKey( video ); } ) );
        keyCalls.push_back( rawlevels::clipKeyCountForTesting() );
    }
    ASSERT_EQ( 2, keyCalls[0] );   // the key before and the key after the measurement
    for( size_t i = 1; i < receipts.size(); ++i )
    {
        ASSERT_EQ( keyCalls[0], keyCalls[i] );
        ASSERT_TRUE( results[0].action == results[i].action );
        ASSERT_TRUE( results[0].verdictText == results[i].verdictText );
        ASSERT_EQ( receipts[0].rawBlack(), receipts[i].rawBlack() );
        ASSERT_EQ( receipts[0].rawWhite(), receipts[i].rawWhite() );
        ASSERT_EQ( receipts[0].rawLevelsSource(), receipts[i].rawLevelsSource() );
        ASSERT_EQ( receipts[0].rawLevelsHeaderBlack(), receipts[i].rawLevelsHeaderBlack() );
        ASSERT_EQ( receipts[0].rawLevelsHeaderWhite(), receipts[i].rawLevelsHeaderWhite() );
        ASSERT_EQ( receipts[0].rawLevelsMeasuredBlack(), receipts[i].rawLevelsMeasuredBlack() );
        ASSERT_EQ( receipts[0].rawLevelsMeasuredWhite(), receipts[i].rawLevelsMeasuredWhite() );
        ASSERT_EQ( receipts[0].rawLevelsValidatorVersion(), receipts[i].rawLevelsValidatorVersion() );
        ASSERT_TRUE( receipts[0].rawLevelsVerdict() == receipts[i].rawLevelsVerdict() );
        ASSERT_TRUE( receipts[0].rawLevelsClipKey() == receipts[i].rawLevelsClipKey() );
    }
}
