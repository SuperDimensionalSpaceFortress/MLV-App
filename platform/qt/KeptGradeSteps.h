#ifndef KEPTGRADESTEPS_H
#define KEPTGRADESTEPS_H

// The steps of the window that decide what happens to a kept grade (a grade that the user edited): when its receipt is loaded, when a
// look is pasted onto it and when its frame is ready. MainWindow.cpp calls them, and the tests run the same ones.

#include "ExportReceiptClone.h"
#include "LookAssistLifecyclePolicy.h"
#include "ReceiptSettings.h"

namespace kept_grade
{

// What setSliders does with the look of the receipt that it loads.
struct SliderLook
{
    bool keep = false;      // a grade that the user edited stays as it is: no baseline, no analysis, no wait
    bool onFrame = false;   // the clip on screen is graded once its baseline frame is ready
};

inline SliderLook sliderLook( bool fileLoaded, ReceiptSettings *receipt, const ReceiptSettings *active )
{
    SliderLook look;
    if( !export_receipt::shouldRunLookAssistInSetSliders( fileLoaded, receipt ) ) return look;
    look.keep = look_assist_lifecycle::keepsEditedGrade( *receipt );
    look.onFrame = !look.keep && active && receipt == active;
    return look;
}

// The look of a paste with the RAW correction mask, after the switch itself.
inline void takePastedLook( ReceiptSettings *target, ReceiptSettings *source, lookassist::LookAssistAppliedMarker &applied )
{
    if( target != source ) target->setLookAssistManualEdit( 0 );   // the look of another receipt: grade for it
    applied.clearIf( target );   // a kept grade counts as analysed; the pasted look is not
    target->setLookAssistFlavor( look_assist_lifecycle::flavorForReceiptCopy(
        source->lookAssistFlavor(), source->lookAssistBaselineValid(), source->lookAssistGradeLanded() ) );
    target->setLookAssistDynamic( source->lookAssistDynamic() );
    target->setLookAssistKeyframes( QString() );
}

// The frame that a grade waited for is ready. analyse says whether it finished; active is asked again after it, because the analysis
// can run the event loop.
template<class Active, class Analyse, class Landed>
inline bool gradeOnFrame( lookassist::LookAssistAppliedMarker &applied, Active active, Analyse analyse, Landed landed )
{
    if( applied.isApplied( active() ) || !analyse() ) return false;
    applied.markApplied( active() );
    landed();
    return true;
}

} // namespace kept_grade

#endif // KEPTGRADESTEPS_H
