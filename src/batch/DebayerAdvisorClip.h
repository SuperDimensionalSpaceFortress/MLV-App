#ifndef DEBAYERADVISORCLIP_H
#define DEBAYERADVISORCLIP_H

#include "DebayerAdvisor.h"
#include "../../src/mlv_include.h"

#include <QString>

#include <cstdint>

/* DEBAYER-ADVISOR-1: the mlv adapter of the debayer advisor (the pure core is DebayerAdvisor.h).
 *
 * Facts: getMlvWidth / getMlvHeight / getMlvBlackLevel / getMlvWhiteLevel / getMlvIso / getMlvFrames (src/mlv/macros.h)
 * and llrpGetDualIsoValidity, read from the object as the caller left it (after ReceiptApplier::applyToMlv).
 * Frames: getMlvRawFrameUint16Uncached (video_mlv.h:579-582), which never reads or fills the LJ92 prefetch ring. Its
 * samples are the RAW values in the clip's NATIVE bits_per_pixel domain: an uncompressed frame is bit-unpacked with
 * dng_unpack_image_bits, which masks each sample to bpp bits and never shifts it (dng.c: unpacked_bits[i] = data & mask);
 * an LJ92 frame must decode at exactly RAWI's bits_per_pixel (video_mlv.c, the bitdepth != expected_bitdepth refusal);
 * no path scales to 16 bit (the "0-65535" in the getMlvRawFrameUint16 comment is the type's range, not the domain).
 * RAWI's black and white levels are in that same domain, so they are used unscaled; the pipeline fixture test pins it.
 *
 * MLVAPP_NO_DEBAYER_ADVISOR (non-zero, read once, as MLVAPP_NO_LOOK_ASSIST is) gives status=disabled with no decode.
 * The rule table is the resource :/debayer-advisor/DebayerAdvisorRules.json, parsed once; a table that does not parse
 * gives status=rules-invalid with no decode and no recommendation. */
debayeradvisor::Verdict adviseClipDebayer( mlvObject_t *mlvObject, int currentDebayer, uint32_t cutIn1, uint32_t cutOut1,
                                           bool applyRequested );

/* The shipped table's id, or "invalid" when it does not parse. */
QString debayerAdvisorShippedRulesId();

/* The verdict of an advice that threw (the caller's catch): status=error, no recommendation, the receipt's debayer. */
debayeradvisor::Verdict debayerAdvisorErrorVerdict( int currentDebayer, bool applyRequested );

#endif // DEBAYERADVISORCLIP_H
