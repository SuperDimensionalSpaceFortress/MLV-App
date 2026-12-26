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

// The matching method after a reset of the EV or black delta slider. A negative method is the normal state, with matching done or
// still to do. With Dynamic on a second reset keeps matching enabled. With Dynamic off it flips the sign each time, as it always did.
inline int dualIsoMethodForReset( int method, bool dynamicLook )
{
    return dynamicLook && method < 0 ? method : -method;
}

// Another dark frame asks for a new black delta. With Dynamic off only when the method is positive, as it always did.
template<class Calibration>
inline void dualIsoResetForDarkFrame( Calibration &raw, bool dynamicLook )
{
    if( dynamicLook ? raw.diso_auto_correction == 0 : raw.diso_auto_correction <= 0 ) return;
    raw.diso_auto_correction = dualIsoMethodForReset( raw.diso_auto_correction, dynamicLook );
    raw.diso_black_delta = -1;
}

// Other rows ask for a new matching by method 2. With Dynamic off only when that method is positive, as it always did.
template<class Calibration>
inline void dualIsoResetForPattern( Calibration &raw, bool forced, bool dynamicLook )
{
    if( !forced && raw.diso_auto_correction != 2 && !( dynamicLook && raw.diso_auto_correction == -2 ) ) return;
    raw.diso_auto_correction = -2;
    raw.diso_ev_correction = 1;
    raw.diso_black_delta = -1;
}

#endif
