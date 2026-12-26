#ifndef DUALISOPATTERNMAPPING_H
#define DUALISOPATTERNMAPPING_H

inline int dualIsoUiPatternIndexFromCorePattern( int pattern )
{
    const int corePattern = pattern < 0 ? -pattern : pattern;
    if( corePattern >= 1 && corePattern <= 4 )
        return corePattern;
    if( corePattern == 5 )
        return 5;
    return 0;
}

inline int dualIsoCorePatternFromUiIndex( int index )
{
    if( index >= 1 && index <= 4 )
        return index;
    if( index == 5 )
        return 5;
    return 0;
}

// Whether the decoder has the pattern that the controls show. A detected pattern (negative) is the fixed one of that number.
inline bool dualIsoPatternIsLive( int uiIndex, int corePattern )
{
    return dualIsoUiPatternIndexFromCorePattern( corePattern ) == uiIndex;
}

// Both resets request automatic matching. Resetting either control
// again must leave matching enabled and preserve the selected algorithm.
inline int dualIsoMethodForReset( int method )
{
    return method > 0 ? -method : method;
}

// A negative method means a previous reset is still pending. A new
// dark frame changes the black reference even during that interval.
template<class Calibration>
inline void dualIsoResetForDarkFrame( Calibration &raw )
{
    if( raw.diso_auto_correction == 0 ) return;
    raw.diso_auto_correction = dualIsoMethodForReset( raw.diso_auto_correction );
    raw.diso_black_delta = -1;
}

template<class Calibration>
inline void dualIsoResetForPattern( Calibration &raw, bool forced )
{
    if( !forced && dualIsoMethodForReset( raw.diso_auto_correction ) != -2 ) return;
    raw.diso_auto_correction = -2;
    raw.diso_ev_correction = 1;
    raw.diso_black_delta = -1;
}

#endif
