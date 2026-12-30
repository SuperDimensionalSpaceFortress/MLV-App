# Look Assist batch export regression, December 22, 2026

## Failed white balance and a black output

A Dual ISO preview can contain almost entirely the raw floor. In the failing
case, the processed meter measured a median of 0, p95 of 1 and p99 of 2.
Rejecting the initial grade correctly removed an unverified color adjustment.
Restoring exposure to zero as part of the same rollback left the output black.

The batch exporter still restores the baseline, including the original balance
and raw levels. Only the specific failed floor check with no balance decision,
zero baseline exposure and measurable highlight signal can try recovery.
It tests the restored grade at exposure slider values 400 through 200 in
steps of 50. A render failure, poor visibility, clipping or a cast can veto
recovery. At the ceiling, a mixed-light scene may also receive shadows +32
and highlights −32 if both were initially zero and a second render shows
better midtones with preserved blacks and highlights. The fallback warning
still records the rejected grade. Read the exposure probe and final applied
line to see the actual result. Dynamic keyframes stay off after rollback.

## Missing aperture and a false night verdict

A valid camera date and daytime hour, short exposure and Dual ISO recovery
range allow an additional check. A dark frame with no neutral patch must
show usable detail and little warm-locus coverage in a brighter probe before
skipping tungsten refinement. A successful recovery then uses the artificial
lights class. An already accepted daylight balance needs a verified bright
picture before the shared classifier can reclassify it. Extensive foliage
can pass only with enough balanced neutral pixels. The batch path keeps the
accepted static exposure and balance. The initial December 22 change covered batch export only.

## Validation

Run the console tests in test_look_assist_scene.cpp, including
ManualDualIsoNeedsDaytimeAndPictureEvidence, RecoverOnlyVerifiedExposureAfterFloorRevert
and CpuAndCudaShareOneClassifier. The other Look Assist console files exercise
dynamic curves, presets, UI labels, the analysis pump and export wiring.
Link the console pipeline stubs for the dynamic frame test. Its processing
fixture lacks the runtime lookup tables used by the production renderer.

Export the first 120 frames with batch Look Assist enabled, H.264 MP4,
1920 pixels wide and height locked. Decode every frame and average the
per-frame FFmpeg signalstats YAVG values using identical windows.

| Scene | Previous mean | Corrected mean | Final exposure slider | Final WB |
| --- | ---: | ---: | ---: | ---: |
| Indoor mixed light | 17.18 | 54.99 | 400 | 6000 K |
| Outdoor with foliage | 127.37 | 127.36 | 295 | 6030 K |
| Outdoor playground | 113.64 | 113.67 | 292 | 5970 K |

Each stream decoded to 120 frames at 1920 × 804. On ten matched samples
the indoor export measured 53.64 versus 54.04 for the finished reference
after conversion to video-range luma. The export still looked warmer.
Brightness alone cannot validate white balance. These are private regression
examples. They do not establish generalization to unseen projects.

## Evaluating future changes

Use finished frames as targets, record whether each target is a delivered
JPEG or a render from editing metadata, and exclude duplicates and proxies.
Hold out complete shoots together. Compare exposure, neutral color, saturation,
clipping and temporal stability per scene against the current default. Test
personal tone preferences separately. Borrow color from a nearby manually
graded shot only when lighting agrees, and meter exposure for every shot.
Keep evaluation data and media private and separate from the application.

## GUI integration and optional recovery model, December 23, 2026

The active GUI and batch exporter share the manual-lens check, mixed-light
probe and restoration of a usable exposure. A candidate that needs the live
picture takes the GUI's synchronous decision path. The analysis pump runs
the heavy work on a worker. An accepted recovery updates the active receipt,
sliders, scene, cached result and thumbnail. The restored grade retains the
fallback flag to prevent dynamic sampling from reapplying the failed solve.
The GUI's existing adjustment after a successful solve can still produce
different slider values from batch export.

The five flavor definitions, default selection and saved curves are unchanged.
The recovery model has no role in an accepted white balance. It runs only
after the specific dark-frame failure above, a verified exposure recovery,
mixed-light evidence, a default 6000 K balance with zero tint and a strong
red excess. Neither a daylight label nor a camera timestamp triggers the model
by itself.

### Training and installation

Run the trainer on a private copy of the DNG Auto Processor teaching store or
read it in place. The optional targets file is a JSON array of triples
`[projectId, clipId, meanRed / meanBlue]` from finished sequences. Give
mirrors and alternate deliveries the same clip key. Provide a JSON object
mapping related project IDs to one canonical shoot via `--aliases`. A
delivered ratio supersedes the stored one for a matching clip. Supply
`--exclude <shoot>` for each group withheld for evaluation.

```text
python -B tools/testing/train_look_assist_recovery.py <store> --targets <ratios> --aliases <groups> --output <new-file>
python -B -m unittest tools.repo_hygiene.test_train_look_assist_recovery tools.repo_hygiene.test_verify_look_assist_parity
```

For this one-shot workflow choose a new output path in the private review
directory. The trainer refuses replacement. Keep the reviewed JSON with its
training receipt and record its hash. The app reads one optional file named
`look-assist-recovery.json` beside the executable. The loader rejects files
over 4 KiB and unsupported or invalid coefficients. Without that file the
independent exposure rescue still works. Keep the model, media and project
identifiers outside source control. The review owner authorizes retirement
of the local copy and any prior generations after the replacement is verified.

