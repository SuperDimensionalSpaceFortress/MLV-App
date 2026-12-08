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

} // namespace windows_fullscreen_border

#endif // WINDOWSFULLSCREENBORDERPOLICY_H
