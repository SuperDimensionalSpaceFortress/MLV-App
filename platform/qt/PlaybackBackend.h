/*!
 * \file PlaybackBackend.h
 * \brief PLAYBACK-BACKEND-SETTING-UI-1: applies the user's Playback Backend setting once, at app start (main.cpp, before the
 *        QApplication and the GL decisions). The policy is PlaybackBackendPolicy.h; this is the app-only side: the CUDA probe,
 *        the environment, the one log line and the session's decision for the menu and the info label.
 */

#ifndef PLAYBACKBACKEND_H
#define PLAYBACKBACKEND_H

#include "PlaybackBackendPolicy.h"

namespace playback_backend
{

/*! \brief Reads the setting, the preset and the overrides; probes CUDA only when it can change the outcome (never when CUDA is
 *  suppressed: no CUDA call at all); applies the decided environment; logs one line. Called once, normal GUI starts only. */
void applyAtStartup( bool automationRun, bool gpuFlagOnCommandLine );

/*! \brief Performance Profiling accepted mid-session (the dialog persists the preset itself). On: the preset's full environment,
 *  as on the base. Off: the preset's environment is removed, then the backend rows THIS start's setting applied are restored
 *  (the two share their *_GUI_MANAGED markers; adversary A1 on e901c6bf). The session label follows what is now set. */
void profilingPresetChanged( bool presetOn );

/*! \brief This session's decision and probe (defaults when applyAtStartup never ran: smoke, profile, batch, trim). */
const Decision &sessionDecision();
const Probe &sessionProbe();

} // namespace playback_backend

#endif // PLAYBACKBACKEND_H