The trainer averages the per-shoot 90th percentiles of the delivered R/B
ratios to estimate the usual warm range. Only a visible R/B ratio greater
than twice the bounded estimate warrants a correction. JPEG-only projects
inform that threshold. They cannot supply a camera white balance label.

Indoor DNG samples provide gray-world and white-patch log R/B and manual
temperature targets. The trainer fits a two-feature ridge regression and
enables it only if leaving out whole shoots beats the indoor median on
average absolute temperature error. The application estimates those features
from black-subtracted linear image data. Weak or out-of-range readings use
the indoor median. A prediction can cool the failed result by at most 2000 K.
The app tries bounded positive tint changes only when the rendered image
shows green contamination. It requires reduced red excess, retained midtones,
safe highlights, adequate visible samples and a passing color check before
using the candidate. Otherwise the verified exposure remains in effect.

### Verification

The private corpus yielded 5,516 eligible targets across 71 shoot groups.
The indoor subset supplied 474 usable temperature labels and 400 paired
illuminant samples. Project-held-out temperature MAE on those pairs was
1,153 K compared with 1,334 K for the median. This measures prediction on
the DNG features. The MLV image path also needs independent render checks.

The GUI check uses `--profile-playback --input <clip> --frames 3 --threads 1
--exercise-look-assist-settle --output <new-json>`. Verify that Look Assist
was enabled and the settle exercise ran, reported valid diagnostics and
stabilized. Check the final scene and controls in addition to the exit code.

The batch check repeated all three 120-frame exports using both the full
model and one trained without the two review shoots. Their matching file
hashes establish that including the shoots did not change these exports.
The scenes informed development, so this check does not establish performance
on unseen footage. The two outdoor exports were also identical to the
previous batch fix. The indoor export changed from 6000 K to 4000 K and
mean absolute RGB error fell from 13.15 to 9.78 against ten matched finished
frames. The delivered grade has deeper shadows and more contrast.

The December 23 run exposed a separate shutdown delay under CPU contention.
The outdoor GUI trace had already recorded profile-complete. A thumbnail
thread at below-normal priority stayed ready for minutes while the main
thread waited. Restoring that one test thread to normal priority allowed the
process to exit within six seconds. For future regression work, measure the
time between profile completion and process exit under CPU load. Check
thumbnail cancellation and worker join latency separately from grading.
No scheduling policy was changed in the application.

All three final GUI probes settled and exited successfully. Two test workers
needed the temporary scheduling adjustment described above after their
profiles completed. Final controls were as follows.

| Clip | Scene | GUI exposure / K / tint | Batch exposure / K / tint |
| --- | --- | --- | --- |
| Indoor mixed light | Artificial lights | 400 / 4000 / 40 | 400 / 4000 / 60 |
| Outdoor with foliage | Shade | 160 / 6250 / 22 | 295 / 6030 / 12 |
| Outdoor playground | Shade | 292 / 5780 / 10 | 292 / 5970 / 16 |

These are slider units. The three MP4 comparisons measure batch output.
The GUI measures the active processing state separately, including the
post-balance adjustments. Exact GUI and batch pixel parity remains unverified.

## December 23 follow-up on GUI parity and shutdown

The previous GUI run could choose a different representative frame and
refine the white balance on a playback image. The indoor example moved
from frame 0 to frame 160. Both outdoor examples stayed at frame 0, but
the processing state and the GUI's additional adjustment could still
change the result. Sharing only the final recovery step did not ensure
the same inputs.

Manual-lens Dual ISO daylight candidates with a flat RAW thumbnail now
use the batch decision before the GUI scans alternate frames. The GUI
passes a copy of the receipt and the requested, corruption-resolved frame
to a private full clip and processing object. The solve runs through the
analysis pump. A successful decision uses the existing GUI machinery for
sliders, owned RAW levels, flavor, curve and safety state. This keeps the
original disable/restore baseline in the GUI. An unavailable private clip
or skipped solve leaves the existing GUI path available. The profile
definitions and trained model are unchanged. Compare the same source
frame, starting receipt, flavor and model when testing parity.

Shutdown now invalidates thumbnail work before waiting on other workers.
Workers check cancellation between expensive operations, including display
meter samples and white balance probes. A pause observed during a job is
remembered even if playback resumes during cleanup. Only still-current
jobs can be requeued. On Windows the worker keeps a handle to its own
thread so shutdown can restore normal priority before joining. An active
decode still has to finish. No thread is detached or terminated.

### Reproducing the comparison

Use an empty private evidence folder. Set
`MLVAPP_PROFILE_LOOK_ASSIST_RECEIPT=1` in the test process environment.
The settle probe includes the saved receipt XML in the profile. It may
contain local file information. The batch job logs its final controls as
JSON. Run both with the same binary and recovery model.

1. Run the three-frame GUI settle command above, then repeat with
   `MLVAPP_LOOK_ASSIST_ASYNC=1`. Measure exit from the final
   `profile-complete` trace write to process exit. Include a busy CPU run.
2. Run a fresh batch rendered export with the same source and flavor.
   Save stdout. Verify that the encoder and decoder report success.
3. Write the profile's `metadata.look_assist_receipt_xml` as UTF-8 in the
   evidence folder. For each selected frame run
   `--receipt-parity --input <clip> --receipt <saved.marxml> --frame <n> --output <new.json>`.
   Fast Open can omit the Dual ISO block and produce a single-exposure
   preview. The probe now forces a full read without creating an index and
   restores the open preferences. It freezes the saved slider values on
   both sides so the GUI cannot undo the grade when automation turns off.
