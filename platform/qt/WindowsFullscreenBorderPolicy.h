/*!
 * \file WindowsFullscreenBorderPolicy.h
 * \brief Pure policy for keeping Qt's Windows WS_BORDER in fullscreen (WINDOWS-FULLSCREEN-HDR-BORDER-1).
 *
 * Enabling QWindowsWindow::setHasBorderInFullScreen(true) keeps DWM composition active when a
 * fullscreen QMainWindow hosts an OpenGL viewport on Windows + NVIDIA, preventing Exclusive
 * Fullscreen promotion that drops Windows HDR or blanks monitors.
 *
 * MLVAPP_WINDOWS_FULLSCREEN_BORDER defaults ON (true) and acts as an A/B kill-switch when set to
 * 0/false/off/no (trimmed, case-insensitive via PlaybackEnvFlags.h). Invalid values flag
 * invalidEnv=true while failing safe to the default ON state.
 */

#ifndef WINDOWSFULLSCREENBORDERPOLICY_H
#define WINDOWSFULLSCREENBORDERPOLICY_H

#include "PlaybackEnvFlags.h"
#include <cmath>

namespace windows_fullscreen_border
{

inline constexpr const char *kEnvVarName = "MLVAPP_WINDOWS_FULLSCREEN_BORDER";
inline constexpr bool kDefaultEnabled = true;

struct Decision
{
    bool enabled = kDefaultEnabled;
    bool invalidEnv = false;
};

/*! Evaluates MLVAPP_WINDOWS_FULLSCREEN_BORDER, keeping kDefaultEnabled on unset or malformed values. */
inline Decision evaluate( const char *rawEnv )
{
    const playback_env_flag::Value parsed = playback_env_flag::parse( rawEnv );
    Decision decision;
    decision.invalidEnv = ( parsed == playback_env_flag::Value::Invalid );
    decision.enabled = playback_env_flag::resolve( parsed, kDefaultEnabled );
    return decision;
}

/*! Convenience accessor returning whether border-in-fullscreen should be enabled. */
inline bool isEnabled( const char *rawEnv, bool *outInvalid = nullptr )
{
    const Decision d = evaluate( rawEnv );
    if( outInvalid ) *outInvalid = d.invalidEnv;
    return d.enabled;
}

/*! Platform-gated check: returns true only on Windows when policy evaluates enabled. */
inline bool shouldEnableForPlatform( bool isWindows, const char *rawEnv, bool *outInvalid = nullptr )
{
    if( !isWindows )
    {
        if( outInvalid ) *outInvalid = false;
        return false;
    }
    return isEnabled( rawEnv, outInvalid );
}

/*! Maximum logical inset (in Qt logical px) from Qt's 1px physical WS_BORDER per side at DPR. */
inline int maxLogicalBorderInsetForDpr( double devicePixelRatio )
{
    if( devicePixelRatio <= 0.0 ) return 2;
    const int maxInset = static_cast<int>( std::ceil( 2.0 / devicePixelRatio ) );
    return maxInset < 1 ? 1 : maxInset;
}

/*! Verifies fullscreen MainWindow geometry against target screen size, accounting for Windows 1px WS_BORDER inset. */
inline bool fullscreenWindowMatchesTarget( int targetWidth,
                                           int targetHeight,
                                           int clientWidth,
                                           int clientHeight,
                                           int frameWidth,
                                           int frameHeight,
                                           bool borderInFullScreenActive,
                                           double devicePixelRatio )
{
    if( targetWidth <= 0 || targetHeight <= 0 ) return false;
    if( clientWidth <= 0 || clientHeight <= 0 ) return false;
    if( !borderInFullScreenActive )
    {
        return clientWidth == targetWidth && clientHeight == targetHeight;
    }
    const int maxInset = maxLogicalBorderInsetForDpr( devicePixelRatio );
    const int dw = targetWidth - clientWidth;
    const int dh = targetHeight - clientHeight;
    if( dw < 0 || dw > maxInset || dh < 0 || dh > maxInset ) return false;
    if( frameWidth < clientWidth || frameHeight < clientHeight ) return false;
    return std::abs( frameWidth - targetWidth ) <= maxInset
        && std::abs( frameHeight - targetHeight ) <= maxInset;
}

/*! Verifies embedded GpuDisplayWindow size fills MainWindow client area (and matches target when border is off). */
inline bool fullscreenGpuViewportMatchesTarget( int targetWidth,
                                                int targetHeight,
                                                int clientWidth,
                                                int clientHeight,
                                                int gpuWidth,
                                                int gpuHeight,
                                                bool borderInFullScreenActive,
                                                double devicePixelRatio )
{
    if( targetWidth <= 0 || targetHeight <= 0 ) return false;
    if( !borderInFullScreenActive )
    {
        return gpuWidth == targetWidth && gpuHeight == targetHeight;
    }
    const int maxInset = maxLogicalBorderInsetForDpr( devicePixelRatio );
    const int dw = targetWidth - clientWidth;
    const int dh = targetHeight - clientHeight;
    if( clientWidth <= 0 || clientHeight <= 0 || dw < 0 || dw > maxInset || dh < 0 || dh > maxInset )
    {
        return false;
    }
    return gpuWidth == clientWidth && gpuHeight == clientHeight;
}

/*! Returns true when a fullscreen window is active and should sit HWND_TOPMOST above desktop bars/widgets. */
inline bool shouldApplyFullscreenTopmost( bool isFullScreen, bool isActiveWindow )
{
    return isFullScreen && isActiveWindow;
}

} // namespace windows_fullscreen_border

#endif // WINDOWSFULLSCREENBORDERPOLICY_H
