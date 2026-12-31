#ifndef KEPTGRADESTEPS_H
#define KEPTGRADESTEPS_H

// The steps of the window that decide what happens to a kept grade (a grade that the user edited): when its receipt is loaded, when a
// look is pasted onto it, when its frame is ready and when its icon is drawn. MainWindow.cpp calls them, and the tests run the same ones.

#include "ExportReceiptClone.h"
#include "LookAssistLifecyclePolicy.h"
#include "ReceiptSettings.h"
#include "../../src/mlv_include.h"
#include "../../src/batch/LookAssistAnalysis.h"
#include "../../src/batch/ReceiptGradeMapping.h"

#include <cstring>
#include <mutex>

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

// The first icon of a clip whose session is opened. The ordinary icon has no saved curve, so a kept grade is owed its icon until the
// clip is shown and idle.
template<class MayBeDrawn, class Draw>
inline void firstIcon( bool takeThumbnail, bool kept, MayBeDrawn mayBeDrawn, Draw draw )
{
    if( takeThumbnail && ( !kept || mayBeDrawn() ) ) draw( kept );
}

// What came of one attempt to draw an icon.
enum class IconDraw { Installed, Failed, Deferred };

// The end of a draw. For a kept grade only a picture of that grade is shown and counted: when nothing was drawn the buffer holds another
// picture, and a frame that is known to be unreadable comes back black and as a success. install puts the picture in the list and says
// whether it is there.
template<class Install, class Count>
inline IconDraw iconDrawn( bool kept, int drawn, bool unreadable, Install install, Count count )
{
    if( kept && ( !drawn || unreadable ) ) return IconDraw::Failed;
    const bool installed = install();
    if( !kept ) return IconDraw::Installed;
    if( !installed ) return IconDraw::Failed;
    count();
    return IconDraw::Installed;
}

// The icon that is owed to one visit of a clip with its receipt, and how many draws of it have failed.
struct OwedIcon
{
    static constexpr int mostDraws = 5;   // the first draw and four more
    look_assist_lifecycle::LookTarget visit;
    int failed = 0;
};

// No grade lands for a kept receipt, so nothing else draws its icon with the edit. shown: the visit whose kept grade is on screen, or none.
// Only an installed icon pays the debt. While the clip is busy, and after a draw that failed (no memory, for one), askAgain has this step
// run once more later, so the icon comes without another action of the user. It is given up after mostDraws draws that failed, and at
// once for a frame that is known to be unreadable. A debt of another visit is dropped.
template<class MayBeDrawn, class Draw, class Unreadable, class AskAgain>
inline void owedIcon( OwedIcon &owed, const look_assist_lifecycle::LookTarget &shown, MayBeDrawn mayBeDrawn, Draw draw,
                      Unreadable unreadable, AskAgain askAgain )
{
    // Stub: a click on Dynamic ends the debt, as it does in the window, which asks keptGradeIsActive().
    if( !owed.visit.sameVisit( shown ) || owed.visit.dynamic != shown.dynamic ) return;
    const IconDraw result = mayBeDrawn() ? draw() : IconDraw::Deferred;
    if( result == IconDraw::Failed ) ++owed.failed;
    if( result == IconDraw::Installed
     || ( result == IconDraw::Failed && ( owed.failed >= OwedIcon::mostDraws || unreadable() ) ) )
        owed = OwedIcon();
    else askAgain();
}

// The draw of the icon of the clip on screen, for the debt or for a grade that landed. draw gets whether the rule of a kept grade applies.
// Stub: the receipt alone decides that, and a landing leaves the debt as it is.
template<class Draw>
inline IconDraw activeIcon( OwedIcon &, const look_assist_lifecycle::LookTarget &, bool keepsEdit, Draw draw )
{
    return draw( keepsEdit );
}

// Whether a new grade was asked for and is still to come. analysed: its analysis has ended. Stub: nobody asks.
inline bool gradeIsComing( ReceiptSettings &, bool )
{
    return false;
}

// Whether an icon may be drawn now. It is worth no wait, and it reads a frame, which can take longer than the time that is left to start
// the next clip. So it comes after that start is decided, whatever the decision is. idle is asked last.
template<class Idle>
inline bool iconMayBeDrawn( const look_assist_lifecycle::NextClipAdmission &next, bool timeLeft, int workers, Idle idle )
{
    return !next.pending() && timeLeft && workers <= 0 && idle();
}

// Whether neither the preparation of a frame nor the renderer works on the clip. It waits for nothing. The preparation is asked first,
// because one that ends can still hand the renderer something.
template<class PrepInFlight, class RendererIdle>
inline bool clipIsIdle( std::mutex &prepMutex, const PrepInFlight &prep, const bool &prepPending, RendererIdle rendererIdle )
{
    {
        std::unique_lock<std::mutex> lk( prepMutex, std::try_to_lock );
        if( !lk.owns_lock() || prep.inFlightLocked() || prepPending ) return false;
    }
    return rendererIdle();
}

// The picture of an icon. kept: the receipt of a kept grade, or null. 0: out does not hold the picture of that grade.
inline int drawIcon( mlvObject_t *video, const ReceiptSettings *kept, bool keepRawFix, int frame, int downscale, int threads, unsigned char *out )
{
    processingObject_t *clone = keepRawFix ? processingCloneForAnalysis( video->processing ) : nullptr;
    if( !clone )
    {
        if( kept ) return 0;
        get_area_average_downscale_thumnail( video, frame, downscale, threads, out );
        return 1;
    }
    // The sliders hold one value for all frames; the editor shows this frame with the value of the curve.
    lookassist::LookAssistKeyframeCurve own;
    if( kept && kept->lookAssistDynamic() && !export_receipt::isLookAssistDisabledByEnv()
     && lookassist::LookAssistKeyframeCurve::parse( kept->lookAssistKeyframes(), &own ) && own.isDynamic() )
    {
        const lookassist::LookAssistKeyframe key = own.evaluate( frame );
        processingSetExposureStops( clone, receipt_grade::exposureStops( key.exposure ) );
        processingSetWhiteBalance( clone, key.temperature, receipt_grade::tint( key.tint ) );
    }
    mlv_processed_thumbnail_settings_t settings;
    memset( &settings, 0, sizeof( settings ) );
    settings.flags = MLV_PROCESSED_THUMBNAIL_DISPLAY_LEVELS;
    const int drawn = get_area_average_downscale_thumnail_with_processing( video, frame, downscale, threads, clone, &settings, out );
    processingFreeClone( clone );
    return drawn;
}

} // namespace kept_grade

#endif // KEPTGRADESTEPS_H
