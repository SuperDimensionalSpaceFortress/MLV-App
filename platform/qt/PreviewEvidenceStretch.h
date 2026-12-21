#ifndef PREVIEWEVIDENCESTRETCH_H
#define PREVIEWEVIDENCESTRETCH_H

// GPU-PREVIEW-PRESENTATION-RUNTIME-1 r7 (adversary 8b07f68d A16): the producer (tools/repo_hygiene/gpu_preview_matrix.py
// display_dims) derives a clip's display size from its RAWC sampling alone, with rawAspectStretchSelectionForRatio's
// factors applied as they are. The app takes each digest at the size it presents, from the GUI's stretch. A session is
// evidence only when both say the same thing, so the app publishes nothing when:
//   - the GUI stretch is not the clip's own RAWC selection (a receipt or a user choice changed it; no RAWC is 1 x 1);
//   - the RAWC selection is vertical 1/3, which the GUI presents as width x3 while the producer reads it as height
//     x0.3333 (the producer's rule is GPU-PREVIEW-MATRIX-PRODUCER-1's to change);
//   - the RAWC ratio has no selection (the producer refuses it as BAD_ASPECT).
// Header-only and Qt-free, so tests/console/preview_evidence_stretch_oracle.cpp drives it against the producer.

#include <cmath>

#include "../../src/batch/RawAspectStretchPolicy.h"

namespace preview_evidence {

// The tolerance the app's own neutral-stretch check uses (mainWindowShouldApplyMlvAspectForNeutralReceiptStretch).
constexpr double kStretchTolerance = 0.0001;

// nullptr admits the session; otherwise the typed reason, without the PREVIEW_EVIDENCE_ prefix.
inline const char *stretchRefusal(double mlvAspectRatio, double guiStretchX, double guiStretchY)
{
    if( !std::isfinite( guiStretchX ) || !std::isfinite( guiStretchY ) || guiStretchX <= 0.0 || guiStretchY <= 0.0 )
        return "STRETCH_NOT_CLIP (the GUI stretch is not a finite positive pair)";
    double clipX = 1.0;
    double clipY = 1.0;
    // getMlvAspectRatio is 0 without RAWC: an unstretched clip, exactly as the producer reads it
    if( mlvAspectRatio != 0.0 )
    {
        const RawAspectStretchSelection selection = rawAspectStretchSelectionForRatio( mlvAspectRatio );
        if( !selection.valid ) return "STRETCH_UNREPRESENTABLE (the RAWC ratio has no stretch selection)";
        if( selection.verticalIndex == 3 )
            return "STRETCH_VERTICAL_THIRD (the GUI presents RAWC 1/3 as width x3, the producer as height x0.3333)";
        clipX = selection.horizontalFactor;
        clipY = selection.verticalFactor;
    }
    if( std::fabs( guiStretchX - clipX ) > kStretchTolerance || std::fabs( guiStretchY - clipY ) > kStretchTolerance )
        return "STRETCH_NOT_CLIP (the GUI stretch is not the clip's RAWC selection)";
    return nullptr;
}

} // namespace preview_evidence

#endif // PREVIEWEVIDENCESTRETCH_H
