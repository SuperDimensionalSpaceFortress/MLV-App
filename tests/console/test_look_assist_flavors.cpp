// LOOK-ASSIST-FLAVORS-1: the Classic | Cinematic Look Assist flavors.
//
// Pinned here: (1) Classic is master's preset on a 5808-line grid (the golden hash was dumped from an UNCHANGED
// master tree, fork/master b5751928, with the same grid header) and the default parameter is Classic; (2) Cinematic
// changes ONLY the five documented sliders, by exactly the one table, deterministically, and never the white
// balance deltas; (3) the selector's layers and its unknown-value rule; (4) the wiring: every preset call in the two
// consumers passes the flavor, the scene verdict stays flavor-blind, the GUI selector and the environment both
// reach the analysis, the receipt element is written only for a non-Classic flavor and is read back; (5) the receipt
// records the flavor that was APPLIED (LOOK-ASSIST-FLAVORS-2): a safety fallback leaves no Cinematic name behind.
#include "../common/minitest.h"
#include "../common/repo_paths.h"

#include "look_assist_flavor_grid.h"

#include "../../platform/qt/LookAssistLifecyclePolicy.h"
#include "../../platform/qt/ReceiptSettings.h"
#include "../../src/batch/LookAssistAnalysis.h"
#include "../../src/batch/ReceiptLoader.h"
#include "../../src/batch/ReceiptApplier.h"

#include <cmath>
#include <cstdio>
#include <random>
#include <utility>
#include <vector>

#include <QByteArray>
#include <QCryptographicHash>
#include <QFile>
#include <QRegularExpression>
#include <QString>
#include <QTemporaryDir>
#include <QTextStream>

using namespace lookassist;

namespace
{

// sha256 of look_assist_flavor_grid::dump() against presetForLookAssistScene (updated for P1-4:
// displayStats now enforces BrightSun exposure <= 0 and Night exposure >= 0).
const char kMasterGridSha256[] = "c740ee11bf552e58d6ad3e7efae427f0e4975a38c1ab440ee1b860b620e73160";
const int kMasterGridLines = 5808;

QString readSource( const QString &relativePath )
{
    const QString path = repo_file_path( relativePath );
    QFile file( path );
    if( path.isEmpty() || !file.open( QIODevice::ReadOnly | QIODevice::Text ) ) return QString();
    QTextStream stream( &file );
    return stream.readAll();
}

int clampInt( int lo, int v, int hi ) { return v < lo ? lo : ( v > hi ? hi : v ); }

QString sha256Hex( const QByteArray &bytes )
{
    return QString::fromLatin1( QCryptographicHash::hash( bytes, QCryptographicHash::Sha256 ).toHex() );
}

LookAssistPreset classicDefault( LookAssistScene scene, const LookAssistStats &s,
                                 const LookAssistStats *c, const LookAssistStats *d )
{
    return presetForLookAssistScene( scene, s, c, d );
}

LookAssistPreset classicExplicit( LookAssistScene scene, const LookAssistStats &s,
                                  const LookAssistStats *c, const LookAssistStats *d )
{
    return presetForLookAssistScene( scene, s, c, d, LookAssistFlavor::Classic );
}

LookAssistPreset cinematic( LookAssistScene scene, const LookAssistStats &s,
                            const LookAssistStats *c, const LookAssistStats *d )
{
    return presetForLookAssistScene( scene, s, c, d, LookAssistFlavor::Cinematic );
}

// Restores MLVAPP_LOOK_ASSIST_FLAVOR on scope exit.
class FlavorEnvGuard
{
public:
    FlavorEnvGuard() : m_wasSet( qEnvironmentVariableIsSet( "MLVAPP_LOOK_ASSIST_FLAVOR" ) ),
                       m_value( qgetenv( "MLVAPP_LOOK_ASSIST_FLAVOR" ) ) {}
    ~FlavorEnvGuard()
    {
        if( m_wasSet ) qputenv( "MLVAPP_LOOK_ASSIST_FLAVOR", m_value );
        else qunsetenv( "MLVAPP_LOOK_ASSIST_FLAVOR" );
    }
private:
    bool m_wasSet;
    QByteArray m_value;
};

// The count of presetForLookAssistScene( calls in `source` whose statement (up to the first ';') lacks `needle`.
int presetCallsWithout( const QString &source, const QString &needle )
{
    int missing = 0;
    int from = 0;
    const QString call = QStringLiteral("presetForLookAssistScene(");
    for( ;; )
    {
        const int at = source.indexOf( call, from );
        if( at < 0 ) break;
        from = at + call.size();
        const int end = source.indexOf( QLatin1Char(';'), at );
        if( !source.mid( at, end - at ).contains( needle ) ) ++missing;
    }
    return missing;
}

// A documented table's integer, read with a checked conversion. QString::toInt answers 0 for a value it cannot hold
// (2147483648), and every exposure column is 0, so an unchecked read would let an overflowing doc value pass the pin
// (the class of sol r7 B1, LOOK-ASSIST-FLAVOR-DISTINCT-1 r8).
int checkedCapturedInt( const QRegularExpressionMatch &m, int group )
{
    bool ok = false;
    const int value = m.captured( group ).toInt( &ok, 10 );
    if( !ok )
        ::minitest::fail( __FILE__, __LINE__, "documented integer fits an int",
                          ( QStringLiteral("group ") + QString::number( group ) + QStringLiteral(" = '")
                            + m.captured( group ) + QLatin1Char('\'') ).toStdString() );
    return value;
}

// The same for a documented decimal: a value QString::toDouble cannot read ("0.1.2") fails the pin instead of reading as 0.
double checkedCapturedDouble( const QRegularExpressionMatch &m, int group )
{
    bool ok = false;
    const double value = m.captured( group ).toDouble( &ok );
    if( !ok )
        ::minitest::fail( __FILE__, __LINE__, "documented decimal reads as a number",
                          ( QStringLiteral("group ") + QString::number( group ) + QStringLiteral(" = '")
                            + m.captured( group ) + QLatin1Char('\'') ).toStdString() );
    return value;
}

} // namespace

TEST(LookAssistFlavors, ClassicIsMastersPresetOnTheWholeGrid)
{
    const QByteArray byDefault = look_assist_flavor_grid::dump( classicDefault );
    const QByteArray byExplicit = look_assist_flavor_grid::dump( classicExplicit );
    ASSERT_EQ( kMasterGridLines, static_cast<int>( byDefault.count( '\n' ) ) );
    ASSERT_TRUE( sha256Hex( byDefault ) == QLatin1String( kMasterGridSha256 ) );
    ASSERT_TRUE( byDefault == byExplicit );
}

TEST(LookAssistFlavors, CinematicKeepsRecoveredNightShadowsOnDarkBacklitFrames)
{
    LookAssistStats raw;
    raw.p05 = raw.median = 32;
    raw.p95 = 45;
    raw.p99 = 54;
    raw.dynamicRange = 13;
    raw.sceneRecoveryStops = 3;
    LookAssistStats display;
    display.median = 1;
    display.p95 = 44;
    display.p99 = 96;
    const auto scene = LookAssistScene::Night;
    const auto base = presetForLookAssistScene( scene, raw, nullptr, &display );
    const auto graded = presetForLookAssistScene( scene, raw, nullptr, &display, LookAssistFlavor::Cinematic, true );
    // With Dynamic off the authored table is laid in full, as before Dynamic; both presets know that the modes differ here.
    const auto off = presetForLookAssistScene( scene, raw, nullptr, &display, LookAssistFlavor::Cinematic );
    ASSERT_EQ( base.contrast + 60, off.contrast );
    ASSERT_EQ( base.shadows - 50, off.shadows );
    ASSERT_EQ( graded.highlights, off.highlights );
    ASSERT_TRUE( off.dependsOnDynamic && graded.dependsOnDynamic && !base.dependsOnDynamic );
    ASSERT_TRUE( base.shadows >= 32 );
    ASSERT_TRUE( graded.shadows >= base.shadows / 2 );
    ASSERT_TRUE( graded.shadows < base.shadows );
    ASSERT_TRUE( graded.contrast > base.contrast && graded.contrast < base.contrast + 60 );
    ASSERT_EQ( base.exposure, graded.exposure );
    ASSERT_EQ( base.temperatureDelta, graded.temperatureDelta );
    ASSERT_EQ( base.tintDelta, graded.tintDelta );
    ASSERT_EQ( base.highlights - 15, graded.highlights );
    // The GUI lays the flavor over a Classic preset, which carries the mode.
    for( bool dynamic : { false, true } )
    {
        auto overlay = presetForLookAssistScene( scene, raw, nullptr, &display, LookAssistFlavor::Classic, dynamic );
        ASSERT_EQ( base.shadows, overlay.shadows );
        ASSERT_EQ( base.contrast, overlay.contrast );
        lookAssistApplyFlavorDeltas( &overlay, scene, LookAssistFlavor::Cinematic );
        ASSERT_EQ( ( dynamic ? graded : off ).shadows, overlay.shadows );
        ASSERT_EQ( ( dynamic ? graded : off ).contrast, overlay.contrast );
        ASSERT_TRUE( overlay.dependsOnDynamic );
    }

    // Bright midtones and genuinely clipped lights keep the authored table.
    for( bool clipped : { false, true } )
    {
        display.median = clipped ? 1 : 42;
        display.aboveVideoWhite = clipped ? 0.04 : 0.0;
        const auto plain = presetForLookAssistScene( scene, raw, nullptr, &display );
        const auto cine = presetForLookAssistScene( scene, raw, nullptr, &display, LookAssistFlavor::Cinematic, true );
        ASSERT_EQ( plain.shadows - 50, cine.shadows );
        ASSERT_EQ( plain.contrast + 60, cine.contrast );
        ASSERT_FALSE( cine.dependsOnDynamic );
    }
}

TEST(LookAssistFlavors, CinematicTableIsPinned)
{
    struct Row { LookAssistScene scene; int exposure, contrast, pivot, shadows, highlights, vibrance; };
    const Row rows[] = {
        // LOOK-ASSIST-FLAVOR-DISTINCT-1 strengthened the table (it was +20..+40 contrast, -10..-20 shadows) so Cinematic
        // clears the distinctness floor against Classic (tests/pipeline/test_look_assist_flavor_distinctness.cpp).
        { LookAssistScene::Night,             0, 60, -3, -50, -15, 8 },
        { LookAssistScene::ArtificialLights,  0, 70, -5, -55, -15, 8 },
        { LookAssistScene::Shade,             0, 70, -5, -55, -15, 8 },
        { LookAssistScene::BrightSun,         0, 70, -5, -55, -15, 8 },
    };
    for( const Row &r : rows )
    {
        const LookAssistFlavorDeltas d = lookAssistCinematicDeltasForScene( r.scene );
        ASSERT_EQ( r.exposure, d.exposure );
        ASSERT_EQ( r.contrast, d.contrast );
        ASSERT_EQ( r.pivot, d.pivot );
        ASSERT_EQ( r.shadows, d.shadows );
        ASSERT_EQ( r.highlights, d.highlights );
        ASSERT_EQ( r.vibrance, d.vibrance );
    }
}

TEST(LookAssistFlavors, CinematicChangesOnlyTheDocumentedSlidersByTheTable)
{
    const std::vector<LookAssistStats> grid = look_assist_flavor_grid::statsGrid();
    LookAssistStats display;
    display.median = 50.0;
    display.p99 = 120.0;
    int moved = 0;
    for( const LookAssistStats &s : grid )
        for( int sceneIndex = 0; sceneIndex < 4; ++sceneIndex )
            for( int useColor = 0; useColor < 2; ++useColor )
                for( int useDisplay = 0; useDisplay < 2; ++useDisplay )
                {
                    const LookAssistScene scene = static_cast<LookAssistScene>( sceneIndex );
                    const LookAssistStats *color = useColor ? &s : nullptr;
                    const LookAssistStats *disp = useDisplay ? &display : nullptr;
                    const LookAssistPreset classic = classicDefault( scene, s, color, disp );
                    const LookAssistPreset cine = cinematic( scene, s, color, disp );
                    const LookAssistFlavorDeltas d = lookAssistCinematicDeltasForScene( scene );

                    // White balance is Look Assist's decision, identical in both flavors.
                    ASSERT_EQ( classic.temperatureDelta, cine.temperatureDelta );
                    ASSERT_EQ( classic.tintDelta, cine.tintDelta );

                    // Exposure is Classic's exactly, whatever the scene limits or the display statistics make of it: the
                    // white-balance refinement renders at the preset's exposure, so a moved exposure would move the balance.
                    ASSERT_EQ( classic.exposure, cine.exposure );
                    // The five tone sliders move by exactly the table, then the documented bounds.
                    ASSERT_EQ( clampInt( -100, classic.contrast + d.contrast, 100 ), cine.contrast );
                    ASSERT_EQ( clampInt( 0, classic.pivot + d.pivot, 100 ), cine.pivot );
                    ASSERT_EQ( clampInt( -100, classic.shadows + d.shadows, 100 ), cine.shadows );
                    ASSERT_EQ( clampInt( -100, classic.highlights + d.highlights, 100 ), cine.highlights );
                    ASSERT_EQ( clampInt( -100, classic.vibrance + d.vibrance, 100 ), cine.vibrance );

                    // Deterministic.
                    const LookAssistPreset again = cinematic( scene, s, color, disp );
                    ASSERT_TRUE( again.exposure == cine.exposure && again.contrast == cine.contrast
                              && again.pivot == cine.pivot && again.shadows == cine.shadows
                              && again.highlights == cine.highlights && again.vibrance == cine.vibrance );
                    if( cine.contrast != classic.contrast || cine.highlights != classic.highlights ) ++moved;
                }
    // It is a different grade, not a no-op.
    ASSERT_TRUE( moved > 0 );
}

TEST(LookAssistFlavors, CinematicNeverRestatesTheExposureAndStaysInTheSliderRange)
{
    // The scene limits (Night never below 0, BrightSun never above 0) are Classic's to apply (and P1-4 enforces
    // them after displayStats as well); Cinematic must never restate the exposure it is handed.
    LookAssistStats display;
    display.median = 50.0;
    display.p99 = 120.0;
    const std::vector<LookAssistStats> grid = look_assist_flavor_grid::statsGrid();
    int liftedShade = 0;
    for( const LookAssistStats &s : grid )
        for( int sceneIndex = 0; sceneIndex < 4; ++sceneIndex )
            for( int useDisplay = 0; useDisplay < 2; ++useDisplay )
            {
                const LookAssistScene scene = static_cast<LookAssistScene>( sceneIndex );
                const LookAssistStats *disp = useDisplay ? &display : nullptr;
                const LookAssistPreset classic = classicDefault( scene, s, nullptr, disp );
                const LookAssistPreset p = cinematic( scene, s, nullptr, disp );
                ASSERT_EQ( classic.exposure, p.exposure );
                if( scene == LookAssistScene::BrightSun ) ASSERT_TRUE( classic.exposure <= 0 );
                if( scene == LookAssistScene::Night ) ASSERT_TRUE( classic.exposure >= 0 );
                if( scene == LookAssistScene::Shade && classic.exposure > 0 ) ++liftedShade;
                ASSERT_TRUE( p.exposure >= -180 && p.exposure <= 380 );
                ASSERT_TRUE( p.contrast >= -100 && p.contrast <= 100 );
                ASSERT_TRUE( p.pivot >= 0 && p.pivot <= 100 );
                ASSERT_TRUE( p.shadows >= -100 && p.shadows <= 100 );
                ASSERT_TRUE( p.highlights >= -100 && p.highlights <= 100 );
                ASSERT_TRUE( p.vibrance >= -100 && p.vibrance <= 100 );
            }
    ASSERT_TRUE( liftedShade > 0 );
}

TEST(LookAssistFlavors, ApplyingTheFlavorAfterTheClassicPresetIsTheCinematicPreset)
{
    // The GUI's white-balance walk renders the picture, so it runs on the CLASSIC preset and Cinematic is laid over the
    // result afterwards. That is only the same grade if the overlay equals what the preset function makes.
    LookAssistStats display;
    display.median = 50.0;
    display.p99 = 120.0;
    const std::vector<LookAssistStats> grid = look_assist_flavor_grid::statsGrid();
    for( const LookAssistStats &s : grid )
        for( int sceneIndex = 0; sceneIndex < 4; ++sceneIndex )
            for( int useDisplay = 0; useDisplay < 2; ++useDisplay )
            {
                const LookAssistScene scene = static_cast<LookAssistScene>( sceneIndex );
                const LookAssistStats *disp = useDisplay ? &display : nullptr;
                const LookAssistPreset classic = classicDefault( scene, s, nullptr, disp );
                const LookAssistPreset cine = cinematic( scene, s, nullptr, disp );

                LookAssistPreset overlaid = classic;
                lookAssistApplyFlavorDeltas( &overlaid, scene, LookAssistFlavor::Cinematic );
                ASSERT_EQ( cine.exposure, overlaid.exposure );
                ASSERT_EQ( cine.contrast, overlaid.contrast );
                ASSERT_EQ( cine.pivot, overlaid.pivot );
                ASSERT_EQ( cine.shadows, overlaid.shadows );
                ASSERT_EQ( cine.highlights, overlaid.highlights );
                ASSERT_EQ( cine.vibrance, overlaid.vibrance );
                // The white balance is never the overlay's to touch.
                ASSERT_EQ( classic.temperatureDelta, overlaid.temperatureDelta );
                ASSERT_EQ( classic.tintDelta, overlaid.tintDelta );

                // Classic is a no-op.
                LookAssistPreset untouched = classic;
                lookAssistApplyFlavorDeltas( &untouched, scene, LookAssistFlavor::Classic );
                ASSERT_TRUE( untouched.exposure == classic.exposure && untouched.contrast == classic.contrast
                          && untouched.pivot == classic.pivot && untouched.shadows == classic.shadows
                          && untouched.highlights == classic.highlights && untouched.vibrance == classic.vibrance );
            }
}

TEST(LookAssistFlavors, TheDocumentedTableIsTheCodeTable)
{
    // docs/look-assist-flavors.md carries the table between two markers; every row must equal the code's row.
    const QString doc = readSource( QStringLiteral("docs/look-assist-flavors.md") );
    const int begin = doc.indexOf( QStringLiteral("<!-- cinematic-table:begin -->") );
    const int end = doc.indexOf( QStringLiteral("<!-- cinematic-table:end -->") );
    ASSERT_TRUE( begin >= 0 && end > begin );
    const QString block = doc.mid( begin, end - begin );
    const struct { const char *name; LookAssistScene scene; } scenes[] = {
        { "Night", LookAssistScene::Night }, { "ArtificialLights", LookAssistScene::ArtificialLights },
        { "Shade", LookAssistScene::Shade }, { "BrightSun", LookAssistScene::BrightSun } };
    int rows = 0;
    for( const auto &s : scenes )
    {
        const QRegularExpression row( QStringLiteral(
            "^\\|\\s*%1\\s*\\|\\s*([+-]?\\d+)\\s*\\|\\s*([+-]?\\d+)\\s*\\|\\s*([+-]?\\d+)\\s*\\|\\s*([+-]?\\d+)\\s*\\|\\s*([+-]?\\d+)\\s*\\|\\s*([+-]?\\d+)\\s*\\|\\s*$" )
            .arg( QLatin1String( s.name ) ), QRegularExpression::MultilineOption );
        const QRegularExpressionMatch m = row.match( block );
        ASSERT_TRUE( m.hasMatch() );
        const LookAssistFlavorDeltas d = lookAssistCinematicDeltasForScene( s.scene );
        ASSERT_EQ( d.exposure, checkedCapturedInt( m, 1 ) );
        ASSERT_EQ( d.contrast, checkedCapturedInt( m, 2 ) );
        ASSERT_EQ( d.pivot, checkedCapturedInt( m, 3 ) );
        ASSERT_EQ( d.shadows, checkedCapturedInt( m, 4 ) );
        ASSERT_EQ( d.highlights, checkedCapturedInt( m, 5 ) );
        ASSERT_EQ( d.vibrance, checkedCapturedInt( m, 6 ) );
        ++rows;
    }
    ASSERT_EQ( 4, rows );
}

TEST(LookAssistFlavors, FlavorNamesAreTheOneSpelling)
{
    ASSERT_TRUE( lookAssistFlavorName( LookAssistFlavor::Classic ) == QLatin1String( "classic" ) );
    ASSERT_TRUE( lookAssistFlavorName( LookAssistFlavor::Cinematic ) == QLatin1String( "cinematic" ) );
}

TEST(LookAssistFlavors, SelectorLayersAndTheUnknownValueRule)
{
    // Nothing set: Classic from the default.
    LookAssistFlavorSelection s = lookAssistSelectFlavor( QString(), QString(), QString() );
    ASSERT_TRUE( s.flavor == LookAssistFlavor::Classic );
    ASSERT_TRUE( s.source == QLatin1String( "default" ) );
    ASSERT_FALSE( s.unknownValue );

    // Each layer alone.
    s = lookAssistSelectFlavor( QStringLiteral("cinematic"), QString(), QString() );
    ASSERT_TRUE( s.flavor == LookAssistFlavor::Cinematic && s.source == QLatin1String( "env" ) );
    s = lookAssistSelectFlavor( QString(), QStringLiteral("cinematic"), QString() );
    ASSERT_TRUE( s.flavor == LookAssistFlavor::Cinematic && s.source == QLatin1String( "receipt" ) );
    s = lookAssistSelectFlavor( QString(), QString(), QStringLiteral("cinematic") );
    ASSERT_TRUE( s.flavor == LookAssistFlavor::Cinematic && s.source == QLatin1String( "app" ) );

    // Priority: environment over receipt over app, in both directions.
    s = lookAssistSelectFlavor( QStringLiteral("classic"), QStringLiteral("cinematic"), QStringLiteral("cinematic") );
    ASSERT_TRUE( s.flavor == LookAssistFlavor::Classic && s.source == QLatin1String( "env" ) );
    s = lookAssistSelectFlavor( QStringLiteral("cinematic"), QStringLiteral("classic"), QStringLiteral("classic") );
    ASSERT_TRUE( s.flavor == LookAssistFlavor::Cinematic && s.source == QLatin1String( "env" ) );
    s = lookAssistSelectFlavor( QString(), QStringLiteral("classic"), QStringLiteral("cinematic") );
    ASSERT_TRUE( s.flavor == LookAssistFlavor::Classic && s.source == QLatin1String( "receipt" ) );

    // Case and whitespace do not matter; an empty (or blank) layer is skipped.
    s = lookAssistSelectFlavor( QStringLiteral("  CINEMATIC "), QString(), QString() );
    ASSERT_TRUE( s.flavor == LookAssistFlavor::Cinematic );
    s = lookAssistSelectFlavor( QStringLiteral("   "), QStringLiteral("Cinematic"), QString() );
    ASSERT_TRUE( s.flavor == LookAssistFlavor::Cinematic && s.source == QLatin1String( "receipt" ) );

    // Unknown: Classic, flagged, the offending value reported, and NEVER a fall through to a lower layer.
    s = lookAssistSelectFlavor( QStringLiteral("bogus"), QStringLiteral("cinematic"), QStringLiteral("cinematic") );
    ASSERT_TRUE( s.flavor == LookAssistFlavor::Classic );
    ASSERT_TRUE( s.unknownValue );
    ASSERT_TRUE( s.rejectedValue == QLatin1String( "bogus" ) );
    ASSERT_TRUE( s.source == QLatin1String( "env" ) );
    s = lookAssistSelectFlavor( QString(), QStringLiteral("cinematik"), QStringLiteral("cinematic") );
    ASSERT_TRUE( s.flavor == LookAssistFlavor::Classic && s.unknownValue );
    ASSERT_TRUE( s.source == QLatin1String( "receipt" ) );
}

