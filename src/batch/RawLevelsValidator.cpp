#include "RawLevelsValidator.h"

#include "../../platform/qt/ReceiptSettings.h"

#include <QCryptographicHash>
#include <QDateTime>
#include <QFile>
#include <QFileInfo>
#include <QMutex>
#include <QMutexLocker>
#include <QStringList>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <exception>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <set>
#include <tuple>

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

int aboveGap( int W )
{
    return std::max( 2, W / 8 );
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
    /* adversary A1 (e490bb98): a clip edge has NOTHING above it. Samples above v* + W (a brighter patch too small to
     * reach the window threshold) disprove it. */
    /* r1 pass 2 A3 (a054d98f): "above" starts just past the spike's own noise (v* + max(2, W/8)), not past a whole window */
    /* r10 (sol r9 blocker 2): the top code counts too. Before r10 it was skipped as "stuck / hot pixels", so a material
     * patch AT the top code (16383 on 14 bits) was invisible while the same patch one code lower disproved the edge. Hot
     * pixels stay tolerated by the same 1e-4 share of the site (about 52 per Bayer site of a 1080p frame). */
    const uint64_t above = rangeSum( cum, vStar + aboveGap( W ), bins - 1 );
    if( static_cast<double>( above ) > 1e-4 * static_cast<double>( sitePixels ) ) return edge;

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

/* adversary A7 (e490bb98): a reusable stamp names THIS clip (clipKey) and a complete result (both levels written and a
 * verdict on record); a receipt carried to another clip with the same header, or a partial receipt, is re-measured. */
/* r1 pass 2 A2 (a054d98f): the stored verdict must be exactly "b=<decision>[:reason] w=<decision>[:reason]" with known
 * decisions; anything else (a partial / hand-edited receipt) is not a result. */
bool parseStoredVerdict( const QString &text, QString *black, QString *white )
{
    const QStringList tokens = text.split( QLatin1Char( ' ' ), Qt::SkipEmptyParts );
    if( tokens.size() != 2 || !tokens[0].startsWith( QLatin1String( "b=" ) ) || !tokens[1].startsWith( QLatin1String( "w=" ) ) )
        return false;
    const QString b = tokens[0].mid( 2 ).section( QLatin1Char( ':' ), 0, 0 );
    const QString w = tokens[1].mid( 2 ).section( QLatin1Char( ':' ), 0, 0 );
    auto known = []( const QString &d )
    {
        return d == QLatin1String( "corrected" ) || d == QLatin1String( "agrees" ) || d == QLatin1String( "abstain" );
    };
    if( !known( b ) || !known( w ) ) return false;
    /* r4 (pass 6 A2, 877fb79e): each token is EXACTLY what verdictText writes: "corrected", "agrees", "abstain" or
     * "abstain:<one known reason>" (one colon, no suffix after the reason), so "abstain:budget:x" cannot dodge the
     * incomplete-reason check and "corrected:x" is not a result. */
    auto wellFormed = []( const QString &token, const QString &decision )
    {
        const QString body = token.mid( 2 );
        if( body == decision ) return true;
        if( decision != QLatin1String( "abstain" ) ) return false;
        static const char *const kReasons[] = { "bpp", "frames", "budget", "error", "black_unconfirmed",
                                                "brighter_than_edge", "no_clipped_highlights", "range",
                                                "header_below_clip", "ambiguous_restricted_or_fractional_iso", "pair" };
        for( const char *reason : kReasons )
            if( body == QLatin1String( "abstain:" ) + QLatin1String( reason ) ) return true;
        return false;
    };
    if( !wellFormed( tokens[0], b ) || !wellFormed( tokens[1], w ) ) return false;
    if( black ) *black = b;
    if( white ) *white = w;
    return true;
}

/* r2 pass 3 A2 (f89f0590): the abstention reasons of an INCOMPLETE measurement (verdictIsComplete); a stored verdict
 * carrying one is never a reusable result, whatever version it claims. */
bool incompleteReason( const QString &reason )
{
    return reason == QLatin1String( "frames" ) || reason == QLatin1String( "budget" ) || reason == QLatin1String( "error" );
}

/* r2 pass 3 A2: the stored verdict is a measured result: well-formed, no incomplete-measurement reason, and every
 * corrected / agrees decision names its measurement (validate sets measuredBlack / measuredWhite for both). */
bool storedVerdictIsMeasured( ReceiptSettings *receipt, QString *black, QString *white )
{
    QString b;
    QString w;
    if( !parseStoredVerdict( receipt->rawLevelsVerdict(), &b, &w ) ) return false;
    const QStringList tokens = receipt->rawLevelsVerdict().split( QLatin1Char( ' ' ), Qt::SkipEmptyParts );
    if( incompleteReason( tokens[0].mid( 2 ).section( QLatin1Char( ':' ), 1 ) )
     || incompleteReason( tokens[1].mid( 2 ).section( QLatin1Char( ':' ), 1 ) ) )
        return false;
    if( b != QLatin1String( "abstain" ) && receipt->rawLevelsMeasuredBlack() < 0 ) return false;
    if( w != QLatin1String( "abstain" ) && receipt->rawLevelsMeasuredWhite() < 0 ) return false;
    if( black ) *black = b;
    if( white ) *white = w;
    return true;
}

/* r4 (pass 6 A2, 877fb79e): the pair the resolver may leave applied: the header pair, or one whose gap (in tenths) is at
 * least 256 codes at 14 bits. finish() refuses to WRITE any other pair, and a stored stamp over such a pair is not a
 * reusable result either (a hand-edited inverted pair would otherwise be kept with zero reads). */
bool pairIsWritable( int blackX10, int white, int headerBlack, int headerWhite, int bpp )
{
    if( static_cast<int64_t>( blackX10 ) == static_cast<int64_t>( headerBlack ) * 10 && white == headerWhite ) return true;
    return static_cast<int64_t>( white ) * 10 - static_cast<int64_t>( blackX10 ) >= ( 256 / levelScale( bpp ) ) * 10;
}

int scaleBlackX10( int black )
{
    const int64_t scaled = static_cast<int64_t>( black ) * 10;
    return static_cast<int>( std::max<int64_t>( std::numeric_limits<int>::min(),
                                                std::min<int64_t>( scaled, std::numeric_limits<int>::max() ) ) );
}

/* r12 (sol r9 B5): the stamps THIS process measured. A receipt carries its stamp in from disk, another session or another
 * build, and every field of it (version, clip key, header pair, measured pair, verdict) is a claim a hand edit can forge;
 * a forged "w=corrected" with measuredWhite == rawWhite == 12000 under the real key was reused with zero reads. Only a
 * stamp this process wrote from its own COMPLETE measurement is reused, or shown in the badge as a measurement. Keyed by
 * the exact tuple stamp() writes; process-local and mutex-guarded (the GUI and batch threads both resolve). */
using StampRecord = std::tuple<QString, int, int, int, int, int, QString>;

StampRecord stampRecord( ReceiptSettings *receipt )
{
    return StampRecord( receipt->rawLevelsClipKey(), receipt->rawLevelsValidatorVersion(), receipt->rawLevelsHeaderBlack(),
                        receipt->rawLevelsHeaderWhite(), receipt->rawLevelsMeasuredBlack(),
                        receipt->rawLevelsMeasuredWhite(), receipt->rawLevelsVerdict() );
}

QMutex &measuredStampsMutex()
{
    static QMutex mutex;
    return mutex;
}

std::set<StampRecord> &measuredStamps()
{
    static std::set<StampRecord> stamps;
    return stamps;
}

void recordMeasuredStamp( ReceiptSettings *receipt )
{
    const StampRecord record = stampRecord( receipt );
    QMutexLocker lock( &measuredStampsMutex() );
    measuredStamps().insert( record );
}

bool stampMeasuredHere( ReceiptSettings *receipt )
{
    if( receipt->rawLevelsValidatorVersion() != kValidatorVersion ) return false;
    const StampRecord record = stampRecord( receipt );
    QMutexLocker lock( &measuredStampsMutex() );
    return measuredStamps().count( record ) != 0;
}

/* r15 (sol r14 B4): a pasted pair is a CLAIM judged against the data, so a stamp vouches only for the claim it judged
 * (and for the pair that judgement left applied). A stamp judged for a pasted 2048/6010 kept a later pasted 2048/16200 on
 * the same clip with zero reads. Keyed by the stamp tuple plus the pair (rawBlack x10, rawWhite) as the receipt holds it. */
using ClaimRecord = std::tuple<StampRecord, int, int>;

std::set<ClaimRecord> &judgedClaims()
{
    static std::set<ClaimRecord> claims;
    return claims;
}

void recordJudgedClaim( ReceiptSettings *receipt, int blackX10, int white )
{
    const ClaimRecord record( stampRecord( receipt ), blackX10, white );
    QMutexLocker lock( &measuredStampsMutex() );
    judgedClaims().insert( record );
}

bool claimJudgedHere( ReceiptSettings *receipt )
{
    const ClaimRecord record( stampRecord( receipt ), receipt->rawBlack(), receipt->rawWhite() );
    QMutexLocker lock( &measuredStampsMutex() );
    return judgedClaims().count( record ) != 0;
}

bool stampMatches( ReceiptSettings *receipt, int headerBlack, int headerWhite, const QString &key, int bpp )
{
    /* r6 pass 7 (b6d19a48 A6): the pair check guards a reused AUTO result only. A User / Pasted pair is deliberate and
     * kept whatever the measurement says, so re-measuring it on every open (five uncached reads) changes nothing. */
    const bool deliberate = receipt->rawLevelsSource() == SourceUser || receipt->rawLevelsSource() == SourcePasted;
    /* r16 (adversary dcdaa39e A2): a pasted receipt is vouched for by a judgement that left its pair standing
     * (claimJudgedHere); every other source by a stamp whose verdict judged the header (stampMeasuredHere). A stamp judged
     * against a pasted claim never vouches for the header, and a header judgement never for a pasted claim. */
    const bool vouched = receipt->rawLevelsSource() == SourcePasted ? claimJudgedHere( receipt ) : stampMeasuredHere( receipt );
    if( receipt->rawLevelsValidatorVersion() != kValidatorVersion
     || ( !deliberate && !pairIsWritable( receipt->rawBlack(), receipt->rawWhite(), headerBlack, headerWhite, bpp ) )
     || receipt->rawLevelsHeaderBlack() != headerBlack
     || receipt->rawLevelsHeaderWhite() != headerWhite
     || receipt->rawLevelsClipKey() != key
     || key.endsWith( QStringLiteral( "|h!" ) ) /* r8 (b6d19a48 A5): an unreadable payload never vouches for a stamp */
     || receipt->rawBlack() == -1
     || receipt->rawWhite() == -1
     || !storedVerdictIsMeasured( receipt, nullptr, nullptr )
     || !vouched /* r12 (sol r9 B5): a receipt-borne claim is never a measurement */ )
        return false;
    return true;
}

/* r1 pass 2 A2: an AUTO result is reused only when every component owned by its verdict matches what that verdict
 * implied; abstained components may be adjusted by Look Assist without invalidating the stamp on every clip switch. */
bool autoLevelsMatchStamp( ReceiptSettings *receipt )
{
    QString b;
    QString w;
    if( !parseStoredVerdict( receipt->rawLevelsVerdict(), &b, &w ) ) return false;
    const LevelsOwnership owned = levelsOwnership( receipt );
    if( !owned.black && !owned.white ) return false;
    if( owned.black )
    {
        const int black = b == QLatin1String( "corrected" ) ? receipt->rawLevelsMeasuredBlack() : receipt->rawLevelsHeaderBlack();
        if( static_cast<int64_t>( receipt->rawBlack() ) != static_cast<int64_t>( black ) * 10 ) return false;
    }
    if( owned.white )
    {
        const int white = w == QLatin1String( "corrected" ) ? receipt->rawLevelsMeasuredWhite() : receipt->rawLevelsHeaderWhite();
        if( receipt->rawWhite() != white ) return false;
    }
    return true;
}

/* adversary A8 (e490bb98): an incomplete measurement (read failure, budget, one-frame view) is recorded but stamped with
 * version 0, so the next open measures again instead of reusing it. */
void stamp( ReceiptSettings *receipt, const Verdict &verdict, int headerBlack, int headerWhite, const QString &key,
            bool complete )
{
    receipt->setRawLevelsHeaderBlack( headerBlack );
    receipt->setRawLevelsHeaderWhite( headerWhite );
    receipt->setRawLevelsMeasuredBlack( verdict.measuredBlack );
    receipt->setRawLevelsMeasuredWhite( verdict.measuredWhite );
    receipt->setRawLevelsVerdict( verdictText( verdict ) );
    receipt->setRawLevelsClipKey( key );
    receipt->setRawLevelsValidatorVersion( complete ? kValidatorVersion : 0 );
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
    /* r1 pass 2 A13 (a054d98f): exact integer rounding, round( k * (n - 1) / 10 ) half up, for k = 1, 3, 5, 7, 9 (binary64
     * gives 0.7 * 45 = 31.499999999999996, which rounded down) */
    static const uint64_t kTenths[5] = { 1, 3, 5, 7, 9 };
    for( const uint64_t k : kTenths )
    {
        const uint32_t f = static_cast<uint32_t>( ( k * static_cast<uint64_t>( frameCount - 1 ) + 5 ) / 10 );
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
        if( now() - start >= kBudgetMs ) /* adversary A9: the budget is reached AT 2000 ms */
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
    if( now() - start >= kBudgetMs )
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
            const int64_t belowLimit = std::min<int64_t>( bins, static_cast<int64_t>( input.headerBlack ) - tolB );
            for( int v = 1; v < belowLimit; ++v ) belowHeader += h[v];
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
        /* adversary A6 (e490bb98): the canonical black is only evidence when the data's low tail actually sits at it;
         * a bright clip with nothing near the pedestal (or no non-zero sample at all) proves nothing. */
        /* r1 pass 2 A4 (a054d98f): EVERY site's own low tail must sit in the window (no invented midpoint of two
         * clusters), and an AGREES needs that evidence too. */
        /* r6 (pass 6 A7, 877fb79e): a site with no non-zero sample has no low tail, so it cannot corroborate the
         * canonical black; all four sites must give one, or the black abstains. */
        bool tailAtCanonical = nonZero > 0 && quantiles.size() == 4;
        for( const int siteQ : quantiles ) tailAtCanonical = tailAtCanonical && siteQ >= c - margin && siteQ <= c + margin;
        const int64_t headerBlack64 = input.headerBlack;
        if( std::abs( headerBlack64 - c ) <= tolB && tailAtCanonical )
        {
            verdict.black = Decision::Agrees;
            verdict.measuredBlack = c;
        }
        else if( tailAtCanonical && headerBlack64 > static_cast<int64_t>( c ) + tolB
              && static_cast<double>( belowHeader ) >= 0.005 * static_cast<double>( nonZero ) )
        {
            verdict.black = Decision::Corrected;
            verdict.measuredBlack = c;
        }
        else if( tailAtCanonical && headerBlack64 < static_cast<int64_t>( c ) - tolB
              && q > headerBlack64 + margin )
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
        int p = -1;
        for( int site = 0; site < 4; ++site )
        {
            edges[site] = findSiteEdge( agg.data() + static_cast<size_t>( site ) * bins, bins, W, siteTotal[site] );
            if( !edges[site].found ) continue;
            p = ( p < 0 ) ? edges[site].p : std::min( p, edges[site].p );
        }
        /* adversary A2 (e490bb98): the edge that becomes the white must itself be corroborated: only the sites whose
         * edge is AT p (within W) count, on >= 2 sites, and the frame votes use those sites only. */
        bool atP[4] = { false, false, false, false };
        int qualifying = 0;
        for( int site = 0; site < 4; ++site )
        {
            atP[site] = edges[site].found && std::abs( edges[site].p - p ) <= W;
            if( atP[site] ) ++qualifying;
        }
        /* r2 pass 3 A1 (f89f0590): material data above the chosen edge on ANY site (a site with its own, brighter edge
         * included) disproves it: the sensor clips every Bayer site at the same white. */
        bool brighterThanEdge = false;
        if( qualifying >= 2 )
        {
            int edgeTop = -1;
            for( int site = 0; site < 4; ++site )
                if( atP[site] ) edgeTop = std::max( edgeTop, edges[site].vStar );
            for( int site = 0; site < 4 && !brighterThanEdge; ++site )
            {
                const std::vector<uint64_t> cum = prefix( agg.data() + static_cast<size_t>( site ) * bins, bins );
                const uint64_t above = rangeSum( cum, edgeTop + aboveGap( W ), bins - 1 ); /* r10: top code included */
                if( static_cast<double>( above ) > 1e-4 * static_cast<double>( siteTotal[site] ) ) brighterThanEdge = true;
                /* r6 (pass 6 A8, 877fb79e): the same limit holds in EVERY sampled frame, so a brighter patch in one frame
                 * is not diluted by the frames without it (30 samples of 65536 in one frame disprove the edge, while
                 * 30 of 5 x 65536 in the aggregate would not). */
                for( size_t f = 0; f < frameHist.size() && !brighterThanEdge; ++f )
                {
                    const std::vector<uint64_t> frameCum =
                        prefix( frameHist[f].data() + static_cast<size_t>( site ) * bins, bins );
                    const uint64_t frameAbove = rangeSum( frameCum, edgeTop + aboveGap( W ), bins - 1 );
                    if( static_cast<double>( frameAbove ) > 1e-4 * static_cast<double>( frameSitePixels[f][site] ) )
                        brighterThanEdge = true;
                }
            }
        }
        int framesWithEdge = 0;
        if( qualifying >= 2 && !brighterThanEdge )
        {
            for( size_t f = 0; f < frameHist.size(); ++f )
            {
                int sitesInFrame = 0;
                for( int site = 0; site < 4; ++site )
                {
                    if( !atP[site] ) continue;
                    const uint32_t *h = frameHist[f].data() + static_cast<size_t>( site ) * bins;
                    const std::vector<uint64_t> cum = prefix( h, bins );
                    /* r1 pass 2 A3: a voting frame has no brighter samples above the edge either */
                    const uint64_t frameAbove = rangeSum( cum, edges[site].vStar + aboveGap( W ), bins - 1 );
                    if( windowIsEdge( h, cum, W, edges[site].vStar, frameSitePixels[f][site] )
                     && static_cast<double>( frameAbove ) <= 1e-4 * static_cast<double>( frameSitePixels[f][site] ) )
                        ++sitesInFrame;
                }
                if( sitesInFrame >= 2 ) ++framesWithEdge;
            }
        }
        /* adversary A3 (e490bb98): a white correction needs the edge in two sampled frames, always (a one-frame clip or
         * a one-frame Fast Open view abstains). */
        const int framesNeeded = 2;
        const int blackInEffect = verdict.blackToApply;
        const int tolW = std::max(
            64 / s,
            static_cast<int>( std::lround( 0.02 * std::max<int64_t>(
                0, static_cast<int64_t>( input.headerWhite ) - static_cast<int64_t>( blackInEffect ) ) ) ) );
        if( brighterThanEdge )
        {
            verdict.white = Decision::Abstain;
            verdict.whiteReason = QStringLiteral( "brighter_than_edge" );
        }
        else if( qualifying < 2 || framesWithEdge < framesNeeded || p < 0 )
        {
            verdict.white = Decision::Abstain;
            verdict.whiteReason = QStringLiteral( "no_clipped_highlights" );
        }
        else
        {
            verdict.measuredWhite = p;
            /* adversary A20 (e490bb98): the range is checked against the black that will be IN EFFECT with this white
             * (the header's when black abstains), so the resolver never writes an inverted pair. */
            const int64_t headerWhite64 = input.headerWhite;
            if( static_cast<int64_t>( p ) - blackInEffect < 256 / s || p - c < 256 / s )
            {
                verdict.white = Decision::Abstain;
                verdict.whiteReason = QStringLiteral( "range" );
            }
            else if( std::abs( headerWhite64 - p ) <= tolW )
            {
                verdict.white = Decision::Agrees;
            }
            else if( headerWhite64 < static_cast<int64_t>( p ) - tolW )
            {
                verdict.white = Decision::Abstain;
                verdict.whiteReason = QStringLiteral( "header_below_clip" );
            }
            /* adversary A5 (e490bb98): llrawproc decides restricted lossless on the 14-bit-equivalent white, so the guard
             * compares headerWhite * s (10 / 12-bit headers scale to 14-bit) with 15000.
             * r18 (Codex K6): widen headerWhite * s to int64_t so pasted INT_MAX on 10-/12-bit clips never overflows. */
            else if( input.isLj92 && headerWhite64 * s >= 15000 && p - c > 4200 / s )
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

    /* r1 pass 2 A5 (a054d98f): the verdict never asks for an inverted (or near-inverted) pair: a black correction that
     * would meet the white in effect is refused, then a white correction that would. */
    {
        const int minGap = 256 / s;
        if( static_cast<int64_t>( verdict.whiteToApply ) - static_cast<int64_t>( verdict.blackToApply ) < minGap
         && verdict.black == Decision::Corrected )
        {
            verdict.black = Decision::Abstain;
            verdict.blackReason = QStringLiteral( "pair" );
            verdict.measuredBlack = -1;
            verdict.blackToApply = input.headerBlack;
        }
        if( static_cast<int64_t>( verdict.whiteToApply ) - static_cast<int64_t>( verdict.blackToApply ) < minGap
         && verdict.white == Decision::Corrected )
        {
            verdict.white = Decision::Abstain;
            verdict.whiteReason = QStringLiteral( "pair" );
            verdict.whiteToApply = input.headerWhite;
        }
    }

    verdict.ms = now() - start;
    /* adversary A9: a decision reached after the budget is not a decision (a slow reader or classification overran it) */
    if( verdict.ms >= kBudgetMs )
    {
        abstainBoth( &verdict, QStringLiteral( "budget" ) );
        verdict.blackToApply = input.headerBlack;
        verdict.whiteToApply = input.headerWhite;
    }
    return verdict;
}

bool verdictIsComplete( const Verdict &verdict, uint32_t frameCount )
{
    /* adversary A4 / A8: only a measurement over the clip's real sampled frames counts; a read failure, the budget or a
     * one-frame view (a Fast Open index) is re-measured on the next open instead of being reused forever. */
    if( incompleteReason( verdict.blackReason ) || incompleteReason( verdict.whiteReason ) )
        return false;
    if( frameCount < 2 ) return false;
    return verdict.framesUsed >= 2 && verdict.framesUsed == verdict.framesRequested;
}

namespace
{

/* r8 (adversary b6d19a48 A5): size and modification time do not identify content (an edit can keep both), so the key
 * also carries a SHA-256 over the on-disk payload bytes of every frame sampleFrames() picks, the frames a measurement
 * reads. A frame's file is named as clipKey names a chunk (chunk_num 0 = the path, i >= 1 = the path's last two
 * characters replaced by i - 1). "|h!" = a payload that could not be read: stampMatches never reuses such a key. No
 * index (a clip not opened from a recording, the unit-test seam) adds nothing. */
constexpr uint32_t kMaxDigestFrameBytes = 512u << 20;

/* r10 (sol r9 blocker 7): the bytes the decoder reads for an uncompressed frame are the geometry's packed size from the
 * frame offset (getMlvRawFrameUint16Direct), whatever the index says; 0 for an encoded (LJ92 / JPEG2K) clip, which
 * reads frame_size. */
uint64_t uncompressedPackedBytes( mlvObject_t *mlvObject )
{
    if( mlvObject->MLVI.videoClass & ( MLV_VIDEO_CLASS_FLAG_LJ92 | MLV_VIDEO_CLASS_FLAG_JPEG2K ) ) return 0;
    const int bpp = mlvObject->RAWI.raw_info.bits_per_pixel;
    if( mlvObject->RAWI.xRes <= 0 || mlvObject->RAWI.yRes <= 0 || bpp <= 0 ) return 0;
    return static_cast<uint64_t>( mlvObject->RAWI.xRes ) * static_cast<uint64_t>( mlvObject->RAWI.yRes )
         * static_cast<uint64_t>( bpp ) / 8u;
}

QString payloadDigest( mlvObject_t *mlvObject, const std::function<bool()> &cancelled )
{
    if( !mlvObject->path || !mlvObject->video_index ) return QString();
    const QString base = QString::fromLocal8Bit( mlvObject->path );
    QCryptographicHash hash( QCryptographicHash::Sha256 );
    const QString unreadable = QStringLiteral( "|h!" );
    for( const uint32_t f : sampleFrames( getMlvFrames( mlvObject ) ) )
    {
        if( cancelled && cancelled() ) return unreadable;   /* r6 (A11): no sampled read starts once cancelled */
        const frame_index_t &entry = mlvObject->video_index[f];
        QString file;
        if( entry.chunk_num == 0 ) file = base;
        else if( entry.chunk_num < mlvObject->filenum && base.size() >= 2 )
            file = base.left( base.size() - 2 ) + QStringLiteral( "%1" ).arg( entry.chunk_num - 1, 2, 10, QLatin1Char( '0' ) );
        else return unreadable;
        /* r10 (sol r9 blocker 7): hash every byte the decoder unpacks, also past a short indexed extent */
        const uint64_t extent = std::max<uint64_t>( entry.frame_size, uncompressedPackedBytes( mlvObject ) );
        if( entry.frame_size == 0 || extent > kMaxDigestFrameBytes
         || entry.frame_offset > static_cast<uint64_t>( std::numeric_limits<qint64>::max() ) )
            return unreadable;
        QFile in( file );
        if( !in.open( QIODevice::ReadOnly ) ) return unreadable;
        if( cancelled && cancelled() ) return unreadable;   /* r8 (adversary d6f72f9e A6): an open that returned late seeks nothing */
        if( !in.seek( static_cast<qint64>( entry.frame_offset ) ) ) return unreadable;
        qint64 left = static_cast<qint64>( extent );
        while( left > 0 )
        {
            if( cancelled && cancelled() ) return unreadable;
            const QByteArray block = in.read( std::min<qint64>( left, 1 << 20 ) );
            if( block.isEmpty() ) return unreadable;
            hash.addData( block );
            left -= block.size();
        }
    }
    return QStringLiteral( "|h" ) + QString::fromLatin1( hash.result().toHex() );
}

/* r15 (sol r14 B5): the decoder maps every unpacked sample through the clip's CURV linearisation table
 * (getMlvRawFrameUint16Direct: lut[sample]), so the samples a measurement judges depend on the table as much as on the
 * payload bytes. An in-place CURV edit that keeps the file size, time, GUID and sampled payload bytes kept the old stamp
 * (a 6000 edge reused after CURV[6000] became 7000). "|v" + SHA-256 over the whole table the reader allocated
 * (MLV_LINEARISE_LUT_ENTRIES entries); no table adds nothing, so a clip without CURV keeps its key. */
QString linearisationDigest( mlvObject_t *mlvObject )
{
    if( !mlvObject->linearise_lut ) return QString();
    QCryptographicHash hash( QCryptographicHash::Sha256 );
    hash.addData( QByteArray::fromRawData( reinterpret_cast<const char *>( mlvObject->linearise_lut ),
                                           static_cast<int>( MLV_LINEARISE_LUT_ENTRIES * sizeof( uint16_t ) ) ) );
    return QStringLiteral( "|v" ) + QString::fromLatin1( hash.result().toHex() );
}

}

static std::atomic<int> g_clipKeyCount{ 0 };
int clipKeyCountForTesting() { return g_clipKeyCount.load(); }
void resetClipKeyCountForTesting() { g_clipKeyCount.store( 0 ); }

QString clipKey( mlvObject_t *mlvObject )
{
    return clipKey( mlvObject, std::function<bool()>() );
}

QString clipKey( mlvObject_t *mlvObject, const std::function<bool()> &cancelled )
{
    if( !mlvObject ) return QString();
    ++g_clipKeyCount;
    /* r8 (adversary d6f72f9e A6): cancelled before the first pathname query (the base file's size and time below): no query
     * starts, and the key is the unreadable marker alone, which equals no clip's key */
    if( cancelled && cancelled() ) return QStringLiteral( "|h!" );
    /* r1 pass 2 A1 (a054d98f): the identity is the recording's MLVI file GUID (not the file name, which another clip or
     * a replaced file can share), plus frames and size; formatted in ONE pass, so no field can inject a %n. */
    /* r2 pass 3 A3 (f89f0590): plus the file's size and modification time, so an edited replacement that keeps the GUID,
     * name, header, frames and size is re-measured (a copy that changes the time only costs one re-measurement). */
    const QFileInfo file = mlvObject->path ? QFileInfo( QString::fromLocal8Bit( mlvObject->path ) ) : QFileInfo();
    const QString name = mlvObject->path ? file.fileName() : QString();
    const QString bytes = mlvObject->path && file.exists() ? QString::number( file.size() ) : QString();
    const QString mtime = mlvObject->path && file.exists() ? QString::number( file.lastModified().toMSecsSinceEpoch() ) : QString();
    /* r4 (Grok G5 / pass 6 A1, 877fb79e): plus every chunk file the clip reads frames from (file[1..filenum), named
     * as load_all_chunks names them: the path's last two characters replaced by 00, 01, ...), so replacing a .M00 / .M01
     * chunk in place re-measures instead of reusing a stale stamp. A single-file clip's key is unchanged. */
    QString chunks;
    if( mlvObject->path && mlvObject->filenum > 1 )
    {
        const QString base = QString::fromLocal8Bit( mlvObject->path );
        for( int i = 1; i < mlvObject->filenum && base.size() >= 2; ++i )
        {
            if( cancelled && cancelled() ) break;   /* r6 (A11): no chunk query starts once cancelled */
            const QFileInfo chunk( base.left( base.size() - 2 ) + QStringLiteral( "%1" ).arg( i - 1, 2, 10, QLatin1Char( '0' ) ) );
            chunks += QStringLiteral( "|c%1:%2:%3" ).arg( QString::number( i ),
                                                          chunk.exists() ? QString::number( chunk.size() ) : QString(),
                                                          chunk.exists() ? QString::number( chunk.lastModified().toMSecsSinceEpoch() )
                                                                         : QString() );
        }
    }
    return QStringLiteral( "%1|%2|%3|%4x%5|%6|%7" ).arg( QString::number( static_cast<qulonglong>( mlvObject->MLVI.fileGuid ), 16 ),
                                                        name,
                                                        QString::number( getMlvFrames( mlvObject ) ),
                                                        QString::number( mlvObject->RAWI.xRes ),
                                                        QString::number( mlvObject->RAWI.yRes ),
                                                        bytes,
                                                        mtime ) + chunks
         /* r15 (sol r14 B5, sibling sweep): the other header fields the decoder unpacks the payload with (the bit depth
          * and the video class: packed width, LJ92 / JPEG2K) are identity too */
         + QStringLiteral( "|f%1.%2" ).arg( QString::number( mlvObject->RAWI.raw_info.bits_per_pixel ),
                                            QString::number( static_cast<qulonglong>( mlvObject->MLVI.videoClass ) ) )
         /* r16 (adversary dcdaa39e A3): and the camera model, which picks the canonical black the verdict judges
          * against (canonicalBlack: 1792 or 2048 at 14 bits) */
         + QStringLiteral( "|m%1" ).arg( QString::number( static_cast<qulonglong>( getMlvCameraModel( mlvObject ) ), 16 ) )
         + linearisationDigest( mlvObject )
         + payloadDigest( mlvObject, cancelled ); /* "|h!" stays last: stampMatches tests the key's end */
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
        if( !mlvObject || !buf ) return false;
        /* r10 (sol r9 blocker 7): an uncompressed frame whose indexed payload is shorter than its packed geometry would
         * unpack the next block's bytes as pixels; it is not a measured sample (and so no complete stamp vouches for it) */
        if( mlvObject->video_index && frame < getMlvFrames( mlvObject )
         && mlvObject->video_index[frame].frame_size < uncompressedPackedBytes( mlvObject ) )
            return false;
        return getMlvRawFrameUint16Uncached( mlvObject, frame, buf ) == 0;
    };
}

void clearClipLocalRawLevels( ReceiptSettings *receipt )
{
    if( !receipt ) return;
    receipt->setRawBlack( -1 );
    receipt->setRawWhite( -1 );
    receipt->setRawLevelsSource( SourceLegacy );
    receipt->setRawLevelsHeaderBlack( -1 );
    receipt->setRawLevelsHeaderWhite( -1 );
    receipt->setRawLevelsMeasuredBlack( -1 );
    receipt->setRawLevelsMeasuredWhite( -1 );
    receipt->setRawLevelsVerdict( QString() );
    receipt->setRawLevelsValidatorVersion( 0 );
    receipt->setRawLevelsClipKey( QString() );
    /* r2 pass 3 A5 (f89f0590): the Look Assist baseline's raw pair is clip-local too (a baseline restore would otherwise
     * put the other clip's pair back); -1 = the header, as for the levels. */
    receipt->setLookAssistBaselineRawBlack( -1 );
    receipt->setLookAssistBaselineRawWhite( -1 );
}

LevelsOwnership levelsOwnership( ReceiptSettings *receipt )
{
    LevelsOwnership owned;
    if( !receipt ) return owned;
    const int source = receipt->rawLevelsSource();
    if( source == SourceUser || source == SourceHeaderPinned || source == SourcePasted )
    {
        owned.black = true;
        owned.white = true;
        return owned;
    }
    if( source != SourceAuto ) return owned;
    /* the ONE strict reader of a stored result: well-formed, no incomplete-measurement reason, and every decided level
     * names its measurement */
    QString black;
    QString white;
    if( !storedVerdictIsMeasured( receipt, &black, &white ) ) return owned;
    owned.black = black != QLatin1String( "abstain" );
    owned.white = white != QLatin1String( "abstain" );
    return owned;
}

Resolution resolveReceiptRawLevels( ReceiptSettings *receipt,
                                    mlvObject_t *mlvObject,
                                    const Policy &policy,
                                    const FrameReader &reader,
                                    const Clock &clock,
                                    const KeyProvider &keyProvider )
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
        /* r1 pass 2 A5 (a054d98f): the resolver never WRITES an inverted pair (e.g. a kept pasted black over a corrected
         * white): such a change is refused and the pair it found stays. */
        if( receipt->rawBlack() != r.beforeBlackX10 || receipt->rawWhite() != r.beforeWhite )
        {
            const int blackX10 = receipt->rawBlack() == -1 ? scaleBlackX10( input.headerBlack ) : receipt->rawBlack();
            const int white = receipt->rawWhite() == -1 ? input.headerWhite : receipt->rawWhite();
            /* r2 pass 3 A7 (f89f0590): the HEADER pair (a pin / revert, or a correction that ends on it) is the file's own
             * and is never refused; the gap is compared in tenths, so a fractional black is not truncated into it. */
            if( !pairIsWritable( blackX10, white, input.headerBlack, input.headerWhite, input.bpp ) )
            {
                receipt->setRawBlack( r.beforeBlackX10 );
                receipt->setRawWhite( r.beforeWhite );
                receipt->setRawLevelsSource( r.sourceBefore );
                r.action += QStringLiteral( "+inverted_pair_refused" );
            }
        }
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

    const bool queued = receipt->rawLevelsValidatorVersion() == kForcePendingVersion;
    const bool forced = policy.forceRemeasure || ( queued && ( policy.enabled || policy.honourQueuedWhenDisabled ) );

    /* adversary A21 (e490bb98): a header pin is honoured for every clip, validatable or not (and requires no frame
     * reads, so Revert / SourceHeaderPinned on an MLV_OPEN_PREVIEW clip restores header levels immediately too). */
    if( r.sourceBefore == SourceHeaderPinned && !forced && input.headerWhite > 0 )
    {
        receipt->setRawBlack( scaleBlackX10( input.headerBlack ) );
        receipt->setRawWhite( input.headerWhite );
        r.action = QStringLiteral( "header_pinned" );
        return finish();
    }
    if( mlvObject->is_preview_open )
    {
        /* GUI-1 Codex K6 #4: Fast Open preview (MLV_OPEN_PREVIEW) opens only 1 frame; defer validation and preserve
         * saved Auto/User/Pasted levels and stamp until the full clip opens. */
        if( policy.forceRemeasure )
            receipt->setRawLevelsValidatorVersion( kForcePendingVersion );
        r.action = QStringLiteral( "deferred_preview" );
        return finish();
    }
    if( !clipIsValidatable( mlvObject ) )
    {
        r.action = QStringLiteral( "not_applicable" );
        return finish();
    }
    /* adversary A16 (e490bb98): with Raw Fix off the GUI renders the header levels whatever the receipt says, so the
     * validator neither measures nor writes (batch and GUI then agree); an explicit Auto-fix still runs. */
    if( !receipt->rawFixesEnabled() && !forced )
    {
        r.action = QStringLiteral( "raw_fix_off" );
        return finish();
    }
    /* GUI-CLIP-LOAD-IO-OFF-THREAD-1 r5 (opus key3 r4 B1): the clip's files did not answer the GUI's bounded check. Every
     * branch below reads (the key for a stamp check, or a measurement) unless validation is off and nothing is queued; with
     * validation off they read nothing and run as always. A deferred one writes nothing, like a Fast Open preview: a queued
     * Auto-fix stays queued (kept_off, which reads and writes nothing, is reported as deferred too). */
    if( policy.deferClipIo && ( forced || policy.enabled ) )
    {
        if( policy.forceRemeasure ) receipt->setRawLevelsValidatorVersion( kForcePendingVersion );
        r.action = QStringLiteral( "deferred_unanswered" );
        return finish();
    }

    /* r17 (adversary 25011b28 A11): the key reads and hashes the sampled payload extents, so it is computed only where a
     * measurement or a stamp check needs it: --no-raw-levels-validate (and a receipt already "validation off") reads no
     * calibration payload at all. */
    QString keyValue;
    bool keyComputed = false;
    auto key = [&]() -> const QString &
    {
        if( !keyComputed )
        {
            keyValue = keyProvider ? keyProvider() : clipKey( mlvObject );
            keyComputed = true;
        }
        return keyValue;
    };
    bool measureStable = true;
    /* `judged` is the pair the data is judged against: the header, or a pasted claim (r12, sol r9 B1). The stamp always
     * records the clip's real header pair. */
    auto measure = [&]( const Input &judged )
    {
        /* r17b (adversary 9d33bd0c A5): compute the clip key BEFORE validate() reads and verify it is unchanged AFTER
         * validate() returns; a payload mutated during or right after measurement never receives a reusable stamp. */
        const QString keyBefore = key();
        /* r2 pass 3 A13 (f89f0590): a measurement that cannot allocate its frame buffer / histograms (or whose reader
         * throws) is an incomplete abstention, never an exception escaping the import. */
        try
        {
            r.verdict = validate( judged, reader ? reader : defaultReader( mlvObject ), clock );
        }
        catch( const std::exception & )
        {
            r.verdict = Verdict();
            abstainBoth( &r.verdict, QStringLiteral( "error" ) );
            r.verdict.blackToApply = judged.headerBlack;
            r.verdict.whiteToApply = judged.headerWhite;
        }
        r.measured = true;
        const QString keyAfter = keyProvider ? keyProvider() : clipKey( mlvObject );
        measureStable = ( keyBefore == keyAfter );
        if( measureStable ) keyValue = keyAfter;
        const bool complete = verdictIsComplete( r.verdict, input.frameCount ) && measureStable;
        stamp( receipt, r.verdict, input.headerBlack, input.headerWhite, measureStable ? keyBefore : keyAfter, complete );
        /* r12 (sol r9 B5): only a complete measurement made here becomes a reusable stamp.
         * r16 (adversary dcdaa39e A2): and only one whose verdict judged the HEADER: the stamp records the real header,
         * so a verdict judged against a pasted claim (agrees = "the data supports the claim") read as a header verdict
         * vouched for a header the data contradicts. The pasted branch records what its judgement left standing. */
        if( complete && judged.headerBlack == input.headerBlack && judged.headerWhite == input.headerWhite )
            recordMeasuredStamp( receipt );
    };
    auto applyVerdict = [&]()
    {
        /* r16 (adversary dcdaa39e A4): only a COMPLETE measurement takes the levels. An incomplete one (a sampled frame
         * that did not read, the budget, a one-frame view) can still decide from the frames it read, but it is stamped
         * version 0 and re-measured on the next open, so it owns nothing: the header pair stays, unowned (legacy), and
         * headless Look Assist applies fork/master's correction meanwhile. */
        const bool complete = verdictIsComplete( r.verdict, input.frameCount ) && measureStable;
        if( !complete )
        {
            receipt->setRawBlack( scaleBlackX10( input.headerBlack ) );
            receipt->setRawWhite( input.headerWhite );
            receipt->setRawLevelsSource( SourceLegacy );
            return;
        }
        receipt->setRawBlack( scaleBlackX10( r.verdict.blackToApply ) );
        receipt->setRawWhite( r.verdict.whiteToApply );
        /* r13 (fable / opus key3 r12 B1): only a verdict that DECIDED a level takes the levels (source auto). A full
         * abstention decided nothing: the levels stay unowned (legacy, the header pair) so headless Look Assist still
         * applies fork/master's correction, as the GUI does. levelsOwnership says which decided level is owned. */
        const bool decided = r.verdict.black != Decision::Abstain
                          || r.verdict.white != Decision::Abstain;
        receipt->setRawLevelsSource( decided ? SourceAuto : SourceLegacy );
    };
    auto stampCurrent = [&]() { return stampMatches( receipt, input.headerBlack, input.headerWhite, key(), input.bpp ); };

    if( forced )
    {
        measure( input );
        applyVerdict();
        r.action = QStringLiteral( "forced" );
        /* r6 (pass 6 A3, 877fb79e): a QUEUED Auto-fix survives until a usable open. An incomplete measurement (a
         * one-frame Fast Open preview, the budget, a read failure) stamps version 0, which would drop the queue, and the
         * next full open with validation off would then keep the uncorrected levels as Auto: the marker is put back. */
        if( queued && ( !verdictIsComplete( r.verdict, input.frameCount ) || !measureStable ) )
        {
            receipt->setRawLevelsValidatorVersion( kForcePendingVersion );
            r.action += QStringLiteral( "+queue_kept" );
        }
        return finish();
    }

    switch( r.sourceBefore )
    {
        case SourceUser:
            if( policy.enabled && !stampCurrent() )
            {
                measure( input );
                r.action = QStringLiteral( "kept_user_measured" );
            }
            else r.action = QStringLiteral( "kept_user" );
            break;
        case SourceHeaderPinned:
            receipt->setRawBlack( scaleBlackX10( input.headerBlack ) );
            receipt->setRawWhite( input.headerWhite );
            r.action = QStringLiteral( "header_pinned" );
            break;
        case SourceValidationOff:
            r.action = QStringLiteral( "kept_off" );
            break;
        case SourceAuto:
            /* r17 (adversary 25011b28 A11): with validation off the levels are kept whatever the stamp says, so the
             * stamp (and the key it needs) is not checked */
            if( !policy.enabled ) r.action = QStringLiteral( "kept_auto" );
            else if( stampCurrent() && autoLevelsMatchStamp( receipt ) ) r.action = QStringLiteral( "reuse" );
            else
            {
                measure( input );
                applyVerdict();
                r.action = QStringLiteral( "remeasured" );
            }
            break;
        case SourcePasted:
            /* r15 (sol r14 B4): the stamp must have judged THIS claim (claimJudgedHere) */
            if( !policy.enabled || ( stampCurrent() && claimJudgedHere( receipt ) ) ) r.action = QStringLiteral( "kept_pasted" );
            else
            {
                /* r12 (sol r9 B1): the pasted pair is a CLAIM, and the data is judged against it, not through the
                 * header's verdict: CORRECTED then means "the data contradicts the pasted value" and AGREES "the data
                 * supports it". A component left at -1 claims the header. (Judged against the header, a pasted 16200 over
                 * a 6000 edge on a 2047/6000 clip "agreed" and was kept, and a pasted 6010 on a 16200 header was
                 * rewritten to the edge.) */
                Input claim = input;
                if( receipt->rawBlack() != -1 )
                    claim.headerBlack = static_cast<int>( std::lround( receipt->rawBlack() / 10.0 ) );
                if( receipt->rawWhite() != -1 ) claim.headerWhite = receipt->rawWhite();
                measure( claim );
                /* r1 pass 2 A6 (a054d98f): only a COMPLETE measurement corrects pasted levels, component by component;
                 * the receipt turns Auto only when both levels are then exactly the verdict's, otherwise it stays
                 * pasted (a later reopen never rewrites the kept component). */
                const bool complete = verdictIsComplete( r.verdict, input.frameCount ) && measureStable;
                bool corrected = false;
                if( complete && r.verdict.black == Decision::Corrected )
                {
                    receipt->setRawBlack( scaleBlackX10( r.verdict.blackToApply ) );
                    corrected = true;
                }
                if( complete && r.verdict.white == Decision::Corrected )
                {
                    receipt->setRawWhite( r.verdict.whiteToApply );
                    corrected = true;
                }
                /* r17 (adversary 25011b28 A13): and only when the verdict DECIDED both levels: Auto owns only decided levels
                 * (levelsOwnership), so promoting over an abstained component (read as the header by autoLevelsMatchStamp)
                 * dropped the pasted ownership of the component the data left standing */
                if( corrected && r.verdict.black != Decision::Abstain && r.verdict.white != Decision::Abstain
                 && autoLevelsMatchStamp( receipt ) )
                    receipt->setRawLevelsSource( SourceAuto );
                /* r15 (sol r14 B4): a complete judgement vouches for the pair it left standing.
                 * r16 (adversary dcdaa39e A1): and ONLY for that pair: a claim it corrected was contradicted, so recording
                 * it as judged kept the rejected 16200 on its next open with zero reads. An uncorrected claim is the pair
                 * left standing. */
                if( complete ) recordJudgedClaim( receipt, receipt->rawBlack(), receipt->rawWhite() );
                r.action = corrected ? QStringLiteral( "pasted_corrected" ) : QStringLiteral( "kept_pasted_measured" );
            }
            break;
        case SourceLegacy:
        default:
        {
            const bool blackIsHeader = receipt->rawBlack() == -1
                                    || static_cast<int64_t>( receipt->rawBlack() ) == static_cast<int64_t>( input.headerBlack ) * 10;
            const bool whiteIsHeader = receipt->rawWhite() == -1 || receipt->rawWhite() == input.headerWhite;
            if( !blackIsHeader || !whiteIsHeader )
            {
                /* r15 (fable r14 B2): the pair is kept but stays source 0, unowned. Every GUI receipt carries both levels
                 * of the clip it was saved on, with no provenance; as source User a run-wide --receipt from a 2047/16200
                 * clip exported white 16200 over a clip whose data clips at 6000, where fork/master's Look Assist re-derived
                 * both levels from this clip. A real hand-set pair carries source 2 and still owns both levels. */
                if( policy.enabled && !stampCurrent() ) measure( input );
                r.action = QStringLiteral( "legacy_user" );
            }
            else if( !policy.enabled )
            {
                receipt->setRawLevelsSource( SourceValidationOff );
                r.action = QStringLiteral( "off" );
            }
            else
            {
                measure( input );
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
    const int beforeBlack = r.beforeBlackX10 == -1 ? scaleBlackX10( r.headerBlack ) : r.beforeBlackX10;
    const int beforeWhite = r.beforeWhite == -1 ? r.headerWhite : r.beforeWhite;
    const int appliedBlack = r.appliedBlackX10 == -1 ? scaleBlackX10( r.headerBlack ) : r.appliedBlackX10;
    const int appliedWhite = r.appliedWhite == -1 ? r.headerWhite : r.appliedWhite;
    /* adversary A17 (advisory): the verdict comes back from receipt XML as arbitrary text; it never breaks the quoted
     * field or the line in either log sink */
    QString verdictField = r.verdictText;
    verdictField.replace( QLatin1Char( '"' ), QLatin1Char( '\'' ) );
    verdictField.replace( QLatin1Char( '\n' ), QLatin1Char( ' ' ) );
    verdictField.replace( QLatin1Char( '\r' ), QLatin1Char( ' ' ) );
    /* r2 pass 3 A11 (advisory): every other line break a Unicode-aware reader splits on (NEL U+0085, LS U+2028, PS U+2029,
     * VT, FF, FS/GS/RS) and any other control character becomes a space too */
    for( QChar &ch : verdictField )
    {
        const QChar::Category category = ch.category();
        if( ch.unicode() < 0x20 || ch.unicode() == 0x7F || ch.unicode() == 0x85
         || category == QChar::Separator_Line || category == QChar::Separator_Paragraph || category == QChar::Other_Control )
            ch = QLatin1Char( ' ' );
    }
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
        .arg( verdictField );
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
    /* adversary A17 (advisory): the verdict is parsed by exact token ("b=<decision>[:reason] w=<decision>[:reason]"), so
     * an unrecognised or longer token ("uncorrected", "corrected-ext") never shows a correction. */
    /* r2 (adversary a054d98f A15): through the ONE strict parser the stamp uses (exactly one b= then one w= token, known
     * decisions): a duplicated or extra token is no verdict at all, so it can never override the real one. */
    QString blackDecision;
    QString whiteDecision;
    if( !parseStoredVerdict( verdict, &blackDecision, &whiteDecision ) ) return QString();
    const QString blackToken = verdict.split( QLatin1Char( ' ' ), Qt::SkipEmptyParts ).value( 0 ).mid( 2 );
    const QString whiteToken = verdict.split( QLatin1Char( ' ' ), Qt::SkipEmptyParts ).value( 1 ).mid( 2 );
    /* A correction counts only with its measurement on record; a level "suggested by the data" is a measured correction
     * or a header the data agreed with, never a header substituted for an abstention. */
    /* r12 (sol r9 B5): a correction or a "data suggests" value is a MEASUREMENT claim, shown only for a stamp this process
     * measured; a receipt-borne verdict and measured pair are claims, never a measurement. */
    const bool measuredHere = stampMeasuredHere( receipt );
    const bool blackCorrected = measuredHere && blackDecision == QLatin1String( "corrected" )
                             && receipt->rawLevelsMeasuredBlack() >= 0;
    const bool whiteCorrected = measuredHere && whiteDecision == QLatin1String( "corrected" )
                             && receipt->rawLevelsMeasuredWhite() >= 0;
    if( receipt->rawLevelsSource() == SourceAuto && ( blackCorrected || whiteCorrected ) )
    {
        /* a correction is shown only when the applied levels are the corrected ones and differ from the header */
        const bool blackShown = blackCorrected
                               && static_cast<int64_t>( black ) == static_cast<int64_t>( receipt->rawLevelsMeasuredBlack() ) * 10
                               && static_cast<int64_t>( black ) != static_cast<int64_t>( headerBlack ) * 10;
        const bool whiteShown = whiteCorrected && white == receipt->rawLevelsMeasuredWhite() && white != headerWhite;
        if( blackShown || whiteShown )
            return QStringLiteral( "levels corrected: header %1/%2 -> %3" )
                .arg( headerBlack ).arg( headerWhite ).arg( levelText( black, white ) );
        return QString();
    }
    /* r13 (B1): a full abstention now leaves source 0 with its stamp; it is still "unverified" */
    if( receipt->rawLevelsSource() == SourceAuto || receipt->rawLevelsSource() == SourceLegacy )
    {
        const QString reason = blackToken.startsWith( QLatin1String( "abstain:" ) ) ? blackToken.mid( 8 )
                             : whiteToken.startsWith( QLatin1String( "abstain:" ) ) ? whiteToken.mid( 8 ) : QString();
        if( !reason.isEmpty() ) return QStringLiteral( "levels unverified: %1" ).arg( reason );
    }
    if( receipt->rawLevelsSource() == SourceUser )
    {
        /* r2 pass 3 A2 (f89f0590): an "agrees" counts only with its measurement on record too */
        const bool blackKnown = blackCorrected
                             || ( measuredHere && blackDecision == QLatin1String( "agrees" )
                                  && receipt->rawLevelsMeasuredBlack() >= 0 );
        const bool whiteKnown = whiteCorrected
                             || ( measuredHere && whiteDecision == QLatin1String( "agrees" )
                                  && receipt->rawLevelsMeasuredWhite() >= 0 );
        if( !blackKnown || !whiteKnown ) return QString();
        const int suggestedBlack = blackCorrected ? receipt->rawLevelsMeasuredBlack() : headerBlack;
        const int suggestedWhite = whiteCorrected ? receipt->rawLevelsMeasuredWhite() : headerWhite;
        if( static_cast<int64_t>( suggestedBlack ) * 10 != black || suggestedWhite != white )
            return QStringLiteral( "hand-set; data suggests %1/%2" ).arg( suggestedBlack ).arg( suggestedWhite );
    }
    return QString();
}

}
