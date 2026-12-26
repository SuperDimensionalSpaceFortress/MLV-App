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

- **Clip token.** The first 16 hex characters of sha256 over `mlvapp.preview-clip.v2\0` followed by
  one line `<length>:<sha256>\n` per part, in order, where length and sha256 are those of the
  whole part file. It binds the whole verified content, so a copy that shares only the header
  (another continuation) has another token. The emitter computes it from the bytes it opened.
- **Display size.** `mainWindowGpuTexturePresentDisplaySize(RAWI.xRes, RAWI.yRes, stretch)`. The
  stretch is the display stretch (`downScale=false`) of the combo indices that
  `rawAspectStretchSelectionForRatio(getMlvAspectRatio())` picks. The 1/3 vertical setting is shown
  as horizontal x3 with vertical 1. A clip without RAWC is unstretched.

The producer does three things before it reads a clip header:

1. It checks every part through the protected content check
   (`tools/gates/verify_consented_footage.py` `verify`).
2. It reads part 0 once, hashing it and keeping its leading bytes. That length and sha256 must
   equal the frozen table's, so the header comes from the consented bytes.
3. It requires a committed, per-clip owner record for the venue in
   `tools/profiling/dual-venue/venue-clip-consent.json`, read at HEAD with every `GIT_*` selector
   removed. The `ownerLine` must be exactly `CLIP <venue>: <clip>` for this venue and clip.

Only M16-1243 and M16-1456 are accepted. The blanket record is deliberately not used.

**Freshness.** `challenge` runs after `binding.json` exists and before the session is launched.
It creates `<session>.challenge.json` once, with an exclusive create. The file holds a random
nonce and the sha256 of the exact `request.json` and `binding.json` bytes it was issued for.
`challenge` refuses once `result.json` or the session's evidence file exists. It writes and
syncs the challenge under a private staging name, checks both again, and only then gives it its
name with one atomic rename that never replaces an existing challenge and never makes a second
name of the file (OWNER-FOOTAGE-NO-HARDLINK-1). On Windows the rename itself refuses an existing
name; elsewhere the name is first claimed with an exclusive create, and the staging file is
renamed over that claim. A failed write never leaves a challenge, and any failure after the claim
exists (the close of the claim, the rename, a late result) withdraws it, so a retry starts clean.
A withdrawal that itself fails is refused as `CLAIM_NOT_WITHDRAWN` and names the file still there;
it is never swallowed. Whether `result.json`, the session's evidence or the challenge name exists is
read by `lstat`: only a missing name is absence, and any other error (`EIO`, `EACCES`) is refused as
`FRESHNESS_UNREADABLE`, before the stage is written and again after the publish (which withdraws the
challenge). A staging file left by a crash is an unknown evidence entry, which
`assemble` refuses. An issue never removes a staging file it did not make, because it may belong
to an issue that is running: it refuses `STAGING_LEFTOVER` and names the file, and the operator
removes it when no issue is running. The name is marked as this issuer's before it can appear,
so an interrupt at any point withdraws it, and a withdrawal removes only a file holding this
issuer's own bytes from the evidence directory it proved (a moved directory is
`CLAIM_NOT_WITHDRAWN`). The challenge also binds the request directory by its file identity
(device and file number, as a hash, never a path), so a copy challenged under another state root
with byte-identical request files does not verify, and two directories that differ only in case
are two requests.

`request.json` must be a scanner request: `attempt` is 1, 2 or 3, and `cases` is a list of
distinct `mesh`, `export` and `preview` that includes `preview`. Anything else is refused as
`WRONG_REQUEST`, by both `challenge` and `assemble`.

The session echoes the nonce. Its `end` line must close with `,"stream_sha256":"<64 hex>"}`.
That value is sha256 over `mlvapp.preview-stream.v1\0`, the nonce, `\0`, and every byte of the
file up to that closing, so the end line's own counters are covered. A stream recorded for
another request, attempt or binding does not verify. This is freshness and integrity, not a
signature: the trust boundary is the booked venue.

**Frames.** Every frame, seek target and pause frame must be below the clip's frame count: the
sum of `videoFrameCount` over the consented parts, read from the verified bytes.