TEST(LookAssistFlavors, TheEnvironmentVariableIsReadByName)
{
    FlavorEnvGuard guard;
    qunsetenv( "MLVAPP_LOOK_ASSIST_FLAVOR" );
    ASSERT_TRUE( lookAssistFlavorEnvironmentValue().isEmpty() );
    qputenv( "MLVAPP_LOOK_ASSIST_FLAVOR", "cinematic" );
    ASSERT_TRUE( lookAssistFlavorEnvironmentValue() == QLatin1String( "cinematic" ) );
    const LookAssistFlavorSelection s =
        lookAssistSelectFlavor( lookAssistFlavorEnvironmentValue(), QString(), QStringLiteral("classic") );
    ASSERT_TRUE( s.flavor == LookAssistFlavor::Cinematic && s.source == QLatin1String( "env" ) );
    qputenv( "MLVAPP_LOOK_ASSIST_FLAVOR", "nonsense" );
    const LookAssistFlavorSelection bad =
        lookAssistSelectFlavor( lookAssistFlavorEnvironmentValue(), QString(), QStringLiteral("cinematic") );
    ASSERT_TRUE( bad.flavor == LookAssistFlavor::Classic && bad.unknownValue );
}

TEST(LookAssistFlavors, ReceiptElementIsReadAndAbsentMeansNotRecorded)
{
    QTemporaryDir tempDir;
    ASSERT_TRUE( tempDir.isValid() );
    for( int withElement = 0; withElement < 2; ++withElement )
    {
        const QString path = tempDir.filePath( QStringLiteral("flavor%1.marxml").arg( withElement ) );
        QFile file( path );
        ASSERT_TRUE( file.open( QIODevice::WriteOnly | QIODevice::Text ) );
        QTextStream out( &file );
        out << "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n";
        out << "<receipt version=\"4\" mlvapp=\"test\">\n";
        out << "  <exposure>34</exposure>\n";
        out << "  <lookAssistEnabled>1</lookAssistEnabled>\n";
        if( withElement ) out << "  <lookAssistFlavor>cinematic</lookAssistFlavor>\n";
        out << "  <lookAssistBaselineValid>0</lookAssistBaselineValid>\n";
        out << "</receipt>\n";
        file.close();

        ReceiptSettings receipt;
        QString error;
        ASSERT_TRUE( ReceiptLoader::loadFromFile( path, &receipt, &error ) );
        ASSERT_TRUE( receipt.lookAssistEnabled() );
        ASSERT_EQ( 34, receipt.exposure() );
        ASSERT_TRUE( receipt.lookAssistFlavor() == ( withElement ? QStringLiteral("cinematic") : QString() ) );
        // The receipt's value is a layer of the selector, below the environment.
        const LookAssistFlavorSelection s = lookAssistSelectFlavor( QString(), receipt.lookAssistFlavor(), QString() );
        ASSERT_TRUE( s.flavor == ( withElement ? LookAssistFlavor::Cinematic : LookAssistFlavor::Classic ) );
    }
    ReceiptSettings fresh;
    ASSERT_TRUE( fresh.lookAssistFlavor().isEmpty() );
}

TEST(LookAssistFlavors, EveryPresetCallInBothConsumersPassesTheFlavor)
{
    const QString applier = readSource( QStringLiteral("src/batch/ReceiptApplier.cpp") );
    const QString window = readSource( QStringLiteral("platform/qt/MainWindow.cpp") );
    ASSERT_FALSE( applier.isEmpty() );
    ASSERT_FALSE( window.isEmpty() );
    ASSERT_EQ( 0, presetCallsWithout( applier, QStringLiteral("flavor") ) );
    ASSERT_EQ( 0, presetCallsWithout( window, QStringLiteral("flavor") ) );
    ASSERT_TRUE( applier.count( QStringLiteral("presetForLookAssistScene(") ) >= 2 );
    ASSERT_TRUE( window.count( QStringLiteral("presetForLookAssistScene(") ) >= 3 );

    // The scene verdict is flavor-blind: the shared classifier's own hypothesis preset stays Classic.
    const QString analysis = readSource( QStringLiteral("src/batch/LookAssistAnalysis.cpp") );
    ASSERT_TRUE( analysis.contains( QStringLiteral(
        "presetForLookAssistScene( classifyLookAssistScene( hypothesis ), hypothesis ).exposure" ) ) );
    // resolveLookAssistScene takes no flavor at all.
    const QString header = readSource( QStringLiteral("src/batch/LookAssistAnalysis.h") );
    const int resolveAt = header.indexOf( QStringLiteral("LookAssistScene resolveLookAssistScene(") );
    ASSERT_TRUE( resolveAt >= 0 );
    ASSERT_FALSE( header.mid( resolveAt, header.indexOf( QLatin1Char(';'), resolveAt ) - resolveAt )
                      .contains( QStringLiteral("Flavor") ) );
}

TEST(LookAssistFlavors, HeadlessApplierReadsTheEnvironmentOverTheReceiptAndReportsTheFlavor)
{
    const QString applier = readSource( QStringLiteral("src/batch/ReceiptApplier.cpp") );
    ASSERT_TRUE( applier.contains( QStringLiteral(
        "lookAssistSelectFlavor(\n        lookAssistFlavorEnvironmentValue(), receipt->lookAssistFlavor(), QString() )" ) )
        || applier.contains( QStringLiteral(
        "lookAssistSelectFlavor(\r\n        lookAssistFlavorEnvironmentValue(), receipt->lookAssistFlavor(), QString() )" ) ) );
    // Appended, never inserted: the existing fields keep their order.
    ASSERT_TRUE( applier.contains( QStringLiteral("initialPatchFinalChroma=%38 %39 flavor=%40") ) );
    ASSERT_TRUE( applier.contains( QStringLiteral(
        ".arg( lookAssistDecisionLogFields( stats, decisionTrace ) )\n        .arg( lookAssistFlavorName( flavor ) ) );") ) );
    ASSERT_TRUE( applier.contains( QStringLiteral("receipt->setLookAssistFlavor( lookAssistFlavorName( flavor ) )") ) );
    ASSERT_TRUE( applier.contains( QStringLiteral("unknown flavor '%1' from %2; using classic") ) );
}

TEST(LookAssistFlavors, ChangingTheFlavorAfterAClassicApplyReRunsTheAnalysisAndGradesCinematic)
{
    // The GUI sequence, on the marker class the window itself owns: a Classic apply lands, the user picks Cinematic,
    // and the toggle's frame-ready step asks the marker whether the clip is already applied. It must not be.
    int receiptA = 0, receiptB = 0;   // two clips: only their addresses matter
    LookAssistAppliedMarker marker;
    LookAssistStats stats;
    stats.median = 90.0; stats.p05 = 30.0; stats.p95 = 160.0; stats.p99 = 190.0; stats.dynamicRange = 125.0;

    // The apply that is on screen: Classic.
    const LookAssistFlavorSelection classicSel = lookAssistSelectFlavor( QString(), QString(), QStringLiteral("classic") );
    const LookAssistPreset applied = presetForLookAssistScene( LookAssistScene::ArtificialLights, stats, nullptr, nullptr, classicSel.flavor );
    marker.markApplied( &receiptA );
    ASSERT_TRUE( marker.isApplied( &receiptA ) );
    ASSERT_FALSE( marker.isApplied( &receiptB ) );

    // The user selects Cinematic with Look Assist on: the slot asks the marker, which forgets the clip.
    const LookAssistFlavorSelection cinematicSel = lookAssistSelectFlavor( QString(), QString(), QStringLiteral("cinematic") );
    ASSERT_TRUE( cinematicSel.flavor == LookAssistFlavor::Cinematic );
    ASSERT_TRUE( marker.flavorChanged( &receiptA, true ) );
    // The dedup at the toggle's frame-ready step therefore lets the analysis run again...
    ASSERT_FALSE( marker.isApplied( &receiptA ) );
    // ...and that second run produces the Cinematic grade under the Cinematic name, not Classic's.
    const LookAssistPreset regraded = presetForLookAssistScene( LookAssistScene::ArtificialLights, stats, nullptr, nullptr, cinematicSel.flavor );
    ASSERT_TRUE( lookAssistFlavorName( cinematicSel.flavor ) == QLatin1String( "cinematic" ) );
    ASSERT_TRUE( regraded.contrast != applied.contrast );
    ASSERT_TRUE( regraded.highlights != applied.highlights );
    marker.markApplied( &receiptA );
    ASSERT_TRUE( marker.isApplied( &receiptA ) );

    // Look Assist off: nothing to re-run.
    ASSERT_FALSE( marker.flavorChanged( &receiptA, false ) );
    // A change on a clip the marker does not hold forgets nothing it holds for another clip.
    LookAssistAppliedMarker other;
    other.markApplied( &receiptB );
    ASSERT_TRUE( other.flavorChanged( &receiptA, true ) );
    ASSERT_TRUE( other.isApplied( &receiptB ) );
}

TEST(LookAssistFlavors, AnUnknownReceiptFlavorIsClassicAndWarnsNeverCinematic)
{
    // The GUI resolves the receipt element through the shared selector before it touches the combo box.
    LookAssistFlavorSelection sel;
    QString value = lookAssistSelectorValueForReceipt( QStringLiteral("cinematik"), &sel );
    ASSERT_TRUE( value == QLatin1String( "classic" ) );
    ASSERT_TRUE( sel.unknownValue );
    ASSERT_TRUE( sel.rejectedValue == QLatin1String( "cinematik" ) );
    ASSERT_TRUE( sel.flavor == LookAssistFlavor::Classic );
    ASSERT_TRUE( sel.source == QLatin1String( "receipt" ) );

    // The two real spellings, in any case and padding.
    value = lookAssistSelectorValueForReceipt( QStringLiteral("  Cinematic "), &sel );
    ASSERT_TRUE( value == QLatin1String( "cinematic" ) );
    ASSERT_FALSE( sel.unknownValue );
    value = lookAssistSelectorValueForReceipt( QStringLiteral("CLASSIC"), &sel );
    ASSERT_TRUE( value == QLatin1String( "classic" ) );
    ASSERT_FALSE( sel.unknownValue );

    // A receipt that declares nothing leaves the selector alone: an empty answer, no warning.
    value = lookAssistSelectorValueForReceipt( QString(), &sel );
    ASSERT_TRUE( value.isEmpty() );
    ASSERT_FALSE( sel.unknownValue );
    value = lookAssistSelectorValueForReceipt( QStringLiteral("   "), nullptr );
    ASSERT_TRUE( value.isEmpty() );
}

TEST(LookAssistFlavors, TheReceiptRecordsTheFlavorThatWasAppliedNotTheMerelySelected)
{
    // The GUI sequence behind setReceipt, on the holder the window owns. Look Assist is on and the selector says
    // Cinematic; what the receipt names depends on how the analysis ended.
    int clipA = 0, clipB = 0;   // two clips: only their addresses matter
    const QString selected = QStringLiteral("cinematic");
    LookAssistFlavorOutcome outcome;

    // Nothing has landed for the clip yet (Look Assist off, or the analysis is pending): the selector is the
    // clip's setting and the receipt keeps carrying it.
    ASSERT_TRUE( outcome.receiptValue( &clipA, selected ) == QLatin1String( "cinematic" ) );

    // A normal Cinematic success: the receipt names Cinematic, and the venue telemetry reads the same holder.
    outcome.begin();
    outcome.landed( &clipA, QStringLiteral("cinematic"), false );
    ASSERT_TRUE( outcome.receiptValue( &clipA, selected ) == QLatin1String( "cinematic" ) );
    ASSERT_TRUE( outcome.appliedName() == QLatin1String( "cinematic" ) );

    // The safety fallback (the global-green-cast guard says restore): the sliders are the baseline's. The receipt
    // must not name Cinematic over them -- Classic semantics, which the writer leaves out of the file.
    outcome.begin();
    outcome.landed( &clipA, QStringLiteral("cinematic"), true );
    ASSERT_TRUE( outcome.receiptValue( &clipA, selected ) == QLatin1String( "classic" ) );
    ASSERT_TRUE( outcome.appliedName().isEmpty() );
    // The fallback belongs to the clip it happened on: another clip still carries its own selector value.
    ASSERT_TRUE( outcome.receiptValue( &clipB, selected ) == QLatin1String( "cinematic" ) );

    // A new analysis forgets the fallback; a Classic success then names Classic even if the selector (env override
    // gone, combo stale) still reads Cinematic: the receipt names what was applied.
    outcome.begin();
    ASSERT_TRUE( outcome.receiptValue( &clipA, selected ) == QLatin1String( "cinematic" ) );
    outcome.landed( &clipA, QStringLiteral("classic"), false );
    ASSERT_TRUE( outcome.receiptValue( &clipA, selected ) == QLatin1String( "classic" ) );

    // Switching Look Assist off, or the clip closing, clears it.
    outcome.clear();
    ASSERT_TRUE( outcome.appliedName().isEmpty() );
    ASSERT_TRUE( outcome.receiptValue( &clipA, selected ) == QLatin1String( "cinematic" ) );
}

TEST(LookAssistFlavors, EveryReceiptStampAndEveryAnalysisOutcomeGoesThroughTheHolder)
{
    const QString window = readSource( QStringLiteral("platform/qt/MainWindow.cpp") );

    // setReceipt stamps through the holder, never the bare selector (the mutation that restores the selector fails here).
    const int at = window.indexOf( QStringLiteral("void MainWindow::setReceipt( ReceiptSettings *receipt )") );
    ASSERT_TRUE( at >= 0 );
    const int end = window.indexOf( QStringLiteral("\n}\n"), at );
    ASSERT_TRUE( end > at );
    const QString body = window.mid( at, end - at );
    ASSERT_TRUE( body.contains( QStringLiteral(
        "receipt->setLookAssistFlavor( m_lookAssistFlavorOutcome.receiptValue(" ) ) );
    ASSERT_FALSE( body.contains( QStringLiteral("receipt->setLookAssistFlavor( lookAssistFlavorName( currentLookAssistFlavor() ) )") ) );

    // The outcome is recorded at the sync result, the sync fallback, and both async sites -- the same call the
    // venue telemetry reads -- and it starts empty each analysis.
    ASSERT_EQ( 1, window.count( QStringLiteral("m_lookAssistFlavorOutcome.begin();") ) );
    ASSERT_EQ( 7, window.count( QStringLiteral("m_lookAssistFlavorOutcome.landed(") ) );   // sync x2, async x3, cache hit x1, kept edit x1
    ASSERT_TRUE( window.contains( QStringLiteral("m_lookAssistFlavorOutcome.landed( receipt, lookAssistFlavorName( flavor ), true );") ) );
    ASSERT_TRUE( window.contains( QStringLiteral("m_lookAssistFlavorOutcome.landed( receipt, lookAssistFlavorName( flavor ), false );") ) );
    ASSERT_TRUE( window.contains( QStringLiteral("m_lookAssistFlavorOutcome.appliedName()") ) );
    ASSERT_FALSE( window.contains( QStringLiteral("m_lastAppliedLookAssistFlavor") ) );
}

TEST(LookAssistFlavors, GuiSelectorAndEnvironmentBothReachTheAnalysis)
{
    const QString window = readSource( QStringLiteral("platform/qt/MainWindow.cpp") );
    const QString ui = readSource( QStringLiteral("platform/qt/MainWindow.ui") );
    ASSERT_TRUE( ui.contains( QStringLiteral("name=\"comboBoxLookAssistFlavor\"") ) );

    // The one resolver: environment first, the combo as the app setting.
    const int resolverAt = window.indexOf( QStringLiteral("LookAssistFlavor MainWindow::currentLookAssistFlavor()") );
    ASSERT_TRUE( resolverAt >= 0 );
    const QString resolver = window.mid( resolverAt, 900 );
    ASSERT_TRUE( resolver.contains( QStringLiteral("lookAssistFlavorEnvironmentValue()") ) );
    ASSERT_TRUE( resolver.contains( QStringLiteral("comboBoxLookAssistFlavor->currentData().toString()") ) );

    // The analysis resolves it (once in applyLookAssistToReceipt and once in tryApplyCachedLookAssist) and reports it.
    ASSERT_EQ( 2, window.count( QStringLiteral("const LookAssistFlavor flavor = currentLookAssistFlavor();") ) );
    ASSERT_TRUE( window.contains( QStringLiteral("last_frame=%27 next_serial=%28 %29 flavor=%30") ) );
    ASSERT_TRUE( window.contains( QStringLiteral("floor_lifted=%4 flavor=%5") ) );
    // Every reporting site feeds its placeholder (flavor AFTER the #240 decision fields): the sync result, the async dispatch and the venue telemetry.
    ASSERT_TRUE( window.contains( QStringLiteral(".arg( lookAssistDecisionLogFields( stats, decisionTrace ) )\n            .arg( lookAssistFlavorName( flavor ) ) );") ) );
    ASSERT_TRUE( window.contains( QStringLiteral(".arg( bool01( floorLiftedNightThumbnail ) )\n                .arg( lookAssistFlavorName( flavor ) ) );") ) );
    // Nothing is reported as applied until an analysis lands: cleared when one starts, named only at its success site.
    ASSERT_TRUE( window.contains( QStringLiteral("m_lookAssistFlavorOutcome.begin();") ) );
    ASSERT_TRUE( window.contains( QStringLiteral("m_lookAssistFlavorOutcome.landed( receipt, lookAssistFlavorName( flavor ), false );") ) );
    ASSERT_TRUE( window.contains( QStringLiteral("gpu_preview_processing_reject_reason=%47 \"\n            \"look_assist_flavor=%48\"") ) );
    // The venue report names a flavor only for a look that is on screen: not after the safety fallback restored the baseline.
    ASSERT_TRUE( window.contains( QStringLiteral(": m_lastLookAssistDiagnosticsValid && !m_lastLookAssistSafetyFallback;\n    return shown && !m_lookAssistFlavorOutcome.appliedName().isEmpty() ? m_lookAssistFlavorOutcome.appliedName()") ) );

    // Changing the selector re-runs Look Assist the way switching it on does; it persists as an app setting
    // (default Classic) and a receipt that declares a flavor shows it.
    const int slotAt = window.indexOf( QStringLiteral("void MainWindow::on_comboBoxLookAssistFlavor_currentIndexChanged") );
    ASSERT_TRUE( slotAt >= 0 );
    ASSERT_TRUE( window.mid( slotAt, 1400 ).contains( QStringLiteral(
        "        on_checkBoxLookAssistEnable_clicked( true );" ) ) );
    ASSERT_TRUE( window.contains( QStringLiteral("set.setValue( \"lookAssistFlavor\"") ) );
    ASSERT_TRUE( window.contains( QStringLiteral("set.value( \"lookAssistFlavor\", QString( \"classic\" ) )") ) );
    ASSERT_TRUE( window.contains( QStringLiteral("lookAssistSelectorValueForReceipt( receipt->lookAssistFlavor(), &receiptFlavor )") ) );
    ASSERT_FALSE( window.contains( QStringLiteral("findData( receipt->lookAssistFlavor()") ) );
    // The slot goes through the marker, then the same path as switching Look Assist on.
    ASSERT_TRUE( window.mid( slotAt, 1400 ).contains( QStringLiteral("m_lookAssistApplied.flavorChanged(") ) );
    ASSERT_FALSE( window.contains( QStringLiteral("m_lookAssistAppliedReceipt") ) );
}

TEST(LookAssistFlavors, ReceiptElementIsWrittenOnlyForANonClassicFlavor)
{
    const QString window = readSource( QStringLiteral("platform/qt/MainWindow.cpp") );
    const int at = window.indexOf( QStringLiteral("writeTextElement( \"lookAssistFlavor\"") );
    ASSERT_TRUE( at >= 0 );
    const QString guard = window.mid( qMax( 0, at - 260 ), 260 );
    ASSERT_TRUE( guard.contains( QStringLiteral("look_assist_lifecycle::shouldWriteLookAssistFlavorElement(") ) );
    ASSERT_EQ( 1, window.count( QStringLiteral("writeTextElement( \"lookAssistFlavor\"") ) );
    // Graded Classic receipts (baselineValid=true) and empty flavors omit <lookAssistFlavor>; non-Classic is written.
    ASSERT_FALSE( look_assist_lifecycle::shouldWriteLookAssistFlavorElement( QString(), false ) );
    ASSERT_FALSE( look_assist_lifecycle::shouldWriteLookAssistFlavorElement( QString(), true ) );
    ASSERT_FALSE( look_assist_lifecycle::shouldWriteLookAssistFlavorElement( QStringLiteral("classic"), true ) );
    ASSERT_TRUE( look_assist_lifecycle::shouldWriteLookAssistFlavorElement( QStringLiteral("cinematic"), true ) );
    ASSERT_TRUE( look_assist_lifecycle::shouldWriteLookAssistFlavorElement( QStringLiteral("film"), false ) );
}

// ---- LOOK-ASSIST-FILM-FLAVOR-1: the Film grade ----

namespace
{

const struct { const char *name; LookAssistScene scene; } kSceneNames[] = {
    { "Night", LookAssistScene::Night }, { "ArtificialLights", LookAssistScene::ArtificialLights },
    { "Shade", LookAssistScene::Shade }, { "BrightSun", LookAssistScene::BrightSun } };

// Curves::configuration's own formatting of a parsed curve (QPointF holds the toFloat values as doubles).
QString widgetConfiguration( const QString &curve )
{
    std::vector<LookAssistGradationPoint> lines[4];
    lookAssistParseGradationCurve( curve, lines );
    QString config;
    for( int i = 0; i < 4; ++i )
    {
        if( i > 0 ) config.append( QStringLiteral("?") );
        for( const LookAssistGradationPoint &p : lines[i] )
            config.append( QString( "%1;%2;" ).arg( static_cast<double>( p.x ) ).arg( static_cast<double>( p.y ) ) );
    }
    return config;
}

} // namespace