4. Run `py -3 tools/testing/verify_look_assist_parity.py <profile.json> <batch.log> <frame-reports...> --rendered <output.mp4>`.
   Compare dynamic keyframes separately from the full-resolution fixed
   grade frame checks. These checks do not measure GPU display scaling
   or claim that a compressed video preserves every source sample.

The one-off verification owns only its named private output folder.
Allow 360 MiB of local results for the three 120-frame clips and receipts.
Preserve review videos and evidence until the owner releases them. Review
inactive build copies for disposal after verification. Check hashes, sizes
and capacity before any removal. No recurring job or footage sidecar is
required.

### Private verification results

The focused Qt console suite passed 357 tests with no skips. Six Python
tests passed, including negative cases for stale receipts, white balance,
frame selection, curve drift and mismatched RGB evidence. All six profile
runs settled with valid diagnostics and exited without intervention while
other work was running. Times below start at the last profile marker.

| Clip | Scene | Exposure / K / tint in both paths | Default exit | Async opt-in exit |
| --- | --- | --- | ---: | ---: |
| Indoor mixed light | Artificial lights | 400 / 4000 / 60 | 755 ms | 738 ms |
| Outdoor foliage | Shade | 295 / 6030 / 12 | 787 ms | 1188 ms |
| Outdoor playground | Shade | 292 / 5970 / 16 | 1237 ms | 735 ms |

The Classic renders used the same model as the previous batch review.
The GUI and batch controls matched at frame 0, including RAW levels and
chroma smoothing. The mixed light fallback retained no keyframes. The
outdoor curves agreed at one and five keys respectively. With the GUI
receipt held fixed, the full-resolution RGB16 comparisons at frames 0,
59 and 119 matched in all 110,714,688 channel samples. Each H.264 export
was decoded separately for the 120-frame delivery check.

### Review follow-up

A first solve and a cache replay must both retain the curve to restore
when disabling Film, Vision3 50D or ARRI Alexa. A live curve edit must
invalidate a cached grade. The regression exercises all three profiles.
The parity report now includes the SHA-256 of the XML read by the receipt
parser. The verifier rejects reports for other receipts of the same clip.
Use the profile XML as UTF-8 without a BOM. The focused suite with these
checks passed 358 console tests and six Python tests.

### Independent review follow-up

Private solves and thumbnails inherit the GUI import validation policy.
A failed allocation during optional color recovery keeps the accepted
exposure. The fallback warning survives a cache replay.

Run the parity check on a clip without an adjacent MAPP cache. The check
leaves existing maps intact and refuses to certify metadata from them.
Use frames with visible signal. The renderer can return an all-zero buffer
on allocation failure, which makes a completely black pair inconclusive.
Regenerate both reports and batch logs with the updated binary. The
verifier requires the source path in the opt-in controls record, one
positive decoded frame count and integer RGB sample counts consistent
with the reported geometry. Frame numbers refer to a render starting at
the beginning of the source.

The trainer counts each canonical project and clip once for indoor
fitting and held-out validation. It ignores boolean measurements and
checks model bounds against the application before creating an output.
Retraining on the original private corpus produced an identical file.

The held-out evaluation applies the same 4000–6000 K interval and rounding
as the recovery probe starting at 6000 K. Across 400 usable examples in
19 project folds, mean absolute error was 1333.59 K for the median and
1163.19 K for the ridge estimate. This measures proposed temperatures
before rendering and the final safety checks.

For a single-file batch run the opt-in log pairs controls with a decoded
export by run ID and full source path. The export record includes its
destination and file digest. Pass the rendered file to the verifier so
it can check the actual bytes, including after a copy.

```text
python tools/testing/verify_look_assist_parity.py gui.json batch.log frame0.json frame59.json frame119.json --rendered clip.mp4
```

### Verification safeguards

The separate parity opens scan the clip even if a map arrives after the
initial path check. The opt-in export and profile runs skip map loading
as well. A failed full-resolution decode stops the export and invalidates
the comparison before an authored curve can lift a zero-filled buffer.
The report records both decode results. A failed profile curve installation
also stops grade application. The verifier checks both grade and RAW
fingerprints, the actual source frame interval, unique receipt sliders,
keyframes, and the digest of the private output before publication.

The mixed-light probe requires measurable luminance variation. A uniform
orange frame is insufficient. Both optional tone and color probes retain
an already accepted exposure if an allocation fails. The final diagnostics
identify rejected white balance after a safety fallback. The trainer
resolves alias chains before computing holdouts and rejects cycles.
### Source and grade identity in verification

Use the literal value `1` for `MLVAPP_PROFILE_LOOK_ASSIST_RECEIPT` in all
three processes. Other spellings leave evidence mode off. This mode
suppresses both loading and saving MAPP files. It reads every open source
chunk in decoder order and hashes the concatenation of the binary SHA-256
digests of those chunks. Allow extra time for those reads on split clips.
The profile, controls, verified export and both fixed-grade frame paths must
agree on that identity. The frame report uses an absolute source path even
when the input argument was relative.

The verifier compares the receipt's gradation curve with the batch decision.
It checks the digest of the four installed Y, R, G and B lookup tables
against both frame paths. The single render-start record must agree with the
verified source interval and decoded count. A missing digest prevents
publication. Regenerate old evidence with the same build for all three steps.

Training resolves canonical project and clip ownership before checking
indoor eligibility or stored output targets. A stale duplicate cannot supply
a temperature or stored target that the original no longer qualifies for.
Delivered targets continue to take precedence.

