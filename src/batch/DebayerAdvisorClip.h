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
 * the unpack never scales to 16 bit (the "0-65535" in the getMlvRawFrameUint16 comment is the type's range, not the domain).
 * One exception (r2 adversary A2): a clip with an accepted CURV block maps every sample through video->linearise_lut
 * (video_mlv.c, after the unpack), so its samples are in the table's output domain and may exceed the native maximum.
 * RAWI's black and white levels are used unscaled; for a plain clip they share the native domain (the pipeline fixture
 * test pins it). For a CURV clip they do not, so the noise and clip estimates are not trusted (r4 G1): the adapter sets
 * ClipFacts::curvDomain from a non-null linearise_lut and the core caps the verdict at Low with reason=curv-domain, so a
 * CURV clip's debayer is never replaced, whatever its table does to the measured noise.
 *
 * MLVAPP_NO_DEBAYER_ADVISOR (non-zero, read once, as MLVAPP_NO_LOOK_ASSIST is) gives status=disabled with no decode.
 * The rule table is the resource :/debayer-advisor/DebayerAdvisorRules.json, parsed once; a table that does not parse
 * gives status=rules-invalid with no decode and no recommendation. */
debayeradvisor::Verdict adviseClipDebayer( mlvObject_t *mlvObject, int currentDebayer, uint32_t cutIn1, uint32_t cutOut1,
                                           bool applyRequested );

/* The shipped table's id, or "invalid" when it does not parse. */
QString debayerAdvisorShippedRulesId();

/* The verdict of an advice that threw (the caller's catch): status=error, no recommendation, the receipt's debayer.
 * r15 (sol r14 B2): when mlvObject is non-null, its clip facts (including curvDomain) are preserved. */
debayeradvisor::Verdict debayerAdvisorErrorVerdict( int currentDebayer, bool applyRequested,
                                                    mlvObject_t *mlvObject = nullptr );

/* r13 (sol r7 B3): the verdict of a rendered clip that failed before the advice ran (open, cut, Look Assist, job setup,
 * preflight, ffmpeg not found): status=not-reached, no recommendation, the receipt's debayer.
 * r15 (sol r14 B2): when mlvObject is non-null, its clip facts (including curvDomain) are preserved. */
debayeradvisor::Verdict debayerAdvisorNotReachedVerdict( int currentDebayer, bool applyRequested,
                                                         mlvObject_t *mlvObject = nullptr );

#endif // DEBAYERADVISORCLIP_H
