// LOOK-ASSIST-FLAVOR-DISTINCT-1: the Look Assist flavors must stay visibly distinct from each other.
//
// Every flavor is rendered through the real processing engine (the tracked tiny fixture's receipt-applied processing
// object, so the app's own profile, gamut and tonemapping) over four synthetic, scene-linear test scenes:
//   daylight       a 24-patch colour chart and a grey ramp under full light             (BrightSun preset rows)
//   low key        the chart at 1/8 of the light, a near-black field and two lamps     (Night preset rows)
//   skin           eight skin tones from deep to fair, large, plus the chart           (Shade preset rows)
//   high contrast  the chart in shadow (x0.2) beside the chart in sun (x3) and a ramp  (ArtificialLights preset rows)
// Each flavor gets exactly the sliders the app gives it (presetForLookAssistScene: Classic's analysis preset with the
// flavor's deltas laid over) and its gradation curve, pushed the way the GUI pushes them. White balance and exposure are
// the same for every flavor, as in the app.
//
// For every pair of flavors and every scene the test measures the per-pixel CIEDE2000 colour difference (sRGB D65 ->
// CIELAB) and pins:  mean dE00 >= kMinMeanDeltaE00  in EVERY scene. The usual tolerance bands read dE00 < 1 as not
// perceptible, 1-2 as visible on close inspection, 2-3.5 as visible at a glance and 3.5-5 as a clear difference. A look a
// user picks from a list must be a clear difference, not merely a visible one: kMinMeanDeltaE00 is 3.5, the bottom of
// that band, as a WHOLE-FRAME mean (every pixel, the near-black ones included), so no scene can show two flavors a viewer
// would call the same grade. The low-key scene binds: most of its pixels are dark, where every grade differs least.
// A second pin keeps that from hiding a weak look: over the SUBJECT pixels alone (chart, skin, ramp, lamps: every region
// but the flat background field) the mean must be >= kMinSubjectDeltaE00, 4.0 -- the top of "visible at a glance" plus
// half a unit, where the eye actually looks. The p95 is reported, not pinned: a whole-picture look moves every pixel a
// little, so a tail floor would reward a look that wrecks a few patches over one that changes the whole frame.
//
// The report (DISTINCT lines on stderr; with MLVAPP_FLAVOR_DISTINCT_OUT=<file> also a markdown matrix) carries the
// matrix and, per flavor and scene, the tone curve (L* at the ramp's p05 / p50 / p95), the mean chroma C*ab over the
// chart, the skin hue, the foliage hue and the neutral patches' a* / b* lean.
#include "../common/frame_compare.h"
#include "../common/minitest.h"
#include "../common/repo_paths.h"
#include "look_assist_gradation_curve.h"
#include "mlv_pipeline_fixture.h"

#include "../../platform/qt/GpuPreviewProcessing.h"
#include "../../src/batch/LookAssistAnalysis.h"
#include "../../src/mlv_include.h"

#include <QFile>
#include <QRegularExpression>
#include <QString>
#include <QStringList>
#include <QTextStream>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <random>
#include <string>
#include <vector>

using namespace lookassist;

namespace
{

const double kMinMeanDeltaE00 = 3.5;
const double kMinSubjectDeltaE00 = 4.0;

// ---- colour science: sRGB (D65) <-> XYZ <-> CIELAB, CIEDE2000 ----
double srgbToLinear( double v )
{
    return v <= 0.04045 ? v / 12.92 : std::pow( ( v + 0.055 ) / 1.055, 2.4 );
}

double linearToSrgb( double v )
{
    v = std::max( 0.0, v );
    return v <= 0.0031308 ? 12.92 * v : 1.055 * std::pow( v, 1.0 / 2.4 ) - 0.055;
}

struct Lab { double L = 0.0, a = 0.0, b = 0.0; };

void linearSrgbToXyz( const double rgb[3], double xyz[3] )
{
    xyz[0] = 0.4124564 * rgb[0] + 0.3575761 * rgb[1] + 0.1804375 * rgb[2];
    xyz[1] = 0.2126729 * rgb[0] + 0.7151522 * rgb[1] + 0.0721750 * rgb[2];
    xyz[2] = 0.0193339 * rgb[0] + 0.1191920 * rgb[1] + 0.9503041 * rgb[2];
}

Lab srgb16ToLab( const uint16_t *px )
{
    const double rgb[3] = { srgbToLinear( px[0] / 65535.0 ), srgbToLinear( px[1] / 65535.0 ), srgbToLinear( px[2] / 65535.0 ) };
    double xyz[3];
    linearSrgbToXyz( rgb, xyz );
    const double white[3] = { 0.95047, 1.0, 1.08883 };
    auto f = []( double t ) { return t > 216.0 / 24389.0 ? std::cbrt( t ) : ( 24389.0 / 27.0 * t + 16.0 ) / 116.0; };
    const double fx = f( xyz[0] / white[0] ), fy = f( xyz[1] / white[1] ), fz = f( xyz[2] / white[2] );
    Lab lab;
    lab.L = 116.0 * fy - 16.0;
    lab.a = 500.0 * ( fx - fy );
    lab.b = 200.0 * ( fy - fz );
    return lab;
}

// Sharma, Wu, Dalal (2005), kL = kC = kH = 1.
double deltaE2000( const Lab &p, const Lab &q )
{
    const double kPi = 3.14159265358979323846;
    const double deg = kPi / 180.0;
    const double c1 = std::hypot( p.a, p.b ), c2 = std::hypot( q.a, q.b );
    const double cMean = 0.5 * ( c1 + c2 );
    const double c7 = std::pow( cMean, 7.0 );
    const double g = 0.5 * ( 1.0 - std::sqrt( c7 / ( c7 + std::pow( 25.0, 7.0 ) ) ) );
    const double a1 = ( 1.0 + g ) * p.a, a2 = ( 1.0 + g ) * q.a;
    const double cp1 = std::hypot( a1, p.b ), cp2 = std::hypot( a2, q.b );
    auto hueOf = [&]( double b, double a ) {
        if( a == 0.0 && b == 0.0 ) return 0.0;
        double h = std::atan2( b, a ) / deg;
        return h < 0.0 ? h + 360.0 : h;
    };
    const double h1 = hueOf( p.b, a1 ), h2 = hueOf( q.b, a2 );
    const double dL = q.L - p.L;
    const double dC = cp2 - cp1;
    double dh = 0.0;
    if( cp1 * cp2 != 0.0 )
    {
        dh = h2 - h1;
        if( dh > 180.0 ) dh -= 360.0;
        else if( dh < -180.0 ) dh += 360.0;
    }
    const double dH = 2.0 * std::sqrt( cp1 * cp2 ) * std::sin( dh * deg / 2.0 );
    const double lMean = 0.5 * ( p.L + q.L );
    const double cpMean = 0.5 * ( cp1 + cp2 );
    double hMean = h1 + h2;
    if( cp1 * cp2 != 0.0 )
    {
        if( std::fabs( h1 - h2 ) > 180.0 ) hMean = ( h1 + h2 < 360.0 ) ? ( h1 + h2 + 360.0 ) / 2.0 : ( h1 + h2 - 360.0 ) / 2.0;
        else hMean = ( h1 + h2 ) / 2.0;
    }
    const double t = 1.0 - 0.17 * std::cos( ( hMean - 30.0 ) * deg ) + 0.24 * std::cos( 2.0 * hMean * deg )
                   + 0.32 * std::cos( ( 3.0 * hMean + 6.0 ) * deg ) - 0.20 * std::cos( ( 4.0 * hMean - 63.0 ) * deg );
    const double dTheta = 30.0 * std::exp( -std::pow( ( hMean - 275.0 ) / 25.0, 2.0 ) );
    const double cp7 = std::pow( cpMean, 7.0 );
    const double rc = 2.0 * std::sqrt( cp7 / ( cp7 + std::pow( 25.0, 7.0 ) ) );
    const double sl = 1.0 + 0.015 * std::pow( lMean - 50.0, 2.0 ) / std::sqrt( 20.0 + std::pow( lMean - 50.0, 2.0 ) );
    const double sc = 1.0 + 0.045 * cpMean;
    const double sh = 1.0 + 0.015 * cpMean * t;
    const double rt = -std::sin( 2.0 * dTheta * deg ) * rc;
    const double tl = dL / sl, tc = dC / sc, th = dH / sh;
    return std::sqrt( tl * tl + tc * tc + th * th + rt * tc * th );
}

// ---- the synthetic scenes (scene-linear sRGB, then XYZ: the processing object's camera matrix is set to identity,
// so its "camera" space is XYZ and its own Rec.709 output conversion applies) ----
const int kPatch = 24;

// ColorChecker Classic, sRGB 8-bit (the commonly published D65 values).
const int kChart[24][3] = {
    { 115, 82, 68 }, { 194, 150, 130 }, { 98, 122, 157 }, { 87, 108, 67 }, { 133, 128, 177 }, { 103, 189, 170 },
    { 214, 126, 44 }, { 80, 91, 166 }, { 193, 90, 99 }, { 94, 60, 108 }, { 157, 188, 64 }, { 224, 163, 46 },
    { 56, 61, 150 }, { 70, 148, 73 }, { 175, 54, 60 }, { 231, 199, 31 }, { 187, 86, 149 }, { 8, 133, 161 },
    { 243, 243, 242 }, { 200, 200, 200 }, { 160, 160, 160 }, { 122, 122, 121 }, { 85, 85, 85 }, { 52, 52, 52 },
};
const int kFoliagePatch = 3;      // foliage
const int kYellowGreenPatch = 10; // yellow green
const int kGreyPatches[] = { 19, 20, 21, 22 };

// Eight skin tones, deep to fair (sRGB 8-bit; spread around the chart's dark and light skin patches).
const int kSkin[8][3] = {
    { 82, 55, 42 }, { 115, 82, 68 }, { 141, 98, 76 }, { 168, 117, 92 },
    { 189, 135, 108 }, { 194, 150, 130 }, { 222, 171, 146 }, { 236, 196, 176 },
};

enum class Region { Background, Chart, Skin, Ramp, Lamp };

struct Scene
{
    const char *name = "";
    LookAssistScene preset = LookAssistScene::Shade;
    int width = 0, height = 0;
    std::vector<double> linear;      // 3 per pixel, scene-linear sRGB (1.0 = diffuse white under the key light)
    std::vector<Region> region;
    std::vector<int> patch;          // the chart / skin index of the pixel, -1 elsewhere
};

void fill( Scene *s, int x0, int y0, int w, int h, const double rgb[3], Region r, int patch )
{
    for( int y = y0; y < y0 + h; ++y )
        for( int x = x0; x < x0 + w; ++x )
        {
            const size_t i = static_cast<size_t>( y ) * s->width + x;
            for( int c = 0; c < 3; ++c ) s->linear[i * 3 + c] = rgb[c];
            s->region[i] = r;
            s->patch[i] = patch;
        }
}

void beginScene( Scene *s, int width, int height, double background )
{
    s->width = width;
    s->height = height;
    s->linear.assign( static_cast<size_t>( width ) * height * 3, background );
    s->region.assign( static_cast<size_t>( width ) * height, Region::Background );
    s->patch.assign( static_cast<size_t>( width ) * height, -1 );
}

void chart( Scene *s, int x0, int y0, double light )
{
    for( int i = 0; i < 24; ++i )
    {
        double rgb[3];
        for( int c = 0; c < 3; ++c ) rgb[c] = srgbToLinear( kChart[i][c] / 255.0 ) * light;
        fill( s, x0 + ( i % 6 ) * kPatch, y0 + ( i / 6 ) * kPatch, kPatch, kPatch, rgb, Region::Chart, i );
    }
}

void skinRow( Scene *s, int x0, int y0, int size, double light )
{
    for( int i = 0; i < 8; ++i )
    {
        double rgb[3];
        for( int c = 0; c < 3; ++c ) rgb[c] = srgbToLinear( kSkin[i][c] / 255.0 ) * light;
        fill( s, x0 + ( i % 4 ) * size, y0 + ( i / 4 ) * size, size, size, rgb, Region::Skin, i );
    }
}

void ramp( Scene *s, int x0, int y0, int w, int h, double top )
{
    // 48 steps, even in stops over the eight stops from top/256 to top: a tone curve read straight off the picture.
    const int steps = 48;
    for( int i = 0; i < steps; ++i )
    {
        const double v = top * std::pow( 2.0, -8.0 + 8.0 * i / ( steps - 1 ) );
        const double rgb[3] = { v, v, v };
        const int xa = x0 + i * w / steps, xb = x0 + ( i + 1 ) * w / steps;
        fill( s, xa, y0, xb - xa, h, rgb, Region::Ramp, i );
    }
}

std::vector<Scene> scenes()
{
    std::vector<Scene> out;
    {
        Scene s; s.name = "daylight"; s.preset = LookAssistScene::BrightSun;
        beginScene( &s, 10 * kPatch, 4 * kPatch + kPatch, 0.20 );
        chart( &s, 0, 0, 1.0 );
        skinRow( &s, 6 * kPatch, 0, kPatch, 1.0 );
        ramp( &s, 0, 4 * kPatch, 10 * kPatch, kPatch, 1.6 );
        out.push_back( s );
    }
    {
        Scene s; s.name = "low key"; s.preset = LookAssistScene::Night;
        beginScene( &s, 6 * kPatch + 2 * kPatch, 4 * kPatch + kPatch, 0.004 );
        chart( &s, 0, 0, 0.125 );
        const double lamp[3] = { 2.6, 1.9, 1.1 };
        fill( &s, 6 * kPatch + 8, 8, 16, 16, lamp, Region::Lamp, -1 );
        fill( &s, 7 * kPatch + 4, 2 * kPatch + 8, 12, 12, lamp, Region::Lamp, -1 );
        ramp( &s, 0, 4 * kPatch, 8 * kPatch, kPatch, 0.5 );
        out.push_back( s );
    }
    {
        Scene s; s.name = "skin"; s.preset = LookAssistScene::Shade;
        beginScene( &s, 6 * kPatch + 4 * 2 * kPatch, 4 * kPatch + kPatch, 0.18 );
        chart( &s, 0, 0, 0.8 );
        skinRow( &s, 6 * kPatch, 0, 2 * kPatch, 0.8 );
        ramp( &s, 0, 4 * kPatch, 6 * kPatch + 8 * kPatch, kPatch, 1.2 );
        out.push_back( s );
    }
    {
        Scene s; s.name = "high contrast"; s.preset = LookAssistScene::ArtificialLights;
        beginScene( &s, 12 * kPatch, 4 * kPatch + kPatch, 0.03 );
        chart( &s, 0, 0, 0.2 );
        chart( &s, 6 * kPatch, 0, 3.0 );
        ramp( &s, 0, 4 * kPatch, 12 * kPatch, kPatch, 6.0 );
        out.push_back( s );
    }
    return out;
}

// ---- rendering ----
struct Render
{
    std::vector<uint16_t> rgb;
    std::vector<Lab> lab;
};

struct Engine
{
    MlvPipelineFixture fixture;
    double gain[3] = { 1.0, 1.0, 1.0 };   // per-channel input gains that make Classic's grey neutral
    double exposure = 0.0;                // stops: Classic's mid grey at L* ~ 50 in the daylight scene
    bool ok = false;