Each rendered job entry has its own run ID, including repeated exports of
the same clip in one process. Use the complete log for just that export.
The comparison expects the flat, unqualified receipt written by the GUI.
It preserves path case and requires the rendered file in both the command
line and Python interfaces.

The batch export records whether it enabled dynamic grading and actually
used the keyframes. Verification compares those states with the receipt,
matches the output and source interval against the human-readable start
and frame-cap records, and checks the output digest before and after the
decode probes. File names can contain Unicode line separators.

If the user enabled a LUT or filter, the recovery preview cannot establish
how that effect will change highlight clipping. In that case recovery leaves
the original grade in place. This safeguard does not disable the effect or
change the available profiles.

Training removes the full project ID from each stored key before grouping
clips. The project ID itself can contain a double underscore.

The GUI checks that the private solver and displayed clip have the same
open files, including split chunks. The verifier requires version 4 receipt
XML, unique field names, the exact RAW settings and debayer, and the base
grade fingerprint for the export. The structured export record binds the start
and decode lines to the per-export ID. A cancellation that arrives during
verification is checked again before publication.

### Comparing Dual ISO calibration on the same frame

The first attempt to compare export RAW settings rejected all three
fixtures. The GUI had a newly opened receipt with automatic values.
Batch analysis had decoded a preview, which publishes the detected
pattern, EV correction and black delta. The same difference occurs in
one GUI solve between the beginning and end of the first decode.

Keep the before-decode comparison between the two fresh receipt paths.
For each reported frame compare their post-decode RAW settings with
the corresponding batch frame, indexing from the start of the cut.
The verifier rejects a missing, truncated or shifted calibration record
when it cannot establish that match. The opt-in evidence log adds one
RAW fingerprint per decoded frame. Keep the private check bounded to
the 120-frame fixture interval. This change leaves the grade untouched.

### Local adjustments and verified exports

A gradient or vignette can change the displayed exposure after the
analysis clone drops its masks. The recovery guard now leaves the
baseline in place when either is active. The evidence digest covers
the enabled adjustments and their masks as well as gradation tables.

The verifier requires absolute sources, parses the application's
serialized keyframe bounds and order, and compares both original batch
records against copies in the per-export JSON. This keeps existing log
readers compatible. In evidence mode the exporter compares the file
under the published name to the verified digest before logging success.
A mismatch fails the run without deleting or retrying that file. Keep
using an empty private output directory with one writer. Concurrent
replacement of a path by another application is outside this protocol.

The three Classic fixture runs decoded 120 frames apiece. All nine
fixed-grade comparisons had zero differences across 110,714,688 RGB
samples. The last profile marker preceded process exit by 322–375 ms.
The four previously failing native checks passed in a 374-test run.
Both Python partitions accounted for 10,176 tests, with 210 focused
tests executed locally.

### Export trims and per-frame RGB verification

When the export queue captures a slider adjustment before dynamic
sampling finishes, the export clone applies the saved delta to the
completed curve. One-key grades also update the static controls.
The shared cache remains unchanged. An empty result leaves the trim
for the existing sampler. The regression queues a +50 exposure change
and exercises white balance offsets and clipping at slider limits.

The opt-in verification now records full-resolution RGB16 digests before
resizing. Compare those to the GUI's export render at the same frame,
including dynamic keyframes. Keep the fixed-grade comparison separate.
The raw fingerprint includes alias suppression, full-resolution blending
and averaging. The applied grade digest includes sharpening mask and bias.
The verifier also requires one or more frame reports, counts one-shot
iterators once, retains native POSIX backslashes and rejects contradictory
render records and keyframes on a reverted grade.

### Index, cache and receipt consistency

The private solver compares both source chunk handles and a digest of
the ordered video index. A newly arrived sidecar that changes frame
offsets or frame order invalidates the private result. The cache key
and recovery check share the same predicate for active gradients,
vignettes, filters and LUTs. A change in eligibility forces a new solve.

The Static GUI writer omits the Dynamic switch. The verifier accepts
that representation, requires Look Assist enabled in the receipt and
checks the source dimensions, scaled flag, decoded dimensions, decoded
frame size and measured output bytes. Run this check on genuine records
from the controlled export directory. It checks consistency between
the supplied artifacts and does not authenticate third-party records.

Pass a list of delivered triplets and a mapping of aliases. The trainer
rejects malformed containers, missing IDs and conflicting measurements
for the same canonical clip. The original private dataset produced
the same recovery model after the validation change. The focused
regression runs passed 379 native tests and 218 Python tests.

### Source changes and export bounds

Look Assist now checks the identity, size and modification time of each
open chunk and the ordered frame index before replaying a cached grade.
It skips replay when identity is unavailable. A custom transfer function
or an adjustment outside the emergency exposure probe disables that
recovery. The normal grade and the selected Look Assist profile remain
available.

The comparison checks the original GUI cut against the batch interval
before a frame cap. An explicit resize can run even when its dimensions
match the source. The command line reader preserves carriage returns in
POSIX names. The regression run passed 381 native and 221 Python tests.
Both platform partitions covered 10,187 tests in 934 classes.

### Toning, source timestamps and verification inputs

The emergency probe cannot evaluate an authored toning strength or
sharpen mask, so either setting prevents recovery. The normal Look
Assist profile is unchanged. The source check now includes nanoseconds
of modification and status change times on POSIX. This catches writes
in the same second on filesystems that expose the precision. Keep the
source stable during the run. File metadata is a cache key, not a
content digest.

