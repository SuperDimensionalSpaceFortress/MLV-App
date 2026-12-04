#include "RawLevelsValidator.h"

#include "../../platform/qt/ReceiptSettings.h"


#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>

namespace rawlevels
{

namespace
{

double steadyNowMs()
{
    using namespace std::chrono;
    return duration<double, std::milli>( steady_clock::now().time_since_epoch() ).count();
}

struct SiteEdge
{
    bool found = false;
    int vStar = -1;
    int p = -1;
};

/* Sum of h over [lo, hi] (clamped). cum has bins + 1 entries. */
uint64_t rangeSum( const std::vector<uint64_t> &cum, int lo, int hi )
{
    const int bins = static_cast<int>( cum.size() ) - 1;
    lo = std::max( lo, 0 );
    hi = std::min( hi, bins - 1 );
    if( hi < lo ) return 0;
    return cum[hi + 1] - cum[lo];
}

template <typename T>
std::vector<uint64_t> prefix( const T *h, int bins )
{
    std::vector<uint64_t> cum( static_cast<size_t>( bins ) + 1, 0 );
    for( int i = 0; i < bins; ++i ) cum[i + 1] = cum[i] + h[i];
    return cum;
}

double edgeThreshold( uint64_t sitePixels )
{
    return std::max( 32.0, 1e-4 * static_cast<double>( sitePixels ) );
}

/* The window [v* - W, v*] is dense enough and >= 8x the density of [v* - 9W, v* - W). */
template <typename T>
bool windowIsEdge( const T *h, const std::vector<uint64_t> &cum, int W, int vStar, uint64_t sitePixels )
{
    (void)h;
    const uint64_t win = rangeSum( cum, vStar - W, vStar );
    if( static_cast<double>( win ) < edgeThreshold( sitePixels ) ) return false;
    const int belowLo = std::max( 0, vStar - 9 * W );
    const int belowHi = vStar - W - 1;
    const int belowBins = belowHi - belowLo + 1;
    const double densWin = static_cast<double>( win ) / static_cast<double>( W + 1 );
    const double densBelow = belowBins > 0
                           ? static_cast<double>( rangeSum( cum, belowLo, belowHi ) ) / static_cast<double>( belowBins )
                           : 0.0;
    return densWin >= 8.0 * densBelow;
}

SiteEdge findSiteEdge( const uint64_t *h, int bins, int W, uint64_t sitePixels )
{
    SiteEdge edge;
    if( sitePixels == 0 ) return edge;
    const std::vector<uint64_t> cum = prefix( h, bins );
    const double threshold = edgeThreshold( sitePixels );

    /* The topmost window that reaches the threshold: nothing above it does. */
    int vHi = -1;
    for( int u = bins - 1; u >= 0; --u )
    {
        if( static_cast<double>( rangeSum( cum, u - W, u ) ) >= threshold )
        {
            vHi = u;
            break;
        }
    }
    if( vHi < 0 ) return edge;

    /* v* = the top of the dense cluster inside that window, so the window [v* - W, v*] holds the whole spike. */
    const int lo = std::max( 0, vHi - W );
    uint64_t peak = 0;
    for( int v = lo; v <= vHi; ++v ) peak = std::max( peak, h[v] );
    if( peak == 0 ) return edge;
    int vStar = lo;
    for( int v = vHi; v >= lo; --v )
    {
        if( h[v] * 10 >= peak )
        {
            vStar = v;
            break;
        }
    }
    if( !windowIsEdge( h, cum, W, vStar, sitePixels ) ) return edge;

    const int wLo = std::max( 0, vStar - W );
    uint64_t windowPeak = 0;
    for( int v = wLo; v <= vStar; ++v ) windowPeak = std::max( windowPeak, h[v] );
    int p = vStar;
    for( int v = wLo; v <= vStar; ++v )
    {
        if( h[v] * 10 >= windowPeak )
        {
            p = v;
            break;
        }
    }
    edge.found = true;
    edge.vStar = vStar;
    edge.p = p;
    return edge;
}

void abstainBoth( Verdict *verdict, const QString &reason )
{
    verdict->black = Decision::Abstain;
    verdict->white = Decision::Abstain;
    verdict->measuredBlack = -1;
    verdict->measuredWhite = -1;
    verdict->blackReason = reason;
    verdict->whiteReason = reason;
}

bool stampMatches( ReceiptSettings *receipt, int headerBlack, int headerWhite )
{
    return receipt->rawLevelsValidatorVersion() == kValidatorVersion
        && receipt->rawLevelsHeaderBlack() == headerBlack
        && receipt->rawLevelsHeaderWhite() == headerWhite;
}

void stamp( ReceiptSettings *receipt, const Verdict &verdict, int headerBlack, int headerWhite )
{
    receipt->setRawLevelsHeaderBlack( headerBlack );
    receipt->setRawLevelsHeaderWhite( headerWhite );
    receipt->setRawLevelsMeasuredBlack( verdict.measuredBlack );
    receipt->setRawLevelsMeasuredWhite( verdict.measuredWhite );
    receipt->setRawLevelsVerdict( verdictText( verdict ) );
    receipt->setRawLevelsValidatorVersion( kValidatorVersion );
}

QString levelText( int blackX10, int white )
{
    const QString black = ( blackX10 % 10 == 0 ) ? QString::number( blackX10 / 10 )
                                                 : QString::number( blackX10 / 10.0, 'f', 1 );
    return QStringLiteral( "%1/%2" ).arg( black ).arg( white );
}

}

int levelScale( int bpp )
{
    switch( bpp )
    {
        case 10: return 16;
        case 12: return 4;
        default: return 1;
    }
}

int canonicalBlack( uint32_t cameraModel, int bpp )
{
    const int s = levelScale( bpp );
    if( cameraModel == 0x80000218 || cameraModel == 0x80000261 ) return 1792 / s;
    return 2048 / s;
}

std::vector<uint32_t> sampleFrames( uint32_t frameCount )
{
    std::vector<uint32_t> frames;
    if( frameCount == 0 ) return frames;
    if( frameCount < 5 )
    {
        for( uint32_t f = 0; f < frameCount; ++f ) frames.push_back( f );
        return frames;
    }
    static const double kFractions[5] = { 0.10, 0.30, 0.50, 0.70, 0.90 };
    for( double fraction : kFractions )
    {
        const uint32_t f = static_cast<uint32_t>( std::lround( fraction * static_cast<double>( frameCount - 1 ) ) );
        if( std::find( frames.begin(), frames.end(), f ) == frames.end() ) frames.push_back( f );
    }
    return frames;
}

const char *decisionName( Decision decision )
{
    switch( decision )
    {
        case Decision::Corrected: return "corrected";
        case Decision::Agrees: return "agrees";
        default: return "abstain";
    }
}

QString verdictText( const Verdict &verdict )
{
    QString black = QString::fromLatin1( decisionName( verdict.black ) );
    if( verdict.black == Decision::Abstain && !verdict.blackReason.isEmpty() ) black += QLatin1Char( ':' ) + verdict.blackReason;
    QString white = QString::fromLatin1( decisionName( verdict.white ) );
    if( verdict.white == Decision::Abstain && !verdict.whiteReason.isEmpty() ) white += QLatin1Char( ':' ) + verdict.whiteReason;
    return QStringLiteral( "b=%1 w=%2" ).arg( black, white );
}

Verdict validate( const Input &input, const FrameReader &reader, const Clock &clock )
{
    const Clock now = clock ? clock : Clock( steadyNowMs );
    const double start = now();

    Verdict verdict;
    verdict.blackToApply = input.headerBlack;
    verdict.whiteToApply = input.headerWhite;

    const std::vector<uint32_t> frames = sampleFrames( input.frameCount );
    verdict.framesRequested = static_cast<int>( frames.size() );

    if( input.bpp != 10 && input.bpp != 12 && input.bpp != 14 )
    {
        abstainBoth( &verdict, QStringLiteral( "bpp" ) );
        verdict.ms = now() - start;
        return verdict;
    }
    if( frames.empty() || !reader || input.width <= 0 || input.height <= 0 )
    {
        abstainBoth( &verdict, QStringLiteral( "frames" ) );
        verdict.ms = now() - start;
        return verdict;
    }

    const int s = levelScale( input.bpp );
    const int bins = 1 << input.bpp;
    const size_t pixels = static_cast<size_t>( input.width ) * static_cast<size_t>( input.height );
    std::vector<uint16_t> buffer( pixels );
    /* One histogram per Bayer site (y & 1, x & 1) per sampled frame; the clip's is their sum. */
    std::vector<std::vector<uint32_t>> frameHist;
    std::vector<std::vector<uint64_t>> frameSitePixels;

    for( const uint32_t frame : frames )
    {
        if( now() - start > kBudgetMs )
        {
            abstainBoth( &verdict, QStringLiteral( "budget" ) );
            verdict.framesUsed = static_cast<int>( frameHist.size() );
            verdict.ms = now() - start;
            return verdict;
        }
        if( !reader( frame, buffer.data() ) ) continue;
        std::vector<uint32_t> hist( static_cast<size_t>( 4 ) * bins, 0 );
        std::vector<uint64_t> sitePixels( 4, 0 );
        for( int y = 0; y < input.height; ++y )
        {
            const uint16_t *row = buffer.data() + static_cast<size_t>( y ) * input.width;
            const int siteRow = ( y & 1 ) * 2;
            for( int x = 0; x < input.width; ++x )
            {
                const int site = siteRow + ( x & 1 );
                const int value = std::min<int>( row[x], bins - 1 );
                ++hist[static_cast<size_t>( site ) * bins + value];
                ++sitePixels[site];
            }
        }
        frameHist.push_back( std::move( hist ) );
        frameSitePixels.push_back( std::move( sitePixels ) );
    }
    verdict.framesUsed = static_cast<int>( frameHist.size() );
    if( now() - start > kBudgetMs )
    {
        abstainBoth( &verdict, QStringLiteral( "budget" ) );
        verdict.ms = now() - start;
        return verdict;
    }
    if( frameHist.empty() || ( input.frameCount >= 2 && frameHist.size() < 2 ) )
    {
        abstainBoth( &verdict, QStringLiteral( "frames" ) );
        verdict.ms = now() - start;
        return verdict;
    }

    std::vector<uint64_t> agg( static_cast<size_t>( 4 ) * bins, 0 );
    uint64_t siteTotal[4] = { 0, 0, 0, 0 };
    for( size_t f = 0; f < frameHist.size(); ++f )
    {
        for( size_t i = 0; i < agg.size(); ++i ) agg[i] += frameHist[f][i];
        for( int site = 0; site < 4; ++site ) siteTotal[site] += frameSitePixels[f][site];
    }

    /* ---- BLACK: the low tail of the non-zero pixels against the camera's canonical black ---- */
    const int c = canonicalBlack( input.cameraModel, input.bpp );
    const int tolB = std::max( 1, 16 / s );
    {
        uint64_t nonZero = 0;
        uint64_t belowHeader = 0;
        std::vector<int> quantiles;
        for( int site = 0; site < 4; ++site )
        {
            const uint64_t *h = agg.data() + static_cast<size_t>( site ) * bins;
            uint64_t siteNonZero = 0;
            for( int v = 1; v < bins; ++v ) siteNonZero += h[v];
            nonZero += siteNonZero;
            for( int v = 1; v < std::min( bins, input.headerBlack - tolB ); ++v ) belowHeader += h[v];
            if( siteNonZero == 0 ) continue;
            const uint64_t rank = std::max<uint64_t>( 1, static_cast<uint64_t>( std::ceil( 0.001 * static_cast<double>( siteNonZero ) ) ) );
            uint64_t cumulative = 0;
            for( int v = 1; v < bins; ++v )
            {
                cumulative += h[v];
                if( cumulative >= rank )
                {
                    quantiles.push_back( v );
                    break;
                }
            }
        }
        int q = -1;
        if( !quantiles.empty() )
        {
            std::sort( quantiles.begin(), quantiles.end() );
            const size_t n = quantiles.size();
            q = ( n % 2 ) ? quantiles[n / 2] : ( quantiles[n / 2 - 1] + quantiles[n / 2] ) / 2;
        }
        const int margin = 64 / s;
        if( std::abs( input.headerBlack - c ) <= tolB )
        {
            verdict.black = Decision::Agrees;
            verdict.measuredBlack = c;
        }
        else if( nonZero > 0 && q >= 0 && input.headerBlack > c + tolB
              && static_cast<double>( belowHeader ) >= 0.005 * static_cast<double>( nonZero )
              && q >= c - margin )
        {
            verdict.black = Decision::Corrected;
            verdict.measuredBlack = c;
        }
        else if( nonZero > 0 && q >= 0 && input.headerBlack < c - tolB
              && q > input.headerBlack + margin
              && q >= c - margin )
        {
            verdict.black = Decision::Corrected;
            verdict.measuredBlack = c;
        }
        else
        {
            verdict.black = Decision::Abstain;
            verdict.blackReason = QStringLiteral( "black_unconfirmed" );
        }
        if( verdict.black == Decision::Corrected ) verdict.blackToApply = c;
    }

    /* ---- WHITE: a clipping edge on >= 2 sites and in >= 2 sampled frames ---- */
    {
        const int W = std::max( 1, 64 / s );
        SiteEdge edges[4];
        int qualifying = 0;
        int p = -1;
        for( int site = 0; site < 4; ++site )
        {
            edges[site] = findSiteEdge( agg.data() + static_cast<size_t>( site ) * bins, bins, W, siteTotal[site] );
            if( !edges[site].found ) continue;
            ++qualifying;
            p = ( p < 0 ) ? edges[site].p : std::min( p, edges[site].p );
        }
        int framesWithEdge = 0;
        if( qualifying >= 2 )
        {
            for( size_t f = 0; f < frameHist.size(); ++f )
            {
                int sitesInFrame = 0;
                for( int site = 0; site < 4; ++site )
                {
                    if( !edges[site].found ) continue;
                    const uint32_t *h = frameHist[f].data() + static_cast<size_t>( site ) * bins;
                    const std::vector<uint64_t> cum = prefix( h, bins );
                    if( windowIsEdge( h, cum, W, edges[site].vStar, frameSitePixels[f][site] ) ) ++sitesInFrame;
                }
                if( sitesInFrame >= 2 ) ++framesWithEdge;
            }
        }
        const int framesNeeded = frameHist.size() >= 2 ? 2 : 1;
        const int blackInEffect = verdict.blackToApply;
        const int tolW = std::max( 64 / s,
                                   static_cast<int>( std::lround( 0.02 * std::max( 0, input.headerWhite - blackInEffect ) ) ) );
        if( qualifying < 2 || framesWithEdge < framesNeeded || p < 0 )
        {
            verdict.white = Decision::Abstain;
            verdict.whiteReason = QStringLiteral( "no_clipped_highlights" );
        }
        else
        {
            verdict.measuredWhite = p;
            if( p - c < 256 / s )
            {
                verdict.white = Decision::Abstain;
                verdict.whiteReason = QStringLiteral( "range" );
            }
            else if( std::abs( input.headerWhite - p ) <= tolW )
            {
                verdict.white = Decision::Agrees;
            }
            else if( input.headerWhite < p - tolW )
            {
                verdict.white = Decision::Abstain;
                verdict.whiteReason = QStringLiteral( "header_below_clip" );
            }
            else if( input.isLj92 && input.headerWhite >= 15000 && p - c > 4200 / s )
            {
                /* A header >= 15000 on LJ92 is either a wrong header over restricted (pre-expansion) data or a genuine
                 * full-range clip with a low edge (fractional ISO): only a restricted-range edge is corrected. */
                verdict.white = Decision::Abstain;
                verdict.whiteReason = QStringLiteral( "ambiguous_restricted_or_fractional_iso" );
            }
            else
            {
                verdict.white = Decision::Corrected;
                verdict.whiteToApply = p;
            }
        }
    }

    verdict.ms = now() - start;
    return verdict;
}

bool clipIsValidatable( mlvObject_t *mlvObject )
{
    if( !mlvObject ) return false;
    if( mlvObject->MLVI.videoClass & ( MLV_VIDEO_CLASS_FLAG_DNGSEQ | MLV_VIDEO_CLASS_FLAG_MCRAW ) ) return false;
    const int bpp = getMlvBitdepth( mlvObject );
    if( bpp != 10 && bpp != 12 && bpp != 14 ) return false;
    return mlvObject->RAWI.xRes > 0 && mlvObject->RAWI.yRes > 0 && getMlvFrames( mlvObject ) > 0
        && getMlvOriginalWhiteLevel( mlvObject ) > 0;
}

Input inputForClip( mlvObject_t *mlvObject )
{
    Input input;
    if( !mlvObject ) return input;
    input.headerBlack = getMlvOriginalBlackLevel( mlvObject );
    input.headerWhite = getMlvOriginalWhiteLevel( mlvObject );
    input.bpp = getMlvBitdepth( mlvObject );
    input.cameraModel = getMlvCameraModel( mlvObject );
    input.isLj92 = ( mlvObject->MLVI.videoClass & MLV_VIDEO_CLASS_FLAG_LJ92 ) != 0;
    input.frameCount = getMlvFrames( mlvObject );
    input.width = mlvObject->RAWI.xRes;
    input.height = mlvObject->RAWI.yRes;
    return input;
}

FrameReader defaultReader( mlvObject_t *mlvObject )
{
    return [mlvObject]( uint32_t frame, uint16_t *buf ) -> bool
    {
        return mlvObject && buf && getMlvRawFrameUint16Uncached( mlvObject, frame, buf ) == 0;
    };
}

bool sourceOwnsLevels( int source )
{
    return source == SourceAuto || source == SourceUser || source == SourceHeaderPinned || source == SourcePasted;
}

Resolution resolveReceiptRawLevels( ReceiptSettings *receipt,
                                    mlvObject_t *mlvObject,
                                    const Policy &policy,
                                    const FrameReader &reader,
                                    const Clock &clock )
{
    Resolution r;
    if( !receipt || !mlvObject )
    {
        r.action = QStringLiteral( "no_clip" );
        return r;
    }
    r.sourceBefore = receipt->rawLevelsSource();
    r.sourceAfter = r.sourceBefore;
    r.beforeBlackX10 = receipt->rawBlack();
    r.beforeWhite = receipt->rawWhite();
    r.rawiBlocks = mlvObject->rawi_block_count;
    if( r.rawiBlocks > 0 )
    {
        r.rawiFirstBlack = mlvObject->rawi_first_black;
        r.rawiFirstWhite = mlvObject->rawi_first_white;
        r.rawiLastBlack = mlvObject->rawi_last_black;
        r.rawiLastWhite = mlvObject->rawi_last_white;
    }

    const Input input = inputForClip( mlvObject );
    r.headerBlack = input.headerBlack;
    r.headerWhite = input.headerWhite;

    auto finish = [&]()
    {
        r.appliedBlackX10 = receipt->rawBlack();
        r.appliedWhite = receipt->rawWhite();
        r.sourceAfter = receipt->rawLevelsSource();
        r.levelsChanged = r.appliedBlackX10 != r.beforeBlackX10 || r.appliedWhite != r.beforeWhite;
        if( r.levelsChanged && receipt->lookAssistBaselineValid() )
        {
            receipt->setLookAssistBaselineRawBlack( r.appliedBlackX10 );
            receipt->setLookAssistBaselineRawWhite( r.appliedWhite );
        }
        r.verdictText = receipt->rawLevelsVerdict();
        r.measuredBlack = receipt->rawLevelsMeasuredBlack();
        r.measuredWhite = receipt->rawLevelsMeasuredWhite();
        return r;
    };

    if( !clipIsValidatable( mlvObject ) )
    {
        r.action = QStringLiteral( "not_applicable" );
        return finish();
    }

    auto measure = [&]()
    {
        r.verdict = validate( input, reader ? reader : defaultReader( mlvObject ), clock );
        r.measured = true;
        stamp( receipt, r.verdict, input.headerBlack, input.headerWhite );
    };
    auto applyVerdict = [&]()
    {
        receipt->setRawBlack( r.verdict.blackToApply * 10 );
        receipt->setRawWhite( r.verdict.whiteToApply );
        receipt->setRawLevelsSource( SourceAuto );
    };
    const bool stampCurrent = stampMatches( receipt, input.headerBlack, input.headerWhite );

    if( policy.forceRemeasure )
    {
        measure();
        applyVerdict();
        r.action = QStringLiteral( "forced" );
        return finish();
    }

    switch( r.sourceBefore )
    {
        case SourceUser:
            if( policy.enabled && !stampCurrent )
            {
                measure();
                r.action = QStringLiteral( "kept_user_measured" );
            }
            else r.action = QStringLiteral( "kept_user" );
            break;
        case SourceHeaderPinned:
            receipt->setRawBlack( input.headerBlack * 10 );
            receipt->setRawWhite( input.headerWhite );
            r.action = QStringLiteral( "header_pinned" );
            break;
        case SourceValidationOff:
            r.action = QStringLiteral( "kept_off" );
            break;
        case SourceAuto:
            if( stampCurrent ) r.action = QStringLiteral( "reuse" );
            else if( policy.enabled )
            {
                measure();
                applyVerdict();
                r.action = QStringLiteral( "remeasured" );
            }
            else r.action = QStringLiteral( "kept_auto" );
            break;
        case SourcePasted:
            if( stampCurrent ) r.action = QStringLiteral( "kept_pasted" );
            else if( policy.enabled )
            {
                measure();
                bool corrected = false;
                if( r.verdict.black == Decision::Corrected )
                {
                    receipt->setRawBlack( r.verdict.blackToApply * 10 );
                    corrected = true;
                }
                if( r.verdict.white == Decision::Corrected )
                {
                    receipt->setRawWhite( r.verdict.whiteToApply );
                    corrected = true;
                }
                if( corrected ) receipt->setRawLevelsSource( SourceAuto );
                r.action = corrected ? QStringLiteral( "pasted_corrected" ) : QStringLiteral( "kept_pasted_measured" );
            }
            else r.action = QStringLiteral( "kept_pasted" );
            break;
        case SourceLegacy:
        default:
        {
            const bool blackIsHeader = receipt->rawBlack() == -1 || receipt->rawBlack() == input.headerBlack * 10;
            const bool whiteIsHeader = receipt->rawWhite() == -1 || receipt->rawWhite() == input.headerWhite;
            if( !blackIsHeader || !whiteIsHeader )
            {
                receipt->setRawLevelsSource( SourceUser );
                if( policy.enabled ) measure();
                r.action = QStringLiteral( "legacy_user" );
            }
            else if( !policy.enabled )
            {
                receipt->setRawLevelsSource( SourceValidationOff );
                r.action = QStringLiteral( "off" );
            }
            else
            {
                measure();
                applyVerdict();
                r.action = QStringLiteral( "validated" );
            }
            break;
        }
    }
    return finish();
}

QString formatRawLevelsFields( const Resolution &r )
{
    const int beforeBlack = r.beforeBlackX10 == -1 ? r.headerBlack * 10 : r.beforeBlackX10;
    const int beforeWhite = r.beforeWhite == -1 ? r.headerWhite : r.beforeWhite;
    const int appliedBlack = r.appliedBlackX10 == -1 ? r.headerBlack * 10 : r.appliedBlackX10;
    const int appliedWhite = r.appliedWhite == -1 ? r.headerWhite : r.appliedWhite;
    QString fields = QStringLiteral( "action=%1 source=%2->%3 header=%4/%5 before=%6 applied=%7 measured=%8/%9 verdict=\"%10\"" )
        .arg( r.action )
        .arg( r.sourceBefore )
        .arg( r.sourceAfter )
        .arg( r.headerBlack )
        .arg( r.headerWhite )
        .arg( levelText( beforeBlack, beforeWhite ) )
        .arg( levelText( appliedBlack, appliedWhite ) )
        .arg( r.measuredBlack )
        .arg( r.measuredWhite )
        .arg( r.verdictText );
    fields += QStringLiteral( " measured_now=%1 frames=%2/%3 ms=%4 version=%5 rawi_blocks=%6 first=%7/%8 last=%9/%10" )
        .arg( r.measured ? 1 : 0 )
        .arg( r.verdict.framesUsed )
        .arg( r.verdict.framesRequested )
        .arg( r.verdict.ms, 0, 'f', 1 )
        .arg( kValidatorVersion )
        .arg( r.rawiBlocks )
        .arg( r.rawiFirstBlack )
        .arg( r.rawiFirstWhite )
        .arg( r.rawiLastBlack )
        .arg( r.rawiLastWhite );
    return fields;
}

QString tooltipText( ReceiptSettings *receipt )
{
    if( !receipt ) return QString();
    const QString verdict = receipt->rawLevelsVerdict();
    const int headerBlack = receipt->rawLevelsHeaderBlack();
    const int headerWhite = receipt->rawLevelsHeaderWhite();
    const int black = receipt->rawBlack();
    const int white = receipt->rawWhite();
    if( receipt->rawLevelsSource() == SourceAuto && verdict.contains( QStringLiteral( "corrected" ) ) )
        return QStringLiteral( "levels corrected: header %1/%2 -> %3" )
            .arg( headerBlack ).arg( headerWhite ).arg( levelText( black, white ) );
    if( receipt->rawLevelsSource() == SourceAuto && verdict.contains( QStringLiteral( "abstain:" ) ) )
    {
        const int at = verdict.indexOf( QStringLiteral( "abstain:" ) );
        return QStringLiteral( "levels unverified: %1" )
            .arg( verdict.mid( at + 8 ).section( QLatin1Char( ' ' ), 0, 0 ) );
    }
    if( receipt->rawLevelsSource() == SourceUser && !verdict.isEmpty() )
    {
        const int suggestedBlack = receipt->rawLevelsMeasuredBlack() >= 0 && verdict.startsWith( QStringLiteral( "b=corrected" ) )
                                 ? receipt->rawLevelsMeasuredBlack() : headerBlack;
        const int suggestedWhite = receipt->rawLevelsMeasuredWhite() >= 0 && verdict.contains( QStringLiteral( "w=corrected" ) )
                                 ? receipt->rawLevelsMeasuredWhite() : headerWhite;
        if( suggestedBlack * 10 != black || suggestedWhite != white )
            return QStringLiteral( "hand-set; data suggests %1/%2" ).arg( suggestedBlack ).arg( suggestedWhite );
    }
    return QString();
}

}
