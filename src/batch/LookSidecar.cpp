#include "LookSidecar.h"

#include "LookAssistAnalysis.h"
#include "ReceiptApplier.h"
#include "ReceiptGradeApplier.h"
#include "../../platform/qt/ReceiptSettings.h"

#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QList>
#include <QSaveFile>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>

namespace look_sidecar {

namespace {

/* The app's PROFILE_REC709 transfer function is the BT.709 OETF:
 * (x <= 0.018) ? 4.5x : 1.099 x^0.45 - 0.099 (image_profiles.c). Its inverse, for the input side. */
double bt709Inverse( double v )
{
    if( v <= 0.0 ) return 0.0;
    if( v < 0.081 ) return v / 4.5;
    return std::pow( ( v + 0.099 ) / 1.099, 1.0 / 0.45 );
}

bool invert3x3( const double m[9], double out[9] )
{
    const double det = m[0] * ( m[4] * m[8] - m[5] * m[7] )
                     - m[1] * ( m[3] * m[8] - m[5] * m[6] )
                     + m[2] * ( m[3] * m[7] - m[4] * m[6] );
    if( !std::isfinite( det ) || std::fabs( det ) < 1e-30 ) return false;
    const double inv = 1.0 / det;
    out[0] = ( m[4] * m[8] - m[5] * m[7] ) * inv;
    out[1] = ( m[2] * m[7] - m[1] * m[8] ) * inv;
    out[2] = ( m[1] * m[5] - m[2] * m[4] ) * inv;
    out[3] = ( m[5] * m[6] - m[3] * m[8] ) * inv;
    out[4] = ( m[0] * m[8] - m[2] * m[6] ) * inv;
    out[5] = ( m[2] * m[3] - m[0] * m[5] ) * inv;
    out[6] = ( m[3] * m[7] - m[4] * m[6] ) * inv;
    out[7] = ( m[1] * m[6] - m[0] * m[7] ) * inv;
    out[8] = ( m[0] * m[4] - m[1] * m[3] ) * inv;
    return true;
}

uint16_t toCode( double v )
{
    if( !( v > 0.0 ) ) return 0;
    if( v >= 65535.0 ) return 65535;
    return static_cast<uint16_t>( std::lround( v ) );
}

bool render( processingObject_t *p, const std::vector<uint16_t> &in, std::vector<uint16_t> *out )
{
    out->assign( in.size(), 0 );
    return processingApplyFlatField( p, in.data(), out->data(), static_cast<int>( in.size() / 3 ) ) == 0;
}

/* Green output of the neutral decode for a grey camera input c. */
double neutralGrey( processingObject_t *neutral, double c )
{
    const uint16_t v = toCode( c );
    std::vector<uint16_t> in = { v, v, v }, out;
    if( !render( neutral, in, &out ) ) return -1.0;
    return out[1] / 65535.0;
}

const char *profileName( int profile )
{
    static const char *names[] = { "Standard", "Tonemapped", "Film", "Alexa Log-C", "Cineon Log", "Sony S-Log3",
                                   "Linear", "sRGB", "Rec.709", "DaVinci Wide Gamut Intermediate", "Fuji F-Log",
                                   "Canon Log" };
    if( profile < 0 || profile >= static_cast<int>( sizeof( names ) / sizeof( names[0] ) ) ) return "(unknown)";
    return names[profile];
}

const char *gamutName( int gamut )
{
    static const char *names[] = { "Rec.709", "Rec.2020", "ACES AP0", "Adobe RGB", "ProPhoto RGB", "XYZ",
                                   "ALEXA Wide Gamut", "Sony S-Gamut3", "DaVinci Wide Gamut", "ACES AP1",
                                   "Canon Cinema Gamut", "Panasonic V-Gamut" };
    if( gamut < 0 || gamut >= static_cast<int>( sizeof( names ) / sizeof( names[0] ) ) ) return "(unknown)";
    return names[gamut];
}

bool writeAtomically( const QString &path, const QByteArray &bytes, QString *error )
{
    QSaveFile file( path );
    if( !file.open( QIODevice::WriteOnly ) || file.write( bytes ) != bytes.size() || !file.commit() )
    {
        if( error ) *error = QStringLiteral("cannot write %1: %2").arg( path, file.errorString() );
        return false;
    }
    return true;
}

} // namespace

ReceiptSettings neutralDecodeReceipt( ReceiptSettings &graded )
{
    ReceiptSettings neutral;
    neutral.setTemperature( graded.temperature() );
    neutral.setTint( graded.tint() );
    neutral.setCamMatrixUsed( graded.camMatrixUsed() );
    neutral.setProfile( static_cast<uint8_t>( PROFILE_REC709 + 1 ) ); /* receipt profile = image profile + 1 */
    neutral.setTonemap( -1 );
    neutral.setGamut( -1 );
    neutral.setTransferFunction( QString() );
    neutral.setAgx( false );
    neutral.setLookAssistEnabled( false );
    return neutral;
}

bool buildLookLut( processingObject_t *graded, processingObject_t *neutral, int size, LookLut *lut, QString *error )
{
    if( !graded || !neutral || !lut || size < 2 || size > 129 )
    {
        if( error ) *error = QStringLiteral("bad LUT arguments");
        return false;
    }

    /* 1. A mid-grey operating point: the grey camera input the neutral decode shows at 0.45 (or, when the decode
     * never gets that bright, at half its peak). One ladder render, then bisection inside the bracketing step. */
    constexpr int kLadder = 256;
    std::vector<uint16_t> ladder( kLadder * 3 ), ladderOut;
    for( int k = 0; k < kLadder; ++k )
        for( int c = 0; c < 3; ++c ) ladder[k * 3 + c] = toCode( 65535.0 * k / ( kLadder - 1 ) );
    if( !render( neutral, ladder, &ladderOut ) )
    {
        if( error ) *error = QStringLiteral("neutral render failed");
        return false;
    }
    double peak = 0.0;
    for( int k = 0; k < kLadder; ++k ) peak = std::max( peak, ladderOut[k * 3 + 1] / 65535.0 );
    const double greyTarget = std::min( 0.45, 0.5 * peak );
    int step = 1;
    while( step < kLadder && ladderOut[step * 3 + 1] / 65535.0 < greyTarget ) ++step;
    if( peak <= 0.0 || step >= kLadder )
    {
        if( error ) *error = QStringLiteral("neutral decode shows no grey ramp (peak %1)").arg( peak, 0, 'f', 4 );
        return false;
    }
    double lo = 65535.0 * ( step - 1 ) / ( kLadder - 1 ), hi = 65535.0 * step / ( kLadder - 1 );
    for( int i = 0; i < 16 && hi - lo > 0.5; ++i )
    {
        const double mid = 0.5 * ( lo + hi );
        const double g = neutralGrey( neutral, mid );
        if( g < 0.0 )
        {
            if( error ) *error = QStringLiteral("neutral render failed");
            return false;
        }
        if( g < greyTarget ) lo = mid; else hi = mid;
    }
    const double grey = 0.5 * ( lo + hi );

    /* 2. Linearise the neutral decode around it: linear Rec.709 = A (x - b), by central differences, widening
     * the step if the decode is flat over the narrow one (16-bit quantisation, a crushed channel). */
    std::vector<uint16_t> probe( 21 ), probeOut;
    double base[3], a[9], aInv[9];
    bool invertible = false;
    double delta = std::max( 64.0, grey * 0.04 );
    for( int attempt = 0; attempt < 4 && !invertible; ++attempt, delta *= 3.0 )
    {
        for( int c = 0; c < 3; ++c ) probe[c] = toCode( grey );
        for( int col = 0; col < 3; ++col )
            for( int c = 0; c < 3; ++c )
            {
                probe[( 1 + col ) * 3 + c] = toCode( grey + ( c == col ? delta : 0.0 ) );
                probe[( 4 + col ) * 3 + c] = toCode( grey - ( c == col ? delta : 0.0 ) );
            }
        if( !render( neutral, probe, &probeOut ) )
        {
            if( error ) *error = QStringLiteral("neutral render failed");
            return false;
        }
        for( int c = 0; c < 3; ++c ) base[c] = bt709Inverse( probeOut[c] / 65535.0 );
        for( int col = 0; col < 3; ++col )
        {
            const double span = double( probe[( 1 + col ) * 3 + col] ) - double( probe[( 4 + col ) * 3 + col] );
            for( int row = 0; row < 3; ++row )
            {
                const double up = bt709Inverse( probeOut[( 1 + col ) * 3 + row] / 65535.0 );
                const double down = bt709Inverse( probeOut[( 4 + col ) * 3 + row] / 65535.0 );
                a[row * 3 + col] = span > 0.0 ? ( up - down ) / span : 0.0;
            }
        }
        invertible = invert3x3( a, aInv );
    }
    if( !invertible )
    {
        if( error )
            *error = QStringLiteral("neutral decode is not invertible at mid grey (grey %1 shows %2/%3/%4;"
                                    " d/dR %5/%6/%7 d/dG %8/%9/%10 d/dB %11/%12/%13)")
                         .arg( grey, 0, 'f', 1 )
                         .arg( probeOut[0] ).arg( probeOut[1] ).arg( probeOut[2] )
                         .arg( a[0], 0, 'g', 3 ).arg( a[3], 0, 'g', 3 ).arg( a[6], 0, 'g', 3 )
                         .arg( a[1], 0, 'g', 3 ).arg( a[4], 0, 'g', 3 ).arg( a[7], 0, 'g', 3 )
                         .arg( a[2], 0, 'g', 3 ).arg( a[5], 0, 'g', 3 ).arg( a[8], 0, 'g', 3 );
        return false;
    }

    /* 3. Every lattice point: start from the linear inverse, then refine against the real neutral render. */
    const int n = size * size * size;
    std::vector<double> target( n * 3 ), linTarget( n * 3 ), x( n * 3 ), bestX( n * 3 );
    std::vector<double> bestErr( n, 1e9 );
    for( int b = 0; b < size; ++b )
        for( int g = 0; g < size; ++g )
            for( int r = 0; r < size; ++r )
            {
                const int i = ( b * size + g ) * size + r;
                const double y[3] = { r / double( size - 1 ), g / double( size - 1 ), b / double( size - 1 ) };
                for( int c = 0; c < 3; ++c )
                {
                    target[i * 3 + c] = y[c];
                    linTarget[i * 3 + c] = bt709Inverse( y[c] );
                }
                for( int c = 0; c < 3; ++c )
                {
                    double s = probe[c];
                    for( int k = 0; k < 3; ++k ) s += aInv[c * 3 + k] * ( linTarget[i * 3 + k] - base[k] );
                    x[i * 3 + c] = std::min( 65535.0, std::max( 0.0, s ) );
                }
            }

    /* Damped Newton per point with a local Jacobian (forward differences, one batched render of the point and
     * its three nudges per iteration): the neutral decode is far from linear across the lattice (levels clip,
     * the transfer toe), so the mid-grey Jacobian alone stalls. The mid-grey inverse is the fallback whenever
     * the local one is singular (a clipped channel). */
    std::vector<uint16_t> in( n * 3 ), out, batch( n * 12 ), batchOut;
    std::vector<double> damping( n, 1.0 );
    const bool debug = qEnvironmentVariableIsSet( "MLVAPP_LOOK_SIDECAR_DEBUG" );
    if( debug )
        std::fprintf( stderr, "[LOOK_SIDECAR_DEBUG] grey=%.1f peak=%.4f target=%.4f base=%.4f/%.4f/%.4f\n",
                      grey, peak, greyTarget, base[0], base[1], base[2] );
    for( int iteration = 0; iteration < 24; ++iteration )
    {
        for( int i = 0; i < n; ++i )
        {
            const double h = std::max( 16.0, 0.01 * ( x[i * 3] + x[i * 3 + 1] + x[i * 3 + 2] ) / 3.0 );
            for( int v = 0; v < 4; ++v )
                for( int c = 0; c < 3; ++c )
                {
                    double value = x[i * 3 + c];
                    if( v > 0 && c == v - 1 ) value = value + h <= 65535.0 ? value + h : value - h;
                    batch[( i * 4 + v ) * 3 + c] = toCode( value );
                }
        }
        if( !render( neutral, batch, &batchOut ) )
        {
            if( error ) *error = QStringLiteral("neutral render failed");
            return false;
        }
        for( int i = 0; i < n; ++i )
        {
            const uint16_t *at = &batchOut[( i * 4 ) * 3];
            double err = 0.0, residual[3], shownLin[3];
            for( int c = 0; c < 3; ++c )
            {
                const double shown = at[c] / 65535.0;
                err = std::max( err, std::fabs( shown - target[i * 3 + c] ) );
                shownLin[c] = bt709Inverse( shown );
                residual[c] = linTarget[i * 3 + c] - shownLin[c];
            }
            if( err > bestErr[i] )
            {
                /* The last step made it worse: back to the best point, half the step from there next time. */
                for( int c = 0; c < 3; ++c ) x[i * 3 + c] = bestX[i * 3 + c];
                damping[i] = std::max( 0.02, damping[i] * 0.5 );
                continue;
            }
            bestErr[i] = err;
            for( int c = 0; c < 3; ++c ) bestX[i * 3 + c] = x[i * 3 + c];
            damping[i] = std::min( 1.0, damping[i] * 1.5 );
            if( debug && ( i == n / 2 || i == n - 1 || i == ( size * size + size + 1 ) * ( size / 4 ) ) )
                std::fprintf( stderr, "[LOOK_SIDECAR_DEBUG] it=%d i=%d x=%.0f/%.0f/%.0f shown=%u/%u/%u target=%.3f/%.3f/%.3f\n",
                              iteration, i, x[i * 3], x[i * 3 + 1], x[i * 3 + 2], at[0], at[1], at[2],
                              target[i * 3], target[i * 3 + 1], target[i * 3 + 2] );

            double local[9], localInv[9];
            for( int col = 0; col < 3; ++col )
            {
                const double span = double( batch[( i * 4 + 1 + col ) * 3 + col] ) - double( batch[( i * 4 ) * 3 + col] );
                for( int row = 0; row < 3; ++row )
                {
                    const double moved = bt709Inverse( batchOut[( i * 4 + 1 + col ) * 3 + row] / 65535.0 );
                    local[row * 3 + col] = span != 0.0 ? ( moved - shownLin[row] ) / span : 0.0;
                }
            }
            const double *useInv = invert3x3( local, localInv ) ? localInv : aInv;
            for( int c = 0; c < 3; ++c )
            {
                double step = 0.0;
                for( int k = 0; k < 3; ++k ) step += useInv[c * 3 + k] * residual[k];
                step = std::max( -16384.0, std::min( 16384.0, step ) );
                x[i * 3 + c] = std::min( 65535.0, std::max( 0.0, x[i * 3 + c] + damping[i] * step ) );
            }
        }
        if( debug )
        {
            int reached = 0;
            for( int i = 0; i < n; ++i ) reached += bestErr[i] <= 1.5 / 255.0;
            std::fprintf( stderr, "[LOOK_SIDECAR_DEBUG] it=%d reachable=%d/%d\n", iteration, reached, n );
        }
    }

    /* 4. The graded render of the camera colour each lattice point decodes from. */
    for( int k = 0; k < n * 3; ++k ) in[k] = toCode( bestX[k] );
    if( !render( graded, in, &out ) )
    {
        if( error ) *error = QStringLiteral("graded render failed");
        return false;
    }

    lut->size = size;
    lut->rgb.resize( n * 3 );
    for( int k = 0; k < n * 3; ++k ) lut->rgb[k] = static_cast<float>( out[k] / 65535.0 );
    /* Reachable = the neutral decode shows the lattice colour within 1.5 8-bit codes. */
    const double reachable = 1.5 / 255.0;
    double sum = 0.0, maxErr = 0.0;
    int count = 0;
    lut->unreachableCount = 0;
    lut->reachable.assign( n, 0 );
    for( int i = 0; i < n; ++i )
    {
        if( bestErr[i] > reachable )
        {
            lut->unreachableCount++;
            continue;
        }
        lut->reachable[i] = 1;
        sum += bestErr[i];
        maxErr = std::max( maxErr, bestErr[i] );
        count++;
    }
    lut->neutralErrorMax = maxErr;
    lut->neutralErrorMean = count ? sum / count : 0.0;
    return true;
}

void sampleLut( const LookLut &lut, const double in[3], double out[3] )
{
    const int s = lut.size;
    double f[3];
    int i0[3], i1[3];
    for( int c = 0; c < 3; ++c )
    {
        const double v = std::min( 1.0, std::max( 0.0, in[c] ) ) * ( s - 1 );
        i0[c] = std::min( s - 2, static_cast<int>( std::floor( v ) ) );
        i1[c] = i0[c] + 1;
        f[c] = v - i0[c];
    }
    auto at = [&]( int r, int g, int b, int c ) { return lut.rgb[( ( b * s + g ) * s + r ) * 3 + c]; };
    for( int c = 0; c < 3; ++c )
    {
        const double c00 = at( i0[0], i0[1], i0[2], c ) * ( 1 - f[0] ) + at( i1[0], i0[1], i0[2], c ) * f[0];
        const double c10 = at( i0[0], i1[1], i0[2], c ) * ( 1 - f[0] ) + at( i1[0], i1[1], i0[2], c ) * f[0];
        const double c01 = at( i0[0], i0[1], i1[2], c ) * ( 1 - f[0] ) + at( i1[0], i0[1], i1[2], c ) * f[0];
        const double c11 = at( i0[0], i1[1], i1[2], c ) * ( 1 - f[0] ) + at( i1[0], i1[1], i1[2], c ) * f[0];
        const double c0 = c00 * ( 1 - f[1] ) + c10 * f[1];
        const double c1 = c01 * ( 1 - f[1] ) + c11 * f[1];
        out[c] = c0 * ( 1 - f[2] ) + c1 * f[2];
    }
}

QByteArray cubeText( const LookLut &lut, const QString &title, const QStringList &commentLines )
{
    QByteArray text;
    for( const QString &line : commentLines ) text += "# " + line.toUtf8() + "\n";
    QString cleanTitle = title;
    cleanTitle.remove( QLatin1Char('"') );
    text += "TITLE \"" + cleanTitle.toUtf8() + "\"\n";
    text += "LUT_3D_SIZE " + QByteArray::number( lut.size ) + "\n";
    text += "DOMAIN_MIN 0.0 0.0 0.0\nDOMAIN_MAX 1.0 1.0 1.0\n";
    for( size_t k = 0; k + 2 < lut.rgb.size(); k += 3 )
    {
        text += QByteArray::number( lut.rgb[k], 'f', 6 ) + ' ' + QByteArray::number( lut.rgb[k + 1], 'f', 6 ) + ' '
              + QByteArray::number( lut.rgb[k + 2], 'f', 6 ) + '\n';
    }
    return text;
}

bool parseCube( const QByteArray &text, LookLut *lut, QString *error )
{
    if( !lut ) return false;
    lut->size = 0;
    lut->rgb.clear();
    const QList<QByteArray> lines = text.split( '\n' );
    for( QByteArray line : lines )
    {
        line = line.trimmed();
        if( line.isEmpty() || line.startsWith( '#' ) || line.startsWith( "TITLE" ) ) continue;
        const QList<QByteArray> parts = line.simplified().split( ' ' );
        if( parts.first() == "LUT_3D_SIZE" && parts.size() == 2 )
        {
            lut->size = parts.at( 1 ).toInt();
            continue;
        }
        if( parts.first() == "DOMAIN_MIN" || parts.first() == "DOMAIN_MAX" )
        {
            const double expected = parts.first() == "DOMAIN_MIN" ? 0.0 : 1.0;
            for( int c = 1; c < parts.size(); ++c )
                if( parts.size() != 4 || parts.at( c ).toDouble() != expected )
                {
                    if( error ) *error = QStringLiteral("unsupported domain: %1").arg( QString::fromUtf8( line ) );
                    return false;
                }
            continue;
        }
        if( parts.size() != 3 )
        {
            if( error ) *error = QStringLiteral("unexpected line: %1").arg( QString::fromUtf8( line ) );
            return false;
        }
        for( const QByteArray &part : parts )
        {
            bool ok = false;
            const float v = part.toFloat( &ok );
            if( !ok )
            {
                if( error ) *error = QStringLiteral("bad number: %1").arg( QString::fromUtf8( part ) );
                return false;
            }
            lut->rgb.push_back( v );
        }
    }
    if( lut->size < 2 || lut->rgb.size() != static_cast<size_t>( lut->size ) * lut->size * lut->size * 3 )
    {
        if( error ) *error = QStringLiteral("LUT_3D_SIZE %1 does not match %2 entries").arg( lut->size ).arg( lut->rgb.size() / 3 );
        return false;
    }
    return true;
}

QString cubePathFor( const QString &dngFolder )
{
    return QDir::cleanPath( dngFolder ) + QStringLiteral(".look-assist.cube");
}

QString notesPathFor( const QString &dngFolder )
{
    return QDir::cleanPath( dngFolder ) + QStringLiteral(".look-assist.txt");
}

bool makeProcessingPair( ReceiptSettings *receipt, mlvObject_t *mlvObject, const processingObject_t *baseProcessing,
                         bool gradeAlreadyApplied, processingObject_t **graded, processingObject_t **neutral,
                         QStringList *unsupported, QString *error )
{
    *graded = nullptr;
    *neutral = nullptr;
    if( !receipt || !mlvObject || !baseProcessing )
    {
        if( error ) *error = QStringLiteral("no clip");
        return false;
    }

    /* A copy: resolving -1 fields, and the look itself, must not write back into the caller's receipt. */
    ReceiptSettings resolved = *receipt;
    processingObject_t *g = processingCloneForAnalysis( baseProcessing );
    processingObject_t *nn = processingCloneForAnalysis( baseProcessing );
    if( !g || !nn )
    {
        if( g ) processingFreeClone( g );
        if( nn ) processingFreeClone( nn );
        if( error ) *error = QStringLiteral("cannot clone the processing object");
        return false;
    }

    if( !gradeAlreadyApplied )
    {
        const ReceiptGradeResult grade = ReceiptGradeApplier::applyGrade( &resolved, mlvObject, g, false );
        for( const QString &stage : grade.unsupported )
            if( stage != QStringLiteral("vidstab") && unsupported ) unsupported->append( stage );
    }
    else
    {
        if( resolved.temperature() == -1 )
        {
            int temperature = 6000, tintValue = 0;
            ReceiptApplier::asShotWhiteBalanceControls( mlvObject, &temperature, &tintValue );
            resolved.setTemperature( temperature );
            resolved.setTint( tintValue );
        }
        if( resolved.camMatrixUsed() == -1 ) resolved.setCamMatrixUsed( isMcrawLoaded( mlvObject ) ? 0 : 1 );
    }

    ReceiptSettings neutralReceipt = neutralDecodeReceipt( resolved );
    ReceiptGradeApplier::applyGrade( &neutralReceipt, mlvObject, nn, false );
    /* The decode's white balance IS the look's (the DNG's AsShotNeutral is written from it), so the neutral
     * side takes the graded object's own balance, not a re-derivation from the receipt. */
    processingSetWhiteBalance( nn, processingGetWhiteBalanceKelvin( g ), processingGetWhiteBalanceTint( g ) );

    *graded = g;
    *neutral = nn;
    return true;
}

SidecarResult writeForCdngExport( ReceiptSettings *receipt, mlvObject_t *mlvObject,
                                  const processingObject_t *baseProcessing, bool gradeAlreadyApplied,
                                  bool lookAssistApplied, const QString &dngFolder )
{
    SidecarResult result;
    if( !lookAssistApplied )
    {
        result.skippedReason = QStringLiteral("look-assist-not-applied");
        return result;
    }
    if( dngFolder.isEmpty() || !QFileInfo( dngFolder ).isDir() )
    {
        result.error = QStringLiteral("DNG folder missing: %1").arg( dngFolder );
        return result;
    }

    processingObject_t *graded = nullptr, *neutral = nullptr;
    QStringList unsupported;
    if( !makeProcessingPair( receipt, mlvObject, baseProcessing, gradeAlreadyApplied, &graded, &neutral,
                             &unsupported, &result.error ) )
        return result;
    if( !unsupported.isEmpty() )
    {
        processingFreeClone( graded );
        processingFreeClone( neutral );
        result.skippedReason = QStringLiteral("grade-unsupported:%1").arg( unsupported.join( QLatin1Char(',') ) );
        return result;
    }

    const bool built = buildLookLut( graded, neutral, kLatticeSize, &result.lut, &result.error );
    const int outProfileGamut = processingGetGamut( graded );
    const QString outTransfer = QString::fromLatin1( processingGetTransferFunction( graded ) );
    const double kelvin = processingGetWhiteBalanceKelvin( graded );
    const double tintValue = processingGetWhiteBalanceTint( graded );
    processingFreeClone( graded );
    processingFreeClone( neutral );
    if( !built ) return result;

    const QString folderName = QFileInfo( QDir::cleanPath( dngFolder ) ).fileName();
    const lookassist::LookAssistFlavorSelection flavor = lookassist::lookAssistSelectFlavor(
        lookassist::lookAssistFlavorEnvironmentValue(), receipt->lookAssistFlavor(), QString() );
    const QString flavorName = lookassist::lookAssistFlavorName( flavor.flavor );
    const int receiptProfile = static_cast<int>( receipt->profile() ) - 1;
    const QString outputDescription = receiptProfile >= 0
        ? QStringLiteral("profile %1, gamut %2").arg( QLatin1String( profileName( receiptProfile ) ),
                                                     QLatin1String( gamutName( outProfileGamut ) ) )
        : QStringLiteral("gamut %1").arg( QLatin1String( gamutName( outProfileGamut ) ) );

    const QStringList comments = {
        QStringLiteral("MLV App Look Assist look for %1 (flavor: %2).").arg( folderName, flavorName ),
        QStringLiteral("INPUT: display-referred decode of the DNGs: Rec.709 primaries (D65), BT.709 OETF, full range,"),
        QStringLiteral("  white balance As Shot (the DNG AsShotNeutral), BaselineExposure NOT applied, highlight recovery off."),
        QStringLiteral("OUTPUT: MLV App's graded render (%1).").arg( outputDescription ),
        QStringLiteral("See %1 for the full input transform and what the LUT holds.").arg( QFileInfo( notesPathFor( dngFolder ) ).fileName() ),
    };
    result.cubePath = cubePathFor( dngFolder );
    result.notesPath = notesPathFor( dngFolder );
    if( !writeAtomically( result.cubePath,
                          cubeText( result.lut, QStringLiteral("MLV App Look Assist - %1").arg( flavorName ), comments ),
                          &result.error ) )
        return result;

    /* Which receipt stages a per-pixel LUT cannot carry, as the receipt states them. */
    QStringList notInLut;
    if( receipt->sharpen() > 0 ) notInLut << QStringLiteral("sharpening");
    if( receipt->denoiserStrength() > 0 || receipt->rbfDenoiserLuma() > 0 || receipt->rbfDenoiserChroma() > 0 )
        notInLut << QStringLiteral("denoise");
    if( receipt->vignetteStrength() != 0 ) notInLut << QStringLiteral("vignette");
    if( receipt->isGradientEnabled() ) notInLut << QStringLiteral("linear gradient");
    if( receipt->caRed() != 0 || receipt->caBlue() != 0 || receipt->caDesaturate() != 0 )
        notInLut << QStringLiteral("chromatic aberration");
    if( receipt->chromaBlur() > 0 ) notInLut << QStringLiteral("chroma blur");
    if( receipt->grainStrength() > 0 ) notInLut << QStringLiteral("grain");
    if( receipt->isHighlightReconstruction() ) notInLut << QStringLiteral("highlight reconstruction");
    if( receipt->clarity() != 0 ) notInLut << QStringLiteral("clarity (local contrast)");
    const bool localTone = receipt->shadows() != 0 || receipt->highlights() != 0;

    QString notes;
    notes += QStringLiteral("MLV App Look Assist look - %1\n").arg( folderName );
    notes += QStringLiteral("Generated %1 by MLV App.\n\n").arg( QDateTime::currentDateTimeUtc().toString( Qt::ISODate ) );
    notes += QStringLiteral("The DNG frames in %1 are untouched raw. This look is a separate, optional starting point.\n\n").arg( folderName );
    notes += QStringLiteral("FILE\n  %1: 3D LUT, %2x%2x%2, domain 0..1.\n\n")
                 .arg( QFileInfo( result.cubePath ).fileName() ).arg( result.lut.size );
    notes += QStringLiteral("INPUT TRANSFORM THE LUT EXPECTS\n"
                            "  Decode the DNGs display-referred:\n"
                            "  - color space: Rec.709 primaries, D65 white\n"
                            "  - gamma: BT.709 OETF (Rec.709), full-range (data) levels 0..1\n"
                            "  - white balance: As Shot (the DNG's AsShotNeutral, which Look Assist set to %1 K, tint %2)\n"
                            "  - exposure: 0, with BaselineExposure NOT applied. The look's exposure is IN the LUT.\n"
                            "    The DNGs carry BaselineExposure %3 EV; a decoder that applies it shows the clip %3 EV\n"
                            "    brighter than the LUT expects, so pull its exposure down by that amount.\n"
                            "  - highlight recovery off.\n"
                            "  DaVinci Resolve: Camera RAW > Decode Using \"Clip\", White Balance \"As Shot\",\n"
                            "  Color Space \"Rec.709\", Gamma \"Rec.709\", Exposure 0, Highlight Recovery off; apply the\n"
                            "  LUT on a node (or as the clip LUT).\n"
                            "  The input side is MLV App's own neutral decode of the clip (default controls, Rec.709\n"
                            "  profile, AgX off, the clip's camera matrix). A decoder whose camera matrix or white-balance\n"
                            "  math differs shows slightly different colours before the LUT; trim the decode to match.\n\n" )
                 .arg( kelvin, 0, 'f', 0 ).arg( tintValue, 0, 'f', 2 )
                 .arg( receipt->exposure() / 100.0, 0, 'f', 2 );
    notes += QStringLiteral("OUTPUT\n  MLV App's graded render: %1, transfer function %2.\n\n").arg( outputDescription, outTransfer );
    notes += QStringLiteral("WHAT THE LUT HOLDS\n"
                            "  Every per-pixel control of the receipt, as MLV App renders it: exposure, contrast and pivot,\n"
                            "  white balance (already in the decode), vibrance, saturation, curves, hue-vs curves, toning,\n"
                            "  profile / gamut / transfer function, AgX, the 3D LUT and film filter.\n" );
    if( localTone )
        notes += QStringLiteral("  Shadows/highlights are local in MLV App; the LUT holds them as they act on large uniform\n"
                                "  areas, so fine detail can differ from MLV App's render.\n" );
    notes += QStringLiteral("  Not in the LUT (spatial, not a colour mapping): %1.\n\n")
                 .arg( notInLut.isEmpty() ? QStringLiteral("none used by this receipt") : notInLut.join( QStringLiteral(", ") ) );
    notes += QStringLiteral("ADOBE (Lightroom / Camera Raw)\n"
                            "  Not provided. DNG profile tags (ProfileToneCurve, ProfileLookTableData) would change the DNG\n"
                            "  files, and a Camera Raw .xmp would restate the look in Adobe's controls, whose math is not\n"
                            "  MLV App's. Neither would carry this look faithfully.\n\n" );
    notes += QStringLiteral("SELF-CHECK\n"
                            "  Lattice points the neutral decode reaches: %1 of %2; their decode error max %3, mean %4\n"
                            "  (0..1 units; 1/255 = 0.0039). The other points lie outside what the camera's decode can show\n"
                            "  and hold the nearest reachable colour's look.\n" )
                 .arg( result.lut.size * result.lut.size * result.lut.size - result.lut.unreachableCount )
                 .arg( result.lut.size * result.lut.size * result.lut.size )
                 .arg( result.lut.neutralErrorMax, 0, 'f', 5 )
                 .arg( result.lut.neutralErrorMean, 0, 'f', 5 );
    if( !writeAtomically( result.notesPath, notes.toUtf8(), &result.error ) ) return result;

    result.written = true;
    return result;
}

QString logLine( const QString &clipBaseName, const SidecarResult &result )
{
    if( result.written )
        return QStringLiteral("[BATCH] LOOK_SIDECAR %1 written cube=%2 lattice=%3 neutralErrMax=%4 unreachable=%5\n")
            .arg( clipBaseName, result.cubePath ).arg( result.lut.size )
            .arg( result.lut.neutralErrorMax, 0, 'f', 5 ).arg( result.lut.unreachableCount );
    if( !result.skippedReason.isEmpty() )
        return QStringLiteral("[BATCH] LOOK_SIDECAR %1 skipped reason=%2\n").arg( clipBaseName, result.skippedReason );
    return QStringLiteral("[BATCH] WARNING LOOK_SIDECAR %1 failed: %2\n").arg( clipBaseName, result.error );
}

} // namespace look_sidecar