The row's `display_hash` is sha256 over the ordered `trace digest` pairs, so it binds every
presented frame of the row. `trace` entries are `<clip token>:<frame>`. For aba, the row size is
clip A's. Each presentation is still checked against its own clip's size. `readbacks` counts the
phase's processing readbacks. `capture_readbacks` is reported separately.

## Evidence schema `mlvapp.preview-presentation-evidence.v1`

There is one file per app process. Names are a closed set: `main-s<scale>.jsonl` for the process
that runs cold, warm, seek, pause and aba, and `noreadback-s<scale>.jsonl` for the separate
no-readback process, each optionally with `-<n>` before `.jsonl` for a further attempt. The name's
scale must equal `requested_scale`. The evidence directory holds only these files and their
`.challenge.json` files, spelled exactly in lower case. Any other entry (another case or
extension, a stray file, a directory, a challenge that is not a plain file) is refused and
claims every cell. A challenge whose session left no file is `ORPHAN_CHALLENGE` and claims that
session's cells. Cold, warm, seek, pause and aba of one scale must come from one main file
(`SPLIT_PROCESS` otherwise). No two files may report the same pid. One digest may show only one
frame identity across all files of the venue. A seek must follow at least one presentation.
Every `readback`-route presentation must be counted in its phase's processing readbacks
(`READBACK_UNCOUNTED`). It holds one JSON object per line,
separated by LF, ending with LF. Blank lines and repeated keys are refused. Line 1 is the session
record, with exactly these keys:

    {"schema":"mlvapp.preview-presentation-evidence.v1","kind":"session","source":<40-hex>,
     "exe_sha256":<64-hex>,"dll_sha256":<64-hex>,"host":"bachelor|ultra-magnus","pid":<int >= 1>,
     "requested_scale":1|2|4|8,"loop":false,"clips":{"A":<token>,"B":<token>},"nonce":<32-hex>}

`clips` must be exactly the A and B clips given on the command line. Each later line has a
strictly increasing integer `seq` and one of these kinds. Integers are JSON integers, never
booleans or floats, and NaN and Infinity are refused.

| kind | fields |
|---|---|
| `clip_open` | `token`. Exactly one before the first phase, and it opens clip A. |
| `phase` | `phase` (a mode), `processing_readbacks`, `capture_readbacks` (cumulative, never decreasing) |
| `present` | `serial`, `painted_serial`, `clip`, `frame`, `requested_scale`, `actual_scale`, `backend` (`cuda` or `cpu-fallback`), `route` (`texture_no_readback`, `readback` or `cpu`), `reason`, `digest` {`basis`, `sha256`, `width`, `height`} |
| `seek` | `target_frame`, `request_serial` (equal to the last presented serial) |
| `pause` | `frame` |
| `end` | the last line only: `processing_readbacks`, `capture_readbacks`, `stream_sha256` |
| `loop` | never valid: the session is refused |

Allowed inside a phase:

- cold, warm and no-readback: `present` only;
- seek: `seek` and `present`;
- pause: `present` and `pause`;
- aba: `present` and `clip_open`.

The `reason` key is required. A CUDA reason is `""` or `DECLARED_CLAMP`. A `cpu-fallback` reason
is an upper-case code such as `CUDA_UNAVAILABLE`. Every presentation is validated, including a
pause's playing lead-in, which does not enter the row.

Two digest bases are accepted, each only on its own route:

- `gpu_presented_digest`, on the `texture_no_readback` route: the presentation output for that
  serial, digested on the GPU at display size. Only the 32-byte digest leaves the device.
- `presented_video_pixels`, on the `readback` and `cpu` routes: the host image the presenter
  drew for that serial, at display size, with no extra readback.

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
  readbacks and zero capture readbacks. At 8x, the declared 8x→1x clamp. It is its own process
  (`SHARED_PROCESS` otherwise): a `noreadback-s<n>` file holds only this phase, its process-wide
  counters are zero at the phase start, and no other session reports its pid. A `main-s<n>` file
  never holds this phase.

Rules for every row:

- **Backend and route.** One backend, and its routes must agree with it. A `cpu-fallback` row
  needs its own reason.
- **Scale.** The actual scale equals the requested scale. The one exception is the CUDA clamp to
  1x at 8x, or in seek or pause, with reason `DECLARED_CLAMP`. On the texture route that clamp is
  required: it cannot present 8x, a sought frame or a paused frame at a reduced scale.
