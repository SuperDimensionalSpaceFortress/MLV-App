/*!
 * \file FpmExportPreparationPolicy.h
 * \brief Whether a multi-clip export preparation that a focus pixel map decision interrupted is refused as a whole
 *
 * PR1140-FPM-DIALOG-CANCEL-CLEANUP-2 r1 (F2; adversary adfe9c6d A2 = 0616f786 A1): the preparation opens each selected
 * clip; it stops opening clips when a decision is pending or a queued clip is undecided, since opening the next clip
 * would retire that decision. The clips after the stop were never queued. The refused-clips warning that follows runs a
 * nested event loop, and the decision can settle inside it, so a gate that only re-reads "pending now" would export the
 * partial queue as if it were the user's whole selection. The stop is latched, and a latched stop refuses the export.
 */

#ifndef FPMEXPORTPREPARATIONPOLICY_H
#define FPMEXPORTPREPARATIONPOLICY_H

namespace fpm_export_preparation {

// interrupted: the preparation loop stopped early for a focus pixel map decision (latched before any later event loop).
// pendingNow / queueUndecided: the loaded clip's decision is open, or a queued clip is undecided, at the gate.
inline bool refuseWholeExport( bool interrupted, bool pendingNow, bool queueUndecided )
{
    return interrupted || pendingNow || queueUndecided;
}

} // namespace fpm_export_preparation

#endif // FPMEXPORTPREPARATIONPOLICY_H