Use one unmodified stdout capture per clip. The verifier uses the JSON
copies of the start and verification records to read multiline paths.
It checks record order, codec, container aliases, sample aspect ratio
and decoded duration using the native one-frame tolerance plus display
rounding. When the probe is unavailable the decoder check still runs,
but the log must mark the format and aspect fields unchecked.

The trainer refuses duplicate JSON fields at every depth. Rerunning
the registered store and delivered targets produced the same model.
All 383 focused native tests and 225 Python tests passed. Windows and
Ubuntu each accounted for 10,191 tests in 934 classes.

### Capture metadata and EXR mode

The GUI and private analysis must agree on the capture headers as well
as the ordered index. Check the headers after attaching the processing
object, which snapshots the original RAW levels, and before applying a
receipt. Comparing too soon in the first test build sent all three clips
to the older GUI path. The cache also checks the RAW processing inputs
and the EXR checkbox and skips reuse with external dark frames. The
recovery preview and batch renderer use the same inverted EXR switch.

The parity command now fails when the extra dynamic export read fails
or the export digest is missing. The log reader handles scientific
notation in the frame rate, repeated multiline names in progress output
and the unavailable probe fields. It expects a complete, single-export
capture. The trainer rejects non-boolean ignored flags. The private
model was unchanged. Both platform partitions covered 10,194 tests in
934 classes. The focused suites passed 388 native and 228 Python tests.

### Model changes and complete batch captures

A safety fallback evicts the previous decision for that receipt without
caching the fallback. Returning to the shot runs recovery with the current
model, including when the model was just installed, replaced or removed.
Successful non-fallback decisions still use the normal cache.

Use the dedicated single-file invocation described above. Supply absolute
input, output and FFmpeg paths and preserve the complete stdout capture
for one invocation, including START, FILE, DONE and COMPLETE. The verifier
uses the output path recorded by the exporter to frame multiline paths.
It checks the invocation, available frame count, exported count and final
success. A missing completion, failed job or second export invalidates the
comparison. Relative path components are only a consistency check because
the capture omits the working directory. The structured absolute names
and file hashes still have to agree. These checks assume genuine records
from the controlled run. They cannot authenticate edited logs.

The focused run passed 389 native and 230 Python tests. Both platform
partitions accounted for 10,196 tests in 934 classes.

### Legacy channel resets and model eligibility

The preliminary installer now honors the same identity reset as the final
renderer for a channel with zero or one complete point. A lone coordinate
still fails. New evidence includes the resolved FFmpeg executable so
line breaks in its path are preserved when checking the invocation. A
measured display aspect must agree with the output's square pixels.

Each held-out fit now has to satisfy the runtime model bounds and project
minimum. If a fold cannot load, both estimates retain the original 6000 K
probe temperature. The training report counts these folds separately.
All 19 folds in the local replay were usable and the model hash was unchanged.

The focused suites passed 391 native tests and 234 Python tests. Windows
and Ubuntu each accounted for 10,200 tests in 934 classes in partition checks.

### Optional delimiters and multiline batch records

The analyzer now follows the widget and final grade parser when a value
ends at the channel boundary or end of the curve. A missing ordinate is
still invalid. The verifier rejects frame counts and image dimensions
that overflow their native fields.

For evidence stdout only, BatchLogger wraps a write containing internal
line feeds in a single-line JSON array with the LOOK_ASSIST multiline
marker. The verifier decodes it after splitting physical records, so a
path continuation in a receipt or verbose command cannot become an
export event. Plain runs, log mirrors and progress sinks keep their
existing format. Use a new capture for multiline paths in auxiliary
messages. Old plain text cannot always distinguish a path from a record.

A native logger probe checked both ordinary output and opt-in framing.
The focused runs passed 392 native and 236 Python tests. The Windows
and Ubuntu partitions each accounted for 10,202 tests in 934 classes.

### Verifying de-squeeze and decoded dimensions

Use a fresh batch capture with the corresponding GUI profile. The verifier
requires the effective stretch factors used by the native plan and the
requested resize dimensions. It checks them against the settled GUI XML
and the decoded output. A zero resize width means native stretch only.
A positive width with zero height means aspect-locked height. An explicit
width and height can intentionally change the aspect and are checked as
requested. Use locked height for the three-clip comparison.

For these 1808 by 2268 sources the saved factors are 1 and 0.3333.
At width 1920 the rounded height is 803. H.264 aligns it to 804.
Without resizing, the native renderer applies the equivalent horizontal
factor of three instead. The verifier also checks the signed byte limit,
follows Qt basename rules, and handles the C decoder's file diagnostics
for external dark frames and their split files.

392 native and 241 Python tests passed. Each platform's test partition
accounted for 10,207 tests in 934 classes.

### Worker failures, curve round trips and measurement checks

Both optional GUI solves catch exceptions inside the worker callback.
The pump can signal completion and discard the unsuccessful private
grade. The curve widget draws identity for zero or one point without
calling the spline. It saves an explicit empty final channel. Receipt
loading also handles the older widget spelling with a trailing separator.

The comparison requires a successful FFprobe or FFmpeg stream probe.
The decoded byte count alone cannot distinguish transposed dimensions.
The trainer rejects contradictory observations from equal-priority records
of the same clip. A canonical original remains authoritative over mirrors.
The private replay reproduced the existing model digest.

An isolated Qt widget probe round-tripped each of the four channels
with zero and one point. It used a stub for the processing setter.
The focused suites passed 395 native and 244 Python tests. Windows
and Ubuntu partitions each accounted for 10,210 tests in 934 classes.

### Reopening clips and reporting verification failures

