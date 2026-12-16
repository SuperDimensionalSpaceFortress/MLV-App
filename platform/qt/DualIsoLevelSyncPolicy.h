/*!
 * \file DualIsoLevelSyncPolicy.h
 * \brief Pure decision for whether the dual-ISO black/white level sync must
 *        run before a GPU-preview processing config bake.
 */

#ifndef DUALISOLEVELSYNCPOLICY_H
#define DUALISOLEVELSYNCPOLICY_H

namespace dual_iso_level_sync_policy {

/*! \brief Decide whether the wait/sync/invalidate block must run before the
 *         config bake.
 *
 * \param sourceReady    A loaded MLV/object is present (the caller's existing
 *                        null-object guard); callers must not evaluate
 *                        \p levelsOutOfSync when this is false.
 * \param bakePending     The GPU-preview processing config is about to be
 *                        (re)baked for the current settings.
 * \param levelsOutOfSync The dual-ISO black/white levels are stale relative
 *                        to the current recon scale.
 *
 * No dual-mode gate: the out-of-sync signal alone is authoritative, so a
 * normal (non-dual-ISO) clip whose levels are out of sync must still sync.
 */
inline bool shouldSync( bool sourceReady, bool bakePending, bool levelsOutOfSync )
{
    return sourceReady && bakePending && levelsOutOfSync;
}

// Reduced playback reconstruction deliberately does not publish its levels.
// A runtime HQ policy change must not discard the last full reconstruction's
// 16-bit range. The caller also checks that processing still uses this range.
inline bool keepPlaybackLevels( bool playing, bool wasHq, int nextMode,
                                int depth, int black, int white, bool inSync )
{
    return playing && wasHq && nextMode == 1
        && depth == 16 && black >= 0 && white > black && white <= 65535 && inSync;
}

} // namespace dual_iso_level_sync_policy

#endif // DUALISOLEVELSYNCPOLICY_H