    bool open()
    {
        QString error;
        if( !fixture.openClipFile( repo_file_path( QStringLiteral("tests/fixtures/clips/tiny_dual_iso.mlv") ), &error ) )
            return false;
        if( !fixture.applyReceipt( &error ) ) return false;
        double identity[9] = { 1, 0, 0, 0, 1, 0, 0, 0, 1 };
        processingSetCamMatrix( fixture.processing(), identity, identity );
        // The receipt sets the clip's own black and white level; the synthetic input is already scene-linear 16-bit,
        // so the levels stage must be (close to) identity or every patch below the clip's black renders black.
        processingSetBlackAndWhiteLevel( fixture.processing(), 0.0f, 65535, 16 );
        ok = true;
        return true;
    }

    Render render( const Scene &s, const LookAssistPreset &p, const QString &curve )
    {
        processingObject_t *proc = fixture.processing();
        // The app's slider handlers (MainWindow.cpp on_horizontalSlider*_valueChanged), as look_assist_flavor_run.h.
        processingSetExposureStops( proc, exposure );
        processingSetSimpleContrast( proc, p.contrast / 100.0 );
        processingSetPivot( proc, p.pivot / 100.0 );
        processingSetVibrance( proc, std::pow( ( p.vibrance + 100 ) / 200.0 * 2.0, std::log( 3.6 ) / std::log( 2.0 ) ) );
        processingSetShadows( proc, p.shadows * 1.5 / 100.0 );
        processingSetHighlights( proc, p.highlights * 1.5 / 100.0 );
        if( curve.isEmpty() )
            for( int ch = 0; ch < 4; ++ch ) processingSetGCurve( proc, 0, nullptr, nullptr, static_cast<uint8_t>( ch ) );
        else
            lookAssistTestApplyGradationCurve( proc, curve );

        const size_t n = static_cast<size_t>( s.width ) * s.height;
        std::vector<uint16_t> input( n * 3 );
        for( size_t i = 0; i < n; ++i )
        {
            double lin[3], xyz[3];
            // The neutralising gains act in linear RGB, before XYZ: a diagonal on XYZ is coupled through the output
            // matrix's negative terms and drives the cast the wrong way.
            for( int c = 0; c < 3; ++c ) lin[c] = s.linear[i * 3 + c] * gain[c];
            linearSrgbToXyz( lin, xyz );
            for( int c = 0; c < 3; ++c )
            {
                // Diffuse white at a quarter of the 16-bit range: three stops of headroom over the key light (the high
                // contrast scene's sun side and the lamps clip, as they would in camera).
                const double v = xyz[c] * 16383.0;
                input[i * 3 + c] = static_cast<uint16_t>( std::clamp( v, 0.0, 65535.0 ) );
            }
        }
        Render out;
        out.rgb.assign( n * 3, 0 );
        applyProcessingObject( proc, s.width, s.height, input.data(), out.rgb.data(), 1, 1, 0 );
        out.lab.resize( n );
        for( size_t i = 0; i < n; ++i ) out.lab[i] = srgb16ToLab( &out.rgb[i * 3] );
        return out;
    }
};

LookAssistStats statsFor( LookAssistScene scene )
{
    // A plain, neutral, well-exposed thumbnail for the scene: the preset's tone sliders, not its rescue branches.
    LookAssistStats st;
    const bool night = scene == LookAssistScene::Night;
    st.median = night ? 40.0 : 110.0;
    st.p05 = night ? 8.0 : 30.0;
    st.p95 = night ? 150.0 : 210.0;
    st.p99 = night ? 200.0 : 235.0;
    st.dynamicRange = st.p95 - st.p05;
    st.midtoneFraction = night ? 0.35 : 0.8;
    st.medianR = st.medianG = st.medianB = st.median;
    st.balanceR = st.balanceG = st.balanceB = st.median;
    st.balanceSamples = 4000;
    st.visibleMeanR = st.visibleMeanG = st.visibleMeanB = st.median;
    st.visibleSamples = 4000;
    return st;
}

// The sliders and the curve the app gives `flavor` in `scene`.
LookAssistPreset presetFor( LookAssistScene scene, LookAssistFlavor flavor )
{
    const LookAssistStats st = statsFor( scene );
    return presetForLookAssistScene( scene, st, nullptr, nullptr, flavor );
}

double meanOver( const Scene &s, const Render &r, Region region, int c )
{
    double sum = 0.0; int count = 0;
    for( size_t i = 0; i < s.region.size(); ++i )
        if( s.region[i] == region ) { sum += c == 0 ? r.lab[i].L : c == 1 ? r.lab[i].a : r.lab[i].b; ++count; }
    return count ? sum / count : 0.0;
}

// Calibrate once on Classic's BrightSun preset (the daylight scene's row): per-channel input gains so the chart's grey patches render neutral, and an
// exposure so the middle grey (patch 21, sRGB 122) lands at L* 50 in the daylight scene.
bool calibrate( Engine *e )
{
    const std::vector<Scene> all = scenes();
    const Scene &day = all[0];
    const LookAssistPreset classic = presetFor( day.preset, LookAssistFlavor::Classic );
    auto patchMeanRgb = [&]( const Render &r, int patch, double out[3] ) {
        double sum[3] = { 0, 0, 0 }; int count = 0;
        for( size_t i = 0; i < day.patch.size(); ++i )
            if( day.region[i] == Region::Chart && day.patch[i] == patch )
            {
                for( int c = 0; c < 3; ++c ) sum[c] += srgbToLinear( r.rgb[i * 3 + c] / 65535.0 );
                ++count;
            }
        for( int c = 0; c < 3; ++c ) out[c] = count ? sum[c] / count : 0.0;
    };
    for( int iteration = 0; iteration < 12; ++iteration )
    {
        const Render r = e->render( day, classic, QString() );
        double rgb[3];
        patchMeanRgb( r, 21, rgb );
        const double grey = ( rgb[0] + rgb[1] + rgb[2] ) / 3.0;
        // Neutralise in the output's linear RGB through the XYZ input (small corrections: a diagonal on XYZ is enough).
        const double ratio[3] = { grey / std::max( rgb[0], 1e-6 ), grey / std::max( rgb[1], 1e-6 ), grey / std::max( rgb[2], 1e-6 ) };
        e->gain[0] *= std::pow( ratio[0], 0.6 );
        e->gain[1] *= std::pow( ratio[1], 0.6 );
        e->gain[2] *= std::pow( ratio[2], 0.6 );
        const double target = srgbToLinear( 0.4663 );   // L* 50
        e->exposure += 0.8 * std::log2( target / std::max( grey, 1e-6 ) );
    }
    // A black or clipped render would "calibrate" to absurd gains and make every flavor render alike: refuse it.
    const Render r = e->render( day, classic, QString() );
    double rgb[3];
    patchMeanRgb( r, 21, rgb );
    const double grey = ( rgb[0] + rgb[1] + rgb[2] ) / 3.0;
    bool sane = std::fabs( e->exposure ) < 6.0 && std::fabs( grey - srgbToLinear( 0.4663 ) ) < 0.02;
    for( int c = 0; c < 3; ++c ) sane = sane && e->gain[c] > 0.2 && e->gain[c] < 5.0;
    for( int c = 0; c < 3; ++c ) sane = sane && std::fabs( rgb[c] / std::max( grey, 1e-6 ) - 1.0 ) < 0.02;
    {
        size_t at = 0;
        for( size_t i = 0; i < day.patch.size(); ++i )
            if( day.region[i] == Region::Chart && day.patch[i] == 21 ) { at = i; break; }
        const Lab l = srgb16ToLab( &r.rgb[at * 3] );
        std::fprintf( stderr, "DISTINCT calibration patch21 rgb16=%u/%u/%u linear=%.4f/%.4f/%.4f Lab=%.2f/%.2f/%.2f\n",
                      r.rgb[at * 3], r.rgb[at * 3 + 1], r.rgb[at * 3 + 2], rgb[0], rgb[1], rgb[2], l.L, l.a, l.b );
    }
    if( !sane )
        std::fprintf( stderr, "DISTINCT calibration did not converge: grey=%.4f exposure=%.3f gains=%.4f/%.4f/%.4f\n", grey,
                      e->exposure, e->gain[0], e->gain[1], e->gain[2] );
    return sane;
}

QList<LookAssistFlavor> flavorsUnderTest()
{
    return lookAssistFlavors();
}

struct PairStat { double mean = 0.0, subject = 0.0, p95 = 0.0; };

PairStat compare( const Scene &s, const Render &a, const Render &b )
{
    std::vector<double> d( a.lab.size() );
    double sum = 0.0, subjectSum = 0.0;
    int subjectCount = 0;
    for( size_t i = 0; i < a.lab.size(); ++i )
    {
        d[i] = deltaE2000( a.lab[i], b.lab[i] );
        sum += d[i];
        if( s.region[i] != Region::Background ) { subjectSum += d[i]; ++subjectCount; }
    }
    PairStat st;
    st.mean = d.empty() ? 0.0 : sum / d.size();
    st.subject = subjectCount ? subjectSum / subjectCount : 0.0;
    if( !d.empty() )
    {
        const size_t k = static_cast<size_t>( 0.95 * ( d.size() - 1 ) );
        std::nth_element( d.begin(), d.begin() + k, d.end() );
        st.p95 = d[k];
    }
    return st;
}

double hueDeg( double a, double b )
{
    double h = std::atan2( b, a ) * 180.0 / 3.14159265358979323846;
    return h < 0.0 ? h + 360.0 : h;
}

struct Summary
{
    double rampP05 = 0, rampP50 = 0, rampP95 = 0;   // L* of the ramp at its 5th / 50th / 95th step percentile
    double chartChroma = 0;                         // mean C*ab over the chart's chromatic patches
    double skinHue = 0, skinChroma = 0;
    double foliageHue = 0;
    double greyA = 0, greyB = 0;
};

Summary summarize( const Scene &s, const Render &r )
{
    Summary out;
    std::vector<double> rampL;
    double chroma = 0; int chromaN = 0;
    double skinA = 0, skinB = 0; int skinN = 0;
    double folA = 0, folB = 0; int folN = 0;
    double greyA = 0, greyB = 0; int greyN = 0;
    for( size_t i = 0; i < s.region.size(); ++i )
    {
        const Lab &l = r.lab[i];
        if( s.region[i] == Region::Ramp ) rampL.push_back( l.L );
        if( s.region[i] == Region::Chart )
        {
            const int p = s.patch[i];
            if( p < 18 ) { chroma += std::hypot( l.a, l.b ); ++chromaN; }
            if( p == kFoliagePatch || p == kYellowGreenPatch ) { folA += l.a; folB += l.b; ++folN; }
            for( int g : kGreyPatches ) if( p == g ) { greyA += l.a; greyB += l.b; ++greyN; }
            if( p == 0 || p == 1 ) { skinA += l.a; skinB += l.b; ++skinN; }
        }
        if( s.region[i] == Region::Skin ) { skinA += l.a; skinB += l.b; ++skinN; }
    }
    std::sort( rampL.begin(), rampL.end() );
    if( !rampL.empty() )
    {
        out.rampP05 = rampL[static_cast<size_t>( 0.05 * ( rampL.size() - 1 ) )];
        out.rampP50 = rampL[static_cast<size_t>( 0.50 * ( rampL.size() - 1 ) )];
        out.rampP95 = rampL[static_cast<size_t>( 0.95 * ( rampL.size() - 1 ) )];
    }
    out.chartChroma = chromaN ? chroma / chromaN : 0;
    if( skinN ) { out.skinHue = hueDeg( skinA / skinN, skinB / skinN ); out.skinChroma = std::hypot( skinA / skinN, skinB / skinN ); }
    if( folN ) out.foliageHue = hueDeg( folA / folN, folB / folN );
    if( greyN ) { out.greyA = greyA / greyN; out.greyB = greyB / greyN; }
    return out;
}

QString displayName( LookAssistFlavor f )
{
    return lookAssistFlavorName( f );
}

TEST(LookAssistFlavorDistinctness, EveryPairOfFlavorsIsVisiblyDifferentInEveryScene)
{
    Engine engine;
    ASSERT_TRUE( engine.open() );
    ASSERT_TRUE( calibrate( &engine ) );
    std::fprintf( stderr, "DISTINCT calibration gain=%.4f/%.4f/%.4f exposure=%.3f stops\n", engine.gain[0], engine.gain[1],
                  engine.gain[2], engine.exposure );

    const QList<LookAssistFlavor> flavors = flavorsUnderTest();
    ASSERT_TRUE( flavors.size() >= 2 );
    const std::vector<Scene> all = scenes();

    QString md;
    QTextStream mdOut( &md );
    mdOut << "Minimum pinned, for every pair in every scene: whole-frame mean CIEDE2000 >= " << kMinMeanDeltaE00
          << " and subject (non-background) mean >= " << kMinSubjectDeltaE00 << ".\n\n";

    // renders[scene][flavor]
    std::vector<std::vector<Render>> renders( all.size() );
    for( size_t si = 0; si < all.size(); ++si )
    {
        const Scene &s = all[si];
        mdOut << "#### " << s.name << " (preset row " << static_cast<int>( s.preset ) << ")\n\n";
        mdOut << "| flavor | contrast | pivot | shadows | highlights | vibrance | ramp L* p05/p50/p95 | chart C*ab | skin h / C | foliage h | grey a*/b* |\n";
        mdOut << "|---|---|---|---|---|---|---|---|---|---|---|\n";
        for( LookAssistFlavor f : flavors )
        {
            const LookAssistPreset p = presetFor( s.preset, f );
            const QString curve = lookAssistGradationCurveForFlavor( f, s.preset );
            renders[si].push_back( engine.render( s, p, curve ) );
            const Summary sum = summarize( s, renders[si].back() );
            std::fprintf( stderr, "DISTINCT scene=%s flavor=%s sliders c=%d pv=%d sh=%d hi=%d vib=%d ramp=%.1f/%.1f/%.1f chroma=%.2f"
                          " skinHue=%.1f skinC=%.2f foliageHue=%.1f grey=%+.2f/%+.2f\n",
                          s.name, qPrintable( displayName( f ) ), p.contrast, p.pivot, p.shadows, p.highlights, p.vibrance,
                          sum.rampP05, sum.rampP50, sum.rampP95, sum.chartChroma, sum.skinHue, sum.skinChroma,
                          sum.foliageHue, sum.greyA, sum.greyB );
            mdOut << "| " << displayName( f ) << " | " << p.contrast << " | " << p.pivot << " | " << p.shadows << " | "
                  << p.highlights << " | " << p.vibrance << " | "
                  << QString::asprintf( "%.1f / %.1f / %.1f | %.1f | %.1f deg / %.1f | %.1f deg | %+.2f / %+.2f |\n",
                                        sum.rampP05, sum.rampP50, sum.rampP95, sum.chartChroma, sum.skinHue,
                                        sum.skinChroma, sum.foliageHue, sum.greyA, sum.greyB );
        }
        mdOut << "\n";
    }

    // The matrix: per pair, mean / p95 dE00 per scene, and the pair's worst (smallest) mean.
    mdOut << "#### Pairwise CIEDE2000 (whole-frame mean / subject mean / p95 per scene)\n\n| pair |";
    for( const Scene &s : all ) mdOut << " " << s.name << " |";
    mdOut << " min mean |\n|---|";
    for( size_t i = 0; i <= all.size(); ++i ) mdOut << "---|";
    mdOut << "\n";
    double worst = 1e9;
    QString worstPair;
    QStringList failures;
    for( int i = 0; i < flavors.size(); ++i )
        for( int j = i + 1; j < flavors.size(); ++j )
        {
            const QString pair = displayName( flavors[i] ) + QStringLiteral(" vs ") + displayName( flavors[j] );
            mdOut << "| " << pair << " |";
            double pairMin = 1e9;
            for( size_t si = 0; si < all.size(); ++si )
            {
                const PairStat st = compare( all[si], renders[si][i], renders[si][j] );
                std::fprintf( stderr, "DISTINCT pair=%s scene=%s dE00 mean=%.2f subject=%.2f p95=%.2f\n", qPrintable( pair ),
                              all[si].name, st.mean, st.subject, st.p95 );
                mdOut << QString::asprintf( " %.2f / %.2f / %.2f |", st.mean, st.subject, st.p95 );
                pairMin = std::min( pairMin, st.mean );
                if( st.mean < kMinMeanDeltaE00 )
                    failures << QStringLiteral("%1 in %2: mean dE00 %3 < %4").arg( pair ).arg( QLatin1String( all[si].name ) )
                                                                           .arg( st.mean, 0, 'f', 2 ).arg( kMinMeanDeltaE00 );
                if( st.subject < kMinSubjectDeltaE00 )
                    failures << QStringLiteral("%1 in %2: subject mean dE00 %3 < %4").arg( pair )
                                    .arg( QLatin1String( all[si].name ) ).arg( st.subject, 0, 'f', 2 ).arg( kMinSubjectDeltaE00 );
            }
            mdOut << QString::asprintf( " **%.2f** |\n", pairMin );
            if( pairMin < worst ) { worst = pairMin; worstPair = pair; }
        }
    std::fprintf( stderr, "DISTINCT closest pair=%s min mean dE00=%.2f (pinned >= %.1f)\n", qPrintable( worstPair ), worst,
                  kMinMeanDeltaE00 );
    for( const QString &f : failures ) std::fprintf( stderr, "DISTINCT TOO-CLOSE %s\n", qPrintable( f ) );

    const QString outPath = qEnvironmentVariable( "MLVAPP_FLAVOR_DISTINCT_OUT" );
    if( !outPath.isEmpty() )
    {
        QFile file( outPath );
        if( file.open( QIODevice::WriteOnly | QIODevice::Text | QIODevice::Truncate ) ) file.write( md.toUtf8() );
    }
    ASSERT_TRUE( failures.isEmpty() );
}

TEST(LookAssistFlavorDistinctness, FilmAndAlexaExceedRgb8MaeFloorAndAllFiveFlavorsStayGpuSupported)
{
    Engine engine;
    ASSERT_TRUE( engine.open() );
    ASSERT_TRUE( calibrate( &engine ) );

    const QList<LookAssistFlavor> flavors = flavorsUnderTest();
    ASSERT_EQ( 5, static_cast<int>( flavors.size() ) );
    const std::vector<Scene> all = scenes();

    auto meanRgb8AbsDiff = []( const Render &a, const Render &b ) -> double {
        if( a.rgb.empty() || a.rgb.size() != b.rgb.size() ) return 0.0;
        double sum = 0.0;
        for( size_t i = 0; i < a.rgb.size(); ++i )
        {
            const double ca = a.rgb[i] / 257.0;
            const double cb = b.rgb[i] / 257.0;
            sum += std::fabs( ca - cb );
        }
        return sum / static_cast<double>( a.rgb.size() );
    };

    for( const Scene &s : all )
    {
        Render filmRender, alexaRender;
        for( LookAssistFlavor f : flavors )
        {
            const LookAssistPreset p = presetFor( s.preset, f );
            const QString curve = lookAssistGradationCurveForFlavor( f, s.preset );
            const Render r = engine.render( s, p, curve );
            QString rejectReason;
            const bool gpuSupported = gpuPreviewProcessingIsSupported( engine.fixture.processing(), &rejectReason );
            if( !gpuSupported )
                std::fprintf( stderr, "DISTINCT GPU-UNSUPPORTED scene=%s flavor=%s reason=%s\n",
                              s.name, qPrintable( displayName( f ) ), qPrintable( rejectReason ) );
            ASSERT_TRUE( gpuSupported );
            if( f == LookAssistFlavor::Film ) filmRender = r;
            if( f == LookAssistFlavor::Alexa ) alexaRender = r;
        }
        const double mae = meanRgb8AbsDiff( filmRender, alexaRender );
        std::fprintf( stderr, "DISTINCT film_vs_alexa scene=%s rgb8_mae=%.2f (pinned > 3.0)\n", s.name, mae );
        ASSERT_TRUE( mae > 3.0 );
    }
}

TEST(LookAssistFlavorDistinctness, AlexaSceneMatchedPresetsMatchGpuDisplayParityAndKeepMonotonicLuts)
{
    /* Verify both Night (s=0.70) and Shade (s=1.0) polished ARRI Alexa scene-matched presets + alexa-v1 curves:
     * 1. Each scene uses its own flavor delta row (never reusing Night sliders for Shade).
     * 2. All four gradation LUTs (Y, R, G, B) stay non-decreasing across all 65,536 entries.
     * 3. The live GPU display shader matches the production engine (both 16-bit and direct8 routes) within the
     *    engine-anchored parity budget (max abs diff <= 32, <= 0.1% samples above 4 in 16-bit; max abs diff <= 1 in 8-bit). */
    LookAssistPreset classic;
    classic.contrast = 14;
    classic.pivot = 46;
    classic.shadows = 32;
    classic.highlights = -26;
    classic.vibrance = 3;

    const auto applyPresetToProcessing = []( processingObject_t * processing, const LookAssistPreset &preset ) {
        processingSetSimpleContrast( processing, preset.contrast / 100.0 );
        processingSetPivot( processing, preset.pivot / 100.0 );
        processingSetShadows( processing, preset.shadows * 1.5 / 100.0 );
        processingSetHighlights( processing, preset.highlights * 1.5 / 100.0 );
        processingSetVibrance( processing,
                               std::pow( ( preset.vibrance + 100 ) / 200.0 * 2.0, std::log( 3.6 ) / std::log( 2.0 ) ) );
    };

    for( const LookAssistScene scene : { LookAssistScene::Night, LookAssistScene::Shade } )
    {
        LookAssistPreset alexa = classic;
        lookAssistApplyFlavorDeltas( &alexa, scene, LookAssistFlavor::Alexa );
        const LookAssistFlavorDeltas d = lookAssistFlavorDeltasForScene( scene, LookAssistFlavor::Alexa );
        const int expectedContrast = std::clamp( classic.contrast + d.contrast, -100, 100 );
        const int expectedPivot = std::clamp( classic.pivot + d.pivot, 0, 100 );
        const int expectedShadows = std::clamp( classic.shadows + d.shadows, -100, 100 );
        const int expectedHighlights = std::clamp( classic.highlights + d.highlights, -100, 100 );
        const int expectedVibrance = std::clamp( classic.vibrance + d.vibrance, -100, 100 );
        ASSERT_EQ( expectedContrast, alexa.contrast );
        ASSERT_EQ( expectedPivot, alexa.pivot );
        ASSERT_EQ( expectedShadows, alexa.shadows );
        ASSERT_EQ( expectedHighlights, alexa.highlights );
        ASSERT_EQ( expectedVibrance, alexa.vibrance );

        MlvPipelineFixture fixture;
        QString errorMessage;
        ASSERT_TRUE( fixture.openTinyDualIso( &errorMessage ) );
        ASSERT_TRUE( fixture.loadReceipt( QStringLiteral("tests/fixtures/receipts/tiny_dual_iso_hq.marxml"), &errorMessage ) );
        ASSERT_TRUE( fixture.applyReceipt( &errorMessage ) );

        processingObject_t * processing = fixture.processing();
        ASSERT_TRUE( processing != nullptr );
        processing->AgX = 0;
        processingAllowCreativeAdjustments( processing );
        processing->highlight_reconstruction = 0;
        processing->gradient_enable = 0;
        processing->lut_on = 0;
        processing->filter_on = 0;
        processing->exr_mode = 0;
        processing->denoiserStrength = 0;
        processing->rbfDenoiserLuma = 0;
        processing->rbfDenoiserChroma = 0;
        processing->grainStrength = 0;
        processing->ca_desaturate = 0;
        processing->sharpen = 0.0;
        processing->cs_zone.use_cs = 0;
        processing->cs_zone.chroma_blur_radius = 0;
        processing->clarity = 0.0;
        processing->shadows_highlights.shadows = 0.0;
        processing->shadows_highlights.highlights = 0.0;
        processing->vignette_strength = 0;
        processingSetGamut( processing, GAMUT_Rec709 );
        processingSetWhiteBalance( processing, 6250.0, 2.2 );
        applyPresetToProcessing( processing, alexa );

        const QString curve = lookAssistAlexaGradationCurve( scene );
        lookAssistTestApplyGradationCurve( processing, curve );
        int yMoved = 0;
        int rSplit = 0;
        for( int index = 0; index < 65536; ++index )
        {
            if( std::abs( static_cast<int>( processing->gcurve_y[index] ) - index ) > 200 ) ++yMoved;
            if( std::abs( static_cast<int>( processing->gcurve_r[index] )
                          - static_cast<int>( processing->gcurve_g[index] ) ) > 200 )
                ++rSplit;
            if( index > 0 )
            {
                ASSERT_TRUE( processing->gcurve_y[index] >= processing->gcurve_y[index - 1] );
                ASSERT_TRUE( processing->gcurve_r[index] >= processing->gcurve_r[index - 1] );
                ASSERT_TRUE( processing->gcurve_g[index] >= processing->gcurve_g[index - 1] );
                ASSERT_TRUE( processing->gcurve_b[index] >= processing->gcurve_b[index - 1] );
            }
        }
        ASSERT_TRUE( yMoved > 1000 );
        ASSERT_TRUE( rSplit > 10000 );

        const std::vector<uint16_t> primed = fixture.renderFrame16( 0, /*threads=*/1 );
        ASSERT_TRUE( !primed.empty() );

        QString reason;
        ASSERT_TRUE( gpuPreviewProcessingIsSupported( processing, &reason ) );
        GpuPreviewProcessingConfig config = gpuPreviewProcessingBuildConfig( processing, &reason );
        ASSERT_TRUE( config.enabled );
        ASSERT_TRUE( config.applyCreativeCurves );
        ASSERT_TRUE( config.applyInLoopContrast );
        ASSERT_TRUE( config.applyShadowsHighlights );
        ASSERT_TRUE( config.applyVibrance );
        ASSERT_TRUE( gpuPreviewProcessingDisplayShaderRefusedStages( config ).isEmpty() );
        ASSERT_TRUE( gpuPreviewProcessingAttachFrameState( &config, processing, fixture.width(), fixture.height(), &reason ) );
        gpuPreviewProcessingApplyCpuRoute( &config, processing, /*direct8Route=*/false );

        const std::vector<uint16_t> engine = fixture.renderFrame16( 0, /*threads=*/1 );
        const std::vector<uint16_t> debayered = fixture.renderDebayeredFrame16( 0 );
        ASSERT_EQ( debayered.size(), engine.size() );

        qputenv( "MLVAPP_GPU_PREVIEW_ALLOW_SOFTWARE", QByteArray( "1" ) );
        const GpuPreviewProcessingBackendAvailability availability = gpuPreviewProcessingProbeGpuBackend();
        std::vector<uint16_t> display( debayered.size(), 0 );
        QString renderer;
        const bool gpuRan = gpuPreviewProcessingApplyDisplayGpuOffscreen(
            config, debayered.data(), display.data(), fixture.width(), fixture.height(), &reason, &renderer );
        if( !gpuRan )
        {
            if( availability.available || qEnvironmentVariableIntValue( "MLVAPP_REQUIRE_DISPLAY_PARITY_GL" ) != 0 )
                ::minitest::fail( __FILE__, __LINE__, "display shader offscreen render failed for scene-matched Alexa",
                                  reason.toStdString() );
            // Match test_gpu_preview_processing.cpp::render_display_for_parity():
            // headless runners without GL dispatch (e.g. missing glActiveTexture) skip the
            // GPU display-shader comparison; gpuPreviewProcessingApplyCpuReference does not
            // implement all display-shader stages. Dedicated GL parity CI sets
            // MLVAPP_REQUIRE_DISPLAY_PARITY_GL=1 so real GL parity always runs and is enforced.
            SKIP_TEST( "probe: " + availability.reason.toStdString() + "; display render: " + reason.toStdString() );
        }
        const frame_compare_result_t res16 =
            compare_frames_u16( engine.data(), display.data(), fixture.width(), fixture.height(), 3, /*tol=*/4 );
        const frame_tolerance_verdict_t verdict16 = evaluate_frame_tolerance( res16, debayered.size(), 32, 0.001 );
        std::fprintf( stderr, "[ALEXA-SCENE-PARITY] scene=%s gpu=%d: %s\n",
                      scene == LookAssistScene::Night ? "night" : "shade", gpuRan ? 1 : 0,
                      frame_compare_summary( res16 ).c_str() );
        ASSERT_TRUE( verdict16.passed );

        ASSERT_TRUE( processingCanUseDirect8BitOutput( processing ) != 0 );
        const std::vector<uint8_t> engine8 = fixture.renderFrame8( 0, /*threads=*/1 );
        ASSERT_EQ( debayered.size(), engine8.size() );
        GpuPreviewProcessingConfig direct8Config = gpuPreviewProcessingBuildConfig( processing, &reason );
        ASSERT_TRUE( direct8Config.enabled );
        ASSERT_TRUE( gpuPreviewProcessingAttachFrameState( &direct8Config, processing, fixture.width(), fixture.height(), &reason ) );
        gpuPreviewProcessingApplyCpuRoute( &direct8Config, processing, /*direct8Route=*/true );
        std::vector<uint16_t> displayDirect8( debayered.size(), 0 );
        ASSERT_TRUE( gpuPreviewProcessingApplyDisplayGpuOffscreen(
            direct8Config, debayered.data(), displayDirect8.data(), fixture.width(), fixture.height(), &reason, &renderer ) );
        int maxDiff8 = 0;
        for( size_t i = 0; i < engine8.size(); ++i )
        {
            const int d8 = std::abs( static_cast<int>( engine8[i] ) - static_cast<int>( displayDirect8[i] >> 8 ) );
            if( d8 > maxDiff8 ) maxDiff8 = d8;
        }
        ASSERT_TRUE( maxDiff8 <= 1 );
    }
}

// Report only (no assertion): the same matrix for the four flavors as they were BEFORE LOOK-ASSIST-FLAVOR-DISTINCT-1
// (fork/master 6998e3f1c), when Film and Vision50d laid Cinematic's tone row (Vision50d + 12 vibrance) and only their curves
// differed. The curves are unchanged by the card, so the legacy presets are rebuilt here from the Cinematic table.
TEST(LookAssistFlavorDistinctness, ReportTheMatrixBeforeTheFlavorsWereSeparated)
{
    Engine engine;
    ASSERT_TRUE( engine.open() );
    ASSERT_TRUE( calibrate( &engine ) );
    const std::vector<Scene> all = scenes();
    const LookAssistFlavor legacy[] = { LookAssistFlavor::Classic, LookAssistFlavor::Cinematic, LookAssistFlavor::Film,
                                        LookAssistFlavor::Vision50d };
    std::vector<std::vector<Render>> renders( all.size() );
    for( size_t si = 0; si < all.size(); ++si )
        for( LookAssistFlavor f : legacy )
        {
            LookAssistPreset p = presetFor( all[si].preset, LookAssistFlavor::Classic );
            if( f != LookAssistFlavor::Classic )
            {
                // The pre-card Cinematic table (fork/master 6998e3f1c), pinned here: the live one was strengthened.
                static const LookAssistFlavorDeltas kLegacyCinematic[4] = {
                    { 0, 20, -3, -10, -10, 4 }, { 0, 32, -5, -14, -12, 5 }, { 0, 40, -5, -20, -15, 6 }, { 0, 30, -5, -12, -10, 5 } };
                const LookAssistFlavorDeltas d = kLegacyCinematic[static_cast<int>( all[si].preset )];
                p.contrast = std::clamp( p.contrast + d.contrast, -100, 100 );
                p.pivot = std::clamp( p.pivot + d.pivot, 0, 100 );
                p.shadows = std::clamp( p.shadows + d.shadows, -100, 100 );
                p.highlights = std::clamp( p.highlights + d.highlights, -100, 100 );
                p.vibrance = std::clamp( p.vibrance + d.vibrance + ( f == LookAssistFlavor::Vision50d ? 12 : 0 ), -100, 100 );
            }
            renders[si].push_back( engine.render( all[si], p, lookAssistGradationCurveForFlavor( f, all[si].preset ) ) );
        }
    for( int i = 0; i < 4; ++i )
        for( int j = i + 1; j < 4; ++j )
        {
            QString line = QStringLiteral("DISTINCT-BEFORE pair=%1 vs %2").arg( lookAssistFlavorName( legacy[i] ),
                                                                                lookAssistFlavorName( legacy[j] ) );
            double pairMin = 1e9;
            for( size_t si = 0; si < all.size(); ++si )
            {
                const PairStat st = compare( all[si], renders[si][i], renders[si][j] );
                line += QString::asprintf( " | %s %.2f/%.2f/%.2f", all[si].name, st.mean, st.subject, st.p95 );
                pairMin = std::min( pairMin, st.mean );
            }
            line += QString::asprintf( " | min %.2f", pairMin );
            std::fprintf( stderr, "%s\n", qPrintable( line ) );
        }
}

// ---- the sweep's candidate reader (MLVAPP_FLAVOR_DISTINCT_SWEEP), a pure function so its refusals are pinned ----
// One candidate per line:
//   <label> <curve> <c,p,s,h,v>;<c,p,s,h,v>;<c,p,s,h,v>;<c,p,s,h,v>
// the four delta rows in LookAssistScene order (Night, ArtificialLights, Shade, BrightSun) over Classic's preset, and
// <curve> one of: none | film | vision50d | alexa | raw:<gradation curve string, no spaces>.
// Each delta feeds one tone slider, which the sweep clamps exactly as lookAssistApplyFlavorDeltas does (contrast, shadows,
// highlights and vibrance to [-100, 100], pivot to [0, 100]). A delta outside +-(its slider's span) can only saturate that
// clamp, whatever the preset holds, so the part beyond the span is never rendered: such a line is refused, as is a value
// that is not a plain ASCII decimal integer. QString::toInt answers 0 for "abc" and for 2147483648, and that 0 once
// rendered the zero row under the candidate's label (sol r7 B1). A refused line is reported with its reason and never
// becomes a candidate, so nothing is rendered or measured under its label.
struct SweepField { const char *name; int lo, hi; };
const SweepField kSweepFields[5] = {
    { "contrast", -200, 200 }, { "pivot", -100, 100 }, { "shadows", -200, 200 }, { "highlights", -200, 200 },
    { "vibrance", -200, 200 } };

struct SweepCandidate { QString label, curve; LookAssistFlavorDeltas rows[4]; };

bool parseSweepDelta( const QString &text, const SweepField &field, int *value, QString *reason )
{
    // ASCII sign and digits only, then a checked conversion, then the field's bounds -- all before any value is used.
    static const QRegularExpression kDecimal( QStringLiteral("\\A[+-]?[0-9]+\\z") );
    bool ok = false;
    const int v = kDecimal.match( text ).hasMatch() ? text.toInt( &ok, 10 ) : 0;
    if( !ok )
    {
        *reason = QStringLiteral("field=%1 value='%2' is not a decimal int").arg( QString::fromLatin1( field.name ), text );
        return false;
    }
    if( v < field.lo || v > field.hi )
    {
        *reason = QStringLiteral("field=%1 value=%2 outside [%3, %4]").arg( QString::fromLatin1( field.name ) ).arg( v )
                      .arg( field.lo ).arg( field.hi );
        return false;
    }
    *value = v;
    return true;
}

// f40f176f's conversion, kept ONLY as the RED control of the tests below: it never refuses and answers 0 for anything
// QString::toInt cannot read. The tests prove their checks catch it, so a check that passes the live reader is not vacuous.
bool parseSweepDeltaAsF40f176f( const QString &text, const SweepField &, int *value, QString * )
{
    *value = text.toInt();
    return true;
}

// A raw curve must be a well-formed gradation curve: exactly four '?'-separated lines (Y, R, G, B), each a ';'-terminated
// list of at least two x;y points, every number finite and in [0, 1] by a checked conversion -- and the engine's own walk
// (lookAssistParseGradationCurve, the Curves widget's) must read the same four lines with the same point counts. That walk
// reads a malformed string as fewer or zero points, and zero points render the identity curve, so "raw:garbage" once
// rendered as no curve under the candidate's label (adversary r8 A1).
bool sweepRawCurveIsWellFormed( const QString &curve, QString *why )
{
    const QStringList lines = curve.split( QLatin1Char('?') );
    if( lines.size() != 4 )
    {
        *why = QStringLiteral("lines=%1, want 4 (Y?R?G?B)").arg( lines.size() );
        return false;
    }
    int points[4] = { 0, 0, 0, 0 };
    for( int i = 0; i < 4; ++i )
    {
        if( !lines[i].endsWith( QLatin1Char(';') ) )
        {
            *why = QStringLiteral("line %1 does not end in ';'").arg( i );
            return false;
        }
        const QStringList values = lines[i].left( lines[i].size() - 1 ).split( QLatin1Char(';') );
        if( values.size() < 4 || values.size() % 2 != 0 )
        {
            *why = QStringLiteral("line %1 has %2 values, want an even count >= 4").arg( i ).arg( values.size() );
            return false;
        }
        for( const QString &value : values )
        {
            bool ok = false;
            const double v = value.toDouble( &ok );
            if( !ok || !std::isfinite( v ) || v < 0.0 || v > 1.0 )
            {
                *why = QStringLiteral("line %1 value '%2' is not a finite number in [0, 1]").arg( i ).arg( value );
                return false;
            }
        }
        points[i] = static_cast<int>( values.size() / 2 );
    }
    std::vector<LookAssistGradationPoint> parsed[4];
    if( lookAssistParseGradationCurve( curve, parsed ) != 4 )
    {
        *why = QStringLiteral("the engine's curve walk does not read four lines");
        return false;
    }
    for( int i = 0; i < 4; ++i )
        if( static_cast<int>( parsed[i].size() ) != points[i] )
        {
            *why = QStringLiteral("the engine's curve walk reads %1 points on line %2, not %3").arg( parsed[i].size() )
                       .arg( i ).arg( points[i] );
            return false;
        }
    return true;
}

using SweepDeltaReader = bool ( * )( const QString &, const SweepField &, int *, QString * );

bool parseSweepLineWith( const QString &line, SweepCandidate *out, QString *reason, SweepDeltaReader readDelta,
                         bool checkCurve )
{
    const QStringList parts = line.split( QRegularExpression( QStringLiteral("\\s+") ) );
    if( parts.size() != 3 )
    {
        *reason = QStringLiteral("fields=%1, want 3: <label> <curve> <rows>").arg( parts.size() );
        return false;
    }
    SweepCandidate c;
    c.label = parts[0];
    c.curve = parts[1];
    const bool rawCurve = c.curve.startsWith( QLatin1String( "raw:" ) );
    const bool namedCurve = c.curve == QLatin1String( "none" ) || c.curve == QLatin1String( "film" )
                            || c.curve == QLatin1String( "vision50d" ) || c.curve == QLatin1String( "alexa" );
    if( checkCurve && !namedCurve && !rawCurve )
    {
        *reason = QStringLiteral("curve='%1' is not none, film, vision50d, alexa or raw:<curve>").arg( c.curve );
        return false;
    }
    QString curveWhy;
    if( checkCurve && rawCurve && !sweepRawCurveIsWellFormed( c.curve.mid( 4 ), &curveWhy ) )
    {
        *reason = QStringLiteral("curve='%1' raw curve refused: %2").arg( c.curve, curveWhy );
        return false;
    }
    const QStringList rows = parts[2].split( QLatin1Char(';') );
    if( rows.size() != 4 )
    {
        *reason = QStringLiteral("rows=%1, want 4 (Night;ArtificialLights;Shade;BrightSun)").arg( rows.size() );
        return false;
    }
    for( int r = 0; r < 4; ++r )
    {
        const QStringList v = rows[r].split( QLatin1Char(',') );
        if( v.size() != 5 )
        {
            *reason = QStringLiteral("row=%1 values=%2, want 5 (c,p,s,h,v)").arg( r ).arg( v.size() );
            return false;
        }
        int d[5] = { 0, 0, 0, 0, 0 };
        for( int k = 0; k < 5; ++k )
        {
            QString why;
            if( !readDelta( v[k], kSweepFields[k], &d[k], &why ) )
            {
                *reason = QStringLiteral("row=%1 ").arg( r ) + why;
                return false;
            }
        }
        c.rows[r].contrast = d[0];
        c.rows[r].pivot = d[1];
        c.rows[r].shadows = d[2];
        c.rows[r].highlights = d[3];
        c.rows[r].vibrance = d[4];
    }
    *out = c;
    return true;
}

// The live reader, and the f40f176f reader (RED control: its conversion and no curve check).
bool parseSweepLine( const QString &line, SweepCandidate *out, QString *reason )
{
    return parseSweepLineWith( line, out, reason, &parseSweepDelta, true );
}

bool parseSweepLineAsF40f176f( const QString &line, SweepCandidate *out, QString *reason )
{
    return parseSweepLineWith( line, out, reason, &parseSweepDeltaAsF40f176f, false );
}

using SweepLineReader = bool ( * )( const QString &, SweepCandidate *, QString * );

// A whole candidate file: every line that parses is a candidate; every other non-blank, non-comment line is refused as
// "line=<1-based number> <reason>: <line>" and contributes nothing.
void readSweepCandidates( const QString &text, std::vector<SweepCandidate> *candidates, QStringList *refusals,
                          SweepLineReader parseLine = &parseSweepLine )
{
    const QStringList lines = text.split( QLatin1Char('\n') );
    for( int n = 0; n < lines.size(); ++n )
    {
        const QString line = lines[n].trimmed();
        if( line.isEmpty() || line.startsWith( QLatin1Char('#') ) ) continue;
        SweepCandidate c;
        QString reason;
        if( parseLine( line, &c, &reason ) ) candidates->push_back( c );
        else refusals->push_back( QStringLiteral("line=%1 ").arg( n + 1 ) + reason + QStringLiteral(": ") + line );
    }
}

// The oracle the reader must agree with: a plain decimal integer (optional sign, ASCII digits only) whose exact value
// lies in [lo, hi]. Computed digit by digit with no library conversion, so it shares nothing with QString::toInt.
bool oracleAcceptsSweepDelta( const std::string &s, int lo, int hi, long long *value )
{
    size_t i = 0;
    bool negative = false;
    if( i < s.size() && ( s[i] == '+' || s[i] == '-' ) )
    {
        negative = s[i] == '-';
        ++i;
    }
    if( i == s.size() ) return false;
    long long magnitude = 0;
    bool huge = false;
    for( ; i < s.size(); ++i )
    {
        if( s[i] < '0' || s[i] > '9' ) return false;
        if( !huge )
        {
            magnitude = magnitude * 10 + ( s[i] - '0' );
            if( magnitude > 1000000 ) huge = true;
        }
    }
    if( huge ) return false;
    const long long v = negative ? -magnitude : magnitude;
    if( v < lo || v > hi ) return false;
    *value = v;
    return true;
}

// The line of all-zero rows with one value replaced: row r, field k.
QString sweepLineWith( const QString &curve, int r, int k, const QString &value )
{
    QStringList rows;
    for( int rr = 0; rr < 4; ++rr )
    {
        QStringList v = { QStringLiteral("0"), QStringLiteral("0"), QStringLiteral("0"), QStringLiteral("0"),
                          QStringLiteral("0") };
        if( rr == r ) v[k] = value;
        rows << v.join( QLatin1Char(',') );
    }
    return QStringLiteral("cand ") + curve + QLatin1Char(' ') + rows.join( QLatin1Char(';') );
}

int sweepRowValue( const LookAssistFlavorDeltas &d, int k )
{
    const int values[5] = { d.contrast, d.pivot, d.shadows, d.highlights, d.vibrance };
    return values[k];
}

// The B1 contract (sol r7 B1, opus r7 H4, adversary A1), as the list of every way a reader breaks it (empty: it holds).
// A sweep line whose delta overflows int, is not a decimal integer, or lies outside its slider's span is refused with a
// reason naming the row and field, and never becomes a candidate -- for every one of the five fields in every row. The
// bounds themselves are accepted and carried exactly. Sibling: an unknown <curve> token is refused, never rendered as
// "none" under the candidate's label.
QStringList sweepReaderContractViolations( SweepLineReader parseLine )
{
    QStringList violations;
    {
        // sol's exact repro: the overflowing line is refused; only the control is a candidate.
        std::vector<SweepCandidate> candidates;
        QStringList refusals;
        readSweepCandidates( QStringLiteral("bad none 2147483648,0,0,0,0;0,0,0,0,0;0,0,0,0,0;0,0,0,0,0\n"
                                            "control none 0,0,0,0,0;0,0,0,0,0;0,0,0,0,0;0,0,0,0,0\n"),
                             &candidates, &refusals, parseLine );
        if( candidates.size() != 1 || candidates[0].label != QLatin1String( "control" ) || refusals.size() != 1
            || !refusals[0].startsWith( QLatin1String( "line=1 row=0 field=contrast " ) ) )
            violations << QStringLiteral("sol repro: candidates=%1 refusals=[%2]").arg( candidates.size() )
                              .arg( refusals.join( QStringLiteral(" | ") ) );
    }
    const QStringList unparsable = { QStringLiteral("2147483648"), QStringLiteral("-2147483649"),
                                     QStringLiteral("99999999999"), QStringLiteral("abc"), QString(),
                                     QStringLiteral("1.5"), QStringLiteral("0x10"), QStringLiteral("1e2"),
                                     QStringLiteral("--3"), QStringLiteral("+"), QStringLiteral("12a"),
                                     QString::fromUtf8( "\xef\xbc\x95" ) /* FULLWIDTH DIGIT FIVE */ };
    for( int k = 0; k < 5; ++k )
    {
        const SweepField &f = kSweepFields[k];
        QStringList refused = unparsable;
        refused << QString::number( f.hi + 1 ) << QString::number( f.lo - 1 ) << QString::number( 100000 )
                << QString::number( -100000 );
        for( int r = 0; r < 4; ++r )
        {
            const QString where = QStringLiteral("row=%1 field=%2 ").arg( r ).arg( QString::fromLatin1( f.name ) );
            for( const QString &value : refused )
            {
                SweepCandidate c;
                QString reason;
                const QString line = sweepLineWith( QStringLiteral("none"), r, k, value );
                if( parseLine( line, &c, &reason ) || !reason.startsWith( where ) )
                    violations << line + QStringLiteral(" -> accepted or refused without '") + where
                                      + QStringLiteral("': ") + reason;
            }
            for( int value : { f.lo, f.hi, 0 } )
            {
                SweepCandidate c;
                QString reason;
                const QString line = sweepLineWith( QStringLiteral("none"), r, k, QString::number( value ) );
                if( !parseLine( line, &c, &reason ) || sweepRowValue( c.rows[r], k ) != value )
                    violations << line + QStringLiteral(" -> bound not carried exactly: ") + reason;
            }
        }
    }
    // The curve token: the named curves, the identity curve and every shipped flavor curve given raw are accepted;
    // anything else is refused (adversary r8 A1: a raw curve the engine reads as zero points renders as no curve).
    const QString identity = QStringLiteral("1e-05;1e-05;1;1;?1e-05;1e-05;1;1;?1e-05;1e-05;1;1;?1e-05;1e-05;1;1;");
    QStringList good = { QStringLiteral("none"), QStringLiteral("film"), QStringLiteral("vision50d"),
                         QStringLiteral("alexa"), QStringLiteral("raw:") + identity };
    for( LookAssistScene scene : { LookAssistScene::Night, LookAssistScene::ArtificialLights, LookAssistScene::Shade,
                                   LookAssistScene::BrightSun } )
        good << QStringLiteral("raw:") + lookAssistFilmGradationCurve( scene )
             << QStringLiteral("raw:") + lookAssistVision50dGradationCurve( scene )
             << QStringLiteral("raw:") + lookAssistAlexaGradationCurve( scene );
    for( const QString &curve : good )
    {
        SweepCandidate c;
        QString reason;
        if( !parseLine( sweepLineWith( curve, 0, 0, QStringLiteral("0") ), &c, &reason ) || c.curve != curve )
            violations << QStringLiteral("curve %1 refused or changed: %2").arg( curve, reason );
    }
    const QString idLine = QStringLiteral("1e-05;1e-05;1;1;");
    const QStringList bad = {
        QStringLiteral("flim"), QStringLiteral("Film"), QStringLiteral("raw:"), QStringLiteral("alexa-v1"),
        QStringLiteral("classic"), QStringLiteral("raw:garbage"), QStringLiteral("raw:0;0;1;1;"),
        QStringLiteral("raw:") + idLine + QLatin1Char('?') + idLine + QLatin1Char('?') + idLine,
        QStringLiteral("raw:1e-05;nan;1;1;?") + idLine + QLatin1Char('?') + idLine + QLatin1Char('?') + idLine,
        QStringLiteral("raw:1e-05;1e-05;1;2;?") + idLine + QLatin1Char('?') + idLine + QLatin1Char('?') + idLine,
        QStringLiteral("raw:1e-05;1e-05;1;?") + idLine + QLatin1Char('?') + idLine + QLatin1Char('?') + idLine,
        QStringLiteral("raw:1e-05;1e-05;1;1?") + idLine + QLatin1Char('?') + idLine + QLatin1Char('?') + idLine };
    for( const QString &curve : bad )
    {
        SweepCandidate c;
        QString reason;
        if( parseLine( sweepLineWith( curve, 0, 0, QStringLiteral("0") ), &c, &reason )
            || !reason.startsWith( QLatin1String( "curve=" ) ) )
            violations << QStringLiteral("curve %1 accepted or refused without 'curve=': %2").arg( curve, reason );
    }
    return violations;
}

TEST(LookAssistFlavorDistinctness, SweepReaderRefusesAnUnparsableOrOutOfBoundsDelta)
{
    const QStringList live = sweepReaderContractViolations( &parseSweepLine );
    for( const QString &v : live ) std::fprintf( stderr, "SWEEP-CONTRACT live violation: %s\n", qPrintable( v ) );
    ASSERT_EQ( 0, static_cast<int>( live.size() ) );
    // RED control: f40f176f's reader breaks the same contract, starting with sol's repro and the overflow, non-numeric
    // and out-of-bounds value of every field in every row (5 fields x 4 rows x 16 values), plus the twelve bad curves.
    const QStringList red = sweepReaderContractViolations( &parseSweepLineAsF40f176f );
    std::fprintf( stderr, "SWEEP-CONTRACT f40f176f reader violations=%d first=%s\n", static_cast<int>( red.size() ),
                  red.isEmpty() ? "none" : qPrintable( red.first() ) );
    ASSERT_TRUE( !red.isEmpty() && red.first().startsWith( QLatin1String( "sol repro:" ) ) );
    ASSERT_EQ( 1 + 5 * 4 * 16 + 12, static_cast<int>( red.size() ) );
}

// Property test against the exact oracle above (FIX-ROUND-CLASS-SWEEP-1 item 4): generated delta tokens -- in-range and
// just-out-of-range values, random 64-bit values, long digit strings with signs and leading zeros, and values carrying a
// stray character -- are fed through a real sweep line, in a random row and field; a reader must accept exactly the
// tokens the oracle accepts, with the oracle's value, and name the row and field of every refusal. Returns the number
// of disagreements; the first one is described in *first.
int sweepOracleDisagreements( SweepLineReader parseLine, int *accepted, int *refused, QString *first )
{
    std::mt19937_64 rng( 0x944B1ull );
    const char stray[] = { 'a', 'x', 'e', '.', '+', '-', '#', '_', '/', ':' };
    int disagreements = 0;
    *accepted = 0;
    *refused = 0;
    for( int n = 0; n < 20000; ++n )
    {
        const int k = static_cast<int>( rng() % 5 ), r = static_cast<int>( rng() % 4 );
        const SweepField &f = kSweepFields[k];
        std::string token;
        switch( rng() % 4 )
        {
        case 0:
            token = std::to_string( static_cast<long long>( f.lo ) - 5
                                    + static_cast<long long>( rng() % static_cast<unsigned long long>( f.hi - f.lo + 11 ) ) );
            break;
        case 1:
            token = std::to_string( static_cast<long long>( rng() ) );
            break;
        case 2:
        {
            const int sign = static_cast<int>( rng() % 3 );
            if( sign == 1 ) token += '+';
            if( sign == 2 ) token += '-';
            const int zeros = static_cast<int>( rng() % 4 ), digits = 1 + static_cast<int>( rng() % 30 );
            token += std::string( static_cast<size_t>( zeros ), '0' );
            for( int d = 0; d < digits; ++d ) token += static_cast<char>( '0' + rng() % 10 );
            break;
        }
        default:
        {
            token = std::to_string( static_cast<long long>( rng() % 401 ) - 200 );
            const size_t at = static_cast<size_t>( rng() % ( token.size() + 1 ) );
            token.insert( at, 1, stray[rng() % sizeof( stray )] );
            break;
        }
        }
        long long expected = 0;
        const bool oracleOk = oracleAcceptsSweepDelta( token, f.lo, f.hi, &expected );
        SweepCandidate c;
        QString reason;
        const QString line = sweepLineWith( QStringLiteral("none"), r, k, QString::fromStdString( token ) );
        const bool readerOk = parseLine( line, &c, &reason );
        const QString where = QStringLiteral("row=%1 field=%2 ").arg( r ).arg( QString::fromLatin1( f.name ) );
        const bool agree = readerOk == oracleOk
                           && ( readerOk ? sweepRowValue( c.rows[r], k ) == expected : reason.startsWith( where ) );
        if( !agree && disagreements++ == 0 )
            *first = line + QStringLiteral(" oracle=") + ( oracleOk ? QString::number( expected ) : QStringLiteral("refuse") )
                     + QStringLiteral(" reader=") + ( readerOk ? QString::number( sweepRowValue( c.rows[r], k ) ) : reason );
        ( oracleOk ? *accepted : *refused ) += 1;
    }
    return disagreements;
}

TEST(LookAssistFlavorDistinctness, SweepReaderAgreesWithTheExactDecimalOracle)
{
    int accepted = 0, refused = 0;
    QString first;
    const int live = sweepOracleDisagreements( &parseSweepLine, &accepted, &refused, &first );
    std::fprintf( stderr, "SWEEP-ORACLE cases=20000 oracle-accepted=%d oracle-refused=%d live-disagreements=%d first=%s\n",
                  accepted, refused, live, live ? qPrintable( first ) : "none" );
    ASSERT_EQ( 0, live );
    ASSERT_TRUE( accepted > 1000 && refused > 1000 );
    // RED control: f40f176f's reader accepts every token the oracle refuses (and reads most of them as something else).
    QString redFirst;
    const int red = sweepOracleDisagreements( &parseSweepLineAsF40f176f, &accepted, &refused, &redFirst );
    std::fprintf( stderr, "SWEEP-ORACLE f40f176f reader disagreements=%d first=%s\n", red, qPrintable( redFirst ) );
    ASSERT_EQ( refused, red );
}

// A tuning aid, off unless MLVAPP_FLAVOR_DISTINCT_SWEEP names a candidate file (format above). It prints the same matrix
// for the candidates (the "before" matrix of LOOK-ASSIST-FLAVOR-DISTINCT-1 is this run over the pre-card tables). A
// refused line is printed as "SWEEP REFUSED line=<n> <reason>: <line>" and rendered nowhere; the candidates that parsed
// are still measured, and the test then fails, so a typo can never pass as a measured candidate.
TEST(LookAssistFlavorDistinctness, SweepCandidatesWhenAsked)
{
    const QString path = qEnvironmentVariable( "MLVAPP_FLAVOR_DISTINCT_SWEEP" );
    if( path.isEmpty() ) return;
    QFile file( path );
    ASSERT_TRUE( file.open( QIODevice::ReadOnly | QIODevice::Text ) );
    std::vector<SweepCandidate> candidates;
    QStringList refusals;
    readSweepCandidates( QString::fromUtf8( file.readAll() ), &candidates, &refusals );
    for( const QString &refusal : refusals ) std::fprintf( stderr, "SWEEP REFUSED %s\n", qPrintable( refusal ) );
    ASSERT_TRUE( candidates.size() >= 2 );

    Engine engine;
    ASSERT_TRUE( engine.open() );
    ASSERT_TRUE( calibrate( &engine ) );
    const std::vector<Scene> all = scenes();
    std::vector<std::vector<Render>> renders( all.size() );
    for( size_t si = 0; si < all.size(); ++si )
    {
        const Scene &s = all[si];
        const int row = static_cast<int>( s.preset );
        for( const SweepCandidate &c : candidates )
        {
            LookAssistPreset p = presetFor( s.preset, LookAssistFlavor::Classic );
            p.contrast = std::clamp( p.contrast + c.rows[row].contrast, -100, 100 );
            p.pivot = std::clamp( p.pivot + c.rows[row].pivot, 0, 100 );
            p.shadows = std::clamp( p.shadows + c.rows[row].shadows, -100, 100 );
            p.highlights = std::clamp( p.highlights + c.rows[row].highlights, -100, 100 );
            p.vibrance = std::clamp( p.vibrance + c.rows[row].vibrance, -100, 100 );
            QString curve;
            if( c.curve == QLatin1String( "film" ) ) curve = lookAssistFilmGradationCurve( s.preset );
            else if( c.curve == QLatin1String( "vision50d" ) ) curve = lookAssistVision50dGradationCurve( s.preset );
            else if( c.curve == QLatin1String( "alexa" ) ) curve = lookAssistAlexaGradationCurve( s.preset );
            else if( c.curve.startsWith( QLatin1String( "raw:" ) ) ) curve = c.curve.mid( 4 );
            renders[si].push_back( engine.render( s, p, curve ) );
            const Summary sum = summarize( s, renders[si].back() );
            std::fprintf( stderr, "SWEEP scene=%s cand=%s sliders c=%d pv=%d sh=%d hi=%d vib=%d ramp=%.1f/%.1f/%.1f chroma=%.2f"
                          " skinHue=%.1f skinC=%.2f foliageHue=%.1f grey=%+.2f/%+.2f\n",
                          s.name, qPrintable( c.label ), p.contrast, p.pivot, p.shadows, p.highlights, p.vibrance,
                          sum.rampP05, sum.rampP50, sum.rampP95, sum.chartChroma, sum.skinHue, sum.skinChroma,
                          sum.foliageHue, sum.greyA, sum.greyB );
        }
    }
    for( size_t i = 0; i < candidates.size(); ++i )
        for( size_t j = i + 1; j < candidates.size(); ++j )
        {
            QString line = QStringLiteral("SWEEP pair=%1/%2").arg( candidates[i].label, candidates[j].label );
            double pairMin = 1e9, subjectMin = 1e9;
            for( size_t si = 0; si < all.size(); ++si )
            {
                const PairStat st = compare( all[si], renders[si][i], renders[si][j] );
                line += QString::asprintf( " | %s %.2f/%.2f/%.2f", all[si].name, st.mean, st.subject, st.p95 );
                pairMin = std::min( pairMin, st.mean );
                subjectMin = std::min( subjectMin, st.subject );
            }
            line += QString::asprintf( " | min %.2f subj %.2f%s", pairMin, subjectMin,
                                       ( pairMin < kMinMeanDeltaE00 || subjectMin < kMinSubjectDeltaE00 ) ? " TOO-CLOSE" : "" );
            std::fprintf( stderr, "%s\n", qPrintable( line ) );
        }
    ASSERT_TRUE( refusals.isEmpty() );
}

TEST(LookAssistFlavorDistinctness, DeltaE2000MatchesTheSharmaReferencePairs)
{
    // Sharma, Wu, Dalal (2005) Table 1, pairs 1, 7, 15, 19 and 25.
    struct Ref { Lab p, q; double de; };
    const Ref refs[] = {
        { { 50.0, 2.6772, -79.7751 }, { 50.0, 0.0, -82.7485 }, 2.0425 },
        { { 50.0, 0.0, 0.0 }, { 50.0, -1.0, 2.0 }, 2.3669 },
        { { 50.0, 2.4900, -0.0010 }, { 50.0, -2.4900, 0.0011 }, 7.2195 },
        { { 50.0, 2.5, 0.0 }, { 73.0, 25.0, -18.0 }, 27.1492 },
        { { 60.2574, -34.0099, 36.2677 }, { 60.4626, -34.1751, 39.4387 }, 1.2644 },
    };
    for( const Ref &r : refs ) ASSERT_NEAR( r.de, deltaE2000( r.p, r.q ), 1e-3 );
}

TEST(LookAssistFlavorDistinctness, BacklitIndoorM12_1253Separation)
{
    Engine engine;
    ASSERT_TRUE( engine.open() );
    ASSERT_TRUE( calibrate( &engine ) );

    // Model M12-1253 backlit indoor Shade: Dual-ISO recovery clip, display median=2, p95=10, p99=96.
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

    Scene s;
    s.name = "backlit indoor M12-1253";
    s.preset = LookAssistScene::Shade;
    // Backlit indoor Shade canvas (50 kPatch^2 cells): 48% dim chart, 16% dim skin, 20% dark-to-mid ramp, 8% bright window, 8% dark background
    beginScene( &s, 10 * kPatch, 4 * kPatch + kPatch, 0.0003 );
    chart( &s, 0, 0, 0.004 );
    skinRow( &s, 6 * kPatch, 0, kPatch, 0.006 );
    ramp( &s, 0, 4 * kPatch, 10 * kPatch, kPatch, 0.08 );
    const double window[3] = { 0.12, 0.12, 0.12 };
    fill( &s, 6 * kPatch, 2 * kPatch, 2 * kPatch, 2 * kPatch, window, Region::Lamp, -1 );

    const QList<LookAssistFlavor> flavors = flavorsUnderTest();
    std::vector<Render> renders;
    const double savedExposure = engine.exposure;
    for( LookAssistFlavor f : flavors )
    {
        const LookAssistPreset p = presetForLookAssistScene( LookAssistScene::Shade, dualIsoRaw, nullptr, &backlitDisplay, f );
        ASSERT_EQ( 300, p.exposure );
        engine.exposure = savedExposure + p.exposure / 100.0;
        const QString curve = lookAssistGradationCurveForFlavor( f, LookAssistScene::Shade );
        renders.push_back( engine.render( s, p, curve ) );
        std::fprintf( stderr, "M12-1253 flavor=%s exp=%d c=%d pv=%d sh=%d hi=%d vib=%d\n",
                      qPrintable( displayName( f ) ), p.exposure, p.contrast, p.pivot, p.shadows, p.highlights, p.vibrance );
    }
    engine.exposure = savedExposure;

    auto meanRgb8AbsDiff = []( const Render &a, const Render &b ) -> double {
        double sum = 0.0;
        for( size_t i = 0; i < a.rgb.size(); ++i )
            sum += std::fabs( a.rgb[i] / 257.0 - b.rgb[i] / 257.0 );
        return sum / static_cast<double>( a.rgb.size() );
    };

    int guardedPairsChecked = 0;
    for( int i = 0; i < flavors.size(); ++i )
        for( int j = i + 1; j < flavors.size(); ++j )
        {
            const double mae = meanRgb8AbsDiff( renders[i], renders[j] );
            const PairStat st = compare( s, renders[i], renders[j] );
            std::fprintf( stderr, "M12-1253 pair=%s:%s rgb8_mae=%.2f dE00=%.2f\n",
                          qPrintable( displayName( flavors[i] ) ), qPrintable( displayName( flavors[j] ) ), mae, st.mean );
            ASSERT_TRUE( mae > 3.0 );
            auto isPair = [&]( LookAssistFlavor a, LookAssistFlavor b ) {
                return ( flavors[i] == a && flavors[j] == b ) || ( flavors[i] == b && flavors[j] == a );
            };
            // Master #1061 vs pre-#1061 falsifier MAE: classic:alexa 6.01 vs 5.62 (midpoint floor 5.8), classic:vision50d 4.25 vs 3.55 (midpoint floor 4.0).
            if( isPair( LookAssistFlavor::Classic, LookAssistFlavor::Vision50d ) )
            {
                ASSERT_TRUE( mae > 4.0 );
                ++guardedPairsChecked;
            }
            if( isPair( LookAssistFlavor::Classic, LookAssistFlavor::Alexa ) )
            {
                ASSERT_TRUE( mae > 5.8 );
                ++guardedPairsChecked;
            }
        }
    ASSERT_EQ( 2, guardedPairsChecked );
}

} // namespace
