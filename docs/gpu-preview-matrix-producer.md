# GPU preview matrix producer

Card GPU-PREVIEW-MATRIX-PRODUCER-1. Module `tools/repo_hygiene/gpu_preview_matrix.py`, tests
`tools/repo_hygiene/test_gpu_preview_matrix.py`.

The pinned GPU evidence scanner (`tools/factory/gpu_evidence.py` `check_preview`, step 4 of
`tools/factory/gpu-evidence.md`, deployed version `a808d558`) wants 24 preview rows per venue:
requested scale 1, 2, 4 and 8, times mode cold, warm, seek, pause, aba and no-readback. This
producer builds those rows from per-presentation evidence written by an opt-in production playback
session. It proves every row from the presentation records, or it refuses the row. It never measures,
never approves and never writes a reference.

## What a row binds

Every presentation record carries:

- the presented serial, and the serial its paint recorded;
- the original frame number;
- the pseudonymous clip token;
- the requested and actual scale;
- the backend, the route and the fallback or clamp reason;
- a digest of the displayed video pixels at display size.

A phase record carries the scoped processing and capture readback counters.

The producer recomputes two values on the venue, independently of the app:

- **Clip token.** The first 16 hex characters of sha256 over `mlvapp.preview-clip.v1\0` followed by
  the clip's MLVI header block.
- **Display size.** `mainWindowGpuTexturePresentDisplaySize(RAWI.xRes, RAWI.yRes, stretch)`. The
  stretch is `rawAspectStretchSelectionForRatio(getMlvAspectRatio())`. A clip without RAWC is unstretched.

Before it opens a clip, the producer:

1. checks every part through the protected content check
   (`tools/gates/verify_consented_footage.py` `verify`);
2. requires a committed, per-clip owner record for the venue in
   `tools/profiling/dual-venue/venue-clip-consent.json`, read at HEAD.

Only M16-1243 and M16-1456 are accepted. The blanket record is deliberately not used.

The row's `display_hash` is sha256 over the ordered `trace digest` pairs, so it binds every
presented frame of the row. `trace` entries are `<clip token>:<frame>`. For aba, the row size is
clip A's. Each presentation is still checked against its own clip's size. `readbacks` counts the
phase's processing readbacks. `capture_readbacks` is reported separately.

## Evidence schema `mlvapp.preview-presentation-evidence.v1`

There is one JSONL file per app process. Line 1 is the session record:

    {"schema":"mlvapp.preview-presentation-evidence.v1","kind":"session","source":<40-hex>,
     "exe_sha256":<64-hex>,"dll_sha256":<64-hex>,"host":"bachelor|ultra-magnus","pid":<int>,
     "requested_scale":1|2|4|8,"loop":false,"clips":{"A":<token>,"B":<token>}}

Each later line has a strictly increasing `seq` and one of these kinds:

| kind | fields |
|---|---|
| `clip_open` | `token` (must be a declared clip) |
| `phase` | `phase` (a mode), `processing_readbacks`, `capture_readbacks` (cumulative) |
| `present` | `serial`, `painted_serial`, `clip`, `frame`, `requested_scale`, `actual_scale`, `backend` (`cuda` or `cpu-fallback`), `route` (`texture_no_readback`, `readback` or `cpu`), `reason`, `digest` {`basis`, `sha256`, `width`, `height`} |
| `seek` | `target_frame`, `request_serial` (the last serial before the request) |
| `pause` | `frame` |
| `end` | `processing_readbacks`, `capture_readbacks` (cumulative; closes the last phase) |
| `loop` | never valid: the session is refused |

Two digest bases are accepted:

- `gpu_presented_digest`: the presentation output for that serial, digested on the GPU at display
  size. Only the 32-byte digest leaves the device.
- `presented_video_pixels`: the host image the presenter drew for that serial, at display size,
  with no extra readback.

## Mode rules (all refuse)

- **cold**: the first phase of its process. No seek and no clip switch.
- **warm**: in the same process after cold. It presents cold's frames again in the same order
  with the same digests, without looping.
- **seek**: one or more seeks. Each seek is followed by exactly one presentation of its target,
  with a serial after the request.