The open-clip comparison now includes the presence and all entries of the
decoder's CURV table. This keeps an index reopen that lacks the original
linearisation from supplying a different solve. The curve widget also
accepts the legacy final separator when restoring a baseline directly.

The evidence record includes the exact input argument printed by the RAW
decoder. The verifier uses it to interpret relative multiline paths and
checks the signed frame limit. A failed read after publication reports
that publication succeeded but verification was inconclusive. A completed
read with a different digest reports a mismatch. Both return failure for
the evidence run and leave the published path alone.

The trainer rejects invalid output target containers. The private replay
gave the same model hash. The focused suites passed 396 native and 246
Python tests. Each platform partition accounted for 10,212 tests across
934 classes. An isolated Qt widget replay covered direct baseline loading.

### Curve precision, probe failure and complete frame evidence

A legacy empty blue channel is made explicit only after the preceding
channels pass validation. The widget checks all coordinates before
replacing a line. The batch grade rejects unmatched or invalid coordinates.
The verifier compares coordinates at the binary32 precision used by both
readers and still requires identical installed table digests.

The optional white balance renderer now reports failure on exceptions
inside the worker and during a direct batch probe. Evidence exports stop
when a frame digest is missing and check frame counts before publication.
The digest limit test uses the size guard without allocating a large frame.
The publication order is checked in source.

Three native regressions and a Python regression failed on the prior
revision. After correction, 399 native and 247 Python tests passed. Both
platform partitions counted 10,213 tests in 934 classes. The Qt widget
probe covered eight empty or single-point cases and a truncated green
channel that must leave the prior curve intact.

### CinemaDNG resume, measured shoots and calibration evidence

Look Assist resume records now include the exposure slider and all three
white balance multipliers in addition to the existing dynamic curve and
RAW information. Old Look Assist records without the grade cannot vouch
for a prefix. A changed grade restarts the requested range. In an isolated
one-frame prefix test, enabling the private model changed the solve from
6000 K to 4000 K. Resuming to two frames rewrote the first frame. Both
DNGs carried equal AsShotNeutral and BaselineExposure values. A third run
with the same model credited both files unchanged.

Only shoots with usable indoor features qualify a full or held-out fit.
Delivered-only targets still inform the warmth limit. Retraining on the
private corpus yielded the same model hash and validation scores.

The final grader rejects extra channels before installing a curve.
Verification checks every native RAW record and recognizes the multiline
external dark-frame warning. A readable published output with changed
length reports a mismatch. Native tests passed 402 cases and Python
passed 250. Both partitions accounted for 10,216 tests in 934 classes.

### Private meter setup and allocation failure

When Look Assist is enabled, shared receipt application installs EXR
before metering. This covers the private GUI, thumbnail and headless
routes. Final grade installation still applies the receipt setting.

The processing buffer allocator checks the root, filter, LUT, matrices
and blur buffers before use. On failure it releases partial ownership.
An isolated MinGW probe linked the release objects except main and
wrapped malloc and calloc. It failed each of the first 47 allocations
in turn. All returned a null processing object and a subsequent normal
initialization and free succeeded. This test covers the allocation
phase before the default setters. It does not simulate general memory
exhaustion across the decoder or expression evaluator.

RAW verification now enforces native flag, mode and level constraints,
including the matching interpolation fields. Blank clip IDs cannot count
towards training. A private replay reproduced the model hash. Native
tests passed 404 cases and Python passed 252. Both platform partitions
accounted for 10,218 tests in 934 classes.

A separate pre-existing resume limitation remains. A DNG with readable
level tags and a truncated payload can pass the existing level check.
The grade record proves settings and cannot establish payload integrity.

### Protect the existing profile renders during recovery metering

The earlier shared receipt setup applied EXR too broadly. On the Windows
product fixtures this changed output hashes even when the slider values
were identical. Classic and the window-lit fixture reproduced on the
prior revision. EXR now follows the receipt only for the manual-lens
recovery measurement. The temporary setting is restored on scope exit.
The final grader still uses the receipt, and ordinary receipt setup
keeps the caller's setting.

Eleven targeted pipeline tests passed with the original references,
including Classic, Cinematic, Film, daylight balance, window-lit output,
aperture bounds, logging invariance and serial RGB16 byte identity.
The console regression covers both checkbox states, ordinary receipt
application, candidate selection and restoration. The console suite
passed 404 cases. The Python suite passed 252 and both platform
partitions accounted for 10,218 tests across 934 classes.

### End recovery metering before copying the pipeline

The thumbnail, dynamic sampler and fallback solve now receive the
original EXR mode. The meter restores it immediately after the measurement
and relinquishes ownership, so subsequent changes survive scope exit.
The destructor still restores it on early exit. The console regression
checks the two copy sites, both switch states and the second restoration.

The shared fitting function checks both eligible warmth targets and
shoots with measured indoor features for the full model and every
held-out fold. Retraining gave the same model hash. The parity check
trims whitespace around each curve coordinate like the native reader.
All 405 console and 254 Python tests passed. The Windows and Ubuntu
partition checks each covered 10,220 tests across 934 classes.

The allocation test covers optional analysis, where the caller checks
for a missing processing object. Older unconditional batch initialization
still assumes success. That separate limitation predates this change.

### Integrate playback preparation and forced Dual ISO export

The first integrated trial matched all three MP4 hashes, yet the GUI
receipt missed both measured curves. Waiting for the second sampling
pass alone still collapsed a five-key measurement into a single key.
The GUI now carries forward a fresh private measurement after checking
the handles, visit and sampler generation. The existing playback checks
still require a matching cut, anchor and curve. A saved curve alone
cannot satisfy those checks. Receipt evidence waits for readiness before
timing the render and checks it again before serialization.