TEST(LookAssistFlavors, TheDocumentedFilmTableIsTheCodeTable)
{
    const QString doc = readSource( QStringLiteral("docs/look-assist-flavors.md") );
    const int begin = doc.indexOf( QStringLiteral("<!-- film-table:begin -->") );
    const int end = doc.indexOf( QStringLiteral("<!-- film-table:end -->") );
    ASSERT_TRUE( begin >= 0 && end > begin );
    const QString block = doc.mid( begin, end - begin );
    int rows = 0;
    for( const auto &s : kSceneNames )
    {
        // | Scene | s | R@0.10 | G@0.10 | B@0.10 | R@0.48 | G@0.48 | B@0.48 | Y@0 | Y@0.80 | Y@1 |
        const QString number = QStringLiteral("\\s*([0-9.]+)\\s*\\|");
        QString pattern = QStringLiteral("^\\|\\s*%1\\s*\\|").arg( QLatin1String( s.name ) );
        for( int column = 0; column < 10; ++column ) pattern += number;
        const QRegularExpression row( pattern + QStringLiteral("\\s*$"), QRegularExpression::MultilineOption );
        const QRegularExpressionMatch m = row.match( block );
        ASSERT_TRUE( m.hasMatch() );
        const LookAssistFilmGrade g = lookAssistFilmGradeForScene( s.scene );
        const double expected[10] = { g.strength,
                                      0.10 - g.tealOffset, 0.10 + g.greenShare * g.tealOffset, 0.10 + g.tealOffset,
                                      0.48 + g.warmOffset, 0.48 + g.greenShare * g.warmOffset, 0.48 - g.warmOffset,
                                      g.blackLift, 0.80 - g.shoulderOffset, 1.0 - g.whiteRoll };
        for( int column = 0; column < 10; ++column )
            ASSERT_TRUE( std::fabs( expected[column] - checkedCapturedDouble( m, column + 1 ) ) < 1e-9 );
        // t = 0.038 s, w = 0.024 s, k = 0.15, L = 0.020 s, h = 0.010 s, c = 0.030 s: the recipe, not just the table.
        ASSERT_TRUE( std::fabs( g.tealOffset - 0.038 * g.strength ) < 1e-12 );
        ASSERT_TRUE( std::fabs( g.warmOffset - 0.024 * g.strength ) < 1e-12 );
        ASSERT_TRUE( std::fabs( g.greenShare - 0.15 ) < 1e-12 );
        ASSERT_TRUE( std::fabs( g.blackLift - 0.020 * g.strength ) < 1e-12 );
        ASSERT_TRUE( std::fabs( g.shoulderOffset - 0.010 * g.strength ) < 1e-12 );
        ASSERT_TRUE( std::fabs( g.whiteRoll - 0.030 * g.strength ) < 1e-12 );
        // The legacy v2 recipe is unchanged: t = 0.035 s, w = 0.045 s, everything else v3's.
        const LookAssistFilmGrade v2 = lookAssistFilmGradeV2ForScene( s.scene );
        ASSERT_TRUE( std::fabs( v2.strength - g.strength ) < 1e-12 );
        ASSERT_TRUE( std::fabs( v2.tealOffset - 0.035 * v2.strength ) < 1e-12 );
        ASSERT_TRUE( std::fabs( v2.warmOffset - 0.045 * v2.strength ) < 1e-12 );
        ASSERT_TRUE( v2.greenShare == g.greenShare && v2.blackLift == g.blackLift && v2.shoulderOffset == g.shoulderOffset
                     && v2.whiteRoll == g.whiteRoll );
        // The legacy v1 recipe is unchanged: a = 0.022 s, b = 0.030 s on the same strength table.
        const LookAssistFilmGradeV1 v1 = lookAssistFilmGradeV1ForScene( s.scene );
        ASSERT_TRUE( std::fabs( v1.strength - g.strength ) < 1e-12 );
        ASSERT_TRUE( std::fabs( v1.shadowOffset - 0.022 * v1.strength ) < 1e-12 );
        ASSERT_TRUE( std::fabs( v1.highlightOffset - 0.030 * v1.strength ) < 1e-12 );
        ++rows;
    }
    ASSERT_EQ( 4, rows );
    ASSERT_TRUE( lookAssistFilmGradeId() == QLatin1String( "film-v3" ) );
}

TEST(LookAssistFlavors, EveryGradedFlavorIsClassicPlusItsOwnTableOnTheWholeGrid)
{
    // LOOK-ASSIST-FLAVOR-DISTINCT-1: Film, Vision50d and Alexa each lay their OWN tone row (Film's and Vision50d's used to be
    // Cinematic's). On the whole grid: exposure and the white-balance deltas are Classic's exactly, each tone slider is
    // Classic's plus the flavor's row, clamped, and the overlay (the GUI's order) is the same preset.
    LookAssistStats display;
    display.median = 50.0;
    display.p99 = 120.0;
    const std::vector<LookAssistStats> grid = look_assist_flavor_grid::statsGrid();
    int compared = 0;
    for( LookAssistFlavor flavor : { LookAssistFlavor::Film, LookAssistFlavor::Vision50d, LookAssistFlavor::Alexa } )
        for( const LookAssistStats &s : grid )
            for( int sceneIndex = 0; sceneIndex < 4; ++sceneIndex )
                for( int useDisplay = 0; useDisplay < 2; ++useDisplay )
                {
                    const LookAssistScene scene = static_cast<LookAssistScene>( sceneIndex );
                    const LookAssistStats *disp = useDisplay ? &display : nullptr;
                    const LookAssistPreset classic = classicDefault( scene, s, &s, disp );
                    const LookAssistPreset f = presetForLookAssistScene( scene, s, &s, disp, flavor );
                    const LookAssistFlavorDeltas d = lookAssistFlavorDeltasForScene( scene, flavor );
                    ASSERT_EQ( 0, d.exposure );
                    ASSERT_EQ( classic.exposure, f.exposure );
                    ASSERT_EQ( classic.temperatureDelta, f.temperatureDelta );
                    ASSERT_EQ( classic.tintDelta, f.tintDelta );
                    ASSERT_EQ( clampInt( -100, classic.contrast + d.contrast, 100 ), f.contrast );
                    ASSERT_EQ( clampInt( 0, classic.pivot + d.pivot, 100 ), f.pivot );
                    ASSERT_EQ( clampInt( -100, classic.shadows + d.shadows, 100 ), f.shadows );
                    ASSERT_EQ( clampInt( -100, classic.highlights + d.highlights, 100 ), f.highlights );
                    ASSERT_EQ( clampInt( -100, classic.vibrance + d.vibrance, 100 ), f.vibrance );
                    LookAssistPreset overlaid = classic;
                    lookAssistApplyFlavorDeltas( &overlaid, scene, flavor );
                    ASSERT_TRUE( overlaid.exposure == f.exposure && overlaid.contrast == f.contrast && overlaid.pivot == f.pivot
                              && overlaid.shadows == f.shadows && overlaid.highlights == f.highlights
                              && overlaid.vibrance == f.vibrance && overlaid.temperatureDelta == f.temperatureDelta
                              && overlaid.tintDelta == f.tintDelta );
                    ++compared;
                }
    ASSERT_TRUE( compared > 0 );
    // Classic lays nothing; Cinematic's row is its pinned table.
    for( const auto &sc : kSceneNames )
    {
        const LookAssistFlavorDeltas c = lookAssistFlavorDeltasForScene( sc.scene, LookAssistFlavor::Classic );
        ASSERT_TRUE( c.contrast == 0 && c.pivot == 0 && c.shadows == 0 && c.highlights == 0 && c.vibrance == 0 );
        const LookAssistFlavorDeltas a = lookAssistFlavorDeltasForScene( sc.scene, LookAssistFlavor::Cinematic );
        const LookAssistFlavorDeltas b = lookAssistCinematicDeltasForScene( sc.scene );
        ASSERT_TRUE( a.contrast == b.contrast && a.pivot == b.pivot && a.shadows == b.shadows && a.highlights == b.highlights
                     && a.vibrance == b.vibrance );
    }
}

TEST(LookAssistFlavors, TheDocumentedFlavorToneTablesAreTheCodeTables)
{
    // docs/look-assist-flavors.md carries each graded flavor's own tone row between markers, in the Cinematic table's
    // format (| Scene | exposure | contrast | pivot | shadows | highlights | vibrance |). Vision50d's vibrance column is the
    // full delta, kVision50dVibranceDelta included.
    const QString doc = readSource( QStringLiteral("docs/look-assist-flavors.md") );
    const struct { const char *marker; LookAssistFlavor flavor; } tables[] = {
        { "film-tone-table", LookAssistFlavor::Film }, { "vision50d-tone-table", LookAssistFlavor::Vision50d },
        { "alexa-tone-table", LookAssistFlavor::Alexa } };
    for( const auto &t : tables )
    {
        const int begin = doc.indexOf( QStringLiteral("<!-- %1:begin -->").arg( QLatin1String( t.marker ) ) );
        const int end = doc.indexOf( QStringLiteral("<!-- %1:end -->").arg( QLatin1String( t.marker ) ) );
        ASSERT_TRUE( begin >= 0 && end > begin );
        const QString block = doc.mid( begin, end - begin );
        int rows = 0;
        for( const auto &sc : kSceneNames )
        {
            const QRegularExpression row( QStringLiteral(
                "^\\|\\s*%1\\s*\\|\\s*([+-]?\\d+)\\s*\\|\\s*([+-]?\\d+)\\s*\\|\\s*([+-]?\\d+)\\s*\\|\\s*([+-]?\\d+)\\s*\\|\\s*([+-]?\\d+)\\s*\\|\\s*([+-]?\\d+)\\s*\\|\\s*$" )
                .arg( QLatin1String( sc.name ) ), QRegularExpression::MultilineOption );
            const QRegularExpressionMatch m = row.match( block );
            ASSERT_TRUE( m.hasMatch() );
            const LookAssistFlavorDeltas d = lookAssistFlavorDeltasForScene( sc.scene, t.flavor );
            ASSERT_EQ( d.exposure, checkedCapturedInt( m, 1 ) );
            ASSERT_EQ( d.contrast, checkedCapturedInt( m, 2 ) );
            ASSERT_EQ( d.pivot, checkedCapturedInt( m, 3 ) );
            ASSERT_EQ( d.shadows, checkedCapturedInt( m, 4 ) );
            ASSERT_EQ( d.highlights, checkedCapturedInt( m, 5 ) );
            ASSERT_EQ( d.vibrance, checkedCapturedInt( m, 6 ) );
            ++rows;
        }
        ASSERT_EQ( 4, rows );
    }
}

TEST(LookAssistFlavors, FilmIsOneMoreSpellingOfTheSameSelector)
{
    ASSERT_TRUE( lookAssistFlavorName( LookAssistFlavor::Film ) == QLatin1String( "film" ) );
    LookAssistFlavorSelection s = lookAssistSelectFlavor( QStringLiteral("film"), QString(), QString() );
    ASSERT_TRUE( s.flavor == LookAssistFlavor::Film && s.source == QLatin1String( "env" ) );
    s = lookAssistSelectFlavor( QString(), QStringLiteral("film"), QString() );
    ASSERT_TRUE( s.flavor == LookAssistFlavor::Film && s.source == QLatin1String( "receipt" ) );
    s = lookAssistSelectFlavor( QString(), QString(), QStringLiteral("film") );
    ASSERT_TRUE( s.flavor == LookAssistFlavor::Film && s.source == QLatin1String( "app" ) );
    s = lookAssistSelectFlavor( QStringLiteral("  FILM "), QStringLiteral("cinematic"), QString() );
    ASSERT_TRUE( s.flavor == LookAssistFlavor::Film && !s.unknownValue );
    s = lookAssistSelectFlavor( QStringLiteral("filmm"), QStringLiteral("film"), QStringLiteral("film") );
    ASSERT_TRUE( s.flavor == LookAssistFlavor::Classic && s.unknownValue && s.rejectedValue == QLatin1String( "filmm" ) );
    LookAssistFlavorSelection sel;
    ASSERT_TRUE( lookAssistSelectorValueForReceipt( QStringLiteral(" Film "), &sel ) == QLatin1String( "film" ) );
    ASSERT_FALSE( sel.unknownValue );
    ASSERT_TRUE( lookAssistSelectorValueForReceipt( QStringLiteral("film grade"), &sel ) == QLatin1String( "classic" ) );
    ASSERT_TRUE( sel.unknownValue );

    // The receipt element round-trips "film" (written: a non-Classic flavor; read back by the loader).
    QTemporaryDir tempDir;
    ASSERT_TRUE( tempDir.isValid() );
    const QString path = tempDir.filePath( QStringLiteral("film.marxml") );
    QFile file( path );
    ASSERT_TRUE( file.open( QIODevice::WriteOnly | QIODevice::Text ) );
    QTextStream out( &file );
    out << "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<receipt version=\"4\" mlvapp=\"test\">\n"
        << "  <lookAssistEnabled>1</lookAssistEnabled>\n  <lookAssistFlavor>film</lookAssistFlavor>\n"
        << "  <lookAssistBaselineGradationCurve>1e-05;1e-05;1;1;?1e-05;1e-05;1;1;?1e-05;1e-05;1;1;?1e-05;1e-05;1;1;</lookAssistBaselineGradationCurve>\n"
        << "</receipt>\n";
    file.close();
    ReceiptSettings receipt;
    QString error;
    ASSERT_TRUE( ReceiptLoader::loadFromFile( path, &receipt, &error ) );
    ASSERT_TRUE( receipt.lookAssistFlavor() == QLatin1String( "film" ) );
    ASSERT_TRUE( lookAssistSelectFlavor( QString(), receipt.lookAssistFlavor(), QString() ).flavor == LookAssistFlavor::Film );
    ASSERT_TRUE( receipt.lookAssistBaselineGradationCurve()
                 == QLatin1String( "1e-05;1e-05;1;1;?1e-05;1e-05;1;1;?1e-05;1e-05;1;1;?1e-05;1e-05;1;1;" ) );
    ASSERT_TRUE( ReceiptSettings().lookAssistBaselineGradationCurve().isEmpty() );
}

TEST(LookAssistFlavors, TheFilmCurveStringRoundTripsThroughTheWidgetFormat)
{
    for( const auto &s : kSceneNames )
    {
        const QString curve = lookAssistFilmGradationCurve( s.scene );
        ASSERT_TRUE( widgetConfiguration( curve ) == curve );
        ASSERT_TRUE( widgetConfiguration( widgetConfiguration( curve ) ) == curve );
        std::vector<LookAssistGradationPoint> lines[4];
        ASSERT_EQ( 4, lookAssistParseGradationCurve( curve, lines ) );
        ASSERT_EQ( 4, static_cast<int>( lines[0].size() ) );   // Y: lift, mid-point, shoulder, white roll
        ASSERT_EQ( 7, static_cast<int>( lines[1].size() ) );   // R split
        ASSERT_EQ( 7, static_cast<int>( lines[2].size() ) );   // G share
        ASSERT_EQ( 7, static_cast<int>( lines[3].size() ) );   // B split
        const LookAssistFilmGrade g = lookAssistFilmGradeForScene( s.scene );
        ASSERT_TRUE( std::fabs( lines[0][0].y - g.blackLift ) < 1e-6 );
        ASSERT_TRUE( std::fabs( lines[0][1].y - 0.50 ) < 1e-6 );
        ASSERT_TRUE( std::fabs( lines[0][2].y - ( 0.80 - g.shoulderOffset ) ) < 1e-6 );
        ASSERT_TRUE( std::fabs( lines[0][3].y - ( 1.0 - g.whiteRoll ) ) < 1e-6 );
        ASSERT_TRUE( std::fabs( lines[1][1].y - ( 0.10 - g.tealOffset ) ) < 1e-6 );
        ASSERT_TRUE( std::fabs( lines[2][1].y - ( 0.10 + g.greenShare * g.tealOffset ) ) < 1e-6 );
        ASSERT_TRUE( std::fabs( lines[3][1].y - ( 0.10 + g.tealOffset ) ) < 1e-6 );
        for( int channel = 1; channel <= 3; ++channel )   // the teal zero, the neutral zone's end, the split's end
        {
            ASSERT_TRUE( std::fabs( lines[channel][2].x - 0.20 ) < 1e-6 && std::fabs( lines[channel][2].y - 0.20 ) < 1e-6 );
            ASSERT_TRUE( std::fabs( lines[channel][3].x - 0.28 ) < 1e-6 && std::fabs( lines[channel][3].y - 0.28 ) < 1e-6 );
            ASSERT_TRUE( std::fabs( lines[channel][4].x - 0.48 ) < 1e-6 );
            ASSERT_TRUE( std::fabs( lines[channel][5].x - 0.75 ) < 1e-6 && std::fabs( lines[channel][5].y - 0.75 ) < 1e-6 );
        }
        ASSERT_TRUE( std::fabs( lines[1][4].y - ( 0.48 + g.warmOffset ) ) < 1e-6 );
        ASSERT_TRUE( std::fabs( lines[2][4].y - ( 0.48 + g.greenShare * g.warmOffset ) ) < 1e-6 );
        ASSERT_TRUE( std::fabs( lines[3][4].y - ( 0.48 - g.warmOffset ) ) < 1e-6 );
        ASSERT_FALSE( lookAssistIsDefaultGradationCurve( curve ) );
        // The legacy v2 and v1 curves round-trip too (they are still recognised on old receipts).
        for( const QString &legacy : { lookAssistFilmGradationCurveV2( s.scene ), lookAssistFilmGradationCurveV1( s.scene ) } )
        {
            ASSERT_TRUE( widgetConfiguration( legacy ) == legacy );
            ASSERT_FALSE( lookAssistIsDefaultGradationCurve( legacy ) );
        }
    }
    // The shape the widget writes, exactly (Shade): film-v3, and the legacy v2 and v1 byte for byte as #328 and #319 laid
    // them.
    ASSERT_TRUE( lookAssistFilmGradationCurve( LookAssistScene::Shade ) == QLatin1String(
        "1e-05;0.02;0.5;0.5;0.8;0.79;1;0.97;"
        "?1e-05;1e-05;0.1;0.062;0.2;0.2;0.28;0.28;0.48;0.504;0.75;0.75;1;1;"
        "?1e-05;1e-05;0.1;0.1057;0.2;0.2;0.28;0.28;0.48;0.4836;0.75;0.75;1;1;"
        "?1e-05;1e-05;0.1;0.138;0.2;0.2;0.28;0.28;0.48;0.456;0.75;0.75;1;1;" ) );
    ASSERT_TRUE( lookAssistFilmGradationCurveV2( LookAssistScene::Shade ) == QLatin1String(
        "1e-05;0.02;0.5;0.5;0.8;0.79;1;0.97;"
        "?1e-05;1e-05;0.1;0.065;0.2;0.2;0.26;0.26;0.52;0.565;0.85;0.8635;1;1;"
        "?1e-05;1e-05;0.1;0.10525;0.2;0.2;0.26;0.26;0.52;0.52675;0.85;0.852025;1;1;"
        "?1e-05;1e-05;0.1;0.135;0.2;0.2;0.26;0.26;0.52;0.475;0.85;0.8365;1;1;" ) );
    ASSERT_TRUE( lookAssistFilmGradationCurveV1( LookAssistScene::Shade ) == QLatin1String(
        "1e-05;1e-05;1;1;?1e-05;1e-05;0.18;0.158;0.45;0.45;0.72;0.75;1;1;?1e-05;1e-05;1;1;?1e-05;1e-05;0.18;0.202;0.45;0.45;0.72;0.69;1;1;" ) );
    // Default: the receipt default, the widget's rewrite of it, and empty; not three lines, not a moved point.
    ASSERT_TRUE( lookAssistIsDefaultGradationCurve( ReceiptSettings().gradationCurve() ) );
    ASSERT_TRUE( lookAssistIsDefaultGradationCurve( widgetConfiguration( ReceiptSettings().gradationCurve() ) ) );
    ASSERT_TRUE( lookAssistIsDefaultGradationCurve( QString() ) );
    ASSERT_FALSE( lookAssistIsDefaultGradationCurve( QStringLiteral("1e-5;1e-5;1;1;?1e-5;1e-5;1;1;?1e-5;1e-5;1;1;") ) );
    ASSERT_FALSE( lookAssistIsDefaultGradationCurve( QStringLiteral("1e-5;1e-5;1;0.98;?1e-5;1e-5;1;1;?1e-5;1e-5;1;1;?1e-5;1e-5;1;1;") ) );

    // The parse is the widget's: a line ends at '?', a value at ';', numbers by toFloat.
    const QString curves = readSource( QStringLiteral("platform/qt/Curves.cpp") );
    const int at = curves.indexOf( QStringLiteral("void Curves::setConfiguration(QString config)") );
    ASSERT_TRUE( at >= 0 );
    // IN-APP-BATCH-PROCESSING-1 (fable B4): the widget now takes each value through takeValue(), which also ends a
    // value at the end of the text or before a '?', so a curve without a trailing ';' cannot hang it.
    const QString body = curves.mid( at, 2200 );
    ASSERT_TRUE( body.contains( QStringLiteral("!config.startsWith( \"?\" )") ) );
    ASSERT_TRUE( body.contains( QStringLiteral("config.indexOf( \";\" )") ) );
    ASSERT_TRUE( body.contains( QStringLiteral("takeValue().toFloat()") ) );
    ASSERT_TRUE( curves.contains( QStringLiteral("QString( \"%1;%2;\" ).arg(") ) );
    const QString analysis = readSource( QStringLiteral("src/batch/LookAssistAnalysis.cpp") );
    const int parseAt = analysis.indexOf( QStringLiteral("int lookAssistParseGradationCurve(") );
    ASSERT_TRUE( parseAt >= 0 );
    const QString parse = analysis.mid( parseAt, 1300 );
    ASSERT_TRUE( parse.contains( QStringLiteral("startsWith( QLatin1Char('?') )") ) );
    ASSERT_TRUE( parse.contains( QStringLiteral("indexOf( QLatin1Char(';') )") ) );
    ASSERT_TRUE( parse.contains( QStringLiteral(".toFloat()") ) );
}

/* INAPP-BATCH-SPLIT-C-GUI-1 (fable key3 B4): "0;0;1;1" (no trailing ';') made the widget parsers loop for ever:
 * config.indexOf( ";" ) is -1, so remove( 0, 0 ) removed nothing and the loop never ended. Curves::setConfiguration
 * and its sibling HueVsDiagram::setConfiguration both take each value through one takeValue() rule: a value with
 * no ';' before the next '?' (or the end) takes the text up to that '?' (or the end), the same rule as
 * ReceiptGradeApplier::parseCurveConfiguration. A widget-free pin: neither widget links into this suite. */
TEST(LookAssistFlavors, TheCurveWidgetsEndAValueWithoutASemicolon)
{
    for( const QString &spec : { QStringLiteral("platform/qt/Curves.cpp|void Curves::setConfiguration(QString config)"),
                                 QStringLiteral("platform/qt/HueVsDiagram.cpp|void HueVsDiagram::setConfiguration(QString config)") } )
    {
        const QString path = spec.section( QLatin1Char('|'), 0, 0 );
        const QString signature = spec.section( QLatin1Char('|'), 1 );
        const QString source = readSource( path );
        const int at = source.indexOf( signature );
        ASSERT_TRUE( at >= 0 );
        const int end = source.indexOf( QStringLiteral("\nvoid "), at + 1 );
        const QString body = source.mid( at, end < 0 ? -1 : end - at );
        ASSERT_TRUE( body.contains( QStringLiteral("auto takeValue = [&config]()") ) );
        ASSERT_TRUE( body.contains( QStringLiteral("if( sep < 0 || ( mark >= 0 && mark < sep ) )") ) );
        ASSERT_TRUE( body.contains( QStringLiteral("const int end = mark < 0 ? config.size() : mark;") ) );
        ASSERT_TRUE( body.contains( QStringLiteral("float valueX = takeValue().toFloat();") ) );
        ASSERT_TRUE( body.contains( QStringLiteral("float valueY = takeValue().toFloat();") ) );
        // the hanging form is gone: no value is cut at an indexOf that can be -1
        ASSERT_FALSE( body.contains( QStringLiteral("config.remove( 0, config.indexOf( \";\" )+1 );") ) );
    }
}

