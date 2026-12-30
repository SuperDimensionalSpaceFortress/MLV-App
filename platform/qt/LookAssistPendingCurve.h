#ifndef LOOK_ASSIST_PENDING_CURVE_H
#define LOOK_ASSIST_PENDING_CURVE_H

/* LOOK-ASSIST-APPLY-79S-ON-MASTER-1: on the manual Dual ISO route the grade of the export's solver lands before its dynamic curve is
 * sampled. Until then the receipt keeps what it is owed: the inputs of that curve, and the edits that the user makes in the meantime. */

#include "../../src/batch/LookAssistAnalysis.h"

#include <QString>

#include <chrono>
#include <memory>

namespace lookassist {

struct LookAssistCurveInputs;   // DynamicLookAssistSampler.h

// How long one save of a session, one export of a receipt or one drop into the batch queue lets the window wait for curves, all its clips
// together. On the clip that this change was reported for, the whole solve took about 79 s. A curve that is not there by then is reported
// as not measured.
constexpr std::chrono::minutes kCurveWaitForFile{ 10 };

// The edits of one control, as one function of a key. On a curve that is there, each step moves every key and stops it at the end of the
// slider. The sum of the steps forgets such a stop, so the range that the steps leave to a key moves and stops with them.
template<int Min, int Max> struct LookAssistControlEdits
{
    int add = 0, low = Min, high = Max;
    void step( int delta )
    {
        add += delta;
        low = qBound( Min, low + delta, Max );
        high = qBound( Min, high + delta, Max );
    }
    int applied( int key ) const { return qBound( low, key + add, high ); }
    // Whether the steps differ from one step that is their sum.
    bool stopped() const { return low != qBound( Min, Min + add, Max ) || high != qBound( Min, Max + add, Max ); }
    QString range() const { return QString::number( low ) + QLatin1Char( ':' ) + QString::number( high ); }
};

struct LookAssistManualEdits
{
    LookAssistControlEdits<kLookAssistExposureMin, kLookAssistExposureMax> exposure;
    LookAssistControlEdits<kLookAssistTemperatureMin, kLookAssistTemperatureMax> temperature;
    LookAssistControlEdits<kLookAssistTintMin, kLookAssistTintMax> tint;

    void step( int dExp, int dTemp, int dTint )
    {
        exposure.step( dExp );
        temperature.step( dTemp );
        tint.step( dTint );
    }

    // For a record of the edits next to the three sums: the range left to a key of each control, or nothing when the sums say it all.
    QString stops() const
    {
        if( !exposure.stopped() && !temperature.stopped() && !tint.stopped() ) return QString();
        return exposure.range() + QLatin1Char( ';' ) + temperature.range() + QLatin1Char( ';' ) + tint.range();
    }

    // A curve of one key is no dynamic curve: the sliders alone hold the grade, and an edit of them leaves the key as it is.
    LookAssistKeyframeCurve applied( LookAssistKeyframeCurve curve ) const
    {
        if( !curve.isDynamic() ) return curve;
        for( LookAssistKeyframe &key : curve.keyframes )
        {
            key.exposure = exposure.applied( key.exposure );
            key.temperature = temperature.applied( key.temperature );
            key.tint = tint.applied( key.tint );
        }
        return curve;
    }
};

// Without inputs, no curve is owed.
struct PendingLookCurve
{
    std::shared_ptr<const LookAssistCurveInputs> inputs;
    LookAssistManualEdits edits;
};

} // namespace lookassist

#endif // LOOK_ASSIST_PENDING_CURVE_H
