#ifndef LOOK_ASSIST_PENDING_CURVE_H
#define LOOK_ASSIST_PENDING_CURVE_H

/* LOOK-ASSIST-APPLY-79S-ON-MASTER-1: on the manual Dual ISO route the grade of the export's solver lands before its dynamic curve is
 * sampled. Until then the receipt keeps what it is owed: the inputs of that curve, and the edits that the user makes in the meantime. */

#include "../../src/batch/LookAssistAnalysis.h"

#include <memory>

namespace lookassist {

struct LookAssistCurveInputs;   // DynamicLookAssistSampler.h

// The edits of one control, as one function of a key.
template<int Min, int Max> struct LookAssistControlEdits
{
    int add = 0, low = Min, high = Max;
    void step( int delta ) { add += delta; }
    int applied( int key ) const { return qBound( low, key + add, high ); }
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