TEST(LookAssistFlavors, TheFilmGradeIsLaidOnlyOverADefaultCurve)
{
    const QString user = QStringLiteral("1e-05;1e-05;0.5;0.56;1;1;?1e-05;1e-05;1;1;?1e-05;1e-05;1;1;?1e-05;1e-05;1;1;");
    ASSERT_TRUE( lookAssistFilmGradeDecision( LookAssistFlavor::Film, ReceiptSettings().gradationCurve() ) == QLatin1String( "film-v3" ) );
    ASSERT_TRUE( lookAssistFilmGradeDecision( LookAssistFlavor::Film, QString() ) == QLatin1String( "film-v3" ) );
    ASSERT_TRUE( lookAssistFilmGradeDecision( LookAssistFlavor::Film, user ) == QLatin1String( "skipped_user_curve" ) );
    // A Film curve already on the receipt is not "default": a stale one is never re-laid over itself as the user's. (The
    // consumers put a curve Film owns back to its baseline before they ask, so this is only reached for a bare curve.)
    ASSERT_TRUE( lookAssistFilmGradeDecision( LookAssistFlavor::Film, lookAssistFilmGradationCurve( LookAssistScene::Night ) )
                 == QLatin1String( "skipped_user_curve" ) );
    ASSERT_TRUE( lookAssistFilmGradeDecision( LookAssistFlavor::Film, lookAssistFilmGradationCurveV2( LookAssistScene::Night ) )
                 == QLatin1String( "skipped_user_curve" ) );
    ASSERT_TRUE( lookAssistFilmGradeDecision( LookAssistFlavor::Film, lookAssistFilmGradationCurveV1( LookAssistScene::Night ) )
                 == QLatin1String( "skipped_user_curve" ) );
    ASSERT_TRUE( lookAssistFilmGradeDecision( LookAssistFlavor::Cinematic, ReceiptSettings().gradationCurve() ) == QLatin1String( "none" ) );
    ASSERT_TRUE( lookAssistFilmGradeDecision( LookAssistFlavor::Classic, user ) == QLatin1String( "none" ) );
}

// r4 (sol r3 B2 on 875d5e40): a curve that is identity-shaped but malformed (an odd tail, a token that is no number,
// content after the fourth line) or holds a non-finite knot is not the default curve, so neither Film nor Vision50d
// may lay its grade over it, and no grade claims to own it (its restore never replaces it either).
TEST(LookAssistFlavors, AMalformedOrNonFiniteCurveIsNeverTheDefault)
{
    const QString id = QStringLiteral("1e-5;1e-5;1;1;");
    const QString three = id + QStringLiteral("?") + id + QStringLiteral("?") + id + QStringLiteral("?");
    const QString notDefault[] = {
        three + QStringLiteral("1e-5;1e-5;1;1;0.5;"),     // sol's input: an x with no y on line four
        three + QStringLiteral("nan;1e-5;1;1;"),          // sol's input: a nan knot
        three + QStringLiteral("1e-5;1e-5;1;inf;"),
        three + QStringLiteral("1e-5;1e-5;-inf;1;"),
        three + QStringLiteral("1e-5;1e-5;1;1x;"),
        id + QStringLiteral("0.5;?") + id + QStringLiteral("?") + id + QStringLiteral("?") + id,
        three + id + QStringLiteral("?0.5;"),             // content after the fourth line
    };
    for( const QString &curve : notDefault )
    {
        ASSERT_FALSE( lookAssistIsDefaultGradationCurve( curve ) );
        ASSERT_TRUE( lookAssistGradeDecision( LookAssistFlavor::Film, curve ) == QLatin1String( "skipped_user_curve" ) );
        ASSERT_TRUE( lookAssistGradeDecision( LookAssistFlavor::Vision50d, curve ) == QLatin1String( "skipped_user_curve" ) );
        std::vector<LookAssistGradationPoint> lines[4];
        bool wellFormed = true;
        lookAssistParseGradationCurve( curve, lines, &wellFormed );
        ASSERT_FALSE( wellFormed );
    }
    // A grade's own curve with a malformed tail is the user's, not the grade's: the restore keeps it.
    const QString base = ReceiptSettings().gradationCurve();
    for( const QString &laid : { lookAssistFilmGradationCurve( LookAssistScene::Shade ),
                                 lookAssistVision50dGradationCurve( LookAssistScene::Shade ) } )
    {
        ASSERT_TRUE( lookAssistGradeOwnsGradationCurve( laid ) );
        const QString tail = laid + QStringLiteral("0.5;");
        ASSERT_FALSE( lookAssistGradeOwnsGradationCurve( tail ) );
        ASSERT_TRUE( lookAssistGradationCurveAfterFilmRestore( tail, base ) == tail );
    }
    // The well-formed defaults still are: the receipt default, the widget's rewrite, an empty string, a trailing '?'.
    ASSERT_TRUE( lookAssistIsDefaultGradationCurve( base ) );
    ASSERT_TRUE( lookAssistIsDefaultGradationCurve( widgetConfiguration( base ) ) );
    ASSERT_TRUE( lookAssistIsDefaultGradationCurve( QString() ) );
    ASSERT_TRUE( lookAssistIsDefaultGradationCurve( base + QStringLiteral("?") ) );
}

TEST(LookAssistFlavors, LookAssistOffLeavesAFilmSettingUntouchedAndPutsALaidCurveBack)
{
    FlavorEnvGuard guard;
    qputenv( "MLVAPP_LOOK_ASSIST_FLAVOR", "film" );
    // Off, Film selected, nothing laid: the receipt is unchanged (the applier never reaches the grade).
    ReceiptSettings off;
    off.setLookAssistEnabled( false );
    off.setLookAssistFlavor( QStringLiteral("film") );
    const QString curveBefore = off.gradationCurve();
    const int contrastBefore = off.contrast();
    ASSERT_FALSE( ReceiptApplier::applyHeadlessLookAssist( &off, nullptr, nullptr, 0 ) );
    ASSERT_TRUE( off.gradationCurve() == curveBefore );
    ASSERT_TRUE( off.lookAssistBaselineGradationCurve().isEmpty() );
    ASSERT_TRUE( off.lookAssistFlavor() == QLatin1String( "film" ) );
    ASSERT_EQ( contrastBefore, off.contrast() );

    // Off after a Film grade was laid: the curve it replaced comes back and the element goes away.
    ReceiptSettings graded;
    graded.setLookAssistEnabled( false );
    graded.setGradationCurve( lookAssistFilmGradationCurve( LookAssistScene::Shade ) );
    graded.setLookAssistBaselineGradationCurve( ReceiptSettings().gradationCurve() );
    ASSERT_FALSE( ReceiptApplier::applyHeadlessLookAssist( &graded, nullptr, nullptr, 0 ) );
    ASSERT_TRUE( graded.gradationCurve() == ReceiptSettings().gradationCurve() );
    ASSERT_TRUE( graded.lookAssistBaselineGradationCurve().isEmpty() );
}

TEST(LookAssistFlavors, AUserEditOfTheFilmCurveIsKeptAndRetiresFilmsOwnership)
{
    // Film laid over the default curve, then the user adds a Y point (0.5,0.56) to it. The edit is the user's curve now:
    // putting the baseline back (Look Assist off, here; a Classic re-run takes the same helper) keeps the edit and drops
    // the baseline, so Film no longer owns the curve. An untouched Film curve still goes back to the baseline.
    QStringList lines = lookAssistFilmGradationCurve( LookAssistScene::Shade ).split( QLatin1Char('?') );
    ASSERT_EQ( 4, lines.size() );
    lines[0] = QStringLiteral("1e-05;1e-05;0.5;0.56;1;1;");
    const QString edited = lines.join( QLatin1Char('?') );
    const QString base = ReceiptSettings().gradationCurve();
    for( int s = 0; s < 4; ++s )
        ASSERT_TRUE( lookAssistFilmOwnsGradationCurve( lookAssistFilmGradationCurve( static_cast<LookAssistScene>( s ) ) ) );
    ASSERT_FALSE( lookAssistFilmOwnsGradationCurve( edited ) );
    QStringList v1Lines = lookAssistFilmGradationCurveV1( LookAssistScene::Shade ).split( QLatin1Char('?') );
    v1Lines[0] = QStringLiteral("1e-05;1e-05;0.5;0.56;1;1;");
    ASSERT_FALSE( lookAssistFilmOwnsGradationCurve( v1Lines.join( QLatin1Char('?') ) ) );   // an edit of a v1 curve too
    QStringList v2Lines = lookAssistFilmGradationCurveV2( LookAssistScene::Shade ).split( QLatin1Char('?') );
    v2Lines[0] = QStringLiteral("1e-05;1e-05;0.5;0.56;1;1;");
    ASSERT_FALSE( lookAssistFilmOwnsGradationCurve( v2Lines.join( QLatin1Char('?') ) ) );   // and of a v2 curve
    ASSERT_FALSE( lookAssistFilmOwnsGradationCurve( base ) );
    ASSERT_FALSE( lookAssistFilmOwnsGradationCurve( QString() ) );
    ASSERT_TRUE( lookAssistGradationCurveAfterFilmRestore( lookAssistFilmGradationCurve( LookAssistScene::Night ), base ) == base );
    ASSERT_TRUE( lookAssistGradationCurveAfterFilmRestore( edited, base ) == edited );

    FlavorEnvGuard guard;
    qputenv( "MLVAPP_LOOK_ASSIST_FLAVOR", "classic" );
    ReceiptSettings receipt;
    receipt.setLookAssistEnabled( false );
    receipt.setGradationCurve( edited );
    receipt.setLookAssistBaselineGradationCurve( base );
    ASSERT_FALSE( ReceiptApplier::applyHeadlessLookAssist( &receipt, nullptr, nullptr, 0 ) );
    ASSERT_TRUE( receipt.gradationCurve() == edited );
    ASSERT_TRUE( receipt.lookAssistBaselineGradationCurve().isEmpty() );

    // The GUI helper takes the same rule, on the curve the widget shows.
    const QString window = readSource( QStringLiteral("platform/qt/MainWindow.cpp") );
    const int at = window.indexOf( QStringLiteral("void MainWindow::restoreLookAssistBaselineGradationCurve( ReceiptSettings *receipt )") );
    ASSERT_TRUE( at >= 0 );
    ASSERT_TRUE( window.mid( at, 900 ).contains( QStringLiteral("lookAssistGradationCurveAfterFilmRestore( ui->labelCurves->configuration(),") ) );
    const QString applier = readSource( QStringLiteral("src/batch/ReceiptApplier.cpp") );
    const int headlessAt = applier.indexOf( QStringLiteral("static void restoreHeadlessLookAssistGradationCurve( ReceiptSettings *receipt )") );
    ASSERT_TRUE( headlessAt >= 0 );
    ASSERT_TRUE( applier.mid( headlessAt, 600 ).contains( QStringLiteral("lookAssistGradationCurveAfterFilmRestore( receipt->gradationCurve(),") ) );
}

TEST(LookAssistFlavors, AV2LaidCurveIsStillRestoredByLookAssistOff)
{
    // A receipt saved under #328 holds a film-v2 curve and the default as lookAssistBaselineGradationCurve. film-v3
    // replaced v2, but Film still owns every v2 curve, so Look Assist off puts the default back -- headless, and through
    // the GUI's shared helper -- instead of keeping the v2 curve as if the user had drawn it.
    const QString base = ReceiptSettings().gradationCurve();
    for( int s = 0; s < 4; ++s )
    {
        const LookAssistScene scene = static_cast<LookAssistScene>( s );
        const QString v2 = lookAssistFilmGradationCurveV2( scene );
        ASSERT_TRUE( v2 != lookAssistFilmGradationCurve( scene ) );
        ASSERT_TRUE( lookAssistFilmOwnsGradationCurve( v2 ) );
        ASSERT_TRUE( lookAssistGradationCurveAfterFilmRestore( v2, base ) == base );   // the GUI's and headless's helper
    }

    FlavorEnvGuard guard;
    qputenv( "MLVAPP_LOOK_ASSIST_FLAVOR", "film" );
    ReceiptSettings receipt;
    receipt.setLookAssistEnabled( false );
    receipt.setGradationCurve( lookAssistFilmGradationCurveV2( LookAssistScene::Shade ) );
    receipt.setLookAssistBaselineGradationCurve( base );
    ASSERT_FALSE( ReceiptApplier::applyHeadlessLookAssist( &receipt, nullptr, nullptr, 0 ) );
    ASSERT_TRUE( receipt.gradationCurve() == base );
    ASSERT_TRUE( receipt.lookAssistBaselineGradationCurve().isEmpty() );
}

TEST(LookAssistFlavors, AV1LaidCurveIsStillRestoredByLookAssistOff)
{
    // A receipt saved under #319 holds a film-v1 curve and the default as lookAssistBaselineGradationCurve. film-v2 and
    // then film-v3 replaced v1, but Film still owns every v1 curve, so Look Assist off puts the default back --
    // headless, and through the GUI's shared helper -- instead of keeping the v1 curve as if the user had drawn it.
    const QString base = ReceiptSettings().gradationCurve();
    for( int s = 0; s < 4; ++s )
    {
        const LookAssistScene scene = static_cast<LookAssistScene>( s );
        const QString v1 = lookAssistFilmGradationCurveV1( scene );
        ASSERT_TRUE( v1 != lookAssistFilmGradationCurve( scene ) );
        ASSERT_TRUE( lookAssistFilmOwnsGradationCurve( v1 ) );
        ASSERT_TRUE( lookAssistGradationCurveAfterFilmRestore( v1, base ) == base );   // the GUI's and headless's helper
    }

    FlavorEnvGuard guard;
    qputenv( "MLVAPP_LOOK_ASSIST_FLAVOR", "film" );
    ReceiptSettings receipt;
    receipt.setLookAssistEnabled( false );
    receipt.setGradationCurve( lookAssistFilmGradationCurveV1( LookAssistScene::Shade ) );
    receipt.setLookAssistBaselineGradationCurve( base );
    ASSERT_FALSE( ReceiptApplier::applyHeadlessLookAssist( &receipt, nullptr, nullptr, 0 ) );
    ASSERT_TRUE( receipt.gradationCurve() == base );
    ASSERT_TRUE( receipt.lookAssistBaselineGradationCurve().isEmpty() );
}

TEST(LookAssistFlavors, NoGradeIsLoggedAfterTheSyncSafetyFallback)
{
    // LOOK-ASSIST-FILM-GRADE-LOG-AFTER-FALLBACK-1: the sync safety fallback puts the curve back after the grade was laid,
    // so its block must return before look_assist.apply.result (the one line that appends grade=filmGrade) is logged.
    const QString window = readSource( QStringLiteral("platform/qt/MainWindow.cpp") );
    const int fallbackAt = window.indexOf( QStringLiteral("restoreLookAssistSafetyBaseline( receipt, safeChromaSmooth, safeChromaSmoothAuto );") );
    ASSERT_TRUE( fallbackAt >= 0 );
    const int resultAt = window.indexOf( QStringLiteral("QStringLiteral(\"look_assist.apply.result\")"), fallbackAt );
    ASSERT_TRUE( resultAt > fallbackAt );
    const int returnAt = window.indexOf( QStringLiteral("return;"), fallbackAt );
    ASSERT_TRUE( returnAt > fallbackAt && returnAt < resultAt );
    ASSERT_TRUE( window.indexOf( QStringLiteral("filmGradeLogTail"), fallbackAt ) > returnAt );
}

TEST(LookAssistFlavors, TheFilmBaselineElementIsWrittenOnlyWhileSet)
{
    const QString window = readSource( QStringLiteral("platform/qt/MainWindow.cpp") );
    const QString loader = readSource( QStringLiteral("src/batch/ReceiptLoader.cpp") );
    const int at = window.indexOf( QStringLiteral("writeTextElement( \"lookAssistBaselineGradationCurve\"") );
    ASSERT_TRUE( at >= 0 );
    ASSERT_TRUE( window.mid( qMax( 0, at - 120 ), 120 ).contains( QStringLiteral("if( !receipt->lookAssistBaselineGradationCurve().isEmpty() )") ) );
    ASSERT_EQ( 1, window.count( QStringLiteral("writeTextElement( \"lookAssistBaselineGradationCurve\"") ) );
    // Read by both readers; carried with the curve on paste and cleared on reset.
    ASSERT_TRUE( window.contains( QStringLiteral("Rxml->name() == QString( \"lookAssistBaselineGradationCurve\" )") ) );
    ASSERT_TRUE( loader.contains( QStringLiteral("Rxml->name() == QString( \"lookAssistBaselineGradationCurve\" )") ) );
    ASSERT_TRUE( window.contains( QStringLiteral("if( look_assist_lifecycle::shouldCopyClipLocalBaselineOnPaste( receiptTarget, receiptSource, m_pReceiptClipboard ) )\n            receiptTarget->setLookAssistBaselineGradationCurve( receiptSource->lookAssistBaselineGradationCurve() );") ) );
    ASSERT_TRUE( window.contains( QStringLiteral("ACTIVE_RECEIPT->setLookAssistBaselineGradationCurve( receipt->lookAssistBaselineGradationCurve() );") ) );
}

TEST(LookAssistFlavors, TheFilmGradeIsLaidAndPutBackAtEverySite)
{
    const QString window = readSource( QStringLiteral("platform/qt/MainWindow.cpp") );
    const QString applier = readSource( QStringLiteral("src/batch/ReceiptApplier.cpp") );
    const QString ui = readSource( QStringLiteral("platform/qt/MainWindow.ui") );

    // GUI: laid with the tone overlay at both sync sites, the WB-only retry, and at the async apply; put back by the baseline restore, a fresh
    // capture and the safety fallback.
    ASSERT_EQ( 3, window.count( QStringLiteral("filmGrade = applyLookAssistFilmGrade( receipt, scene, flavor );") ) );
    ASSERT_EQ( 1, window.count( QStringLiteral("applyLookAssistFilmGrade( activeReceipt, r.sceneId, r.flavor );") ) );
    ASSERT_TRUE( window.count( QStringLiteral("restoreLookAssistBaselineGradationCurve( receipt );") ) >= 2 );
    ASSERT_EQ( 1, window.count( QStringLiteral("restoreLookAssistBaselineGradationCurve( targetReceipt );") ) );
    const int restoreAt = window.indexOf( QStringLiteral("void MainWindow::restoreLookAssistBaseline( ReceiptSettings *receipt )") );
    const int restoreEnd = window.indexOf( QStringLiteral("\n}"), restoreAt );
    ASSERT_TRUE( window.mid( restoreAt, restoreEnd - restoreAt ).contains( QStringLiteral("restoreLookAssistBaselineGradationCurve( receipt );") ) );
    const int captureAt = window.indexOf( QStringLiteral("void MainWindow::captureLookAssistBaseline( ReceiptSettings *receipt )") );
    ASSERT_TRUE( window.mid( captureAt, 400 ).contains( QStringLiteral("restoreLookAssistBaselineGradationCurve( receipt );") ) );
    // grade= is appended only for Film (Classic / Cinematic lines are byte-identical).
    ASSERT_EQ( 1, window.count( QStringLiteral("lookAssistFlavorLaysGradationCurve( flavor ) ? QStringLiteral(\" grade=\") + filmGrade : QString();") ) );
    ASSERT_TRUE( window.contains( QStringLiteral("flavor=%30\") + filmGradeLogTail )") ) );
    ASSERT_TRUE( window.contains( QStringLiteral("floor_lifted=%4 flavor=%5\") + dispatchFilmGradeLogTail )") ) );

    // Headless: restored at the top of a pass, by a fresh capture and with Look Assist off; laid after the preset.
    ASSERT_TRUE( applier.count( QStringLiteral("restoreHeadlessLookAssistGradationCurve( receipt );") ) >= 3 );
    ASSERT_EQ( 1, applier.count( QStringLiteral("applyHeadlessLookAssistFilmGrade( receipt, scene, flavor );") ) );
    ASSERT_TRUE( applier.contains( QStringLiteral(".replace( QLatin1Char('\\n'), filmGradeLogTail + QLatin1Char('\\n') )") ) );
    ASSERT_TRUE( applier.contains( QStringLiteral("lookAssistFlavorLaysGradationCurve( flavor ) ? QStringLiteral(\" grade=\") + filmGrade : QString();") ) );

    // The selector: item 2 carries the self-describing "Film" display label (preserving the "film"
    // Qt::UserRole id) with its unchanged tooltip.
    ASSERT_TRUE( ui.contains( QStringLiteral("<string>Film \u2014 Matte Teal / Warm</string>") ) );
    ASSERT_TRUE( window.contains( QStringLiteral("setItemData( 2, lookAssistFlavorName( LookAssistFlavor::Film ) );") ) );
    // Its tooltip is its LOOK-ASSIST-FLAVOR-TOOLTIPS-1 blurb (the same text as help.htm).
    ASSERT_TRUE( window.contains( QStringLiteral("setItemData( 2, tr( \"A matte colour grade:") ) );
}

// ---- LOOK-ASSIST-KODAK-VISION-50D-1: the Kodak Vision3 50D grade (vision50d) ----

namespace
{

LookAssistPreset vision50d( LookAssistScene scene, const LookAssistStats &s,
                            const LookAssistStats *c, const LookAssistStats *d )
{
    return presetForLookAssistScene( scene, s, c, d, LookAssistFlavor::Vision50d );
}

// The owner's knots (look C), the recipe the docs table and the builder must both carry.
const double kVision50dOwnerY[5][2] = { { 1e-5, 0.005 }, { 0.18, 0.15 }, { 0.50, 0.51 }, { 0.82, 0.86 }, { 1.0, 0.985 } };
const double kVision50dOwnerR[3][2] = { { 1e-5, 1e-5 }, { 0.50, 0.505 }, { 1.0, 1.0 } };
const double kVision50dOwnerG[3][2] = { { 1e-5, 1e-5 }, { 0.50, 0.50 }, { 1.0, 1.0 } };
const double kVision50dOwnerB[3][2] = { { 1e-5, 1e-5 }, { 0.50, 0.495 }, { 1.0, 1.0 } };

} // namespace

TEST(LookAssistFlavors, Vision50dIsOneMoreSpellingOfTheSameSelector)
{
    ASSERT_TRUE( lookAssistFlavorName( LookAssistFlavor::Vision50d ) == QLatin1String( "vision50d" ) );
    // The three existing spellings are unchanged.
    ASSERT_TRUE( lookAssistFlavorName( LookAssistFlavor::Classic ) == QLatin1String( "classic" ) );
    ASSERT_TRUE( lookAssistFlavorName( LookAssistFlavor::Cinematic ) == QLatin1String( "cinematic" ) );
    ASSERT_TRUE( lookAssistFlavorName( LookAssistFlavor::Film ) == QLatin1String( "film" ) );
    LookAssistFlavorSelection s = lookAssistSelectFlavor( QStringLiteral("vision50d"), QString(), QString() );
    ASSERT_TRUE( s.flavor == LookAssistFlavor::Vision50d && s.source == QLatin1String( "env" ) && !s.unknownValue );
    s = lookAssistSelectFlavor( QString(), QStringLiteral("vision50d"), QString() );
    ASSERT_TRUE( s.flavor == LookAssistFlavor::Vision50d && s.source == QLatin1String( "receipt" ) );
    s = lookAssistSelectFlavor( QString(), QString(), QStringLiteral("vision50d") );
    ASSERT_TRUE( s.flavor == LookAssistFlavor::Vision50d && s.source == QLatin1String( "app" ) );
    // Case and spacing do not matter; the environment still wins.
    s = lookAssistSelectFlavor( QStringLiteral("  VISION50D "), QStringLiteral("film"), QStringLiteral("cinematic") );
    ASSERT_TRUE( s.flavor == LookAssistFlavor::Vision50d && !s.unknownValue && s.source == QLatin1String( "env" ) );
    s = lookAssistSelectFlavor( QStringLiteral("classic"), QStringLiteral("Vision50D"), QString() );
    ASSERT_TRUE( s.flavor == LookAssistFlavor::Classic && s.source == QLatin1String( "env" ) );
    // The label is not a spelling, nor is a near miss: Classic, flagged, never a fall through.
    for( const char *bad : { "Kodak Vision3 50D", "vision 50d", "vision50", "50d", "film50d" } )
    {
        s = lookAssistSelectFlavor( QString(), QLatin1String( bad ), QStringLiteral("vision50d") );
        ASSERT_TRUE( s.flavor == LookAssistFlavor::Classic && s.unknownValue && s.source == QLatin1String( "receipt" ) );
        ASSERT_TRUE( s.rejectedValue == QLatin1String( bad ) );
    }
    // Receipt -> the GUI selector's value, the same rule.
    LookAssistFlavorSelection sel;
    ASSERT_TRUE( lookAssistSelectorValueForReceipt( QStringLiteral(" Vision50D "), &sel ) == QLatin1String( "vision50d" ) );
    ASSERT_FALSE( sel.unknownValue );
    ASSERT_TRUE( sel.flavor == LookAssistFlavor::Vision50d );
    ASSERT_TRUE( lookAssistSelectorValueForReceipt( QStringLiteral("Kodak Vision3 50D"), &sel ) == QLatin1String( "classic" ) );
    ASSERT_TRUE( sel.unknownValue );
}

