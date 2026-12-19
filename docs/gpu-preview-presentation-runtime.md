# GPU preview presentation runtime (evidence emitter and GPU digest)

Card GPU-PREVIEW-PRESENTATION-RUNTIME-1. It implements D1 and D2 of
[gpu-preview-matrix-producer.md](gpu-preview-matrix-producer.md): the app side that writes the evidence
`tools/repo_hygiene/gpu_preview_matrix.py` consumes. Default off. Ordinary playback and export do not
change: nothing below runs unless a GUI smoke run passes `--preview-evidence`.

## What the app writes

Each process writes one JSONL file in schema `mlvapp.preview-presentation-evidence.v1`
(`platform/qt/PreviewPresentationEvidence.{h,cpp}`). The file is reserved when the session opens. It is written whole only on
the run's success exit, after every verdict has passed and before the `DONE` line. Any failing exit leaves the file
empty, and the producer refuses it. The session is written whole to a temporary file beside the reservation first,
so a short write never leaves a prefix under the final name. The reservation is then opened with no sharing, so
nobody can replace it while it is checked: it must still be the same file and still empty. It is renamed off the
name through that handle, the session is moved to the name without replacing anything, and the old reservation is
deleted. If another writer puts a file at the name in between, that file is kept and the run ends with
`PREVIEW_EVIDENCE_RESERVATION_REPLACED`.

The clip is held from before its open (share-read-only), as a visual-capture run holds it. Before the loader opens
the clip, the run opens the `.MLV` and each chunk the loader will open (`SourcePreOpenGuard.h`), so no writer can
change a byte between the loader's first read and the open guard. The open guard is taken only over files that
pre-open guard covers. The run checks that open guard
twice, the same way the visual-capture path does (`held()` and `unchanged()`): right after the open, and again
before the file is written. A guard that could not be taken ends the run with `SOURCE_NOT_HELD`, files that moved
since the open with `SOURCE_CHANGED`, and a build whose guard excludes no writer (not Windows) with
`SOURCE_GUARD_UNAVAILABLE`.