The profile and batch verification now agree on the three sampled
frames of every clip, with the same five keys for M25-1159 and the same
constant key for M04-0830. M25-1256 uses the safety fallback. The three
120-frame files match the previously verified exports byte for byte.
The last profile markers preceded exit by 579, 229 and 397 ms for
M04-0830, M25-1159 and M25-1256 respectively.

The file loader returns the digest of its parsed XML, including newline
normalization. The in-memory path shares the parser. Normal forced HQ
exports keep the existing warning for a known unreadable frame. Evidence
runs reject that placeholder. The targeted test suites passed 496 console
cases and 254 Python cases. Both platform partitions covered 10,323 tests
across 946 classes. All 13 pipeline tests passed against the existing references.

### Keep the preparation deadline inside the analysis worker

A private clip open can consume the last part of the preparation budget.
The worker checks the same monotonic deadline again before applying the
receipt, starting the solve and running further probes and samples. A
started operation can still take time to return. No worker is detached.

When external dark subtraction is active, the GUI uses the live clip for
the main decision and skips private cache reuse. The dynamic sampler uses
a single decoder. It must match the loaded subtraction pixels and black
level on the active clip before a curve can land. A missing or busy
calibration fails the measurement. A synthetic regression changes the
retained sample and black level independently. The three field clips
do not establish external dark-frame performance.

The verifier now compares the grade against the sliders using the engine
mapping for exposure, contrast, pivot, temperature, nonlinear tint,
vibrance, shadows and highlights. Eleven inconsistent fingerprints
previously passed. The native suite passed 500 cases, Python passed 255,
and the pipeline replay passed 13. The GUI and batch matched again on
frames 0, 59 and 119 in each of the three 120-frame exports. All files
still match the prior verified outputs. The final profile markers
preceded exit by 541, 227 and 253 ms in clip order.

### Keep ordinary exports and calibration consistent

The daylight retry now receives the original preparation deadline. The
recovery pass checks it before reading the white balance model and again
before starting a linear measurement. An ordinary export retains the
existing policy for unreadable frames. A verification run still rejects
any placeholder. The forced HQ reconstruction checks remain in force.

When the GUI and an older receipt disagree, private analysis now copies
the active RAW correction switch, dark subtraction mode and external
filename. A missing file with subtraction switched off no longer prevents
dynamic sampling. An external calibration no longer changes which frame
the manual daytime solver selects. The GUI compares the actual subtraction
pixels and black level with the private decoder before accepting the grade.
If it cannot establish agreement, it skips that result. A newly captured
receipt can carry the SHA-256 of the loaded calibration. Batch checks that
value before rendering video or exporting CinemaDNG. An old receipt without
a digest cannot establish which earlier contents a pathname once held.
The substitution test uses synthetic calibration data. None of the three
field clips uses an external dark frame.

The verifier checks chroma smoothing, black level in tenths converted to
the integer sensor field, and white level on every decoded frame. Tests
cover both an unsampled substitution and one repeated on both sides of
the comparison. A second shutdown test starts shutdown with both workers
inside a job and verifies they receive cancellation before join. A blocked
operating system read can still delay return until the read completes.
The optional offline trainer writes one new private model at the explicit
output path. It never replaces an existing model or runs during playback.

The console suite passed 502 tests and the focused Python suite passed
256. Both CI partitions accounted for 10,325 tests in 946 classes. The
13 pipeline tests passed against unchanged references. At frames 0, 59
and 119 on all three clips the GUI and batch controls and decoded pixels
agreed. The 120-frame outputs were byte-identical to the private review
copies. The last profile markers preceded exit by 424, 256 and 261 ms
in clip order.

Visual inspection of the three export strips against the finished first
frames found the outdoor grass lighter, the climbing net and brick wall
brighter with less contrast, and the indoor floor and clothing visible in
the shadows. No sampled frame went blank. The strips show the encoded
output. Pixel checks tie the GUI export to the encoder input. This does
not measure monitor presentation or prove an artistic match.

### Match export at the cut and keep the transfer on unreadable frames

A paused frame at 59 previously selected a different grade than export.
For .MLV clips with missing aperture metadata and valid or forced Dual ISO,
the viewer now sends the original cut-in to the shared solver regardless
of capture hour. The choice precedes representative-frame scanning. An
empty anchor cannot trigger a second solve on a brighter frame. The cache
and lightweight session icon use the same cut-in. Only the private solve
sets the grade here. The existing representative-frame behavior of other
clips is separate work under LOOK-ASSIST-GUI-BATCH-ANCHOR-FRAME-1.

An unreadable placeholder still sets the decode failure flag. Ordinary
exports process the placeholder through the grade as before. Only diagnostic
verification bypasses that step and rejects the frame. Before this change
the new real-decoder regression failed on a known-bad frame under Alexa
Log-C. The test now verifies a uniform transfer floor near 6082 in RGB16.

The model reader checks time after open and size and before each subsequent
operation. Probe renderers carry the original deadline through allocation,
clone preparation and decoding. The private import checks each sampled
RAW read and dark-frame validation. A pipeline test expires the callback
during color preparation. There is still no interruption of an individual
OS call already in progress.

503 native tests, 256 Python tests and 15 pipeline tests passed with
unchanged references. The frame-59 toggle check ran and stabilized on
all three clips, with frame 0 recorded and all eleven controls unchanged.
The nine GUI and batch frame comparisons agreed on 110,714,688 RGB16
samples. The three 120-frame exports matched the private review files
byte for byte. Time from the last trace marker to exit was 252 ms for
M04-0830, 247 ms for M25-1159 and 232 ms for M25-1256.

