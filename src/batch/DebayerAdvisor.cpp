#include "DebayerAdvisor.h"

#include <QElapsedTimer>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QSet>
#include <QStringList>

#include <algorithm>
#include <cmath>
#include <new>
#include <utility>

namespace debayeradvisor
{

namespace
{

const char *const kNames[] = { "None", "Simple", "Bilinear", "LMMSE", "IGV", "AMaZE", "AHD", "RCD", "DCB" };
const int kNameCount = 9;

/* The element at index n / 2 of a copy (nth_element): the upper middle for an even count. */
template <typename T>
double medianOf( std::vector<T> values )
{
    if( values.empty() ) return 0.0;
    const size_t mid = values.size() / 2;
    std::nth_element( values.begin(), values.begin() + static_cast<std::ptrdiff_t>( mid ), values.end() );
    return static_cast<double>( values[mid] );
}

/* The median over the good frames: the middle of an odd count, the mean of the two middle values of an even one. */
double frameMedian( std::vector<double> values )
{
    if( values.empty() ) return 0.0;
    std::sort( values.begin(), values.end() );
    const size_t n = values.size();
    if( n % 2 == 1 ) return values[n / 2];
    return 0.5 * ( values[n / 2 - 1] + values[n / 2] );
}

bool readNumber( const QJsonObject &o, const char *key, double *out, QString *error )
{
    const QJsonValue v = o.value( QLatin1String( key ) );
    if( !v.isDouble() || !std::isfinite( v.toDouble() ) )
    {
        if( error ) *error = QStringLiteral("%1 is missing or not a finite number").arg( QLatin1String( key ) );
        return false;
    }
    *out = v.toDouble();
    return true;
}

bool readRecommend( const QJsonObject &o, const char *key, int *out, QString *error )
{
    const QJsonValue v = o.value( QLatin1String( key ) );
    const int id = v.isString() ? debayerIdFromName( v.toString() ) : -1;
    if( id < 0 || !debayerIsExportGrade( id ) )
    {
        if( error ) *error = QStringLiteral("recommend.%1 must name an export-grade debayer (not None, Simple or Bilinear)")
                                 .arg( QLatin1String( key ) );
        return false;
    }
    *out = id;
    return true;
}

bool onlyKeys( const QJsonObject &o, const QStringList &allowed, const QString &where, QString *error )
{
    const QStringList keys = o.keys();
    for( const QString &k : keys )
        if( !allowed.contains( k ) )
        {
            if( error ) *error = QStringLiteral("unknown key %1%2").arg( where, k );
            return false;
        }
    for( const QString &k : allowed )
        if( !o.contains( k ) )
        {
            if( error ) *error = QStringLiteral("missing key %1%2").arg( where, k );
            return false;
        }
    return true;
}

/* Never a preview-grade debayer, whatever the table holds (a hand-built table can hold one; a parsed one cannot). */
int exportGradeOr( int id )
{
    return debayerIsExportGrade( id ) ? id : static_cast<int>( kAmaze );
}

} // namespace

QString debayerName( int id )
{
    if( id < 0 || id >= kNameCount ) return QStringLiteral("unknown");
    return QString::fromLatin1( kNames[id] );
}

int debayerIdFromName( const QString &name )
{
    for( int id = 0; id < kNameCount; ++id )
        if( name == QLatin1String( kNames[id] ) ) return id;
    return -1;
}

bool debayerIsExportGrade( int id )
{
    return id > kBilinear && id < kNameCount;
}

bool parseDebayerAdvisorRules( const QByteArray &json, DebayerAdvisorRules *rules, QString *error )
{
    QJsonParseError parseError;
    const QJsonDocument doc = QJsonDocument::fromJson( json, &parseError );
    if( parseError.error != QJsonParseError::NoError || !doc.isObject() )
    {
        if( error ) *error = QStringLiteral("not a JSON object");
        return false;
    }
    const QJsonObject o = doc.object();
    static const QStringList top = { QStringLiteral("schema"), QStringLiteral("id"), QStringLiteral("calibrated"),
                                     QStringLiteral("calibrationSource"), QStringLiteral("noiseCleanMax"),
                                     QStringLiteral("noiseNoisyMin"), QStringLiteral("isoNoisyMin"),
                                     QStringLiteral("edgeDetailMin"), QStringLiteral("edgeActivitySigmas"),
                                     QStringLiteral("highConfidenceMargin"), QStringLiteral("recommend") };
    static const QStringList recommendKeys = { QStringLiteral("clean"), QStringLiteral("noisy"), QStringLiteral("dualIso") };
    if( !onlyKeys( o, top, QString(), error ) ) return false;
    if( o.value( QStringLiteral("schema") ).toString() != QLatin1String( kDebayerAdvisorRulesSchema ) )
    {
        if( error ) *error = QStringLiteral("schema is not %1").arg( QLatin1String( kDebayerAdvisorRulesSchema ) );
        return false;
    }
    DebayerAdvisorRules r;
    const QJsonValue id = o.value( QStringLiteral("id") );
    const QString idText = id.toString();
    if( !id.isString() || idText.isEmpty()
     || std::any_of( idText.begin(), idText.end(), []( QChar c ) { return c.isSpace() || c.unicode() < 0x20; } ) )
    {
        if( error ) *error = QStringLiteral("id must be a non-empty string without spaces");
        return false;
    }
    r.id = id.toString();
    if( !o.value( QStringLiteral("calibrated") ).isBool() || !o.value( QStringLiteral("calibrationSource") ).isString() )
    {
        if( error ) *error = QStringLiteral("calibrated must be a bool and calibrationSource a string");
        return false;
    }
    r.calibrated = o.value( QStringLiteral("calibrated") ).toBool();
    r.calibrationSource = o.value( QStringLiteral("calibrationSource") ).toString();
    if( !readNumber( o, "noiseCleanMax", &r.noiseCleanMax, error )
     || !readNumber( o, "noiseNoisyMin", &r.noiseNoisyMin, error )
     || !readNumber( o, "isoNoisyMin", &r.isoNoisyMin, error )
     || !readNumber( o, "edgeDetailMin", &r.edgeDetailMin, error )
     || !readNumber( o, "edgeActivitySigmas", &r.edgeActivitySigmas, error )
     || !readNumber( o, "highConfidenceMargin", &r.highConfidenceMargin, error ) )
        return false;
    if( !( r.noiseCleanMax > 0.0 ) || !( r.noiseNoisyMin > 0.0 ) || !( r.isoNoisyMin > 0.0 )
     || !( r.edgeDetailMin >= 0.0 ) || !( r.edgeActivitySigmas > 0.0 ) || !( r.highConfidenceMargin >= 1.0 ) )
    {
        if( error ) *error = QStringLiteral("a threshold is out of range (> 0; edgeDetailMin >= 0; highConfidenceMargin >= 1)");
        return false;
    }
    if( r.noiseCleanMax >= r.noiseNoisyMin )
    {
        if( error ) *error = QStringLiteral("noiseCleanMax must be below noiseNoisyMin");
        return false;
    }
    const QJsonValue rec = o.value( QStringLiteral("recommend") );
    if( !rec.isObject() )
    {
        if( error ) *error = QStringLiteral("recommend must be an object");
        return false;
    }
    const QJsonObject ro = rec.toObject();
    if( !onlyKeys( ro, recommendKeys, QStringLiteral("recommend."), error ) ) return false;
    if( !readRecommend( ro, "clean", &r.recommendClean, error )
     || !readRecommend( ro, "noisy", &r.recommendNoisy, error )
     || !readRecommend( ro, "dualIso", &r.recommendDualIso, error ) )
        return false;
    if( rules ) *rules = r;
    return true;
}

int debayerAdvisorStride( int quadsW, int quadsH )
{
    if( quadsW <= 0 || quadsH <= 0 ) return 1;
    int s = 1;
    while( ( ( static_cast<int64_t>( quadsW ) + s - 1 ) / s ) * ( ( static_cast<int64_t>( quadsH ) + s - 1 ) / s )
           > kDebayerAdvisorMaxQuads )
        ++s;
    return s;
}

FrameStats analyzeBayerFrame( const uint16_t *bayer, int w, int h, int black, int white, double edgeActivitySigmas )
{
    FrameStats out;
    if( !bayer || w <= 4 || h <= 4 || white <= black ) return out;
    const int quadsW = ( w - 2 ) / 2;
    const int quadsH = h / 2;
    const int s = debayerAdvisorStride( quadsW, quadsH );
    const int gridW = ( quadsW + s - 1 ) / s;
    const int gridH = ( quadsH + s - 1 ) / s;
    const int blocksW = ( gridW + 7 ) / 8;
    const int blocksH = ( gridH + 7 ) / 8;
    const double clipLevel = 0.98 * static_cast<double>( white );
    const size_t stride = static_cast<size_t>( w );

    struct Block { double activity; size_t first; size_t count; };
    std::vector<Block> blocks;
    blocks.reserve( static_cast<size_t>( blocksW ) * static_cast<size_t>( blocksH ) );
    std::vector<uint16_t> diffs;   // |d| of every unclipped block, block after block
    diffs.reserve( static_cast<size_t>( gridW ) * static_cast<size_t>( gridH ) * 4u );
    std::vector<uint16_t> blockDiffs;
    blockDiffs.reserve( 256 );

    for( int by = 0; by < blocksH; ++by )
        for( int bx = 0; bx < blocksW; ++bx )
        {
            blockDiffs.clear();
            double sum = 0.0;
            int samples = 0;
            double absSum = 0.0;
            for( int gy = by * 8; gy < std::min( by * 8 + 8, gridH ); ++gy )
                for( int gx = bx * 8; gx < std::min( bx * 8 + 8, gridW ); ++gx )
                {
                    const size_t x0 = static_cast<size_t>( gx ) * static_cast<size_t>( s ) * 2u;
                    const size_t y0 = static_cast<size_t>( gy ) * static_cast<size_t>( s ) * 2u;
                    for( size_t dy = 0; dy < 2; ++dy )
                        for( size_t dx = 0; dx < 2; ++dx )
                        {
                            const size_t at = ( y0 + dy ) * stride + x0 + dx;
                            const int p = bayer[at];
                            const int q = bayer[at + 2];
                            const int d = q > p ? q - p : p - q;
                            sum += p;
                            ++samples;
                            absSum += d;
                            blockDiffs.push_back( static_cast<uint16_t>( d ) );
                        }
                }
            /* quads visited: every visited quad of the block gives four differences, clipped block or not */
            out.samplesVisited += static_cast<int>( blockDiffs.size() / 4u );
            if( samples == 0 || sum / samples >= clipLevel ) continue;
            blocks.push_back( Block{ absSum / static_cast<double>( blockDiffs.size() ), diffs.size(), blockDiffs.size() } );
            diffs.insert( diffs.end(), blockDiffs.begin(), blockDiffs.end() );
        }

    if( blocks.empty() ) return FrameStats();

    /* flat = the lowest-activity quarter (at least one block); ties by block order, so the choice is deterministic. */
    std::vector<std::pair<double, size_t>> order;
    order.reserve( blocks.size() );
    for( size_t i = 0; i < blocks.size(); ++i ) order.push_back( std::make_pair( blocks[i].activity, i ) );
    std::sort( order.begin(), order.end() );
    const size_t flatCount = std::max<size_t>( 1, blocks.size() / 4 );
    std::vector<uint16_t> flatDiffs;
    for( size_t k = 0; k < flatCount; ++k )
    {
        const Block &b = blocks[order[k].second];
        flatDiffs.insert( flatDiffs.end(), diffs.begin() + static_cast<std::ptrdiff_t>( b.first ),
                          diffs.begin() + static_cast<std::ptrdiff_t>( b.first + b.count ) );
    }
    const double sigma = 1.4826 * medianOf( flatDiffs ) / std::sqrt( 2.0 );
    const double edgeThreshold = edgeActivitySigmas * 1.128 * sigma;
    size_t edges = 0;
    for( const Block &b : blocks )
        if( b.activity > 0.0 && b.activity >= edgeThreshold ) ++edges;

    out.valid = true;
    out.noise = sigma / ( static_cast<double>( white ) - static_cast<double>( black ) );
    out.edgeDensity = static_cast<double>( edges ) / static_cast<double>( blocks.size() );
    return out;
}

QString statusName( Status status )
{
    switch( status )
    {
    case Status::Ok:           return QStringLiteral("ok");
    case Status::Disabled:     return QStringLiteral("disabled");
    case Status::NoFrames:     return QStringLiteral("no-frames");
    case Status::Geometry:     return QStringLiteral("geometry");
    case Status::RulesInvalid: return QStringLiteral("rules-invalid");
    case Status::NotReached:   return QStringLiteral("not-reached");
    case Status::Error:        break;
    }
    return QStringLiteral("error");
}

QString confidenceName( Confidence c )
{
    switch( c )
    {
    case Confidence::Low:    return QStringLiteral("low");
    case Confidence::Medium: return QStringLiteral("medium");
    case Confidence::High:   return QStringLiteral("high");
    case Confidence::None:   break;
    }
    return QStringLiteral("none");
}

Recommendation recommendDebayer( const DebayerAdvisorRules &rules, int current, int dualIsoValidity, int iso,
                                 double noise, double edgeDensity, int frames )
{
    Recommendation r;
    const double margin = rules.highConfidenceMargin >= 1.0 ? rules.highConfidenceMargin : 1.0;
    if( dualIsoValidity == 1 || dualIsoValidity == 2 )
    {
        r.recommended = exportGradeOr( rules.recommendDualIso );
        r.confidence = Confidence::Low;
        r.reason = QStringLiteral("dual-iso-uncalibrated");
        return r;
    }
    const bool isoNoisy = iso > 0 && static_cast<double>( iso ) >= rules.isoNoisyMin;
    const bool noisyByNoise = noise >= rules.noiseNoisyMin;
    if( noisyByNoise || ( isoNoisy && noise > rules.noiseCleanMax ) )
    {
        r.recommended = exportGradeOr( rules.recommendNoisy );
        r.reason = noisyByNoise ? QStringLiteral("noisy-flat-region") : QStringLiteral("high-iso");
        r.confidence = ( noise >= margin * rules.noiseNoisyMin && frames >= 2 ) ? Confidence::High : Confidence::Medium;
        return r;
    }
    if( noise <= rules.noiseCleanMax && !isoNoisy )
    {
        /* r4 G4: a detail-grade current pick (export grade, but not the noise-oriented LMMSE) is a match here, as any
         * export-grade current is in the mid band, so the uncalibrated table never overrides a deliberate grade. */
        const bool detailGradeCurrent = debayerIsExportGrade( current ) && current != kLmmse;
        r.recommended = detailGradeCurrent ? current : exportGradeOr( rules.recommendClean );
        r.reason = edgeDensity >= rules.edgeDetailMin ? QStringLiteral("clean-high-detail") : QStringLiteral("clean");
        r.confidence = ( noise <= rules.noiseCleanMax / margin && frames >= 2 ) ? Confidence::High : Confidence::Medium;
        return r;
    }
    if( debayerIsExportGrade( current ) )
    {
        r.recommended = current;
        r.reason = QStringLiteral("mid-band-keep-current");
        r.confidence = Confidence::Low;
        return r;
    }
    r.recommended = kAmaze;
    r.reason = QStringLiteral("current-not-export-grade");
    r.confidence = Confidence::Medium;
    return r;
}

std::vector<uint32_t> debayerAdvisorFrameIndices( uint32_t cutIn1, uint32_t cutOut1, uint32_t totalFrames )
{
    std::vector<uint32_t> out;
    if( totalFrames == 0 ) return out;
    const uint32_t in1 = cutIn1 == 0 ? 1u : cutIn1;
    const uint32_t out1 = ( cutOut1 == 0 || cutOut1 > totalFrames ) ? totalFrames : cutOut1;
    if( in1 > out1 ) return out;
    const uint32_t first = in1 - 1u;
    const uint32_t last = out1 - 1u;
    const uint32_t middle = first + ( last - first ) / 2u;
    out.push_back( first );
    if( middle != first ) out.push_back( middle );
    if( last != middle ) out.push_back( last );
    return out;
}

Verdict debayerAdvisorStatusVerdict( Status status, const ClipFacts &facts, const QString &rulesId, bool applyRequested )
{
    Verdict v;
    v.status = status;
    v.current = facts.currentDebayer;
    v.iso = facts.iso;
    v.dualIso = facts.dualIsoValidity;
    v.rulesId = rulesId;
    v.applyRequested = applyRequested;
    v.used = facts.currentDebayer;
    v.usedSource = UsedSource::Receipt;
    /* r13 (sol r7 B2): the usage text promises Low with reason=curv-domain for a CURV clip, whatever stopped the advice
     * (an all-clipped frame, a failed decode, a geometry refusal, out of memory, disabled, an invalid table). */
    if( facts.curvDomain )
    {
        v.confidence = Confidence::Low;
        v.reason = QStringLiteral("curv-domain");
    }
    return v;
}

Verdict debayerAdvisorUnrendered( const Verdict &verdict )
{
    Verdict v = verdict;
    v.applied = false;
    v.used = verdict.current;
    v.usedSource = UsedSource::Receipt;
    return v;
}

Verdict adviseDebayer( const ClipFacts &facts, const FrameProvider &provider, const DebayerAdvisorRules &rules,
                       bool applyRequested )
{
    QElapsedTimer timer;
    timer.start();
    Verdict v = debayerAdvisorStatusVerdict( Status::NoFrames, facts, rules.id, applyRequested );
    try
    {
        if( facts.width <= 4 || facts.height <= 4 || facts.white <= facts.black )
        {
            v.status = Status::Geometry;
            v.analysisMs = timer.elapsed();
            return v;
        }
        const size_t pixels = static_cast<size_t>( facts.width ) * static_cast<size_t>( facts.height );
        std::vector<double> noises;
        std::vector<double> edges;
        std::vector<uint16_t> frame;
        if( provider )
            for( uint32_t index : debayerAdvisorFrameIndices( facts.cutIn1, facts.cutOut1, facts.totalFrames ) )
            {
                frame.clear();
                if( !provider( index, &frame ) || frame.size() != pixels ) continue;
                const FrameStats st = analyzeBayerFrame( frame.data(), facts.width, facts.height, facts.black,
                                                         facts.white, rules.edgeActivitySigmas );
                if( !st.valid ) continue;
                noises.push_back( st.noise );
                edges.push_back( st.edgeDensity );
            }
        if( noises.empty() )
        {
            v.analysisMs = timer.elapsed();
            return v;
        }
        v.frames = static_cast<int>( noises.size() );
        v.noise = frameMedian( noises );
        v.edgeDensity = frameMedian( edges );
        const Recommendation rec = recommendDebayer( rules, facts.currentDebayer, facts.dualIsoValidity, facts.iso,
                                                     v.noise, v.edgeDensity, v.frames );
        v.status = Status::Ok;
        v.recommended = rec.recommended;
        v.confidence = rec.confidence;
        v.reason = rec.reason;
        /* r4 G1: a CURV clip's samples are in its linearise table's output domain while black and white stay RAWI's, so
         * clipLevel and sigma / (white - black) rest on a false invariant. Cap at Low (debayerAdvisorShouldApply needs
         * medium or high), so its debayer is never replaced; the reason names why, over any other arm's. */
        if( facts.curvDomain )
        {
            v.confidence = Confidence::Low;
            v.reason = QStringLiteral("curv-domain");
        }
        v.mismatch = rec.recommended != facts.currentDebayer;
        v.applied = debayerAdvisorShouldApply( v, applyRequested );
        if( v.applied )
        {
            v.used = v.recommended;
            v.usedSource = UsedSource::Advisor;
        }
    }
    catch( const std::bad_alloc & )
    {
        v = debayerAdvisorStatusVerdict( Status::Error, facts, rules.id, applyRequested );
    }
    v.analysisMs = timer.elapsed();
    return v;
}

bool debayerAdvisorShouldApply( const Verdict &verdict, bool applyRequested )
{
    /* r2 A1: only a known receipt debayer (None..DCB) is ever replaced. An out-of-range one is the receipt's own defect,
     * which ReceiptGradeApplier::applyGrade refuses (debayer-out-of-range) AFTER the advice; repairing it here first would
     * turn that refusal into an export. */
    return applyRequested && verdict.status == Status::Ok && verdict.mismatch
        && verdict.current >= kNone && verdict.current < kNameCount
        && debayerIsExportGrade( verdict.recommended )
        && ( verdict.confidence == Confidence::Medium || verdict.confidence == Confidence::High );
}

QString debayerAdvisorLogFields( const Verdict &verdict )
{
    const bool analysed = verdict.frames > 0;
    const QString dual = verdict.dualIso == 2 ? QStringLiteral("valid")
                       : verdict.dualIso == 1 ? QStringLiteral("forced") : QStringLiteral("off");
    QStringList f;
    f << QStringLiteral("status=") + statusName( verdict.status )
      << QStringLiteral("current=") + debayerName( verdict.current )
      << QStringLiteral("recommended=") + ( verdict.recommended < 0 ? QStringLiteral("none") : debayerName( verdict.recommended ) )
      << QStringLiteral("confidence=") + confidenceName( verdict.confidence )
      << QStringLiteral("reason=") + ( verdict.reason.isEmpty() ? QStringLiteral("none") : verdict.reason )
      << QStringLiteral("mismatch=") + ( verdict.mismatch ? QStringLiteral("1") : QStringLiteral("0") )
      << QStringLiteral("iso=") + ( verdict.iso > 0 ? QString::number( verdict.iso ) : QStringLiteral("NA") )
      << QStringLiteral("dual_iso=") + dual
      << QStringLiteral("noise=") + ( analysed ? QString::number( verdict.noise, 'f', 6 ) : QStringLiteral("NA") )
      << QStringLiteral("edge_density=") + ( analysed ? QString::number( verdict.edgeDensity, 'f', 4 ) : QStringLiteral("NA") )
      << QStringLiteral("frames=") + QString::number( verdict.frames )
      << QStringLiteral("analysis_ms=") + QString::number( verdict.analysisMs )
      << QStringLiteral("rules=") + verdict.rulesId
      << QStringLiteral("apply_requested=") + ( verdict.applyRequested ? QStringLiteral("1") : QStringLiteral("0") )
      << QStringLiteral("applied=") + ( verdict.applied ? QStringLiteral("1") : QStringLiteral("0") )
      << QStringLiteral("used=") + debayerName( verdict.used )
      << QStringLiteral("used_source=") + ( verdict.usedSource == UsedSource::Advisor ? QStringLiteral("advisor")
                                                                                      : QStringLiteral("receipt") );
    return f.join( QLatin1Char(' ') );
}

} // namespace debayeradvisor
