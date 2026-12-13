/*!
 * \file PlaybackAutoHideEditPanelPolicy.h
 * \brief PLAYBACK-AUTOHIDE-EDIT-PANEL-1: automatically hides dockWidgetEdit during
 *        windowed playback to eliminate per-frame edit-panel / scope widget work at Play
 *        start, and restores it cleanly when playback stops unless the user manually
 *        changed Show Edit Area during playback or an explicit --scope run needs it.
 */

#ifndef PLAYBACKAUTOHIDEEDITPANELPOLICY_H
#define PLAYBACKAUTOHIDEEDITPANELPOLICY_H

#include "AutomationSettings.h"

#include <QByteArray>
#include <QDebug>
#include <QLatin1String>
#include <QString>

namespace playback_autohide_edit_panel
{

inline constexpr const char * kSettingsKey()
{
    return "Playback/AutoHideEditPanelDuringPlayback";
}

inline constexpr bool kSettingsDefault()
{
    return true;
}

inline constexpr const char * kEnvOverrideName()
{
    return "MLVAPP_PLAYBACK_AUTOHIDE_EDIT_PANEL";
}

struct EditPanelPlaybackState
{
    bool enabled = kSettingsDefault();
    bool hiddenForPlayback = false;
    bool suppressedByScopeOption = false;
};

struct EditPanelVisibilityAction
{
    bool changeVisibility = false;
    bool targetVisible = false;
};

/*! \brief Parses an automation-only override token ("1"|"true"|"yes"|"on" -> 1,
 *  "0"|"false"|"no"|"off" -> 0, anything else -> -1). */
inline int parseEnvOverrideToken( const QByteArray &raw )
{
    const QByteArray token = raw.trimmed().toLower();
    if ( token == "1" || token == "true" || token == "yes" || token == "on" ) return 1;
    if ( token == "0" || token == "false" || token == "no" || token == "off" ) return 0;
    return -1;
}

/*! \brief Reads the persisted preference, defaulting to ON (true). */
inline bool readEnabledFromSettings()
{
    auto setStore = automation_settings::openAppSettings(); QSettings &set = *setStore;
    return set.value( QLatin1String( kSettingsKey() ), kSettingsDefault() ).toBool();
}

/*! \brief Persists the Auto-Hide Edit Panel During Playback preference. */
inline void writeEnabledToSettings( bool enabled )
{
    auto setStore = automation_settings::openAppSettings(); QSettings &set = *setStore;
    set.setValue( QLatin1String( kSettingsKey() ), enabled );
}

/*! \brief Resolves the effective flag: valid env override beats setting; else setting. */
inline bool resolveEnabled( int envOverride, bool settingValue )
{
    return envOverride >= 0 ? ( envOverride != 0 ) : settingValue;
}

/*! \brief Launch-time setting lookup: honors MLVAPP_PLAYBACK_AUTOHIDE_EDIT_PANEL only in
 *  isolated automation runs (mirroring PlaybackScopesDuringPlayback.h PSO-01) and logs it. */
inline bool effectiveEnabledFromSettingsAndEnv()
{
    const bool settingValue = readEnabledFromSettings();
    if ( !automation_settings::isolated() ) return settingValue;

    const QByteArray raw = qgetenv( kEnvOverrideName() );
    const int envOverride = parseEnvOverrideToken( raw );
    if ( envOverride >= 0 )
    {
        qInfo().noquote()
            << QStringLiteral( "%1 = %2 (automation override; %3 setting is bypassed)." )
                   .arg( QLatin1String( kEnvOverrideName() ),
                         QString::fromLatin1( raw.trimmed() ),
                         QLatin1String( kSettingsKey() ) );
        return envOverride != 0;
    }
    return settingValue;
}

/*! \brief Evaluates Play start / stop transitions for dockWidgetEdit visibility.
 *  Windowed Play start hides a visible edit panel when enabled and not suppressed by an
 *  explicit --scope option, arming hiddenForPlayback. Play stop restores it only when
 *  hiddenForPlayback is still armed. Fullscreen owns actionShowEditArea while active. */
inline EditPanelVisibilityAction onPlayStateChanged(
    EditPanelPlaybackState &state,
    bool playing,
    bool fullscreen,
    bool editPanelVisible )
{
    if ( playing )
    {
        if ( state.enabled && !state.suppressedByScopeOption && !fullscreen && editPanelVisible )
        {
            state.hiddenForPlayback = true;
            return { true, false };
        }
        return { false, editPanelVisible };
    }

    if ( state.hiddenForPlayback )
    {
        state.hiddenForPlayback = false;
        if ( !fullscreen && !editPanelVisible )
        {
            return { true, true };
        }
    }
    return { false, editPanelVisible };
}

/*! \brief Clears auto-hide ownership when the user manually changes Show Edit Area or closes
 *  the edit dock, so Stop never fights the user's explicit choice during playback. */
inline void onManualEditPanelVisibilityChanged( EditPanelPlaybackState &state )
{
    state.hiddenForPlayback = false;
}

/*! \brief Captures pre-fullscreen edit-panel activity: preserves hiddenForPlayback as active
 *  so stopping in fullscreen and exiting fullscreen restores the edit panel properly. */
inline bool onFullscreenEntered(
    EditPanelPlaybackState &state,
    bool editPanelVisible )
{
    const bool editWasActive = editPanelVisible || state.hiddenForPlayback;
    state.hiddenForPlayback = false;
    return editWasActive;
}

/*! \brief Returns whether exiting fullscreen should restore dockWidgetEdit now. If playback
 *  is still active in windowed mode with auto-hide enabled, keeps the panel hidden and
 *  re-arms hiddenForPlayback so Stop restores it later. */
inline bool shouldRestoreEditPanelOnFullscreenExit(
    EditPanelPlaybackState &state,
    bool editWasActive,
    bool editPanelVisible,
    bool playing )
{
    const bool wantVisible = !editPanelVisible && editWasActive;
    if ( !wantVisible ) return false;

    if ( playing && state.enabled && !state.suppressedByScopeOption )
    {
        state.hiddenForPlayback = true;
        return false;
    }
    return true;
}

/*! \brief Updates enabled state from the Playback menu action and immediately applies
 *  hide/restore if windowed playback is currently running. */
inline EditPanelVisibilityAction onAutoHideSettingToggled(
    EditPanelPlaybackState &state,
    bool newEnabled,
    bool playing,
    bool fullscreen,
    bool editPanelVisible )
{
    state.enabled = newEnabled;
    if ( !playing || fullscreen || state.suppressedByScopeOption )
    {
        if ( !newEnabled ) state.hiddenForPlayback = false;
        return { false, editPanelVisible };
    }

    if ( newEnabled )
    {
        if ( editPanelVisible )
        {
            state.hiddenForPlayback = true;
            return { true, false };
        }
        return { false, editPanelVisible };
    }

    if ( state.hiddenForPlayback )
    {
        state.hiddenForPlayback = false;
        if ( !editPanelVisible ) return { true, true };
    }
    return { false, editPanelVisible };
}

} // namespace playback_autohide_edit_panel

#endif // PLAYBACKAUTOHIDEEDITPANELPOLICY_H
