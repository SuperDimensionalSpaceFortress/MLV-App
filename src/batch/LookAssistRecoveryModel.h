#ifndef LOOKASSISTRECOVERYMODEL_H
#define LOOKASSISTRECOVERYMODEL_H

#include "LookAssistAnalysis.h"
#include <QJsonArray>
#include <QJsonObject>
#include <algorithm>
#include <cmath>
#include <cstdint>

#include <new>

namespace lookassist {

// Keep the exception inside the pump callback. The pump can then signal
// completion and the caller can discard its private, partially solved copy.
template<class Solve>
inline auto guardedLookAssistSolve( bool &solved, Solve solve )
{
    return [&solved, solve]() noexcept {
        solved = false;
        try { solve(); }
        catch( ... ) { solved = false; }
    };
}

template<class Probe>
inline void tryRecoveryBalance( Probe probe )
{
    try { probe(); }
    catch( const std::bad_alloc & )
    {
        // An optional measurement must not discard a recovered exposure.
    }
}

// DNG Auto Processor's gray-world and white-patch features use the low-chroma
// half of linear, black-subtracted midtones. Never feed them display RGB.
struct RecoveryIlluminant
{
    bool valid = false;
    double gray = 0;
    double white = 0;
};

inline RecoveryIlluminant recoveryIlluminant( const uint16_t *rgb, int count, double black )
{
    if( !rgb || count < 128 || !( black >= 0 && black < 65535 ) ) return {};
    struct Sample { double r, b, y, chroma; };
    std::vector<Sample> pixels;
    const int step = 1 + ( count - 1 ) / 250000;
    for( int i = 0; i < count; i += step )
    {
        const auto *p = rgb + size_t(i) * 3;
        const double r = std::max( 0.0, p[0] - black );
        const double g = std::max( 0.0, p[1] - black );
        const double b = std::max( 0.0, p[2] - black );
        const double high = std::max({r,g,b});
        pixels.push_back({r, b, .299*r + .587*g + .114*b,
                          high > 0 ? 1.0 - std::min({r,g,b}) / high : 1.0});
    }
    auto byLight = []( const Sample &a, const Sample &b ) { return a.y < b.y; };
    std::sort( pixels.begin(), pixels.end(), byLight );
    const double lo = pixels[pixels.size()/4].y;
    const double hi = pixels[pixels.size()*95/100].y;
    if( hi < 64 || hi - lo < 32 ) return {};
    pixels.erase( std::remove_if( pixels.begin(), pixels.end(), [&]( const Sample &s ) {
        return s.y < lo || s.y > hi;
    } ), pixels.end() );
    std::vector<double> chroma;
    for( const auto &s : pixels ) chroma.push_back( s.chroma );
    auto mid = chroma.begin() + chroma.size()/2;
    std::nth_element( chroma.begin(), mid, chroma.end() );
    pixels.erase( std::remove_if( pixels.begin(), pixels.end(), [&]( const Sample &s ) {
        return s.chroma > *mid;
    } ), pixels.end() );
    if( pixels.size() < 100 ) return {};
    double bright = pixels[pixels.size()*99/100].y;
    if( pixels.size() < 500 ) bright = pixels[pixels.size()*95/100].y;
    double r = 0, b = 0, wr = 0, wb = 0;
    for( const auto &s : pixels )
    {
        r += s.r; b += s.b;
        if( s.y >= bright ) { wr += s.r; wb += s.b; }
    }
    if( std::min({r,b,wr,wb}) <= 0 ) return {};
    return {true, std::log(r/b), std::log(wr/wb)};
}

struct RecoveryModel
{
    double mean[2]{}, scale[2]{}, slope[2]{};
    double intercept = 0, indoorK = 0, warmLimit = 0;
    bool useRidge = false;

    static RecoveryModel parse( const QJsonObject &json )
    {
        RecoveryModel m;
        if( json["schema"].toInt() != 1 || json["projects"].toInt() < 3
         || json["illuminants"].toInt() < 30 || !json["useRidge"].isBool() ) return {};
        for( int i = 0; i < 2; ++i )
        {
            m.mean[i] = json["mean"].toArray().at(i).toDouble(99);
            m.scale[i] = json["scale"].toArray().at(i).toDouble();
            m.slope[i] = json["slope"].toArray().at(i).toDouble(1e9);
            if( !( std::abs(m.mean[i]) < 2 && m.scale[i] > 1e-5 && m.scale[i] < 2
                && std::abs(m.slope[i]) < 5000 ) ) return {};
        }
        m.useRidge = json["useRidge"].toBool();
        m.intercept = json["intercept"].toDouble();
        m.indoorK = json["indoorK"].toDouble();
        m.warmLimit = json["warmLimit"].toDouble();
        if( !( m.intercept >= 2000 && m.intercept <= 10000 && m.indoorK >= 2500
            && m.indoorK <= 7500 && m.warmLimit >= 1.25 && m.warmLimit <= 2.5 ) ) return {};
        return m;
    }

    int candidate( const RecoveryIlluminant &sample, int original ) const
    {
        if( warmLimit == 0 || original < 4800 || original > 7500 ) return original;
        double k = indoorK;
        if( useRidge && sample.valid )
        {
            const double a = (sample.gray - mean[0]) / scale[0];
            const double b = (sample.white - mean[1]) / scale[1];
            if( std::abs(a) <= 3 && std::abs(b) <= 3 )
                k = intercept + slope[0]*a + slope[1]*b;
        }
        return qBound( qMax(3200, original - 2000), qRound(k), original );
    }

    bool excessiveWarmth( const LookAssistStats &s ) const
    {
        return warmLimit > 0 && s.visibleMeanB > 2 && s.visibleMeanR > 2*warmLimit*s.visibleMeanB;
    }
};

} // namespace lookassist
#endif