- **Paint.** `painted_serial == serial`, and serials strictly increase.
- **Clip.** The presented clip is the loaded clip.
- **Digest.** The digest is 64 lowercase hex and not all zero, at the aspect-rule size. Two
  different frame identities in one process may not share a digest (an unchanged tail image).
- **Provenance.** The session's source, exe and dll are the request's `binding.json`, whose exe,
  dll, archive and both manifest digests must all be 64 hex. The host is the request's host. The
  nonce and stream digest verify. A cell claimed twice is refused, not chosen, even when one copy
  is invalid.

## Invocation (on the venue, after `gpu_evidence.py --bind`)

Before launching each session:

    py -3 -B tools/repo_hygiene/gpu_preview_matrix.py challenge --request <REQUEST_DIR> --evidence <SESSION_DIR> --session main-s2.jsonl

After the sessions:

    py -3 -B tools/repo_hygiene/gpu_preview_matrix.py assemble --request <REQUEST_DIR> --evidence <SESSION_DIR> --clip "A=M16-1243=<part0>|<part1>..." --clip "B=M16-1456=<part0>..." --out <PRIVATE_DIR>\preview-matrix.json

Exit codes:

- 0: all 24 rows proven, and `status` is `measured`.
- 1: partial or refused. The output lists every refusal by scale, mode and code. An earlier
  output is removed before anything is read. A run that cannot remove it stops with
  `OUTPUT_LOCKED`. A refusal before assembly writes `status: refused` with no rows. A session file
  that cannot be parsed is one refusal, and its cells are still counted as claims. A file that
  cannot be read, is a link or a second name, has any line that is not one strict JSON object
  (a repeated key, a torn line), or has no readable scale claims every cell. A damaged file
  therefore voids the venue's matrix until it is moved out of the evidence directory.
- Only one `assemble` runs per output at a time. A second one refuses `OUTPUT_LOCKED` and touches
  nothing. The lock is an OS lock on `<output>.lock` beside the output, the same file for every
  process whatever its environment. It ends with its process, even on a crash. Held open, it
  also pins the output directory on Windows. The directory's identity is checked again before
  the old output is removed and before the publish (`OUTPUT_MOVED`). The evidence directory is
  fingerprinted (identity, and name, size, modification time and file number of every entry)
  before the first read, again before the publish and again after it; a difference is refused as
  `EVIDENCE_CHANGED`, and an output already published is withdrawn. The input census (the files
  the output may not replace) is listed again under the lock. A protected request or evidence
  directory is not listed or stat'ed for its children before it is refused.
- 2: usage error.

The consent registry is always read from the producer's own checkout. There is no repository
option. The output never contains a path, and refusals never echo file names or free text. The
worker copies `preview` into `result.json` (step 4). It reports `partial` with `running: false`
when any row is refused.

The producer refuses an evidence or request directory, or an output, under any `approved`
directory, given or resolved. It also refuses an output that:

- is named `preview-reference.json`, or has a leaf name that is not plain (a trailing dot or
  space, a stream or drive separator, a device name such as `NUL`);
- is a link;
- is the same file as an input, or sits inside an input directory. This is compared by file
  identity (device and file number), not by spelling, so a Windows alias or a hard link of an
  input is refused. The inputs include the implicit ones: `request.json`, `binding.json`, the
  consent registry, everything under the producer checkout's `tools/` and `.git`, and the git
  dir and common dir git names for it (a linked worktree's real state).

Every file it reads (request, binding, challenge, evidence, the consent registry's working copy)
must be a plain file with no second name, opened through a handle proven to be that same file.
Clip parts are checked the same way, except that a second name is allowed. They are held open
while the protected content check reads them by name, and each name must still be the held file
afterwards.

It writes through a fresh, exclusively created staging file in the resolved output directory,
then one replace.

## Operator sequence

Do not run playback on the hub VM.

1. Build and bind as in gpu-evidence steps 1 and 2.
2. On each venue in turn, with the venue booked through the normal chain runner, run per scale
   one main process (cold, warm, seek, pause and aba with clips A and B) and one no-readback
   process. This gives 8 JSONL files. Issue each one's challenge just before its launch.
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