- **pause**: exactly one pause. The last playing frame is the pause frame. Every paused
  presentation shows it. The row is made of the paused presentations.
- **aba**: exactly two clip switches A→B→A, with one presentation per segment. The return
  shows the same frame of clip A with A's first digest.
- **no-readback**: CUDA on the `texture_no_readback` route with a GPU digest. Zero processing
  readbacks and zero capture readbacks. At 8x, the declared 8x→1x clamp.

Rules for every row:

- **Backend and route.** One backend, and its routes must agree with it. A `cpu-fallback` row
  needs its own reason.
- **Scale.** The actual scale equals the requested scale. The one exception is the CUDA clamp to
  1x at 8x, or in seek or pause, with reason `DECLARED_CLAMP`.
- **Paint.** `painted_serial == serial`, and serials strictly increase.
- **Clip.** The presented clip is the loaded clip.
- **Digest.** The digest is 64 lowercase hex and not all zero, at the aspect-rule size. Two
  different frame identities in one process may not share a digest (an unchanged tail image).
- **Provenance.** The session's source, exe and dll are the request's `binding.json`. The host
  is the request's host. A cell seen twice is refused, not chosen.
- **Types.** Scales, serials, digest sizes, seek targets and frames are JSON integers. A boolean
  or a float such as `21.0` is refused. A frame is a uint32 VIDF number, so the runtime's `-1`
  sentinel is refused. A JSON object that repeats a key is refused, in the evidence and in
  `binding.json` and `request.json`. Blank exe or dll values are unbound.
- **Every presentation in the phase.** The pause row's playing lead-in is held to the same
  backend, route, scale and digest rules as the row itself. A seek's `request_serial` is the
  last serial presented before it. The processing readback count of a phase is at least the
  number of its readback-route presentations.
- **No path out.** A reason is the runtime's own words, never a path. Path-like text in a
  refusal is redacted before it is written.
- **Partial output.** A session file that does not load (truncated or malformed) is one refusal
  in the partial matrix. The matrix is still written, with `running: false`.
- **Clip facts.** The clip header is read from part 0 through one handle that also re-proves
  that part's consented length and sha256, never from a second open of the file name.
- **Consent line.** The owner line is exactly `CLIP <venue>: <clip id>`, or the same line with
  the hyphens removed from the venue name.

## Invocation (on the venue, after `gpu_evidence.py --bind`)

    py -3 -B tools/repo_hygiene/gpu_preview_matrix.py --request <REQUEST_DIR> --evidence <SESSION_DIR> --clip "A=M16-1243=<part0>|<part1>..." --clip "B=M16-1456=<part0>..." --out <PRIVATE_DIR>\preview-matrix.json

Exit codes:

- 0: all 24 rows proven, and `status` is `measured`.
- 1: partial or refused. The output lists every refusal by scale, mode and code.
- 2: usage error.

The output never contains a path. The worker copies `preview` into `result.json` (step 4). It
reports `partial` with `running: false` when any row is refused. The producer refuses an output
under any `approved` directory, or one named `preview-reference.json`.

## Operator sequence

Do not run playback on the hub VM.

1. Build and bind as in gpu-evidence steps 1 and 2.
2. On each venue in turn, with the venue booked through the normal chain runner, run per scale
   one main process (cold, warm, seek, pause and aba with clips A and B) and one no-readback
   process. This gives 8 JSONL files.
3. Run the producer above and keep its output private.
4. An independent reviewer approves `approved/HOST/preview-reference.json`, and a human approves
   the golden. Only then may a new pinned candidate run start. The producer has no part in that
   step.

## Not in this producer (filed to the hub as dependencies)

- **D1.** An app emitter for this schema behind an opt-in flag, on the production presentation
  path (MP1, MP8).
- **D2.** A GPU presented-frame digest at display size that transfers only the digest, and
  scoped processing and capture readback counters (MP2, MP3).
- **D3.** A scripted in-process driver: warm re-presentation without looping, and A-B-A with real
  clip switches (MP4, MP7).
- **D4.** Committed venue legs or job forwarding for the 8 sessions per venue: s8, CUDA seek and
  M16-1456 (MP5, MP9, clip).