TEST(LookAssistFlavors, AlexaIsOneMoreSpellingOfTheSameSelector)
{
    ASSERT_TRUE( lookAssistFlavorName( LookAssistFlavor::Alexa ) == QLatin1String( "alexa" ) );
    LookAssistFlavorSelection s = lookAssistSelectFlavor( QStringLiteral("alexa"), QString(), QString() );
    ASSERT_TRUE( s.flavor == LookAssistFlavor::Alexa && s.source == QLatin1String( "env" ) && !s.unknownValue );
    s = lookAssistSelectFlavor( QString(), QStringLiteral(" ALEXA "), QString() );
    ASSERT_TRUE( s.flavor == LookAssistFlavor::Alexa && s.source == QLatin1String( "receipt" ) );
    s = lookAssistSelectFlavor( QString(), QString(), QStringLiteral("Alexa") );
    ASSERT_TRUE( s.flavor == LookAssistFlavor::Alexa && s.source == QLatin1String( "app" ) );
    // The label is not a spelling: Classic, flagged, never a fall through.
    for( const char *bad : { "ARRI Alexa", "arri", "alexa65", "logc" } )
    {
        s = lookAssistSelectFlavor( QString(), QLatin1String( bad ), QStringLiteral("alexa") );
        ASSERT_TRUE( s.flavor == LookAssistFlavor::Classic && s.unknownValue && s.source == QLatin1String( "receipt" ) );
    }
    LookAssistFlavorSelection sel;
    ASSERT_TRUE( lookAssistSelectorValueForReceipt( QStringLiteral("alexa"), &sel ) == QLatin1String( "alexa" ) );
    ASSERT_TRUE( sel.flavor == LookAssistFlavor::Alexa && !sel.unknownValue );
    // Every flavor in the list round-trips through its one spelling.
    for( LookAssistFlavor f : lookAssistFlavors() )
        ASSERT_TRUE( lookAssistSelectFlavor( lookAssistFlavorName( f ), QString(), QString() ).flavor == f );
}

TEST(LookAssistFlavors, TheAlexaCurveIsOwnedOnlyByItsGradeAndLeansWarmWithinTheCastSafety)
{
    // alexa-v1 is not the default, no other grade owns it, it owns none of theirs, and the union owns it. A user's edit of
    // the laid curve retires the ownership. At every R / G / B knot its R - B lean is warm and at most 3 / 255, inside the
    // colour-cast safety's 4 / 255, and its green-magenta lean is within 1.5 / 255.
    for( const auto &sc : kSceneNames )
    {
        const QString a = lookAssistAlexaGradationCurve( sc.scene );
        ASSERT_FALSE( lookAssistIsDefaultGradationCurve( a ) );
        ASSERT_TRUE( lookAssistAlexaOwnsGradationCurve( a ) );
        ASSERT_TRUE( lookAssistGradeOwnsGradationCurve( a ) );
        ASSERT_FALSE( lookAssistFilmOwnsGradationCurve( a ) );
        ASSERT_FALSE( lookAssistVision50dOwnsGradationCurve( a ) );
        ASSERT_FALSE( lookAssistAlexaOwnsGradationCurve( lookAssistFilmGradationCurve( sc.scene ) ) );
        ASSERT_FALSE( lookAssistAlexaOwnsGradationCurve( lookAssistVision50dGradationCurve( sc.scene ) ) );
        QStringList lines = a.split( QLatin1Char('?') );
        ASSERT_EQ( 4, static_cast<int>( lines.size() ) );
        lines[0] = QStringLiteral("1e-05;0.02;0.5;0.52;1;1;");
        ASSERT_FALSE( lookAssistAlexaOwnsGradationCurve( lines.join( QLatin1Char('?') ) ) );
        std::vector<LookAssistGradationPoint> parsed[4];
        ASSERT_EQ( 4, lookAssistParseGradationCurve( a, parsed ) );
        ASSERT_TRUE( parsed[1].size() == parsed[2].size() && parsed[2].size() == parsed[3].size() );
        for( size_t k = 0; k < parsed[1].size(); ++k )
        {
            const double r = parsed[1][k].y - parsed[1][k].x;
            const double g = parsed[2][k].y - parsed[2][k].x;
            const double b = parsed[3][k].y - parsed[3][k].x;
            ASSERT_TRUE( r - b >= -1e-6 );                         // warm or neutral, never cool
            ASSERT_TRUE( ( r - b ) * 255.0 <= 3.0 + 1e-6 );
            ASSERT_TRUE( std::fabs( g - 0.5 * ( r + b ) ) * 255.0 <= 1.5 );
        }
    }
    ASSERT_TRUE( lookAssistAlexaGradeId() == QLatin1String( "alexa-v1" ) );
}

TEST(LookAssistFlavors, ANanPointIsNeverAGradesCurveSoTheOffRestoreKeepsTheUsersEdit)
{
    // LOOK-ASSIST-FLAVOR-DISTINCT-1 r2 (sol r1c A1): an off receipt whose curve is the Alexa Shade curve with one point
    // edited to nan. A NaN difference is never within 1e-6, so no grade owns that curve, the off restore keeps it and the
    // default-curve test refuses a default curve carrying a nan.
    const QString edited = QStringLiteral("1e-5;nan;0.18;0.176;0.45;0.455;0.70;0.688;0.88;0.835;1;0.945;?1e-5;1e-5;0.35;0.354;0.65;0.657;1;1;?1e-5;1e-5;0.35;0.351;0.65;0.651;1;1;?1e-5;1e-5;0.35;0.347;0.65;0.646;1;1;");
    const QString identity = QStringLiteral("1e-05;1e-05;1;1;?1e-05;1e-05;1;1;?1e-05;1e-05;1;1;?1e-05;1e-05;1;1;");
    QTemporaryDir tempDir;
    ASSERT_TRUE( tempDir.isValid() );
    const QString path = tempDir.filePath( QStringLiteral("alexa-nan-off.marxml") );
    QFile file( path );
    ASSERT_TRUE( file.open( QIODevice::WriteOnly | QIODevice::Text ) );
    QTextStream out( &file );
    out << "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<receipt version=\"4\" mlvapp=\"test\">\n"
        << "  <lookAssistEnabled>0</lookAssistEnabled>\n  <lookAssistFlavor>alexa</lookAssistFlavor>\n"
        << "  <gradationCurve>" << edited << "</gradationCurve>\n"
        << "  <lookAssistBaselineGradationCurve>" << identity << "</lookAssistBaselineGradationCurve>\n"
        << "</receipt>\n";
    file.close();
    ReceiptSettings receipt;
    QString error;
    ASSERT_TRUE( ReceiptLoader::loadFromFile( path, &receipt, &error ) );
    ASSERT_TRUE( receipt.gradationCurve() == edited );
    ASSERT_FALSE( receipt.lookAssistBaselineGradationCurve().isEmpty() );
    ASSERT_FALSE( lookAssistAlexaOwnsGradationCurve( receipt.gradationCurve() ) );
    ASSERT_FALSE( lookAssistGradeOwnsGradationCurve( receipt.gradationCurve() ) );
    ASSERT_TRUE( lookAssistGradationCurveAfterFilmRestore( receipt.gradationCurve(), receipt.lookAssistBaselineGradationCurve() )
                 == edited );
    // The same nan in a Vision3 50D and a default curve.
    QStringList v = lookAssistVision50dGradationCurve( LookAssistScene::Shade ).split( QLatin1Char('?') );
    ASSERT_EQ( 4, static_cast<int>( v.size() ) );
    v[1] = QStringLiteral("1e-05;nan;0.5;0.5035;1;1;");
    ASSERT_FALSE( lookAssistVision50dOwnsGradationCurve( v.join( QLatin1Char('?') ) ) );
    ASSERT_FALSE( lookAssistIsDefaultGradationCurve( QStringLiteral("1e-05;nan;1;1;?1e-05;1e-05;1;1;?1e-05;1e-05;1;1;?1e-05;1e-05;1;1;") ) );
    ASSERT_FALSE( lookAssistIsDefaultGradationCurve( QStringLiteral("1e-05;1e-05;nan;1;?1e-05;1e-05;1;1;?1e-05;1e-05;1;1;?1e-05;1e-05;1;1;") ) );
    ASSERT_TRUE( lookAssistGradeDecision( LookAssistFlavor::Alexa,
                                          QStringLiteral("1e-05;nan;1;1;?1e-05;1e-05;1;1;?1e-05;1e-05;1;1;?1e-05;1e-05;1;1;") )
                 == QLatin1String( "skipped_user_curve" ) );
}

// ---- The curve-sameness oracle (LOOK-ASSIST-FLAVOR-DISTINCT-1 r2, sol r1c A1 class sweep). Independent of the product's
// parser and comparison: its own tokenizer (lines on '?', pairs on ';', numbers by toFloat, the widget's storage), and an
// exact difference in long double. A float and a double are exact in long double; near the 1e-6 boundary (|a - b| < 1e-5)
// the operands share their leading bits, so their difference fits a long double's 64-bit mantissa, and far from it
// rounding cannot flip the verdict. kOracleInexact counts (and the test refuses) any near-boundary difference that was
// not exact.
namespace
{

struct OracleCurve
{
    bool ok = false;
    std::vector<std::pair<float, float>> lines[4];
};

int kOracleInexact = 0;

OracleCurve oracleParseCurve( const QString &curve )
{
    OracleCurve c;
    const QStringList lines = curve.split( QLatin1Char('?') );
    if( lines.size() != 4 ) return c;
    for( int i = 0; i < 4; ++i )
    {
        const QStringList t = lines[i].split( QLatin1Char(';'), Qt::SkipEmptyParts );
        if( t.size() % 2 != 0 ) return c;
        for( int k = 0; k + 1 < t.size(); k += 2 ) c.lines[i].push_back( { t[k].toFloat(), t[k + 1].toFloat() } );
    }
    c.ok = true;
    return c;
}

bool oracleWithin( long double a, long double b )
{
    if( !std::isfinite( a ) || !std::isfinite( b ) ) return false;
    const long double d = a - b;
    const long double m = d < 0 ? -d : d;
    // Only a difference near the 1e-6 boundary can be flipped by rounding; there the operands are close and it is exact.
    if( m < 1e-5L && b + d != a ) ++kOracleInexact;
    return m <= static_cast<long double>( 1e-6 );
}

bool oracleSame( const OracleCurve &a, const OracleCurve &b )
{
    if( !a.ok || !b.ok ) return false;
    for( int i = 0; i < 4; ++i )
    {
        if( a.lines[i].size() != b.lines[i].size() ) return false;
        for( size_t p = 0; p < a.lines[i].size(); ++p )
            if( !oracleWithin( a.lines[i][p].first, b.lines[i][p].first ) || !oracleWithin( a.lines[i][p].second, b.lines[i][p].second ) )
                return false;
    }
    return true;
}

bool oracleIsDefault( const QString &curve )
{
    if( curve.trimmed().isEmpty() ) return true;
    const OracleCurve c = oracleParseCurve( curve );
    if( !c.ok ) return false;
    for( const auto &line : c.lines )
    {
        if( line.size() != 2 ) return false;
        if( !oracleWithin( line[0].first, 1e-5 ) || !oracleWithin( line[0].second, 1e-5 ) ) return false;
        if( !oracleWithin( line[1].first, 1.0 ) || !oracleWithin( line[1].second, 1.0 ) ) return false;
    }
    return true;
}

bool oracleOwnedBy( const QString &curve, const std::vector<QString> &laid )
{
    const OracleCurve c = oracleParseCurve( curve );
    for( const QString &l : laid )
        if( oracleSame( c, oracleParseCurve( l ) ) ) return true;
    return false;
}

QString formatCurve( const std::vector<std::vector<QString>> &tokens )
{
    QStringList lines;
    for( const auto &line : tokens )
    {
        QString s;
        for( const QString &t : line ) s += t + QLatin1Char(';');
        lines << s;
    }
    return lines.join( QLatin1Char('?') );
}

// One variant of a base curve: one to three values replaced by a nan / inf / -inf token, or moved by k * 1e-7
// (k in [-20, 20], so 1e-6 apart is k = +-10) or by 1e-6 itself, printed with 9 or 17 significant digits; now and then a
// point is dropped.
QString perturbCurve( const QString &base, std::mt19937 &rng )
{
    std::vector<std::vector<QString>> tokens;
    for( const QString &line : base.split( QLatin1Char('?') ) )
    {
        std::vector<QString> parts;
        for( const QString &t : line.split( QLatin1Char(';'), Qt::SkipEmptyParts ) ) parts.push_back( t );
        tokens.push_back( parts );
    }
    std::uniform_int_distribution<int> edits( 1, 3 ), kind( 0, 9 ), step( -20, 20 ), digits( 0, 1 );
    const int n = edits( rng );
    for( int e = 0; e < n; ++e )
    {
        std::uniform_int_distribution<int> lineAt( 0, static_cast<int>( tokens.size() ) - 1 );
        std::vector<QString> &line = tokens[lineAt( rng )];
        if( line.empty() ) continue;
        std::uniform_int_distribution<int> tokenAt( 0, static_cast<int>( line.size() ) - 1 );
        const int at = tokenAt( rng );
        const int k = kind( rng );
        const double v = line[at].toFloat();
        if( k == 0 ) line[at] = QStringLiteral("nan");
        else if( k == 1 ) line[at] = QStringLiteral("inf");
        else if( k == 2 ) line[at] = QStringLiteral("-inf");
        else if( k == 3 && line.size() > 2 ) { const int p = ( at / 2 ) * 2; line.erase( line.begin() + p, line.begin() + p + 2 ); }
        else if( k == 4 ) line[at] = QString::number( v + ( digits( rng ) ? 1e-6 : -1e-6 ), 'g', 17 );
        else line[at] = QString::number( v + step( rng ) * 1e-7, 'g', digits( rng ) ? 17 : 9 );
    }
    return formatCurve( tokens );
}

} // namespace

TEST(LookAssistFlavors, CurveOwnershipAndTheDefaultTestAgreeWithAnExactOracleOverGeneratedCurves)
{
    // Property (sol r1c A1 class): for generated variants of every curve a grade lays and of the identity curve -- with nan,
    // inf and -inf points, points 1e-7 .. 2e-6 apart, both printed precisions and dropped points -- each grade's ownership,
    // the union, the default-curve test, the grade decision and the off restore are exactly what the oracle says.
    std::vector<QString> film, vision, alexa;
    for( const auto &sc : kSceneNames )
    {
        film.push_back( lookAssistFilmGradationCurve( sc.scene ) );
        film.push_back( lookAssistFilmGradationCurveV2( sc.scene ) );
        film.push_back( lookAssistFilmGradationCurveV1( sc.scene ) );
        vision.push_back( lookAssistVision50dGradationCurve( sc.scene ) );
        alexa.push_back( lookAssistAlexaGradationCurve( sc.scene ) );
        alexa.push_back( lookAssistAlexaGradationCurveLegacyV1( sc.scene ) );
    }
    const QString identity = QStringLiteral("1e-05;1e-05;1;1;?1e-05;1e-05;1;1;?1e-05;1e-05;1;1;?1e-05;1e-05;1;1;");
    std::vector<QString> bases = film;
    bases.insert( bases.end(), vision.begin(), vision.end() );
    bases.insert( bases.end(), alexa.begin(), alexa.end() );
    bases.push_back( identity );
    std::mt19937 rng( 20261130u );
    kOracleInexact = 0;
    int cases = 0, owned = 0, notOwned = 0, defaults = 0, nonFinite = 0;
    for( const QString &base : bases )
        for( int i = 0; i < 300; ++i )
        {
            const QString c = i == 0 ? base : perturbCurve( base, rng );
            const bool f = oracleOwnedBy( c, film ), v = oracleOwnedBy( c, vision ), a = oracleOwnedBy( c, alexa );
            ASSERT_EQ( f, lookAssistFilmOwnsGradationCurve( c ) );
            ASSERT_EQ( v, lookAssistVision50dOwnsGradationCurve( c ) );
            ASSERT_EQ( a, lookAssistAlexaOwnsGradationCurve( c ) );
            ASSERT_EQ( f || v || a, lookAssistGradeOwnsGradationCurve( c ) );
            ASSERT_TRUE( lookAssistGradationCurveAfterFilmRestore( c, identity ) == ( ( f || v || a ) ? identity : c ) );
            const bool d = oracleIsDefault( c );
            ASSERT_EQ( d, lookAssistIsDefaultGradationCurve( c ) );
            ASSERT_TRUE( lookAssistGradeDecision( LookAssistFlavor::Alexa, c ) == ( d ? lookAssistAlexaGradeId() : QStringLiteral("skipped_user_curve") ) );
            ++cases;
            ( f || v || a ) ? ++owned : ++notOwned;
            if( d ) ++defaults;
            if( c.contains( QLatin1String( "nan" ) ) || c.contains( QLatin1String( "inf" ) ) ) ++nonFinite;
        }
    ASSERT_EQ( 0, kOracleInexact );
    // The generator reaches every side of the property: owned and not, default and not, and the non-finite tokens.
    ASSERT_TRUE( cases == static_cast<int>( bases.size() ) * 300 );
    ASSERT_TRUE( owned > static_cast<int>( bases.size() ) && notOwned > 1000 && defaults > 1 && nonFinite > 1000 );
}

TEST(LookAssistFlavors, CurveOwnershipIsByShapeAcrossFlavorsSoAnAlexaCurveUnderAFilmReceiptIsRestored)
{
    // Pins the documented by-shape design (docs/look-assist-flavors.md; HUB RULING 2026-11-30T18:26:24Z, sol r5 A1
    // DISTINGUISH): ownership is the union Film || Vision50d || Alexa over the curve's shape, whatever flavor the receipt
    // names, as master's Film || Vision50d union already was. Binding ownership to the grade that laid the curve needs a
    // persisted receipt field and is queued as LOOK-ASSIST-CURVE-OWNERSHIP-BY-LAYING-GRADE-1.
    FlavorEnvGuard guard;
    qunsetenv( "MLVAPP_LOOK_ASSIST_FLAVOR" );
    const QString identity = ReceiptSettings().gradationCurve();
    const QString alexa = lookAssistAlexaGradationCurve( LookAssistScene::Shade );
    ASSERT_FALSE( lookAssistFilmOwnsGradationCurve( alexa ) );
    ASSERT_FALSE( lookAssistVision50dOwnsGradationCurve( alexa ) );
    ASSERT_TRUE( lookAssistGradeOwnsGradationCurve( alexa ) );

    // The adversary's input: a Film receipt, Look Assist off, identity baseline, the current curve exactly Alexa's Shade
    // curve. The union owns that shape, so the off restore puts the baseline back and clears the field.
    ReceiptSettings r;
    r.setLookAssistEnabled( false );
    r.setLookAssistFlavor( QStringLiteral("film") );
    r.setLookAssistBaselineGradationCurve( identity );
    r.setGradationCurve( alexa );
    ASSERT_FALSE( ReceiptApplier::applyHeadlessLookAssist( &r, nullptr, nullptr, 0 ) );
    ASSERT_TRUE( r.gradationCurve() == identity );
    ASSERT_TRUE( r.lookAssistBaselineGradationCurve().isEmpty() );

    // A user's edit (one knot of the Y line moved) is not any grade's shape, so it is kept.
    QStringList lines = alexa.split( QLatin1Char('?') );
    QStringList y = lines[0].split( QLatin1Char(';'), Qt::SkipEmptyParts );
    ASSERT_EQ( 12, y.size() );
    y[5] = QString::number( y[5].toDouble() + 0.02, 'g', 9 );
    lines[0] = y.join( QLatin1Char(';') ) + QLatin1Char(';');
    const QString edited = lines.join( QLatin1Char('?') );
    ASSERT_FALSE( edited == alexa );
    ASSERT_FALSE( lookAssistGradeOwnsGradationCurve( edited ) );
    ReceiptSettings user;
    user.setLookAssistEnabled( false );
    user.setLookAssistFlavor( QStringLiteral("film") );
    user.setLookAssistBaselineGradationCurve( identity );
    user.setGradationCurve( edited );
    ASSERT_FALSE( ReceiptApplier::applyHeadlessLookAssist( &user, nullptr, nullptr, 0 ) );
    ASSERT_TRUE( user.gradationCurve() == edited );
    ASSERT_TRUE( user.lookAssistBaselineGradationCurve().isEmpty() );
}

TEST(LookAssistFlavors, TheVision50dReceiptElementIsWrittenAndReadBack)
{
    // Written: the GUI writer keeps the element for any non-Classic flavor (its two guards are pinned by
    // ReceiptElementIsWrittenOnlyForANonClassicFlavor), so vision50d is written. Read back by the loader, it is a layer
    // of the selector and the GUI selector's value.
    const QString value = lookAssistFlavorName( LookAssistFlavor::Vision50d );
    ASSERT_TRUE( !value.isEmpty() && value != QLatin1String( "classic" ) );
    QTemporaryDir tempDir;
    ASSERT_TRUE( tempDir.isValid() );
    const QString path = tempDir.filePath( QStringLiteral("vision50d.marxml") );
    QFile file( path );
    ASSERT_TRUE( file.open( QIODevice::WriteOnly | QIODevice::Text ) );
    QTextStream out( &file );
    out << "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<receipt version=\"4\" mlvapp=\"test\">\n"
        << "  <lookAssistEnabled>1</lookAssistEnabled>\n  <lookAssistFlavor>" << value << "</lookAssistFlavor>\n"
        << "  <gradationCurve>" << lookAssistVision50dGradationCurve( LookAssistScene::Shade ) << "</gradationCurve>\n"
        << "  <lookAssistBaselineGradationCurve>1e-05;1e-05;1;1;?1e-05;1e-05;1;1;?1e-05;1e-05;1;1;?1e-05;1e-05;1;1;</lookAssistBaselineGradationCurve>\n"
        << "</receipt>\n";
    file.close();
    ReceiptSettings receipt;
    QString error;
    ASSERT_TRUE( ReceiptLoader::loadFromFile( path, &receipt, &error ) );
    ASSERT_TRUE( receipt.lookAssistFlavor() == QLatin1String( "vision50d" ) );
    ASSERT_TRUE( lookAssistSelectFlavor( QString(), receipt.lookAssistFlavor(), QString() ).flavor == LookAssistFlavor::Vision50d );
    ASSERT_TRUE( lookAssistSelectorValueForReceipt( receipt.lookAssistFlavor(), nullptr ) == QLatin1String( "vision50d" ) );
    ASSERT_TRUE( receipt.gradationCurve() == lookAssistVision50dGradationCurve( LookAssistScene::Shade ) );
    ASSERT_TRUE( lookAssistVision50dOwnsGradationCurve( receipt.gradationCurve() ) );
    ASSERT_TRUE( lookAssistGradationCurveAfterFilmRestore( receipt.gradationCurve(), receipt.lookAssistBaselineGradationCurve() )
                 == receipt.lookAssistBaselineGradationCurve() );
}