### Keep the viewer and export together after edits

Changing Cut In with Look Assist on now updates the receipt for a
missing-aperture Dual ISO MLV, clears the old decision and schedules the
same baseline restore and solve as a profile change. Loading a receipt
does not schedule an extra solve. The as-shot marker on an imported
baseline resolves to the clip's temperature and tint before restoration.
The DNG writer clamps the local tag without overwriting the source crop.

The MLV scan and external calibration loader check cancellation before
each new read, including the gap between the generic and full MLVI
headers. The check follows the current analysis thread and its private
sampling workers. The synchronous system call already running can still
delay completion. Cancellation leaves all opened chunks available to
cleanup.

The Cut In wiring and single-DNG tests failed before the correction.
The new pipeline tests export a DNG from a clip with an oversized source
area and expire the scanner between the two headers. The new white
balance case covers 6000 K, 4300 K and an explicit manual choice.

505 console tests, 17 pipeline tests and 278 focused Python tests passed.
The four partition checks each accounted for all 10,325 Python tests.
In a separate instrumented GUI run, moving Cut In from 1 to 60 selected
frame 59 for all three clips. The displayed exposure and temperature
matched one-frame batch exports at that cut (295 and 6090 K, 0 and 6000 K,
400 and 4700 K). The middle clip fell back to its baseline. Removing the
cut restored frame 0 and the original controls. This establishes agreement,
not artistic quality at a different cut.

At the original cut the three 120-frame rerenders matched the private
review copies byte for byte. Nine comparisons covered 110,714,688 RGB16
samples. Last trace marker to process exit was 326 ms, 248 ms and 223 ms.

### Cut changes, camera white balance and file identity

A busy renderer could leave a new Cut In paired with an old grade.
The viewer now retires the previous request immediately and retries
after playback and rendering settle. It checks the clip, cut, user
edits and any original time limit on each retry. In an instrumented
GUI test I changed Cut In from 1 to 20 to 60 while simulating a busy
renderer for 2.25 seconds. All three clips landed on frame 59, matched
the one-frame batch exports in exposure and temperature, and returned
to frame 0 and the previous settings when I removed the cut.

A first batch solve on a missing-aperture Dual ISO MLV now resolves
the camera white balance before saving its baseline. With a 4300 K
camera setting the old batch path saved 6000 K. The tests cover a new
receipt, a saved baseline, a daylight preset and manual overrides.
The profile choices and the recovery model are unchanged.

Exporting one DNG no longer strips the extension from the open clip.
The reel tag uses a local copy of the basename up to 255 bytes.
Version 4 indexes cannot store camera curves. New opens skip creating
that index for clips with a CURV table. Existing indexes are untouched.
Private analysis checks for cancellation again when a read returns
and before it starts decompression. A running system read can still
take time to finish. Timing out no longer marks the frame as corrupt.
The verifier resolves relative source names from the batch working
directory and rejects ambiguous matches.

The ownership and label tests now catch an extra unguarded write and
spaced member calls. The pipeline tests reproduced a late read, loss of
the camera curve on reopening, the DNG path change and the incorrect
first white balance before the fixes. The corrected version passed
635 console cases, 22 pipeline cases and 279 focused Python tests.
All four partition checks accounted for 10,326 Python tests. The new
120-frame renders matched the private review copies byte for byte.
The nine frame comparisons covered 110,714,688 RGB16 samples. Times
from the last trace entry to process exit were 268, 231 and 240 ms.
These are processing measurements on Ultra Magnus. Interactive fleet
playback is a separate release check.

### First reads, Dynamic mode and Windows paths

Camera-folder discovery now checks for cancellation during enumeration,
before opening another file, after header and strip reads and before
unpacking. MotionCam also checks before and after container reads.
Failed opens release the file and decoder. A successful open transfers
the file to the clip for cleanup. A synchronous read already in progress
can still finish late.

The old DNG reader never consulted the deadline inside the header
parser. The MotionCam reader advanced into the next item when the
header exhausted the budget. The tests use a DNG exported from the
fixture and a temporary MotionCam file with a valid header. They check
that cancellation leaves the output pixels untouched or the stream
position at the header boundary. The DNG test retries the same frame.

The viewer now keeps a pending Cut In change when Dynamic is switched
off before the renderer is ready. It uses the current mode for the same
clip visit. Changing clips, disabling Look Assist or editing the grade
still invalidates the request. Playback retains its stricter mode check.

Windows relative paths now resolve against the recorded working
directory with Windows rules, including parent steps above the drive
root. The verifier still rejects the wrong folder and differing case.

Open follow-up CLIP-MAP-LEGACY-NO-CURVE-TABLE-1 covers older v4 maps
that omitted a camera curve before the new writer guard. This revision
does not rewrite those maps.

An instrumented GUI run on each review clip changed Cut In from 1 to
20 and 60, turned Dynamic off while the request was pending, held the
renderer busy for 2.25 seconds and released it. Each used frame 59 and
matched the static batch exposure and temperature. Removing the cut
restored frame 0. All three 120-frame exports again matched the private
review files byte for byte. The nine frame checks compared 110,714,688
RGB16 samples. Final trace to process exit took 260, 244 and 242 ms.

636 console cases, 23 pipeline cases and 280 focused Python tests passed.
Four partition checks each accounted for 10,327 Python tests.