The smoke opens its clip more than once (the import, then the editor's own open), so the files held from before
the open stay held until every one of those opens is done. An open guard not taken under that hold (any later
open) ends the run with `SOURCE_NOT_HELD`. The session also keeps the clip object and lifecycle generation it
registered as A. If another clip is open at the end (one dropped on the window during the run, for example), the
run ends with `PREVIEW_EVIDENCE_CLIP_REPLACED` and nothing is written.

At the end, the backend-info read names the loaded recon DLL. Once it holds the backend mutex it also runs the
queued releases, which every acquisition must do, and a driver call there can take any time. So the read runs on
its own thread, and the run waits at most 500 ms for its answer. No answer by then ends the run with
`PREVIEW_EVIDENCE_BACKEND_INFO_OVERRUN`, and nothing is written. The 500 ms count from before the thread is
created, and the thread stamps the time of its answer. An answer stamped after the bound is an overrun too, even
when the waiting thread is scheduled late and finds the answer ready.

The wait reads only the steady clock. It polls the thread's answer flag and sleeps short relative spans, never
past the deadline, so a wall clock set back during the wait does not stretch it. (A `std::future` wait did: the
MinGW runtime turns its deadline into a wall-clock one.) An answer counts only when it is visible when the wait
ends and the thread's own stamp, taken when its read returned and before it published, is within the bound.
`tests/console/preview_evidence_answer_wait_sweep.cpp` sweeps this with a fake clock.

The evidence file must be its own destination. A path equal to the screenshot, window screenshot, input,
receipt or stress-switch input, or one inside the contact-sheet, seek or visual-capture directory, is refused
with `OUTPUT_PATH_SHARED` before anything is reserved. So is a folder on the way to any of those paths, because
the writer would create it as a file. So is a name the loader opens as a part of the input or stress-switch input:
the input's name with its last two characters replaced by two digits. The rule is
`preview_evidence::destinationRefusal` in `platform/qt/PreviewEvidenceDestination.h`.
`tests/console/preview_evidence_destination_oracle.cpp` checks it against an exact oracle. The GUI smoke runner
also refuses an evidence path that is a folder on the way to one of its own outputs.

- **Session record.** Every value is derived inside the process. None comes from an argument.
  - `source` comes from the clean `MLVAPP_BUILDSTAMP_v1` stamp. A dirty or unknown stamp is written as it
    is.
  - `exe_sha256` hashes the running exe.
  - `dll_sha256` hashes the module the recon backend actually loaded (its resolved path, read at the end).
    No loaded backend leaves it empty.
  - `host` comes from the machine name (`bachelor` or `ultra-magnus`, otherwise the name itself).
  - `requested_scale` is `playbackScaleFactorPolicyDecision()`, taken when the phase starts, after the clip
    opens. `loop` is false.
  - `clips.A` is the token of the opened clip's own in-memory MLVI. It is computed the way the producer
    computes it, and it must equal the token read from the path before the open. Otherwise the run ends with
    `CLIP_CHANGED_DURING_OPEN`.

  The producer refuses any value that is not clean.
- **`clip_open`.** It is written when the clip is loaded. It records the first render request serial the
  clip can receive. A presentation keeps the token of the clip loaded when it was *requested*. A stale
  frame shown after a switch therefore carries the old clip, and the producer refuses it as `CROSS_CLIP`.
- **`phase`.** The measured Play is recorded as `--preview-evidence-phase` (`cold` or `no-readback`). The
  phase opens when the measured clock starts, after the Play has started. Presentations before it (open, settle
  and the Play's start-up) and after its window belong to no phase and are not taken. A paint made while the
  phase is closed proves nothing. If its presentation's facts were taken, it joins them with basis `unavailable`
  and the failure `painted_before_window` or `painted_after_window`, and the producer refuses it. This covers a
  capture paint committed after the window, whose readback was not counted.
- **`present`.** It joins two halves of one serial. The two arrive in either order:
  - the facts from `MainWindow::recordPresentedFrame`, which `finishPresentedFrame` calls: serial, original frame
    (the VIDF frame number, `getMlvFrameNumber`, never the timeline index), clip, requested and actual
    scale, and backend, route and reason through `preview_evidence::classifyPresentation`;
  - the paint: the serial `GpuDisplayWindow::paintGL` actually promoted, plus the digest of what it drew.
    A paint inside a capture (`grabPresentedFramebufferIfActive`) is held. It counts only after the
    capture's swap puts that serial on screen. A failed capture drops it.

  A serial whose paint never comes is still written. Its `painted_serial` is the serial painted instead,
  or null at the end. The producer refuses it as `MISSED_PRESENT`. A paint without facts is never written.
- **`end`.** It carries the cumulative counters. A session without it is refused as truncated. If a loop
  ever happens, a `loop` record is written and the whole session is refused.

Backend, route and reason:

| Route | backend | reason |
|---|---|---|
| texture, no readback | `cuda` (`gl-compute` under GL compute, never claimed as cuda) | empty, or `DECLARED_CLAMP` when the actual scale differs |
| CUDA recon read back for the host presenter | `cuda` | empty, or `undeclared_scale_change` (refused) |
| CPU | `cpu-fallback` | the fallback's own reason. An empty reason stays empty and is refused as a silent fallback. |

Readback scope:

- `processing_readbacks` counts presented frames on the readback route. It also counts every frame download at
  the site that makes it: output validation, reuse verification, the reuse-miss dump and the validation's recon
  replay.
- `capture_readbacks` counts each GL-window framebuffer read and each PrintWindow capture.
- Both counters run only while the phase's intake is open. Nothing after the measured window is counted, and no
  paint is waited for at the end.
- The 32-byte digest transfer is neither. No downloaded frame is ever counted as no-readback.

## The digest (`gpu_presented_digest`, definition `mlvapp.presented-digest.v1`)

After the frame is drawn on screen, `GpuDisplayWindow::paintGL` draws it a second time
(`platform/qt/GpuPresentedFrameDigest.{h,cpp}`):

- with the same program, uniforms, texture and LUTs;
- into an RGBA8 target of exactly the clip's display size (`mainWindowGpuTexturePresentDisplaySize`: RAWI times
  the `getMlvAspectRatio` stretch), set when the phase starts. This holds on every route. The host-image route
  hands the window the scene (letterbox) size, which only sets the fit, never the digest size;
- with no letterbox, look label or control bar, which are drawn only on screen.

Two GLSL 4.30 compute passes then hash the target:

```
row_i  = SHA-256( R,G,B,0xFF for each pixel of image row i, left to right )     i = 0 is the top row
digest = SHA-256( be32(width) || be32(height) || row_0 || ... || row_{h-1} )
```

Only the 32-byte digest is mapped back. If the context has no compute shaders, or the screen draw itself raised
a GL error (`gpu_digest_screen_draw_gl_error_0x<code>`), or the target or digest fails, the present is written
with basis `unavailable` and the failure. The producer refuses it. No
window, raw texture, synthetic or tail image is ever substituted.
`preview_evidence::referencePresentedDigest` is the CPU reference. The Python test re-implements it
independently.

**Self-check on the venue.** In a `cold` session, the first digested paint also reads its target back one
time. The paint then compares the GPU digest with the CPU reference over those pixels. That read is counted
as a capture readback inside `cold`. It never runs in a `no-readback` session. If the digests differ, or the
read fails, every later digest of the session is written as `unavailable` with
`gpu_digest_self_check_<detail>`, and the producer refuses the session. The session-end log line
`preview_evidence.session_end ... digest_self_check=match|mismatch|not_run` reports the outcome.

The digest exists only on the GL window presenter (`MLVAPP_EXPERIMENTAL_GL_WINDOW_VIEWPORT=1`). That is
the presenter the CUDA venue legs use. Every other presenter writes `unavailable`.

## Invocation (on a booked venue only)

Never on the hub VM. The app's `hubHostPlaybackRefused()` and the runner's HUB-VM guard refuse there. The
supported route is `tools/profiling/run-release-gui-smoke.ps1` with its existing `-AdditionalArgs`
pass-through and the CUDA environment of the venue job:

    -ScaleFactor <1|2|4|8> -DropFrameMode off -Zebras off -AdditionalArgs @('--preview-evidence', '<PRIVATE_DIR>\<phase>-s<scale>.jsonl', '--preview-evidence-phase', '<cold|no-readback>')

The runner's pass-through gate (`tools/profiling/gui-smoke-length-gate.ps1`) classifies both options
`allow`: they record the measured Play and never change what is played or for how long.

The app refuses a session (exit 2, before anything is presented) in these cases:

- the phase is not `cold` or `no-readback`;
- the run uses the clip lifecycle stress, or is launch-only. A looping run never gets this far: `main.cpp`
  refuses `--loop` for every smoke run;
- zebras are not explicitly off. A host-rendered frame bakes them in.
- the phase is `no-readback` while the output validation (`MLVAPP_GPU_PLAYBACK_RECON_VALIDATE_OUTPUT`) is on.
  That validation downloads texture-route frames. In a `cold` session each download is counted where it happens.
- the clip has no MLVI block;
- the evidence file already exists.

Keep the GL window's default paint-per-submit. Without it, a coalesced paint leaves a serial unpainted, and the
producer refuses the session.

The evidence file must be new: an existing file is refused. It and the producer's output stay in the venue's
private evidence directory. They are never uploaded or committed. Feed them to the producer exactly as
[gpu-preview-matrix-producer.md](gpu-preview-matrix-producer.md) describes. The producer runs the protected
content check and requires the committed per-clip owner record (M16-1243 and M16-1456 only) before it opens a
clip.

## Tests

`tools/repo_hygiene/test_preview_presentation_runtime.py` (`py -3 -B -m unittest
tools.repo_hygiene.test_preview_presentation_runtime`) feeds the producer the sessions under
`tests/fixtures/preview_evidence/`. Those sessions are written by `tests/console/preview_evidence_fixture.pro`,
which links the app's writer unchanged.

- **Good set.** All 24 rows are proven and pass the deployed `check_preview`.
- **Failure scenarios.** Each one costs its cell or its session with the expected code: stale or missing
  paint, failed GPU digest, off-aspect size, processing or capture readback in no-readback, silent CPU
  fallback, GL compute claimed as CUDA, stale cross-clip frame, loop, truncation, unapproved clip,
  unverified footage, and a paint before or after the measured window.
- **Publishing.** With the fixture, `--publish-check` runs the writer's real `end()` and `abandon()`. A whole
  session is published; a short write and an abandoned session leave only the empty reservation.
- **Fixture drift.** With `MLVAPP_PREVIEW_EVIDENCE_FIXTURE` set to a built fixture, the test regenerates
  every session and requires byte-identical output. Regenerate after a writer change with `--regenerate`.

## Not yet in this card (successors)

- **D3.** The in-process driver for warm, seek, pause and A-B-A in one process, through real
  presentation. Today a process records only its measured Play as `cold` or `no-readback`.
- **D4.** Committed venue legs or generator forwarding for the 8 sessions per venue and both clips (s8,
  CUDA seek, M16-1456).
- **Collection.** Independent UNAPPROVED baselines on Bachelor and Ultra-Magnus, one after the other. A human
  approves before any reference is promoted. This card authors no pin, no reference and no golden.