TEST(LookAssistFlavors, TheDocumentedVision50dTableIsTheCodeTable)
{
    // docs/look-assist-vision50d.md carries the recipe between two markers: one row per scene (s and the vibrance delta)
    // and one row per curve line (the owner's knots). Every value must be the code's.
    const QString doc = readSource( QStringLiteral("docs/look-assist-vision50d.md") );
    const int begin = doc.indexOf( QStringLiteral("<!-- vision50d-table:begin -->") );
    const int end = doc.indexOf( QStringLiteral("<!-- vision50d-table:end -->") );
    ASSERT_TRUE( begin >= 0 && end > begin );
    const QString block = doc.mid( begin, end - begin );
    int rows = 0;
    for( const auto &s : kSceneNames )
    {
        // | Scene | s | vibrance delta |
        const QRegularExpression row( QStringLiteral("^\\|\\s*%1\\s*\\|\\s*([0-9.]+)\\s*\\|\\s*([+-]?\\d+)\\s*\\|\\s*$")
                                      .arg( QLatin1String( s.name ) ), QRegularExpression::MultilineOption );
        const QRegularExpressionMatch m = row.match( block );
        ASSERT_TRUE( m.hasMatch() );
        ASSERT_TRUE( std::fabs( lookAssistVision50dGradeForScene( s.scene ).strength - checkedCapturedDouble( m, 1 ) ) < 1e-12 );
        ASSERT_EQ( lookAssistVision50dVibranceDelta(), checkedCapturedInt( m, 2 ) );
        ++rows;
    }
    ASSERT_EQ( 4, rows );

    // | Y | (1e-5, 0.005) (0.18, 0.15) ... |: the knots, which at s = 1 are the laid curve's points.
    std::vector<LookAssistGradationPoint> laid[4];
    ASSERT_EQ( 4, lookAssistParseGradationCurve( lookAssistVision50dGradationCurve( LookAssistVision50dGrade{ 1.0 } ), laid ) );
    const struct { const char *name; const double ( *knots )[2]; int count; int line; } lines[] = {
        { "Y", kVision50dOwnerY, 5, 0 }, { "R", kVision50dOwnerR, 3, 1 }, { "G", kVision50dOwnerG, 3, 2 }, { "B", kVision50dOwnerB, 3, 3 } };
    const QRegularExpression pair( QStringLiteral("\\(\\s*([0-9.eE+-]+)\\s*,\\s*([0-9.eE+-]+)\\s*\\)") );
    for( const auto &l : lines )
    {
        const QRegularExpression row( QStringLiteral("^\\|\\s*%1\\s*\\|([^|]*)\\|\\s*$").arg( QLatin1String( l.name ) ),
                                      QRegularExpression::MultilineOption );
        const QRegularExpressionMatch m = row.match( block );
        ASSERT_TRUE( m.hasMatch() );
        QRegularExpressionMatchIterator it = pair.globalMatch( m.captured( 1 ) );
        int k = 0;
        while( it.hasNext() )
        {
            const QRegularExpressionMatch p = it.next();
            ASSERT_TRUE( k < l.count );
            ASSERT_TRUE( std::fabs( checkedCapturedDouble( p, 1 ) - l.knots[k][0] ) < 1e-12 );
            ASSERT_TRUE( std::fabs( checkedCapturedDouble( p, 2 ) - l.knots[k][1] ) < 1e-12 );
            ASSERT_TRUE( std::fabs( laid[l.line][k].x - l.knots[k][0] ) < 1e-6 );
            ASSERT_TRUE( std::fabs( laid[l.line][k].y - l.knots[k][1] ) < 1e-6 );
            ++k;
        }
        ASSERT_EQ( l.count, k );
        ASSERT_EQ( l.count, static_cast<int>( laid[l.line].size() ) );
    }
    ASSERT_TRUE( lookAssistVision50dGradeId() == QLatin1String( "vision50d-v1" ) );
}

TEST(LookAssistFlavors, Vision50dPresetIsCinematicsSolveWithItsOwnToneAndTheVibranceDeltaOnTheWholeGrid)
{
    // T7 PRESET (LOOK-ASSIST-FLAVOR-DISTINCT-1): on the grid the Cinematic preset tests use, the Vision50d preset has
    // Cinematic's exposure, temperature and tint exactly, and its own tone row (kVision50dFlavorDeltas, whose vibrance
    // includes D) laid over Classic's preset. The overlay (the GUI's order: the Classic preset first, the flavor laid over
    // it) is the same preset.
    const int D = lookAssistVision50dVibranceDelta();
    std::fprintf( stderr, "VISION50D-T7 D=%d\n", D );
    ASSERT_EQ( 12, D );   // the shipped ladder rung (docs/look-assist-vision50d.md)
    LookAssistStats display;
    display.median = 50.0;
    display.p99 = 120.0;
    const std::vector<LookAssistStats> grid = look_assist_flavor_grid::statsGrid();
    int compared = 0;
    for( const LookAssistStats &s : grid )
        for( int sceneIndex = 0; sceneIndex < 4; ++sceneIndex )
            for( int useColor = 0; useColor < 2; ++useColor )
                for( int useDisplay = 0; useDisplay < 2; ++useDisplay )
                {
                    const LookAssistScene scene = static_cast<LookAssistScene>( sceneIndex );
                    const LookAssistStats *color = useColor ? &s : nullptr;
                    const LookAssistStats *disp = useDisplay ? &display : nullptr;
                    const LookAssistPreset cine = cinematic( scene, s, color, disp );
                    const LookAssistPreset v = vision50d( scene, s, color, disp );
                    const LookAssistPreset classic = classicDefault( scene, s, color, disp );
                    const LookAssistFlavorDeltas row = lookAssistFlavorDeltasForScene( scene, LookAssistFlavor::Vision50d );
                    ASSERT_EQ( cine.exposure, v.exposure );
                    ASSERT_EQ( cine.temperatureDelta, v.temperatureDelta );
                    ASSERT_EQ( cine.tintDelta, v.tintDelta );
                    ASSERT_EQ( clampInt( -100, classic.contrast + row.contrast, 100 ), v.contrast );
                    ASSERT_EQ( clampInt( 0, classic.pivot + row.pivot, 100 ), v.pivot );
                    ASSERT_EQ( clampInt( -100, classic.shadows + row.shadows, 100 ), v.shadows );
                    ASSERT_EQ( clampInt( -100, classic.highlights + row.highlights, 100 ), v.highlights );
                    ASSERT_EQ( clampInt( -100, classic.vibrance + row.vibrance, 100 ), v.vibrance );
                    // The richest colour of the graded flavors: Cinematic's vibrance row plus at least D.
                    ASSERT_TRUE( row.vibrance >= lookAssistCinematicDeltasForScene( scene ).vibrance + D );
                    LookAssistPreset overlaid = classicDefault( scene, s, color, disp );
                    lookAssistApplyFlavorDeltas( &overlaid, scene, LookAssistFlavor::Vision50d );
                    ASSERT_TRUE( overlaid.exposure == v.exposure && overlaid.contrast == v.contrast && overlaid.pivot == v.pivot
                              && overlaid.shadows == v.shadows && overlaid.highlights == v.highlights
                              && overlaid.vibrance == v.vibrance && overlaid.temperatureDelta == v.temperatureDelta
                              && overlaid.tintDelta == v.tintDelta );
                    ++compared;
                }
    ASSERT_TRUE( compared > 0 );
}

TEST(LookAssistFlavors, TheVision50dGradeIsLaidOnlyOverADefaultCurveAndFilmsDecisionsAreUnchanged)
{
    const QString user = QStringLiteral("1e-05;1e-05;0.5;0.56;1;1;?1e-05;1e-05;1;1;?1e-05;1e-05;1;1;?1e-05;1e-05;1;1;");
    const QString def = ReceiptSettings().gradationCurve();
    ASSERT_TRUE( lookAssistGradeDecision( LookAssistFlavor::Vision50d, def ) == QLatin1String( "vision50d-v1" ) );
    ASSERT_TRUE( lookAssistGradeDecision( LookAssistFlavor::Vision50d, QString() ) == QLatin1String( "vision50d-v1" ) );
    ASSERT_TRUE( lookAssistGradeDecision( LookAssistFlavor::Vision50d, user ) == QLatin1String( "skipped_user_curve" ) );
    ASSERT_TRUE( lookAssistGradeDecision( LookAssistFlavor::Vision50d, lookAssistVision50dGradationCurve( LookAssistScene::Night ) )
                 == QLatin1String( "skipped_user_curve" ) );
    ASSERT_TRUE( lookAssistGradeDecision( LookAssistFlavor::Vision50d, lookAssistFilmGradationCurve( LookAssistScene::Night ) )
                 == QLatin1String( "skipped_user_curve" ) );
    ASSERT_TRUE( lookAssistGradeDecision( LookAssistFlavor::Classic, def ) == QLatin1String( "none" ) );
    ASSERT_TRUE( lookAssistGradeDecision( LookAssistFlavor::Cinematic, def ) == QLatin1String( "none" ) );
    // Film through the generic decision is Film's own, unchanged; Film's own decision still says "none" for Vision50d.
    for( const QString &curve : { def, QString(), user, lookAssistFilmGradationCurve( LookAssistScene::Shade ),
                                  lookAssistVision50dGradationCurve( LookAssistScene::Shade ) } )
    {
        ASSERT_TRUE( lookAssistGradeDecision( LookAssistFlavor::Film, curve ) == lookAssistFilmGradeDecision( LookAssistFlavor::Film, curve ) );
        ASSERT_TRUE( lookAssistFilmGradeDecision( LookAssistFlavor::Vision50d, curve ) == QLatin1String( "none" ) );
    }
    ASSERT_TRUE( lookAssistGradeDecision( LookAssistFlavor::Film, def ) == QLatin1String( "film-v3" ) );
    // Which flavors lay a curve, their ids and their curves.
    ASSERT_FALSE( lookAssistFlavorLaysGradationCurve( LookAssistFlavor::Classic ) );
    ASSERT_FALSE( lookAssistFlavorLaysGradationCurve( LookAssistFlavor::Cinematic ) );
    ASSERT_TRUE( lookAssistFlavorLaysGradationCurve( LookAssistFlavor::Film ) );
    ASSERT_TRUE( lookAssistFlavorLaysGradationCurve( LookAssistFlavor::Vision50d ) );
    ASSERT_TRUE( lookAssistFlavorLaysGradationCurve( LookAssistFlavor::Alexa ) );
    ASSERT_TRUE( lookAssistGradeIdForFlavor( LookAssistFlavor::Film ) == QLatin1String( "film-v3" ) );
    ASSERT_TRUE( lookAssistGradeIdForFlavor( LookAssistFlavor::Vision50d ) == QLatin1String( "vision50d-v1" ) );
    ASSERT_TRUE( lookAssistGradeIdForFlavor( LookAssistFlavor::Alexa ) == QLatin1String( "alexa-v1" ) );
    ASSERT_TRUE( lookAssistGradeDecision( LookAssistFlavor::Alexa, def ) == QLatin1String( "alexa-v1" ) );
    ASSERT_TRUE( lookAssistGradeDecision( LookAssistFlavor::Alexa, user ) == QLatin1String( "skipped_user_curve" ) );
    ASSERT_TRUE( lookAssistGradeIdForFlavor( LookAssistFlavor::Classic ).isEmpty() );
    ASSERT_TRUE( lookAssistGradeIdForFlavor( LookAssistFlavor::Cinematic ).isEmpty() );
    for( const auto &s : kSceneNames )
    {
        ASSERT_TRUE( lookAssistGradationCurveForFlavor( LookAssistFlavor::Film, s.scene ) == lookAssistFilmGradationCurve( s.scene ) );
        ASSERT_TRUE( lookAssistGradationCurveForFlavor( LookAssistFlavor::Vision50d, s.scene ) == lookAssistVision50dGradationCurve( s.scene ) );
        ASSERT_TRUE( lookAssistGradationCurveForFlavor( LookAssistFlavor::Alexa, s.scene ) == lookAssistAlexaGradationCurve( s.scene ) );
        ASSERT_TRUE( lookAssistGradationCurveForFlavor( LookAssistFlavor::Cinematic, s.scene ).isEmpty() );
        ASSERT_TRUE( lookAssistGradationCurveForFlavor( LookAssistFlavor::Classic, s.scene ).isEmpty() );
    }
}

TEST(LookAssistFlavors, TheVision50dCurveIsDistinctAndOwnedOnlyByItsGrade)
{
    // T8 DISTINCT: the Vision50d curve is not the default; Film does not own it; Vision50d does not own any of Film's 12
    // (v3 / v2 / v1 x 4 scenes); the union owns both. The curve string is the pre-registered literal and round-trips
    // through the widget format.
    const QString expected = QStringLiteral(
        "1e-05;0.003503;0.18;0.159;0.5;0.507;0.82;0.848;1;0.9895;?1e-05;1e-05;0.5;0.5035;1;1;?1e-05;1e-05;0.5;0.5;1;1;?1e-05;1e-05;0.5;0.4965;1;1;" );
    const QString base = ReceiptSettings().gradationCurve();
    for( const auto &s : kSceneNames )
    {
        const QString v = lookAssistVision50dGradationCurve( s.scene );
        ASSERT_TRUE( v == expected );
        ASSERT_TRUE( widgetConfiguration( v ) == v );
        ASSERT_FALSE( lookAssistIsDefaultGradationCurve( v ) );
        ASSERT_FALSE( lookAssistFilmOwnsGradationCurve( v ) );
        ASSERT_TRUE( lookAssistVision50dOwnsGradationCurve( v ) );
        ASSERT_TRUE( lookAssistGradeOwnsGradationCurve( v ) );
        for( const QString &film : { lookAssistFilmGradationCurve( s.scene ), lookAssistFilmGradationCurveV2( s.scene ),
                                     lookAssistFilmGradationCurveV1( s.scene ) } )
        {
            ASSERT_TRUE( film != v );
            ASSERT_FALSE( lookAssistVision50dOwnsGradationCurve( film ) );
            ASSERT_TRUE( lookAssistFilmOwnsGradationCurve( film ) );
            ASSERT_TRUE( lookAssistGradeOwnsGradationCurve( film ) );
            ASSERT_TRUE( lookAssistGradationCurveAfterFilmRestore( film, base ) == base );   // Film's restore is unchanged
        }
        ASSERT_TRUE( lookAssistGradationCurveAfterFilmRestore( v, base ) == base );
    }
    ASSERT_FALSE( lookAssistVision50dOwnsGradationCurve( base ) );
    ASSERT_FALSE( lookAssistVision50dOwnsGradationCurve( QString() ) );
    ASSERT_FALSE( lookAssistGradeOwnsGradationCurve( base ) );

    // A user's edit of the laid Vision50d curve is the user's: not owned, and kept by the restore (headless and GUI share it).
    QStringList lines = expected.split( QLatin1Char('?') );
    lines[0] = QStringLiteral("1e-05;1e-05;0.5;0.56;1;1;");
    const QString edited = lines.join( QLatin1Char('?') );
    ASSERT_FALSE( lookAssistVision50dOwnsGradationCurve( edited ) );
    ASSERT_FALSE( lookAssistGradeOwnsGradationCurve( edited ) );
    ASSERT_TRUE( lookAssistGradationCurveAfterFilmRestore( edited, base ) == edited );
    // A one-knot nudge of a channel line is an edit too.
    QStringList nudged = expected.split( QLatin1Char('?') );
    nudged[1] = QStringLiteral("1e-05;1e-05;0.5;0.507;1;1;");
    ASSERT_FALSE( lookAssistGradeOwnsGradationCurve( nudged.join( QLatin1Char('?') ) ) );

    FlavorEnvGuard guard;
    qputenv( "MLVAPP_LOOK_ASSIST_FLAVOR", "vision50d" );
    // Look Assist off after a Vision50d grade was laid: the default comes back and the baseline goes.
    ReceiptSettings graded;
    graded.setLookAssistEnabled( false );
    graded.setGradationCurve( expected );
    graded.setLookAssistBaselineGradationCurve( base );
    ASSERT_FALSE( ReceiptApplier::applyHeadlessLookAssist( &graded, nullptr, nullptr, 0 ) );
    ASSERT_TRUE( graded.gradationCurve() == base );
    ASSERT_TRUE( graded.lookAssistBaselineGradationCurve().isEmpty() );
    // ... and the user's edit of it is kept.
    ReceiptSettings user;
    user.setLookAssistEnabled( false );
    user.setGradationCurve( edited );
    user.setLookAssistBaselineGradationCurve( base );
    ASSERT_FALSE( ReceiptApplier::applyHeadlessLookAssist( &user, nullptr, nullptr, 0 ) );
    ASSERT_TRUE( user.gradationCurve() == edited );
    ASSERT_TRUE( user.lookAssistBaselineGradationCurve().isEmpty() );
}

TEST(LookAssistFlavors, TheGuiSelectorOffersKodakVision3_50DAndArriAlexa)
{
    // The owner's labels: the 4th item is "Kodak Vision3 50D" (2026-10-15) and the 5th "ARRI Alexa" (2026-11-29), each with
    // its data the one spelling and its tooltip.
    const QString window = readSource( QStringLiteral("platform/qt/MainWindow.cpp") );
    const QString ui = readSource( QStringLiteral("platform/qt/MainWindow.ui") );
    const int comboAt = ui.indexOf( QStringLiteral("name=\"comboBoxLookAssistFlavor\"") );
    ASSERT_TRUE( comboAt >= 0 );
    const int comboEnd = ui.indexOf( QStringLiteral("</widget>"), comboAt );
    ASSERT_TRUE( comboEnd > comboAt );
    const QString combo = ui.mid( comboAt, comboEnd - comboAt );
    ASSERT_EQ( 5, static_cast<int>( combo.count( QStringLiteral("<item>") ) ) );
    const int classicAt = combo.indexOf( QStringLiteral("<string>Classic \u2014 Balanced Neutral</string>") );
    const int cinematicAt = combo.indexOf( QStringLiteral("<string>Cinematic \u2014 Punchy Contrast</string>") );
    const int filmAt = combo.indexOf( QStringLiteral("<string>Film \u2014 Matte Teal / Warm</string>") );
    const int visionAt = combo.indexOf( QStringLiteral("<string>Vision3 50D \u2014 Vivid Daylight</string>") );
    const int alexaAt = combo.indexOf( QStringLiteral("<string>ARRI Alexa \u2014 Soft Highlights</string>") );
    ASSERT_TRUE( classicAt >= 0 && cinematicAt > classicAt && filmAt > cinematicAt && visionAt > filmAt && alexaAt > visionAt );
    // The combo's tooltip names all five.
    const int tipAt = combo.indexOf( QStringLiteral("<property name=\"toolTip\">") );
    ASSERT_TRUE( tipAt >= 0 && tipAt < classicAt );
    const QString tip = combo.mid( tipAt, classicAt - tipAt );
    for( const char *name : { "Classic", "Cinematic", "Film grade", "Kodak Vision3 50D", "ARRI Alexa" } )
        ASSERT_TRUE( tip.contains( QLatin1String( name ) ) );
    ASSERT_TRUE( window.contains( QStringLiteral("setItemData( 3, lookAssistFlavorName( LookAssistFlavor::Vision50d ) );") ) );
    ASSERT_TRUE( window.contains( QStringLiteral("setItemData( 3, tr( \"Kodak Vision3 50D-style look:") ) );
    ASSERT_TRUE( window.contains( QStringLiteral("setItemData( 4, lookAssistFlavorName( LookAssistFlavor::Alexa ) );") ) );
    ASSERT_TRUE( window.contains( QStringLiteral("setItemData( 4, tr( \"ARRI Alexa-style look") ) );
    // LOOK-ASSIST-FLAVOR-TOOLTIPS-1: every item has its own Qt::ToolTipRole blurb, and help.htm carries the same text.
    const QString help = readSource( QStringLiteral("platform/qt/help/help.htm") );
    const QRegularExpression itemTip( QStringLiteral("setItemData\\( (\\d), tr\\( \"([^\"]+)\" \\), Qt::ToolTipRole \\);") );
    QRegularExpressionMatchIterator tips = itemTip.globalMatch( window );
    int tipped = 0;
    while( tips.hasNext() )
    {
        const QRegularExpressionMatch m = tips.next();
        ASSERT_EQ( tipped, m.captured( 1 ).toInt() );
        const QString blurb = m.captured( 2 );
        ASSERT_TRUE( blurb.count( QStringLiteral(". ") ) >= 1 && blurb.contains( QStringLiteral("Classic") ) );
        ASSERT_TRUE( help.contains( blurb ) );
        ++tipped;
    }
    ASSERT_EQ( static_cast<int>( lookAssistFlavors().size() ), tipped );
    // Every flavor the module knows is offered: one item per flavor in lookAssistFlavors().
    ASSERT_EQ( static_cast<int>( lookAssistFlavors().size() ), static_cast<int>( combo.count( QStringLiteral("<item>") ) ) );
}

TEST(LookAssistFlavors, TheVision50dGradeIsReportedOnTheHeadlessAndGuiResultLines)
{
    // Both result lines end "flavor=%N" + the grade tail, and the tail is appended for the flavors that lay a curve. For
    // Vision50d over a default curve that is " flavor=vision50d grade=vision50d-v1"; Classic and Cinematic get no tail.
    const QString window = readSource( QStringLiteral("platform/qt/MainWindow.cpp") );
    const QString applier = readSource( QStringLiteral("src/batch/ReceiptApplier.cpp") );
    ASSERT_TRUE( window.contains( QStringLiteral("flavor=%30\") + filmGradeLogTail )") ) );
    ASSERT_TRUE( applier.contains( QStringLiteral("flavor=%40\\n\" )\n        .replace( QLatin1Char('\\n'), filmGradeLogTail + QLatin1Char('\\n') )") )
                 || applier.contains( QStringLiteral("flavor=%40\\n\" )\r\n        .replace( QLatin1Char('\\n'), filmGradeLogTail + QLatin1Char('\\n') )") ) );
    // The decision the GUI and headless apply report is the generic one, so Vision50d's id reaches grade=.
    ASSERT_TRUE( window.contains( QStringLiteral("const QString decision = lookAssistGradeDecision( flavor, current );") ) );
    ASSERT_TRUE( applier.contains( QStringLiteral("const QString decision = lookAssistGradeDecision( flavor, receipt->gradationCurve() );") ) );
    ASSERT_TRUE( window.contains( QStringLiteral("? QStringLiteral(\" grade=\") + lookAssistGradeDecision( flavor, ui->labelCurves->configuration() )") ) );
    // The line, composed as the sites compose it.
    const auto line = []( LookAssistFlavor flavor, const QString &curve ) {
        const QString filmGrade = lookAssistGradeDecision( flavor, curve );
        const QString tail = lookAssistFlavorLaysGradationCurve( flavor ) ? QStringLiteral(" grade=") + filmGrade : QString();
        return ( QStringLiteral("... flavor=%1") + tail ).arg( lookAssistFlavorName( flavor ) );
    };
    const QString def = ReceiptSettings().gradationCurve();
    ASSERT_TRUE( line( LookAssistFlavor::Vision50d, def ).endsWith( QStringLiteral(" flavor=vision50d grade=vision50d-v1") ) );
    ASSERT_TRUE( line( LookAssistFlavor::Film, def ).endsWith( QStringLiteral(" flavor=film grade=film-v3") ) );
    ASSERT_TRUE( line( LookAssistFlavor::Cinematic, def ).endsWith( QStringLiteral(" flavor=cinematic") ) );
    ASSERT_TRUE( line( LookAssistFlavor::Classic, def ).endsWith( QStringLiteral(" flavor=classic") ) );
}

TEST(LookAssistFlavors, FilmAndAlexaHaveDistinctToneAndCurveProfilesAcrossEveryScene)
{
    // Film (Matte Teal / Warm) vs ARRI Alexa (Soft Highlights) must sit in clearly opposite corners of the tone,
    // highlight roll-off, black toe, saturation, and shadow-tint space on every scene, with zero overlap.
    const QString base = ReceiptSettings().gradationCurve();
    for( const auto &sc : kSceneNames )
    {
        const LookAssistFlavorDeltas film = lookAssistFlavorDeltasForScene( sc.scene, LookAssistFlavor::Film );
        const LookAssistFlavorDeltas alexa = lookAssistFlavorDeltasForScene( sc.scene, LookAssistFlavor::Alexa );

        // Tone separation: Film lifts matte shadows and prints firmer contrast with open highlights and muted colour;
        // Alexa anchors clean shadows with lower contrast, deep highlight roll-off, and organic saturation.
        ASSERT_EQ( 0, film.exposure );
        ASSERT_EQ( 0, alexa.exposure );
        ASSERT_TRUE( film.shadows - alexa.shadows >= 55 );
        ASSERT_TRUE( film.contrast - alexa.contrast >= 40 );
        ASSERT_TRUE( film.highlights - alexa.highlights >= 45 );
        ASSERT_TRUE( alexa.highlights <= -55 );
        ASSERT_TRUE( alexa.contrast < 0 );
        ASSERT_TRUE( film.vibrance < alexa.vibrance );
        if( sc.scene != LookAssistScene::Night )
        {
            ASSERT_TRUE( alexa.shadows < 0 );
            ASSERT_TRUE( alexa.vibrance >= -12 );
            ASSERT_TRUE( alexa.vibrance - film.vibrance >= 24 );
        }

        // Gradation curves: Film lifts the black toe and carries cool-teal shadow / warm-midtone split;
        // Alexa keeps a clean neutral black toe (zero matte lift), no teal shadow tint, and a soft highlight shoulder.
        std::vector<LookAssistGradationPoint> filmLines[4], alexaLines[4];
        bool filmFormed = false, alexaFormed = false;
        ASSERT_EQ( 4, lookAssistParseGradationCurve( lookAssistFilmGradationCurve( sc.scene ), filmLines, &filmFormed ) );
        ASSERT_EQ( 4, lookAssistParseGradationCurve( lookAssistAlexaGradationCurve( sc.scene ), alexaLines, &alexaFormed ) );
        ASSERT_TRUE( filmFormed && alexaFormed );
        ASSERT_TRUE( filmLines[0][0].y >= 0.009f );       // Film matte black lift
        ASSERT_TRUE( alexaLines[0][0].y <= 1e-4f );       // Alexa clean neutral black toe (zero matte fade)
        ASSERT_TRUE( alexaLines[0].back().y < filmLines[0].back().y );   // Alexa deeper highlight roll-off
        // Alexa highlight shoulder above 0.18 is strictly concave and progressively softer (all slopes < 1.0, decreasing).
        ASSERT_EQ( 6, static_cast<int>( alexaLines[0].size() ) );
        double prevSlope = 10.0;
        for( size_t k = 1; k + 1 < alexaLines[0].size(); ++k )
        {
            const double dx = static_cast<double>( alexaLines[0][k + 1].x ) - static_cast<double>( alexaLines[0][k].x );
            const double dy = static_cast<double>( alexaLines[0][k + 1].y ) - static_cast<double>( alexaLines[0][k].y );
            ASSERT_TRUE( dx > 0.0 && dy > 0.0 );
            const double slope = dy / dx;
            ASSERT_TRUE( slope < 1.0 );
            ASSERT_TRUE( slope < prevSlope );
            prevSlope = slope;
        }
        // Film shadow split at 0.10: R < B (teal shadows); warm midtone at 0.48: R > B.
        ASSERT_TRUE( filmLines[1][1].y < filmLines[3][1].y );
        ASSERT_TRUE( filmLines[1][4].y > filmLines[3][4].y );
        // Alexa has no teal shadow tint: R >= B at every knot.
        for( size_t k = 0; k < alexaLines[1].size(); ++k )
            ASSERT_TRUE( alexaLines[1][k].y >= alexaLines[3][k].y - 1e-6f );
    }

    // Legacy pre-polish alexa-v1 literals (Night s=0.70 and full-strength s=1.0) are still recognised by shape,
    // restore a non-default baseline cleanly through the headless off path, and preserve any user edit.
    const QString kLegacyAlexaNightLiteral = QStringLiteral(
        "1e-05;0.007003;0.18;0.1772;0.45;0.4535;0.7;0.6916;0.88;0.8485;1;0.9615;"
        "?1e-05;1e-05;0.35;0.3528;0.65;0.6549;1;1;"
        "?1e-05;1e-05;0.35;0.3507;0.65;0.6507;1;1;"
        "?1e-05;1e-05;0.35;0.3479;0.65;0.6472;1;1;" );
    const QString kLegacyAlexaFullLiteral = QStringLiteral(
        "1e-05;0.01;0.18;0.176;0.45;0.455;0.7;0.688;0.88;0.835;1;0.945;"
        "?1e-05;1e-05;0.35;0.354;0.65;0.657;1;1;"
        "?1e-05;1e-05;0.35;0.351;0.65;0.651;1;1;"
        "?1e-05;1e-05;0.35;0.347;0.65;0.646;1;1;" );
    const QString customBaseline = QStringLiteral(
        "1e-05;1e-05;0.5;0.54;1;1;?1e-05;1e-05;1;1;?1e-05;1e-05;1;1;?1e-05;1e-05;1;1;" );
    ASSERT_TRUE( lookAssistAlexaGradationCurveLegacyV1( LookAssistScene::Night ) == kLegacyAlexaNightLiteral );
    ASSERT_TRUE( lookAssistAlexaGradationCurveLegacyV1( LookAssistScene::Shade ) == kLegacyAlexaFullLiteral );
    FlavorEnvGuard guard;
    qunsetenv( "MLVAPP_LOOK_ASSIST_FLAVOR" );
    for( const QString &legacyLiteral : { kLegacyAlexaNightLiteral, kLegacyAlexaFullLiteral } )
    {
        ASSERT_TRUE( lookAssistAlexaOwnsGradationCurve( legacyLiteral ) );
        ASSERT_TRUE( lookAssistGradeOwnsGradationCurve( legacyLiteral ) );
        ASSERT_FALSE( lookAssistFilmOwnsGradationCurve( legacyLiteral ) );
        ASSERT_FALSE( lookAssistVision50dOwnsGradationCurve( legacyLiteral ) );
        ASSERT_TRUE( lookAssistGradationCurveAfterFilmRestore( legacyLiteral, base ) == base );
        ASSERT_TRUE( lookAssistGradationCurveAfterFilmRestore( legacyLiteral, customBaseline ) == customBaseline );

        ReceiptSettings r;
        r.setLookAssistEnabled( false );
        r.setLookAssistFlavor( QStringLiteral("alexa") );
        r.setGradationCurve( legacyLiteral );
        r.setLookAssistBaselineGradationCurve( customBaseline );
        ASSERT_FALSE( ReceiptApplier::applyHeadlessLookAssist( &r, nullptr, nullptr, 0 ) );
        ASSERT_TRUE( r.gradationCurve() == customBaseline );
        ASSERT_TRUE( r.lookAssistBaselineGradationCurve().isEmpty() );

        QStringList lines = legacyLiteral.split( QLatin1Char('?') );
        lines[0] = QStringLiteral("1e-05;0.01;0.18;0.176;0.45;0.49;0.7;0.688;0.88;0.835;1;0.945;");
        const QString userEdited = lines.join( QLatin1Char('?') );
        ASSERT_FALSE( lookAssistAlexaOwnsGradationCurve( userEdited ) );
        ASSERT_FALSE( lookAssistGradeOwnsGradationCurve( userEdited ) );
        ReceiptSettings editedReceipt;
        editedReceipt.setLookAssistEnabled( false );
        editedReceipt.setLookAssistFlavor( QStringLiteral("alexa") );
        editedReceipt.setGradationCurve( userEdited );
        editedReceipt.setLookAssistBaselineGradationCurve( customBaseline );
        ASSERT_FALSE( ReceiptApplier::applyHeadlessLookAssist( &editedReceipt, nullptr, nullptr, 0 ) );
        ASSERT_TRUE( editedReceipt.gradationCurve() == userEdited );
        ASSERT_TRUE( editedReceipt.lookAssistBaselineGradationCurve().isEmpty() );
    }
}

TEST(LookAssistFlavors, Vision50dModeratesShadeIndoorAndNightWhilePreservingBrightSunAndGuardingCasts)
{
    const LookAssistFlavorDeltas night = lookAssistFlavorDeltasForScene( LookAssistScene::Night, LookAssistFlavor::Vision50d );
    const LookAssistFlavorDeltas indoor = lookAssistFlavorDeltasForScene( LookAssistScene::ArtificialLights, LookAssistFlavor::Vision50d );
    const LookAssistFlavorDeltas shade = lookAssistFlavorDeltasForScene( LookAssistScene::Shade, LookAssistFlavor::Vision50d );
    const LookAssistFlavorDeltas sun = lookAssistFlavorDeltasForScene( LookAssistScene::BrightSun, LookAssistFlavor::Vision50d );

    // BrightSun retains full vivid daylight punch; Shade and ArtificialLights moderate vibrance strictly below BrightSun;
    // Night stays moderated (<= +50, down from excessive +65) while all four scenes stay above Cinematic + D.
    ASSERT_TRUE( sun.vibrance >= 40 );
    ASSERT_TRUE( shade.vibrance < sun.vibrance );
    ASSERT_TRUE( indoor.vibrance < sun.vibrance );
    ASSERT_TRUE( night.vibrance <= 50 );
    for( const auto &sc : kSceneNames )
    {
        const LookAssistFlavorDeltas v = lookAssistFlavorDeltasForScene( sc.scene, LookAssistFlavor::Vision50d );
        const LookAssistFlavorDeltas c = lookAssistCinematicDeltasForScene( sc.scene );
        ASSERT_TRUE( v.vibrance >= c.vibrance + lookAssistVision50dVibranceDelta() );
        ASSERT_EQ( 0, v.exposure );
    }

    // Exercise the real thumbnail sampler + unified post-safety decision on balanced neutral scenes containing a
    // vivid colored subject (91% neutral (110,110,110) + 9% green (50,150,50) or magenta (150,50,150)) as well as
    // genuine global green/magenta casts and drifted-neutral artifact casts.
    const auto makeTwoColorThumbnail = []( int totalPixels, int coloredPixels,
                                           unsigned char nr, unsigned char ng, unsigned char nb,
                                           unsigned char cr, unsigned char cg, unsigned char cb ) {
        std::vector<unsigned char> rgb( static_cast<size_t>( totalPixels ) * 3u );
        for( int i = 0; i < totalPixels; ++i )
        {
            const bool colored = ( i < coloredPixels );
            rgb[static_cast<size_t>( i ) * 3u + 0u] = colored ? cr : nr;
            rgb[static_cast<size_t>( i ) * 3u + 1u] = colored ? cg : ng;
            rgb[static_cast<size_t>( i ) * 3u + 2u] = colored ? cb : nb;
        }
        return analyzeLookAssistThumbnail( rgb.data(), 100, totalPixels / 100 );
    };

    const auto evalVision50dPost = []( const LookAssistStats &stats ) {
        LookAssistPostSafetyInput in;
        in.scene = LookAssistScene::Shade;
        in.canAnalyzeProcessedColor = true;
        in.postStatsValid = true;
        in.finalTemperature = 5600;
        in.postStats = stats;
        in.flavor = LookAssistFlavor::Vision50d;
        return evaluateLookAssistPostSafety( in, 80, 0 );
    };

    // 91% dead-neutral (110,110,110) + 9% vivid green subject (50,150,50): visG = +9.0, greenArtifactRatio = 0.09,
    // neutralG = 0.0 -> MUST NOT falsely trip global-green-cast on Vision50d.
    const LookAssistStats neutralPlusGreenSubject =
        makeTwoColorThumbnail( 10000, 900, 110, 110, 110, 50, 150, 50 );
    ASSERT_TRUE( neutralPlusGreenSubject.greenArtifactRatio >= 0.089 && neutralPlusGreenSubject.greenArtifactRatio <= 0.091 );
    const LookAssistPostSafetyDecision greenSubjectDec = evalVision50dPost( neutralPlusGreenSubject );
    ASSERT_TRUE( greenSubjectDec.visibleGreenAxis >= 8.5 );
    ASSERT_TRUE( std::fabs( greenSubjectDec.neutralGreenAxis ) <= 0.5 );
    ASSERT_EQ( std::string( "none" ), greenSubjectDec.warning.toStdString() );
    ASSERT_TRUE( greenSubjectDec.action == LookAssistSafetyAction::Keep );

    // 91% dead-neutral (110,110,110) + 9% vivid magenta subject (150,50,150): visG = -9.0, magentaArtifactRatio = 0.09,
    // neutralG = 0.0 -> MUST NOT falsely trip global-magenta-cast on Vision50d.
    const LookAssistStats neutralPlusMagentaSubject =
        makeTwoColorThumbnail( 10000, 900, 110, 110, 110, 150, 50, 150 );
    ASSERT_TRUE( neutralPlusMagentaSubject.magentaArtifactRatio >= 0.089 && neutralPlusMagentaSubject.magentaArtifactRatio <= 0.091 );
    const LookAssistPostSafetyDecision magentaSubjectDec = evalVision50dPost( neutralPlusMagentaSubject );
    ASSERT_TRUE( magentaSubjectDec.visibleGreenAxis <= -8.5 );
    ASSERT_TRUE( std::fabs( magentaSubjectDec.neutralGreenAxis ) <= 0.5 );
    ASSERT_EQ( std::string( "none" ), magentaSubjectDec.warning.toStdString() );
    ASSERT_TRUE( magentaSubjectDec.action == LookAssistSafetyAction::Keep );

    // Genuine global green cast (every pixel shifted green (100,109,100)): neutralG = +9.0, visG = +9.0 -> fails closed.
    const LookAssistStats globalGreenCastStats =
        makeTwoColorThumbnail( 10000, 0, 100, 109, 100, 100, 109, 100 );
    const LookAssistPostSafetyDecision globalGreenDec = evalVision50dPost( globalGreenCastStats );
    ASSERT_EQ( std::string( "global-green-cast" ), globalGreenDec.warning.toStdString() );
    ASSERT_TRUE( globalGreenDec.action != LookAssistSafetyAction::Keep );

    // Genuine global magenta cast (every pixel shifted magenta (110,101,110)): neutralG = -9.0, visG = -9.0 -> fails closed.
    const LookAssistStats globalMagentaCastStats =
        makeTwoColorThumbnail( 10000, 0, 110, 101, 110, 110, 101, 110 );
    const LookAssistPostSafetyDecision globalMagentaDec = evalVision50dPost( globalMagentaCastStats );
    ASSERT_EQ( std::string( "global-magenta-cast" ), globalMagentaDec.warning.toStdString() );
    ASSERT_TRUE( globalMagentaDec.action == LookAssistSafetyAction::RevertBaseline );

    // Drifted neutrals (|neutralG| >= 4.0) paired with same-sign artifact saturation (>= 6%) still fail closed.
    const LookAssistStats driftedShadeMagenta =
        makeTwoColorThumbnail( 10000, 700, 110, 106, 110, 150, 50, 150 );
    const LookAssistPostSafetyDecision driftedMagentaDec = evalVision50dPost( driftedShadeMagenta );
    ASSERT_TRUE( driftedMagentaDec.neutralGreenAxis <= -4.0 );
    ASSERT_EQ( std::string( "global-magenta-cast" ), driftedMagentaDec.warning.toStdString() );
    ASSERT_TRUE( driftedMagentaDec.action == LookAssistSafetyAction::RevertBaseline );

    const LookAssistStats driftedShadeGreen =
        makeTwoColorThumbnail( 10000, 700, 106, 110, 106, 50, 150, 50 );
    const LookAssistPostSafetyDecision driftedGreenDec = evalVision50dPost( driftedShadeGreen );
    ASSERT_TRUE( driftedGreenDec.neutralGreenAxis >= 4.0 );
    ASSERT_EQ( std::string( "global-green-cast" ), driftedGreenDec.warning.toStdString() );
    ASSERT_TRUE( driftedGreenDec.action != LookAssistSafetyAction::Keep );

    // Opposite-sign artifact ratio does not cross-trigger the other axis even with drifted neutrals.
    LookAssistStats oppositeAxis = driftedShadeGreen;
    ASSERT_EQ( std::string( "none" ),
               lookAssistColorCastWarning( true, oppositeAxis, -9.0, 5600, 0.0, true, LookAssistFlavor::Vision50d ).toStdString() );
    LookAssistStats oppositeAxis2 = driftedShadeMagenta;
    ASSERT_EQ( std::string( "none" ),
               lookAssistColorCastWarning( true, oppositeAxis2, 9.0, 5600, 0.0, true, LookAssistFlavor::Vision50d ).toStdString() );
}

TEST(LookAssistFlavors, DefaultLookProfileAppliesToUngradedClipsAndPreservesGradedAndEnvOverrides)
{
    // Normalization covers all 5 known flavor IDs (trimmed/case-insensitive) and falls back safely to "classic".
    for( LookAssistFlavor f : lookAssistFlavors() )
    {
        const QString id = lookAssistFlavorName( f );
        ASSERT_EQ( id.toStdString(),
                   look_assist_lifecycle::normalizeDefaultLookAssistFlavor( id ).toStdString() );
        ASSERT_EQ( id.toStdString(),
                   look_assist_lifecycle::normalizeDefaultLookAssistFlavor(
                       QStringLiteral("  %1 ").arg( id.toUpper() ) ).toStdString() );
    }
    ASSERT_EQ( std::string("classic"),
               look_assist_lifecycle::normalizeDefaultLookAssistFlavor( QString() ).toStdString() );
    ASSERT_EQ( std::string("classic"),
               look_assist_lifecycle::normalizeDefaultLookAssistFlavor( QStringLiteral("   ") ).toStdString() );
    ASSERT_EQ( std::string("classic"),
               look_assist_lifecycle::normalizeDefaultLookAssistFlavor( QStringLiteral("bogus_flavor") ).toStdString() );

    // Ungraded clip (empty receipt flavor, baselineValid=false) receives the user's configured default flavor.
    for( const char *def : { "classic", "cinematic", "film", "vision50d", "alexa" } )
    {
        ASSERT_EQ( std::string( def ),
                   look_assist_lifecycle::effectiveSelectorFlavorForLoadedReceipt(
                       QString(), false, false, QLatin1String( def ) ).toStdString() );
    }

    // Clip with an explicit saved flavor keeps its own flavor even when default is Cinematic.
    ASSERT_EQ( std::string("alexa"),
               look_assist_lifecycle::effectiveSelectorFlavorForLoadedReceipt(
                   QStringLiteral("alexa"), true, false, QStringLiteral("cinematic") ).toStdString() );
    ASSERT_EQ( std::string("alexa"),
               look_assist_lifecycle::effectiveSelectorFlavorForLoadedReceipt(
                   QStringLiteral("alexa"), false, false, QStringLiteral("cinematic") ).toStdString() );
    ASSERT_EQ( std::string("classic"),
               look_assist_lifecycle::effectiveSelectorFlavorForLoadedReceipt(
                   QStringLiteral("classic"), true, false, QStringLiteral("cinematic") ).toStdString() );

    // Previously graded Classic receipt (empty XML flavor, baselineValid=true) preserves Classic even when default is Cinematic.
    ASSERT_EQ( std::string("classic"),
               look_assist_lifecycle::effectiveSelectorFlavorForLoadedReceipt(
                   QString(), true, false, QStringLiteral("cinematic") ).toStdString() );

    // Environment override (MLVAPP_LOOK_ASSIST_FLAVOR) always wins over receipt and user default.
    ASSERT_TRUE( look_assist_lifecycle::effectiveSelectorFlavorForLoadedReceipt(
                     QString(), false, true, QStringLiteral("cinematic") ).isEmpty() );
    ASSERT_TRUE( look_assist_lifecycle::effectiveSelectorFlavorForLoadedReceipt(
                     QString(), true, true, QStringLiteral("cinematic") ).isEmpty() );
    ASSERT_TRUE( look_assist_lifecycle::effectiveSelectorFlavorForLoadedReceipt(
                     QStringLiteral("alexa"), true, true, QStringLiteral("cinematic") ).isEmpty() );

    // Unknown or blank persisted default falls back safely to "classic".
    ASSERT_EQ( std::string("classic"),
               look_assist_lifecycle::effectiveSelectorFlavorForLoadedReceipt(
                   QString(), false, false, QStringLiteral("unknown_profile") ).toStdString() );
    ASSERT_EQ( std::string("classic"),
               look_assist_lifecycle::effectiveSelectorFlavorForLoadedReceipt(
                   QString(), false, false, QString() ).toStdString() );
}

TEST(LookAssistFlavors, DefaultLookProfileUiMenuAndSettingsWiring)
{
    ASSERT_EQ( std::string("LookAssist/DefaultFlavor"),
               std::string( look_assist_lifecycle::kDefaultLookAssistFlavorSettingsKey ) );

    const QString ui = readSource( QStringLiteral("platform/qt/MainWindow.ui") );
    const QString header = readSource( QStringLiteral("platform/qt/MainWindow.h") );
    const QString window = readSource( QStringLiteral("platform/qt/MainWindow.cpp") );

    // Edit panel button sits right beside comboBoxLookAssistFlavor before labelLookAssistFlavorSummary.
    const int comboAt = ui.indexOf( QStringLiteral("name=\"comboBoxLookAssistFlavor\"") );
    const int buttonAt = ui.indexOf( QStringLiteral("name=\"toolButtonLookAssistSetDefault\"") );
    const int summaryAt = ui.indexOf( QStringLiteral("name=\"labelLookAssistFlavorSummary\"") );
    ASSERT_TRUE( comboAt >= 0 && buttonAt > comboAt && summaryAt > buttonAt );

    // Header declares slot, helpers, and persisted state.
    ASSERT_TRUE( header.contains( QStringLiteral("void on_toolButtonLookAssistSetDefault_clicked();") ) );
    ASSERT_TRUE( header.contains( QStringLiteral("void setupDefaultLookAssistFlavorMenu( void );") ) );
    ASSERT_TRUE( header.contains( QStringLiteral("void setDefaultLookAssistFlavor( const QString &rawFlavor );") ) );
    ASSERT_TRUE( header.contains( QStringLiteral("void updateDefaultLookAssistFlavorUi( void );") ) );
    ASSERT_TRUE( header.contains( QStringLiteral("m_defaultLookAssistFlavor") ) );

    // Menu bar offers Default Look Profile radio submenu with all 5 flavors, and persistence uses openAppSettings().
    ASSERT_TRUE( window.contains( QStringLiteral("QMenu *menu = new QMenu( tr( \"Default Look Profile\" ), ui->menuEdit );") ) );
    for( const char *actionName : { "actionDefaultLookFlavorClassic",
                                    "actionDefaultLookFlavorCinematic",
                                    "actionDefaultLookFlavorFilm",
                                    "actionDefaultLookFlavorVision50d",
                                    "actionDefaultLookFlavorAlexa" } )
    {
        ASSERT_TRUE( window.contains( QLatin1String( actionName ) ) );
    }
    ASSERT_TRUE( window.contains( QStringLiteral("kDefaultLookAssistFlavorSettingsKey") ) );
    ASSERT_TRUE( window.contains( QStringLiteral("m_defaultLookAssistFlavor );") ) );
}

TEST(LookAssistFlavors, DefaultLookProfileUntouchedUngradedClipTracksDefaultAcrossClipSwitches)
{
    // Finding #1 (K6): opening an ungraded clip with Look Assist OFF while Film is default, switching away
    // (setReceipt), changing global default to Alexa, and returning must select Alexa, not freeze Film.
    int clipA = 0;
    LookAssistFlavorOutcome outcome;

    // Step 1: clipA opens ungraded with Look Assist OFF under global default "film".
    QString clipAFlavor;
    const QString shownOnFirstOpen = look_assist_lifecycle::effectiveSelectorFlavorForLoadedReceipt(
        clipAFlavor, /*baselineValid=*/false, /*hasEnvOverride=*/false, QStringLiteral("film") );
    ASSERT_EQ( std::string("film"), shownOnFirstOpen.toStdString() );

    // Step 2: user switches away without touching comboBoxLookAssistFlavor -> setReceipt saves outgoing receipt.
    const QString fallbackForSetReceipt = look_assist_lifecycle::flavorToPersistInReceipt(
        clipAFlavor, /*lookAssistEnabled=*/false, /*baselineValid=*/false, /*gradeLanded=*/false, shownOnFirstOpen );
    clipAFlavor = outcome.receiptValue( &clipA, fallbackForSetReceipt );
    ASSERT_TRUE( clipAFlavor.isEmpty() );

    // Step 3: user changes global default to "alexa" and returns to clipA -> clipA tracks the new default.
    const QString shownOnReturn = look_assist_lifecycle::effectiveSelectorFlavorForLoadedReceipt(
        clipAFlavor, /*baselineValid=*/false, /*hasEnvOverride=*/false, QStringLiteral("alexa") );
    ASSERT_EQ( std::string("alexa"), shownOnReturn.toStdString() );

    // Contrast: once the user explicitly picks a flavor (e.g. "classic" or "cinematic"), or Look Assist is enabled
    // / graded / landed, setReceipt persists that clip-specific flavor (while safety fallback still yields "classic").
    ASSERT_EQ( std::string("classic"),
               look_assist_lifecycle::flavorToPersistInReceipt(
                   QStringLiteral("classic"), false, false, false, QStringLiteral("classic") ).toStdString() );
    ASSERT_EQ( std::string("film"),
               look_assist_lifecycle::flavorToPersistInReceipt(
                   QString(), true, false, false, QStringLiteral("film") ).toStdString() );
    ASSERT_EQ( std::string("film"),
               look_assist_lifecycle::flavorToPersistInReceipt(
                   QString(), false, true, false, QStringLiteral("film") ).toStdString() );
    ASSERT_EQ( std::string("film"),
               look_assist_lifecycle::flavorToPersistInReceipt(
                   QString(), false, false, true, QStringLiteral("film") ).toStdString() );
    outcome.landed( &clipA, QStringLiteral("film"), /*safetyFallback=*/true );
    ASSERT_EQ( std::string("classic"),
               outcome.receiptValue(
                   &clipA,
                   look_assist_lifecycle::flavorToPersistInReceipt(
                       QStringLiteral("film"), true, true, false, QStringLiteral("film") ) ).toStdString() );

    // Wiring pin: setReceipt delegates to flavorToPersistInReceipt and Reset Receipt resets lookAssistFlavor.
    const QString window = readSource( QStringLiteral("platform/qt/MainWindow.cpp") );
    const int setReceiptAt = window.indexOf( QStringLiteral("void MainWindow::setReceipt( ReceiptSettings *receipt )") );
    ASSERT_TRUE( setReceiptAt >= 0 );
    const int setReceiptEnd = window.indexOf( QStringLiteral("\n}\n"), setReceiptAt );
    ASSERT_TRUE( setReceiptEnd > setReceiptAt );
    const QString setReceiptBody = window.mid( setReceiptAt, setReceiptEnd - setReceiptAt );
    ASSERT_TRUE( setReceiptBody.contains( QStringLiteral("look_assist_lifecycle::flavorToPersistInReceipt(") ) );
    const int resetAt = window.indexOf( QStringLiteral("void MainWindow::on_actionResetReceipt_triggered()") );
    ASSERT_TRUE( resetAt >= 0 );
    ASSERT_TRUE( window.mid( resetAt, 2000 ).contains(
        QStringLiteral("ACTIVE_RECEIPT->setLookAssistFlavor( receipt->lookAssistFlavor() );") ) );
}

TEST(LookAssistFlavors, DefaultLookProfileExplicitClassicSurvivesSaveAndReopenUnderNonClassicDefault)
{
    // Finding #2 (K6): explicit Classic on an ungraded clip (baselineValid=false) must be serialized to XML so
    // reopening under a non-Classic global default (e.g. "film") preserves Classic, while graded Classic receipts
    // (baselineValid=true) and untouched ungraded clips (empty flavor) remain omitted (byte-identical to master).
    ASSERT_TRUE( look_assist_lifecycle::shouldWriteLookAssistFlavorElement( QStringLiteral("classic"), false ) );
    ASSERT_FALSE( look_assist_lifecycle::shouldWriteLookAssistFlavorElement( QStringLiteral("classic"), true ) );
    ASSERT_FALSE( look_assist_lifecycle::shouldWriteLookAssistFlavorElement( QString(), false ) );
    ASSERT_FALSE( look_assist_lifecycle::shouldWriteLookAssistFlavorElement( QString(), true ) );
    ASSERT_TRUE( look_assist_lifecycle::shouldWriteLookAssistFlavorElement( QStringLiteral("film"), false ) );
    ASSERT_TRUE( look_assist_lifecycle::shouldWriteLookAssistFlavorElement( QStringLiteral("film"), true ) );

    // Round-trip an explicit ungraded Classic receipt through ReceiptLoader and reopen under global default "film".
    QTemporaryDir tempDir;
    ASSERT_TRUE( tempDir.isValid() );
    const QString path = tempDir.filePath( QStringLiteral("explicit-classic-ungraded.marxml") );
    QFile file( path );
    ASSERT_TRUE( file.open( QIODevice::WriteOnly | QIODevice::Text ) );
    QTextStream out( &file );
    out << "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        << "<receipt version=\"4\" mlvapp=\"test\">\n"
        << "  <lookAssistEnabled>0</lookAssistEnabled>\n"
        << "  <lookAssistFlavor>classic</lookAssistFlavor>\n"
        << "  <lookAssistBaselineValid>0</lookAssistBaselineValid>\n"
        << "</receipt>\n";
    file.close();

    ReceiptSettings loaded;
    QString error;
    ASSERT_TRUE( ReceiptLoader::loadFromFile( path, &loaded, &error ) );
    ASSERT_FALSE( loaded.lookAssistEnabled() );
    ASSERT_FALSE( loaded.lookAssistBaselineValid() );
    ASSERT_EQ( std::string("classic"), loaded.lookAssistFlavor().toStdString() );
    LookAssistFlavorSelection sel;
    const QString normalized = lookAssistSelectorValueForReceipt( loaded.lookAssistFlavor(), &sel );
    ASSERT_FALSE( sel.unknownValue );
    ASSERT_EQ( std::string("classic"),
               look_assist_lifecycle::effectiveSelectorFlavorForLoadedReceipt(
                   normalized, loaded.lookAssistBaselineValid(), /*hasEnvOverride=*/false, QStringLiteral("film") ).toStdString() );

    // Wiring pin: writeXmlElementsToFile delegates directly to look_assist_lifecycle::shouldWriteLookAssistFlavorElement.
    const QString window = readSource( QStringLiteral("platform/qt/MainWindow.cpp") );
    const int writeAt = window.indexOf( QStringLiteral("writeTextElement( \"lookAssistFlavor\"") );
    ASSERT_TRUE( writeAt >= 0 );
    const QString guard = window.mid( qMax( 0, writeAt - 260 ), 260 );
    ASSERT_TRUE( guard.contains( QStringLiteral("look_assist_lifecycle::shouldWriteLookAssistFlavorElement(") ) );
    ASSERT_TRUE( guard.contains( QStringLiteral("receipt->lookAssistBaselineValid()") ) );
}

TEST(LookAssistFlavors, DefaultLookProfilePastingLegacyGradedClassicDoesNotFallBackToGlobalDefault)
{
    // Finding #3 (K6): a legacy graded Classic receipt carries lookAssistFlavor="" with baselineValid=true (or
    // gradeLanded=true). Cross-clip paste intentionally drops clip-local baselineValid, so flavorForReceiptCopy
    // resolves that implicit Classic to "classic" rather than letting an ungraded target adopt global default "film".
    const QString copiedFromLegacyBaseline = look_assist_lifecycle::flavorForReceiptCopy(
        QString(), /*sourceBaselineValid=*/true, /*sourceGradeLanded=*/false );
    ASSERT_EQ( std::string("classic"), copiedFromLegacyBaseline.toStdString() );
    ASSERT_EQ( std::string("classic"),
               look_assist_lifecycle::effectiveSelectorFlavorForLoadedReceipt(
                   copiedFromLegacyBaseline, /*baselineValid=*/false, /*hasEnvOverride=*/false, QStringLiteral("film") ).toStdString() );

    const QString copiedFromLegacyLanded = look_assist_lifecycle::flavorForReceiptCopy(
        QString(), /*sourceBaselineValid=*/false, /*sourceGradeLanded=*/true );
    ASSERT_EQ( std::string("classic"), copiedFromLegacyLanded.toStdString() );

    // Explicit non-Classic flavor is preserved; untouched ungraded source remains empty (keeps tracking global default).
    ASSERT_EQ( std::string("alexa"),
               look_assist_lifecycle::flavorForReceiptCopy( QStringLiteral("alexa"), true, true ).toStdString() );
    ASSERT_EQ( std::string("classic"),
               look_assist_lifecycle::flavorForReceiptCopy( QStringLiteral("classic"), false, false ).toStdString() );
    ASSERT_TRUE( look_assist_lifecycle::flavorForReceiptCopy( QString(), false, false ).isEmpty() );

    // Wiring pin: replaceReceipt resolves source flavor through flavorForReceiptCopy, in the step that takes the pasted look.
    const QString window = readSource( QStringLiteral("platform/qt/MainWindow.cpp") );
    const int replaceAt = window.indexOf( QStringLiteral("void MainWindow::replaceReceipt(") );
    const int replaceEnd = window.indexOf( QStringLiteral("bool MainWindow::addClipToExportQueue("), replaceAt );
    ASSERT_TRUE( replaceAt > 0 && replaceEnd > replaceAt );
    const QString replaceBody = window.mid( replaceAt, replaceEnd - replaceAt );
    ASSERT_TRUE( replaceBody.contains( QStringLiteral("kept_grade::takePastedLook( receiptTarget, receiptSource, m_lookAssistApplied );") ) );
    ASSERT_TRUE( readSource( QStringLiteral("platform/qt/KeptGradeSteps.h") ).contains(
        QStringLiteral("target->setLookAssistFlavor( look_assist_lifecycle::flavorForReceiptCopy(") ) );
}

TEST(LookAssistFlavors, DefaultLookProfileSyncsComboImmediatelyForUntouchedOpenClip)
{
    // Pass 2 Finding #1 (K6): changing global Default Look Profile while an untouched ungraded clip with
    // Look Assist OFF is open syncs comboBoxLookAssistFlavor immediately (under QSignalBlocker) so enabling
    // Look Assist right away grades with the new default.
    ASSERT_TRUE( look_assist_lifecycle::shouldSyncComboToNewDefaultFlavor(
        QString(), /*lookAssistEnabled=*/false, /*baselineValid=*/false, /*gradeLanded=*/false, /*hasEnvOverride=*/false ) );
    ASSERT_TRUE( look_assist_lifecycle::shouldSyncComboToNewDefaultFlavor(
        QStringLiteral("   "), false, false, false, false ) );

    // Do NOT overwrite the combo if the clip has an explicit flavor, Look Assist is ON, already graded, or env wins.
    ASSERT_FALSE( look_assist_lifecycle::shouldSyncComboToNewDefaultFlavor(
        QStringLiteral("classic"), false, false, false, false ) );
    ASSERT_FALSE( look_assist_lifecycle::shouldSyncComboToNewDefaultFlavor(
        QStringLiteral("film"), false, false, false, false ) );
    ASSERT_FALSE( look_assist_lifecycle::shouldSyncComboToNewDefaultFlavor(
        QString(), /*lookAssistEnabled=*/true, false, false, false ) );
    ASSERT_FALSE( look_assist_lifecycle::shouldSyncComboToNewDefaultFlavor(
        QString(), false, /*baselineValid=*/true, false, false ) );
    ASSERT_FALSE( look_assist_lifecycle::shouldSyncComboToNewDefaultFlavor(
        QString(), false, false, /*gradeLanded=*/true, false ) );
    ASSERT_FALSE( look_assist_lifecycle::shouldSyncComboToNewDefaultFlavor(
        QString(), false, false, false, /*hasEnvOverride=*/true ) );

    // Wiring pin: setDefaultLookAssistFlavor checks shouldSyncComboToNewDefaultFlavor and updates combo under QSignalBlocker.
    const QString window = readSource( QStringLiteral("platform/qt/MainWindow.cpp") );
    const int at = window.indexOf( QStringLiteral("void MainWindow::setDefaultLookAssistFlavor(") );
    ASSERT_TRUE( at >= 0 );
    const int end = window.indexOf( QStringLiteral("\n}\n"), at );
    ASSERT_TRUE( end > at );
    const QString body = window.mid( at, end - at );
    ASSERT_TRUE( body.contains( QStringLiteral("look_assist_lifecycle::shouldSyncComboToNewDefaultFlavor(") ) );
    ASSERT_TRUE( body.contains( QStringLiteral("QSignalBlocker comboBlocker( ui->comboBoxLookAssistFlavor );") ) );
    ASSERT_TRUE( body.contains( QStringLiteral("ui->comboBoxLookAssistFlavor->setCurrentIndex( idx );") ) );
    ASSERT_TRUE( body.contains( QStringLiteral("lookassist_ui::summarySubtitleForFlavorId( m_defaultLookAssistFlavor )") ) );
    ASSERT_TRUE( body.contains( QStringLiteral("updateDefaultLookAssistFlavorUi();") ) );
}

TEST(LookAssistFlavors, DefaultLookProfileExplicitReselectionPinsInheritedFlavor)
{
    // Pass 2 Finding #2 (K6): explicitly re-picking the already-displayed inherited default flavor in
    // comboBoxLookAssistFlavor fires QComboBox::activated (not currentIndexChanged) and pins that flavor
    // to the clip so subsequent global default changes no longer move it.
    ASSERT_EQ( std::string("film"),
               look_assist_lifecycle::flavorAfterUserActivation( QString(), QStringLiteral("film") ).toStdString() );
    ASSERT_EQ( std::string("classic"),
               look_assist_lifecycle::flavorAfterUserActivation( QStringLiteral("   "), QStringLiteral("classic") ).toStdString() );
    // Already-pinned clips keep their existing value (changes go through currentIndexChanged).
    ASSERT_EQ( std::string("alexa"),
               look_assist_lifecycle::flavorAfterUserActivation( QStringLiteral("alexa"), QStringLiteral("film") ).toStdString() );

    // Once pinned via activated, changing global default to "alexa" does NOT resync the open clip's combo.
    const QString pinned = look_assist_lifecycle::flavorAfterUserActivation( QString(), QStringLiteral("film") );
    ASSERT_FALSE( look_assist_lifecycle::shouldSyncComboToNewDefaultFlavor( pinned, false, false, false, false ) );

    // Wiring pin: MainWindow declares and implements on_comboBoxLookAssistFlavor_activated with ownership guard
    // and reads itemData(index) directly (never currentLookAssistFlavor(), which would pin an env override).
    const QString header = readSource( QStringLiteral("platform/qt/MainWindow.h") );
    const QString window = readSource( QStringLiteral("platform/qt/MainWindow.cpp") );
    ASSERT_TRUE( header.contains( QStringLiteral("void on_comboBoxLookAssistFlavor_activated(int index);") ) );
    const int at = window.indexOf( QStringLiteral("void MainWindow::on_comboBoxLookAssistFlavor_activated(") );
    ASSERT_TRUE( at >= 0 );
    const int end = window.indexOf( QStringLiteral("\n}\n"), at );
    ASSERT_TRUE( end > at );
    const QString body = window.mid( at, end - at );
    ASSERT_TRUE( body.contains( QStringLiteral("receiptOwnedByLoadedClip( \"look-assist-flavor\" )") ) );
    ASSERT_TRUE( body.contains( QStringLiteral("ui->comboBoxLookAssistFlavor->itemData( index ).toString()") ) );
    ASSERT_TRUE( body.contains( QStringLiteral("look_assist_lifecycle::normalizeDefaultLookAssistFlavor(") ) );
    ASSERT_TRUE( body.contains( QStringLiteral("look_assist_lifecycle::flavorAfterUserActivation(") ) );
    ASSERT_TRUE( body.contains( QStringLiteral("ACTIVE_RECEIPT->setLookAssistFlavor(") ) );
    ASSERT_FALSE( body.contains( QStringLiteral("currentLookAssistFlavor()") ) );

    // Pass 4 (K6): on_comboBoxLookAssistFlavor_currentIndexChanged also pins the combo's itemData directly
    // (never currentLookAssistFlavor()), so selecting a different item while MLVAPP_LOOK_ASSIST_FLAVOR is set
    // does not stamp the env override onto the clip's receipt before activated() runs.
    const int changedAt = window.indexOf( QStringLiteral("void MainWindow::on_comboBoxLookAssistFlavor_currentIndexChanged(") );
    ASSERT_TRUE( changedAt >= 0 );
    const int changedEnd = window.indexOf( QStringLiteral("\n}\n"), changedAt );
    ASSERT_TRUE( changedEnd > changedAt );
    const QString changedBody = window.mid( changedAt, changedEnd - changedAt );
    ASSERT_TRUE( changedBody.contains( QStringLiteral("ui->comboBoxLookAssistFlavor->itemData(") ) );
    ASSERT_TRUE( changedBody.contains( QStringLiteral("look_assist_lifecycle::normalizeDefaultLookAssistFlavor(") ) );
    ASSERT_FALSE( changedBody.contains( QStringLiteral("currentLookAssistFlavor()") ) );

    // Pass 3 Finding #1 (K6): when Look Assist is OFF, setReceipt preserves an already-explicit receipt flavor
    // verbatim even when selectedFlavorName differs (e.g. MLVAPP_LOOK_ASSIST_FLAVOR env override is active).
    ASSERT_EQ( std::string("film"),
               look_assist_lifecycle::flavorToPersistInReceipt(
                   QStringLiteral("film"), /*lookAssistEnabled=*/false, /*baselineValid=*/false, /*gradeLanded=*/false,
                   QStringLiteral("alexa") ).toStdString() );
    ASSERT_EQ( std::string("classic"),
               look_assist_lifecycle::flavorToPersistInReceipt(
                   QStringLiteral("  Classic "), /*lookAssistEnabled=*/false, /*baselineValid=*/false, /*gradeLanded=*/false,
                   QStringLiteral("cinematic") ).toStdString() );
    // Untouched ungraded clip with Look Assist OFF still stays empty even when env override supplies a selected flavor.
    ASSERT_TRUE( look_assist_lifecycle::flavorToPersistInReceipt(
                     QString(), /*lookAssistEnabled=*/false, /*baselineValid=*/false, /*gradeLanded=*/false,
                     QStringLiteral("alexa") ).isEmpty() );
}

TEST(LookAssistFlavors, BacklitIndoorM12_1253FlavorSeparationDeltas)
{
    // M12-1253 (backlit indoor Shade, Dual-ISO +300 exposure lift, base shadows >= 44, highlights <= -40):
    // 1. Alexa anchors Shade shadows (-24) and lowers contrast (-38) so it separates cleanly from Classic in dark indoor rooms.
    // 2. Vision50d opens Shade shadows (+8 vs Cinematic -55) and highlights (+24 vs Cinematic -15) with rich vibrance (+34)
    //    so it separates cleanly from both Cinematic and Classic.
    LookAssistStats dualIsoRaw;
    dualIsoRaw.median = 2.0;
    dualIsoRaw.p05 = 1.0;
    dualIsoRaw.p95 = 10.0;
    dualIsoRaw.p99 = 96.0;
    dualIsoRaw.dynamicRange = 9.0;
    dualIsoRaw.midtoneFraction = 0.05;
    dualIsoRaw.sceneRecoveryStops = 3.0;
    dualIsoRaw.hasSceneEv100 = true;
    dualIsoRaw.sceneEv100 = 8.5;

    LookAssistStats backlitDisplay;
    backlitDisplay.median = 2.0;
    backlitDisplay.p05 = 1.0;
    backlitDisplay.p95 = 10.0;
    backlitDisplay.p99 = 96.0;
    backlitDisplay.aboveVideoWhite = 0.0;

    const LookAssistPreset pClassic =
        presetForLookAssistScene( LookAssistScene::Shade, dualIsoRaw, nullptr, &backlitDisplay, LookAssistFlavor::Classic );
    const LookAssistPreset pCinematic =
        presetForLookAssistScene( LookAssistScene::Shade, dualIsoRaw, nullptr, &backlitDisplay, LookAssistFlavor::Cinematic );
    const LookAssistPreset pVision50d =
        presetForLookAssistScene( LookAssistScene::Shade, dualIsoRaw, nullptr, &backlitDisplay, LookAssistFlavor::Vision50d );
    const LookAssistPreset pAlexa =
        presetForLookAssistScene( LookAssistScene::Shade, dualIsoRaw, nullptr, &backlitDisplay, LookAssistFlavor::Alexa );

    ASSERT_EQ( 300, pClassic.exposure );
    ASSERT_TRUE( pClassic.shadows >= 44 );
    ASSERT_TRUE( pClassic.highlights <= -40 );

    // Classic vs Alexa: Alexa pulls shadows down by at least 24 and contrast by at least 35 below Classic's backlit lift.
    ASSERT_TRUE( pClassic.shadows - pAlexa.shadows >= 24 );
    ASSERT_TRUE( pClassic.contrast - pAlexa.contrast >= 35 );

    // Cinematic vs Vision50d: Vision50d opens shadows >= +60 and highlights >= +35 over Cinematic, with richer vibrance.
    ASSERT_TRUE( pVision50d.shadows - pCinematic.shadows >= 60 );
    ASSERT_TRUE( pVision50d.highlights - pCinematic.highlights >= 35 );
    ASSERT_TRUE( pCinematic.contrast - pVision50d.contrast >= 14 );
    ASSERT_TRUE( pVision50d.vibrance - pCinematic.vibrance >= 25 );
}
