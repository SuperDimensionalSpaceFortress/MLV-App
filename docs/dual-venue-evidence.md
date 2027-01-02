# Dual-Venue Evidence

How the fleet gets hardware evidence from **both** test machines -- Bachelor (the laptop) and
Ultra-Magnus ("UM", the 4090 tower) -- in one framework, without ever treating them as one machine.
The venues do **not** run at the same time: each works through its own queue at its own pace and files
its own receipt. This page is the methodology for people; the code is under
`tools/profiling/dual-venue/`.

## The seven principles (each is a refusal the code enforces and a test pins)

| | Principle | Where it is enforced |
|---|---|---|
| P1 | **Independent venues, shared subject.** A leg is defined once; "paired" means the same *subject digest*, never the same moment. No cross-venue timing is ever a verdict. | `subject.digest` in every receipt |
| P2 | **No merged verdict.** Each receipt is judged against its own venue. A reconciler shows the two side by side and a *diagnostic* delta only when both are complete. | `Get-VenueEvidence.ps1` (DUAL-VENUE-RECONCILE-1) |
| P3 | **Venue role is data.** `venues.json` gives each venue a role per card (`acceptance` / `supplementary`); nothing relabels a receipt afterwards. | `venues.json` + `Get-DvVenueRole` |
| P4 | **Typed terminals, zero partial credit.** The outcome is one of `PASS FAIL VENUE_UNHEALTHY VENUE_NOT_QUIESCENT VENUE_HOST_MISMATCH DEVICE_UNAVAILABLE UNRESOLVED RETRACTED INVALID VENUE_TOOLING SCALE_NOT_HONOURED`. Only PASS/FAIL carry signal, and a PASS/FAIL without the receipt oracle's verdict, and the admission it was admitted on, is `INVALID` (rounds 2-3). Exit code, silence or output size are never completion evidence. | `Write-DvReceipt` rejects any other value and any proofless PASS/FAIL |
| P5 | **Health before timing.** A bounded probe (pwsh cold start, write+hash of a fixed 4 MiB buffer, free disk, commit charge, console session lock state) precedes every leg; unhealthy means the leg is **not submitted**. | `Invoke-VenueLeg.ps1` step 4 |
| P6 | **One source of truth for the venue.** The declared `-Venue` must agree with `Get-AttrCudaMeasurementVenue` on the host that runs the job, else `VENUE_HOST_MISMATCH`. | probe check + in-job guard (exit 29) |
| P7 | **Safety unchanged.** A leg names a consented clip id and runs only on a venue the owner consented it for; every share write goes through `tools/profiling/um-run.ps1` (NA-7). | `Get-DvClipAdmission` + `Submit-VenueJob` |

## Long clips only (round 2; `docs/playback-clip-length-rule.md`)

Every leg here **plays the app** (speed, LOOK / contact sheet, on cuda and cpu), so the owner's rule applies to
all of them: at least 20 s of distinct source frames of real footage, never a loop, a replay or a short clip.
The runner does not re-implement that rule; it routes every playing leg through master's evidence launchers and
receipt oracle and refuses to believe a receipt that does not carry the oracle's proof.

* **A leg is addressed by a consented clip id, never a path** (`clipId: "M16-1243"`; the leg-spec schema pins the
  id shape, and `clipPath` is not a property). The runner passes the id to the generator, which resolves it
  through `tools/gates/resolve_consented_clip.py`; no path appears in a leg, a receipt or a refusal.
* **Fixtures are not legs.** `tiny_dual_iso` (2 frames) and `large_dual_iso` (16 frames) can never satisfy 20 s.
  A leg that names one is refused up front, typed `FIXTURE_REFUSED_CLIP_TOO_SHORT` (the verdict of
  `gui-smoke-length-gate.ps1`, the same gate that refuses a short clip anywhere else), before anything is
  generated or submitted -- not even the health probe. The two fixture legs of round 1 are gone.
* **The play window is the spec's `playSeconds`** (default 25, floor 20; under 20 is `PLAY_WINDOW_TOO_SHORT`).
  The generator refuses a window the clip cannot cover.
* **Per-venue consent, read only as committed.** `tools/profiling/dual-venue/venue-clip-consent.json` is a tracked,
  **owner-written** file. Each record is exactly `venue`, `clipId`, `ownerLine` (the owner's exact typed line,
  `CLIP <venue>: <clip id>`, which contains no path), `ownerLineSha256` (the sha256 of that line), `recordedUtc` and
  `recordedBy: "owner"`; the line must name the record's own venue and clip id and hash to `ownerLineSha256`, so a bare hex
  string is not the owner's words. **One alias:** the line may spell the venue as the venue table's name (`CLIP ultra-magnus: M16-1243`)
  or as that same name with every hyphen removed (`CLIP ultramagnus: M16-1243`, which is how the owner typed it). The match is
  case-sensitive and exact -- `UltraMagnus`, `ultra_magnus`, extra whitespace, a path suffix or another venue's name are all refused --
  the record's `venue` field stays the table name, and `ownerLine` is stored verbatim (agents never alter the owner's words). Agents and producer lanes never write the file; the hub adds the owner's lines in its
  own reviewed commit. **Production reads the consent file and the venue table ONLY as committed at `HEAD`**
  (`git rev-parse HEAD:<path>` + `git cat-file blob`) and refuses when the working copy differs
  (`ADMISSION_SOURCE_DIRTY`) or the file is not in `HEAD` (`ADMISSION_SOURCE_NOT_COMMITTED`): a file a caller writes
  anywhere is never consent, and an uncommitted edit to `venues.json` cannot flip the reviewed switch. The
  `-ConsentPath`, `-VenueTablePath`, `-RepoRoot`, `-WorkDir`, `-GeneratorScript` and `-UmRunScript` overrides are
  **test seams, refused (`DVE_TEST_SEAM_IN_PRODUCTION`) unless `-OfflineTestMode`**; offline test mode can never reach a
  venue (it needs a stub `-UmRunScript` that is not `um-run.ps1` by path or content, and every venue's `agentShare` must be a
  local directory under the OS temp folder), and the receipt it writes says `admission.mode = offline-test` and is not
  evidence (`Test-DvReceiptValid` refuses it). The receipt records what it was admitted on: `admission.consentBlobSha`,
  `admission.venueTableBlobSha`, `admission.headCommit`, `admission.consentLastCommit` and the owner line's sha256. A venue
  with no record for the clip is refused before submitting (`VENUE_CLIP_CONSENT_ABSENT`) -- consent on Bachelor never
  implies Ultra-Magnus, nor the reverse. A missing, empty or malformed file refuses everything
  (`VENUE_CLIP_CONSENT_INVALID`); a record is exactly six keys, so a path cannot ride along. `venues.json`
  `ownerFootage.cleanupClassGone` is a second, reviewed switch, and it is **on** (DVE-OWNER-FOOTAGE-GATE-1): the class it
  named -- a job deleting, hard-linking or relocating a *name* of owner footage -- is gone on master (no tool creates a hard
  link to owner footage, a view is a symbolic link or a verified byte copy, the original is pinned `FileShare.Read` for the
  run, and every delete demands a creator-recorded ownership proof; OWNER-FOOTAGE-NO-HARDLINK-1/-2, PR #214, which
  superseded the closed UM-OWNER-FOOTAGE-CROSS-VOLUME-2). Switched off, an owner leg refuses with
  `OWNER_CLIP_REFUSED_PENDING_CROSS_VOLUME_2` (the token is kept for that case).
  **Blanket consent (VENUE-CLIP-CONSENT-BLANKET-1).** The owner's sentence of 2026-10-11 (ledger stamp
  `2026-10-11T03:41:42Z`: "You have my blanket permission to use any MLV clip you like going forward. No need to ask for
  permission", no final period) is recorded as the ONE blanket record in the consent file's top-level `blanketRecords`
  (exactly `kind`, `ownerSentence`, `ownerSentenceSha256`, `recordedUtc`, `recordedBy: owner`, `writtenBy: owner`, `source`,
  `scope: "any clip id, any venue"`). It admits any well-formed clip id on any venue in the table, after the per-clip records
  are checked first; every other rule stands (committed at `HEAD` only, no path, fixtures refused, the cleanup switch). The
  runner pins the sentence's sha256 (`48dc8dea...9fd6`), so a changed sentence, a non-owner writer or a path makes the WHOLE
  file invalid (`VENUE_CLIP_CONSENT_INVALID`: it admits nothing, there is no fallback to admit). A blanket-admitted leg's
  receipt says `admission.consentKind = blanket` and `admission.consentSha256Prefix` (a per-clip admission says `clip`), and
  `Test-DvReceiptValid` re-derives it from the committed blanket record.
  `tools/repo_hygiene/test_dual_venue_owner_footage_gate.py` binds the switch to the guard tests that justify it (it may read
  true only while each named guard test is still defined and not skipped) and censuses the delete / move primitives of the
  sources an owner leg runs. The file
  ships with **no records**: every owner leg refuses until the hub records the owner's lines.
  Honest limit: "committed" is not "reviewed" -- any local commit changes `HEAD`. The receipt names the blob ids and the last
  commit that touched the file so a reader can check them against the reviewed history; the control on *who may write a
  record* is the hub's review of that commit.
* **The receipt carries a verdict it can re-derive.** The proof is taken from the run's OWN records, not from a summary the job
  wrote about itself: the launcher's `result.json` (the nonce it generated, the sha256 of the run log it snapshotted) and the
  app's run log (`logs/smoke-run.log`, the measured session's `playback_smoke.summary` line). The receipt's `playback` block
  carries `sourceAdvanced`, `requiredSourceFrames`, `nativeFps`, `paceFps`, `fpsOverride`, `wrapped`, `wrapCount`,
  `expectedRunNonce` (the launcher's), `observedRunNonce` (the one the app echoed), `manifestRunNonce`, `logSha256` /
  `logShaBound`, `settingsIsolated`, the job's own block for cross-checking, `fixtureRehearsal` and the job's clip id, and
  `Get-DvPlaybackProblems` re-derives the verdict from those fields alone (`Test-DvReceiptValid` does it for a reader; a
  stored `valid: true` is never believed): `source_advanced >= required_source_frames >= ceil(20 s x native_fps)`, paced at
  the native fps (within 0.5 %), no fps override, no wrap, **the app echoed exactly the nonce the launcher generated**, the
  run log is the snapshot the launcher hashed, the app used its run-scoped settings store, a non-rehearsal run of **this**
  leg's clip. **The nonce is the one the real launcher mints** -- `[Guid]::NewGuid().ToString("N")` in
  `tools/profiling/run-release-gui-smoke.ps1`, 32 lowercase hex -- and the tests evaluate that very expression rather than a
  hand-made constant. **Every field must be present** -- an absent field is `INVALID`, never "no wrap". A PASS/FAIL that
  fails this is `INVALID` (`Invoke-VenueLeg.ps1`) and `Write-DvReceipt` refuses to write it a second time; a printed capture
  whose job exited non-zero, or a captured job that wrote no `sourceFrames` block of its own, is `INVALID` too. A job smoke
  refusal of the length class (`PLAY_WINDOW_TOO_SHORT`, `INVALID_LOOPED`, ...) is `INVALID`, never a product `FAIL`.
  Readers (`Get-VenueEvidence`) must call `Test-DvReceiptValid -RepoRoot <repo> [-EvidenceDir <dir>]` (next bullet).
* **PRODUCTION RECEIPTS ARE ADVISORY (DUAL-VENUE-EVIDENCE-2 round 2; the narrowing exit, hub ruling 2026-10-02).** There is no
  venue-held anchor: nothing the venue signs reaches this repo, and `um-run.json` is written by the runner itself, so a receipt
  can show that it is consistent with committed consent and with the hashed files it names, but never that those files came from
  a venue run. `Test-DvReceiptValid` therefore returns, for a production PASS/FAIL receipt that re-derives, `valid = false`,
  `status = ADVISORY` and the typed reason `VENUE_ANCHOR_ABSENT`; it **never returns `VERIFIED`** for a production receipt and
  nothing here produces a usable PASS. A receipt that does not re-derive is `INVALID` / `INCOMPLETE` (and also carries the reason).
  A test pins the advisory result and a mutation that re-enables production PASS fails it. Offline test mode (never evidence)
  keeps `VERIFIED_OFFLINE_TEST` for the harness. **Production PASS verification is a later card, `DUAL-VENUE-PASS-PROVENANCE-1`,
  which needs a design step first**: a venue-agent signature over `summary.json`, or a validator that re-reads
  `\\<venue>\mlv-agent\outbox` by `jobId`. **Declared threat model (forward-only).** *In scope:* our own tools, mislabelling,
  legacy or other-lane receipts, a wrong-leg or wrong-backend pairing, an edited or stale receipt, a line-ending artefact.
  *Out of scope, accepted and shown to the owner:* a deliberate forger who writes a whole matching evidence set.
* **A receipt is advisory only when every claim in it is re-derived from a committed blob or a hashed artifact; no field the
  receipt asserts about itself is an input to the verdict** (DUAL-VENUE-EVIDENCE-2; PR #207's validator believed hash *formats* and
  self-asserted booleans, so a hand-built production PASS over an empty consent blob validated). `Test-DvReceiptValid` returns
  `{ valid; status; reasons; unbound; evidenceDir }`, `status` being `ADVISORY` (production, everything re-derives: **not valid**) |
  `VERIFIED_OFFLINE_TEST` (offline harness only) | `INCOMPLETE` (a piece of evidence is absent: never a PASS/FAIL) |
  `INVALID` (a claim does not re-derive) | `NO_SIGNAL` (any outcome other than PASS/FAIL); `VERIFIED` exists in the contract but no
  production receipt can reach it. `Write-DvReceipt` runs the **same** validator before it writes a PASS/FAIL (an advisory receipt is
  written and stamped `verification.status = ADVISORY`; anything that does not re-derive is refused), and so does every reader
  (`New-VenueSheetPair.ps1` accepts exactly `ADVISORY` and says so in its record, and `Get-VenueEvidence` when RECONCILE-1 builds
  it; a test pins that every in-tree caller passes `-RepoRoot`).
  * *Admission, from git:* `admission.consentBlobSha` and `venueTableBlobSha` must be real **blobs** of the repo (`git cat-file
    -t` says blob; a placeholder hash, a commit or a tree is refused) and be the files committed at `admission.headCommit`;
    the table parses; the consent blob parses with `Read-DvClipConsent` and holds an owner record (`recordedBy: owner`, the
    exact `CLIP <venue>: <clip>` line, the venue spelled as the table name or hyphen-free) **for this venue and clip id** whose line sha256 equals `admission.ownerLineSha256`;
    the committed cleanup switch is on; `venue.role` is the table's. `git` runs with `GIT_DIR`, `GIT_WORK_TREE`,
    `GIT_INDEX_FILE` and the object-store overrides scrubbed and `--no-replace-objects`, so the environment cannot point it at
    another repo. A production receipt validated without `-RepoRoot` is `INCOMPLETE`, never VERIFIED.
  * *The leg, from git:* `subject.legSpecSha256` must name a leg spec **committed under `tools/profiling/dual-venue/legs/`**
    at `headCommit` (the runner refuses `LEG_SPEC_NOT_COMMITTED` up front in production), and PASS vs FAIL is re-derived
    from that committed spec's criteria for the venue's role and backend over the evidence's verbatim metrics.
  * *The run, from hashed files:* the receipt names its `evidence.localEvidenceDir` (only a hint: `-EvidenceDir` wins) and the
    sha256 of each file there -- `summaryJsonSha256`, `evidenceManifestSha256`, `resultJsonSha256`, `logSha256`,
    `umRunJsonSha256` (`um-run.json` records the job's exit code and RESULT token). The validator re-hashes every file (an
    edited one is `INVALID`, an absent one `INCOMPLETE`), re-derives the whole `playback` block with the writer's own parser
    (`Get-DvPlaybackEvidence`) and requires the receipt's copy to equal it, field by field -- `logShaBound` and
    `settingsIsolated` are **derived, never read** -- and checks the evidence's own clip id, venue (`summary.display.venue`) and
    build (`manifest.buildManifest.sha256`), the verbatim `metrics`, the `subject.digest`, and the job's exit code. The
    manifest is optional only on a product-failure terminal (the job writes none); a capture without it is `INCOMPLETE`.
  * *What the hashed summary binds (round 2):* the **backend** is derived from `summary.json`'s own frame counters, never from
    `subject.backend` -- `cuda` needs `gpuFramesTotal > 0`; `cpu` needs `cpuFrames > 0` and `gpuFramesTotal == 0` and a `backend`
    field in the summary (a cpu run is always a variant job) -- a receipt whose backend disagrees is `INVALID`
    (`BACKEND_MISMATCH` / `BACKEND_NOT_DERIVABLE`), and the leg's criteria are selected by the **derived** backend. A product-failure
    terminal is read where the job *actually* writes its counters: `GPU_RECON_FRAMES_ZERO`, `CPU_FALLBACK_DETECTED` and
    `CPU_BACKEND_PATH_MISMATCH` carry them only in the nested `gpuSummary` (`gpuFramesTotal` is the sum of its recon-readback,
    texture-readback and texture-no-readback counts; preview frames never count) and no `backend` / `lookLeg` field, so the validator
    takes the leg's backend from the terminal itself (the two cuda exits 13 / 14 exist only on a cuda leg, exit 28 only on a cpu leg)
    and requires the counters to be the shape that terminal is written under -- a terminal whose counters contradict it is
    `BACKEND_NOT_DERIVABLE`. Its leg type is then *unstated* (`LEG_TYPE_UNSTATED` in `unbound`; the receipt is a `FAIL` derived from
    the terminal's own result token, never a PASS). `PRESENTMON_UNAVAILABLE` has **three** summary shapes: the display-report failure
    (a parse failure after the run) carries a top-level `gpuFramesTotal` and the nested `gpuSummary`; the **wait failure** (PresentMon did not
    exit within 35 s after playback) carries the same two fields since DVE-LEG-TERMINALS-1 (it carried neither before, so a leg that had
    played got **no receipt at all**: `BACKEND_NOT_DERIVABLE`, the runner exited 2); and the spawn failure (PresentMon never started, before
    the smoke run) has no run and so no counters. A summary that names no backend can never become an advisory `FAIL`, but it is no longer a
    refused write either: the runner asks `Get-DvBackendNotDerivable` before it chooses an outcome and ends the leg as a typed `INVALID`
    (no-signal) receipt that keeps its evidence. Tests use the exact summary shapes the job writes (`real_failure_summary`) and the
    Ultra-Magnus shapes of 2026-10-02. The **leg type**
    comes from `summary.lookLeg` (a look-run's evidence can no longer verify as the speed leg, nor the reverse: `LEG_TYPE_MISMATCH`),
    plus `lookAssistForced`, the look flavor and `declaredVenue` when the job wrote them.
  * *Typed UNBOUND claims:* `subject.clipContentSha256` is computed by the local generator and written to **no** artifact the venue
    returns, and `legId` / `legSpecSha256` name a committed spec that no hashed artifact carries (only the leg *type* is bound). They
    are recorded -- the validator's `unbound` list (`CLIP_CONTENT_UNBOUND`, `LEG_IDENTITY_UNBOUND`), `verification.unbound` in a
    written receipt, `unbound` in a sheet-pair record -- and are **never verdict inputs**: they are neither believed nor compared
    when pairing (the pair is keyed on the bound clip id, build and look flavor).
  * *Line endings:* the leg spec is identified by the sha256 of its bytes with CRLF folded to LF (`Get-DvLegSpecSha256`), on **both**
    sides of the committed-spec lookup (the runner hashes the working copy, the lookup hashes the committed blob). On this VM's
    default checkout (system git `core.autocrlf=true`) the working copy is CRLF while the blob is LF, and a raw-byte comparison would
    refuse every committed spec as `LEG_SPEC_NOT_COMMITTED`. `.gitattributes` also pins `legs/*.json`, `venue-clip-consent.json` and
    `venues.json` to `text eol=lf`; the consent file and the venue table are compared through git's own clean filters
    (`git hash-object`). Tests check out the real shipped files under `core.autocrlf=true` with and without the pin.
  * *Honest limits:* (1) the evidence files are local; nothing signs them on the venue, so a forger who can both commit a
    consent record **and** write a hash-consistent evidence directory (or just the evidence directory, once consent is legitimately
    committed) can still make a receipt re-derive -- which is exactly why a production receipt is advisory, never VERIFIED.
    (2) "Committed" is any commit of the repo, not "reviewed master" (`admission.headCommit` may be a dangling commit; fable's
    hardening `DVE-CONSENT-COMMIT-MUST-BE-REVIEWED-1`). (3) `clipContentSha256` and the leg id are UNBOUND (above). (4) A
    product-failure `FAIL` has no manifest, so its build binding is the job's own `summary.json`. A hand-built receipt, a placeholder
    hash, a self-asserted boolean, an empty consent blob, an uncommitted leg spec, a relabelled backend or leg, a line-ending
    difference and missing evidence never *re-derive*, and nothing re-derived is more than advisory.
* **Raw contact-sheet frames are listed too (round 2).** At capture time the runner hashes every raw frame and sidecar into
  `contact-frames.json` (`mlv-app/dual-venue-contact-frames/v1`, named in the receipt as `evidence.contactFramesJsonSha256`).
  A LOOK receipt's validation and `New-VenueSheetPair.ps1` take **only** the files that manifest lists (`Read-DvContactFrames`): an
  unlisted PNG or sidecar, a listed file that is missing or does not hash to its entry, a non-`*.png`/`*.json` name, a
  subdirectory or a reparse point is refused (`CONTACT_FRAME_UNLISTED`, `CONTACT_FRAME_HASH_MISMATCH`, `CONTACT_FRAMES_UNLISTED`),
  and the pair is composed from a staging copy of exactly the bytes that were hashed. Two receipts that share one evidence
  directory are refused. The pair record says `advisory: true`.
* **Queued, not done here:** `DUAL-VENUE-PASS-PROVENANCE-1` (venue-held provenance for a production PASS: design first -- a
  venue-agent signature over `summary.json`, or the validator re-reading `\\<venue>\mlv-agent\outbox` by `jobId`).
* Limit, stated plainly: a venue sitting is still the observation that a real run reaches its frames; nothing here plays
  the app, and no venue run has happened. Until DUAL-VENUE-PASS-PROVENANCE-1 lands, no production receipt counts as a PASS.

## Pieces

* `tools/profiling/dual-venue/venues.json` -- the venue table: share, agent root, scratch root,
  expected host name, health thresholds, per-card roles, `defaultRole`, and the owner-footage gate.
  **Changing a role is a reviewed commit, never a runtime flag.**
* `tools/profiling/bachelor/playback-attr-3-cuda-job.ps1` -- the job generator, now with
  `-Venue bachelor|ultra-magnus`, `-Backend cuda|cpu`, `-ScaleFactor`, `-CpuQuiescenceThresholdPercent`,
  `-ForceLookAssist`, `-LookFlavor`. With default arguments its output is **byte-identical** to before
  (pinned by `tools/repo_hygiene/test_dual_venue_evidence.py` against master's generator at 38ed2d8f, the
  merge that carried the clip-length enforcement). It also takes `-PlaySeconds` (master's) and returns
  `clipContentSha256` for the receipt subject.
* `tools/profiling/dual-venue/Invoke-VenueLeg.ps1` -- runs one leg on one venue and **always** writes a
  receipt. `DualVenueRunner.psm1` holds its testable rules.
* `tools/profiling/dual-venue/New-VenueSheetPair.ps1` -- composes the side-by-side cuda|cpu contact sheet
  for a LOOK leg from two **advisory** receipts (`make-contact-sheet.py --pair-dir`, paired by frame index; a diagnostic sheet,
  never a PASS). **A sheet shows only the frames this run captured and the manifest lists** (DUAL-VENUE-EVIDENCE-3): a listed sidecar
  may name no image but its own listed `<stem>.png` (`CONTACT_FRAME_SIDECAR_PATH` at validation; the app writes exactly that name), the
  pair stages the hashed bytes and hands the composer their sha256 (`--left-listed` / `--right-listed`), and the composer reads only
  those staged files, verifies each hash at read time (`PAIR_FRAME_HASH_MISMATCH`), refuses an unlisted one (`PAIR_FRAME_NOT_LISTED`)
  and refuses an absolute, parent-relative or other-frame `path` (`PAIR_SIDECAR_PATH_OUTSIDE_STAGING`) -- it never falls back to a file
  outside the staging directory, so an edited or stale PNG elsewhere on the VM cannot appear under a receipt's backend label.
* `tools/profiling/dual-venue/leg-spec.schema.json` and `legs/*.json` -- the leg specs.
* `Get-VenueEvidence.ps1` (the reader; built by DUAL-VENUE-RECONCILE-1) -- reads receipts; acceptance
  reads only `-AcceptanceFor <card>`.

## Backends: every playback leg runs as cuda AND cpu on every venue

A speed or look leg has `backends: ["cuda","cpu"]`. `-Backend cpu` omits every `MLVAPP_GPU_*` /
`MLVAPP_EXPERIMENTAL_GPU_*` environment variable, requires `CPU_FRAMES > 0` and zero GPU frames
(a leg that reached a GPU path is `CPU_BACKEND_PATH_MISMATCH`, exit 28), never fires the CUDA-only
exits 13/14, and treats PresentMon as informational (a PresentMon wait failure included: see *CPU legs and a PresentMon wait failure* below). **CPU frame rate is informational** -- it tracks
cores and storage, not the product's GPU work -- and never gates a card. That includes the smoke runner's own
playback-quality limit on the **skipped/unpresented-frame ratio** (default 50 %): on Ultra-Magnus the cpu leg of 2026-10-02 was
failed by it (`SMOKE_RUN_FAILED`, exit 18, 56.17 % > 50 %) with no frame and no sheet. A cpu job passes the runner's own
`-MaxSkippedOrUnpresentedRatio` at its ceiling (1: the ratio cannot exceed it) so the run is never failed on that ratio, and the
ratio is recorded as the measured `skippedOrUnpresentedRatio` field of its success summary (a leg spec's cpu criteria may then
read it, informationally). A cuda job's command is unchanged: its 50 % gate holds. Nothing else is relaxed -- clip length,
no-loop / no-replay, the run nonce, settings isolation and the backend check are enforced by the runner and the receipt oracle,
and the job passes no switch that could loosen them. `backend` is part of the
subject, so a cuda receipt and a cpu receipt are different subjects.

*The time budget (CPU-LEG-SMOKE-CEILING-1, extended to every backend by HFR-NATIVE-M16-1457-TIMEBUDGET-1).* A cpu leg's Play may run to the CPU ceiling (765 s for the 25 s window), and the smoke runner
caps any process timeout at 3600 s. For a ~3.2 GB owner input at the measured 1.5 MB/s that ceiling plus a margined identity read does not fit,
so `Get-AttrCudaLegTimeBudget -ShareSmokeCeiling` lets the **in-runner** re-read allowance shrink to
what is left of the 3600 s (3600 - 60 - 765 - 3 - 30 = 2742 s). The job's own full identity read keeps its margined allowance in the um-run
timeout, which is derived with the smoke timeout and the PresentMon capture ceiling from the same result. The generator asks for the switch for **every** backend,
because the job's own margined identity read precedes the runner on all of them; a fixture leg reads no input and never clamps, and an input that fits the unshared
budget (M16-1243, every fixture) is byte-identical. A leg is refused with
`ATTRCUDA_TIMEBUDGET_EXCEEDS_SMOKE_CEILING` only when that remainder cannot cover the re-read at the measured rate with **no** margin
(about 4113 MB for a cpu leg and about 5200 MB for a CUDA leg, whose fixed smoke time is 133 s, at 1.5 MB/s; M16-1457, 3964 MB, is admitted on CUDA with a 3467 s
re-read allowance and a 9665 s um-run timeout); `Invoke-VenueLeg` records that refusal as the typed receipt refusal `GENERATOR_REFUSED_ATTRCUDA_TIMEBUDGET_EXCEEDS_SMOKE_CEILING`,
not an untyped `RUNNER_ERROR`. A clamped leg's job first trace line carries `smokeCeilingClamped=True appReadAllowanceSec=<n>` (every other leg's job is unchanged, the
default CUDA job byte for byte), so a process timeout on a clamped leg is attributable from the evidence log. A venue's own cold-read rate is not used until one is measured on it.

## LOOK legs and contact sheets

*Contact frames after a PresentMon wait failure (DVE-LEG-TERMINALS-1).* The app grabs the contact-sheet frames during the measured Play
(in-pass, `playback_path=true`, CONTACT-SHEET-PLAYBACK-PARITY-1) and writes them inside the smoke child after the measured session's own
summary line (an optional paired seek capture, `-ContactSheetPairedSeek`, is written there too), and PresentMon is
only waited on once that child has returned. A PresentMon wait failure therefore leaves the captured frames on the venue with nothing to
re-run; the job now publishes them (`contact-sheet\raw`) plus a `compose-status.txt` marker (`CONTACT_SHEET_COMPOSE_UNAVAILABLE ...`: the sheet
is not composed on the venue, whose labels need the eligibility verdict this branch exits before). The runner keeps the frames and
lists them by sha256 in `contact-frames.json`, so `New-VenueSheetPair.ps1` composes the cuda|cpu pair locally from an advisory `FAIL`
receipt. Nothing measured changes: the publish runs after the smoke child, after the run log and counters are read, and writes only
under `contact-sheet\`. The other failure terminals (`GPU_RECON_FRAMES_ZERO`, `CPU_FALLBACK_DETECTED`, ...) still publish raw frames
**without** the marker, so the runner keeps none of them: their frames were drawn by a path the leg's backend label does not describe.
The wait-failure branch applies the same rule to its own frames (DVE-WAIT-FAILURE-FRAMES-BACKEND-GATE-1): it publishes them, and the marker, only when the run's
own counters do not contradict the leg -- a cuda leg needs gpu frames and no cpu frame, a cpu leg the inverse -- so a leg that fell back (partly or wholly) never
lists frames that `New-VenueSheetPair.ps1` would label with a backend the run did not use. Counters that are unavailable do not contradict the leg (that receipt
is a typed `INVALID`, never a labelled PASS/FAIL).
*Contact frames after a display-report failure (DVE-PRESENTMON-EVIDENCE-1).* The display-report failure of `PRESENTMON_UNAVAILABLE` (PresentMon's CSV could not be
parsed or does not exist -- Ultra-Magnus, 2026-10-03: "PresentMon output does not exist" after a clean, immediate stop) now publishes the frames the app already
wrote, and the same `compose-status.txt` marker, under the **same counter gate** as the wait-failure branch (a cuda leg needs gpu frames and no cpu frame; the
cpu variant the inverse). Before it, the UM-2 owner CUDA leg had six frames on the venue and none on the leg. Only the typed `PRESENTMON_UNAVAILABLE` terminal
publishes; `DISPLAY_ASLEEP` (a verified-zero display result) keeps its own receipt shape and lists no frames.

*A PresentMon failure says why (DVE-PRESENTMON-EVIDENCE-1).* PresentMon used to run hidden with no captured streams. Its stdout and stderr are now redirected to
files beside its CSV and published with the artifacts as `presentmon-stdout.txt` / `presentmon-stderr.txt` (bounded: a stream over 64 KiB publishes its tail under
one first line that says so; an empty stream is published empty, a missing one is reported missing). `presentmon-capture.json` records `csvEverExisted` (the CSV was
seen while the launch waited for trace readiness, or exists at stop), `csvSizeAtStop` (null when absent) and a `streams` record (exists, bytes, published, truncated,
error), so "the stop was clean and the CSV never appeared" is a fact in the evidence. A PresentMon that exits at startup (rc=6, ETW access denied) publishes the
same streams from the spawn-failure summary (`presentMonStreams`).

*A leftover PresentMon session is swept before a capture (UM-PRESENTMON-ORPHAN-SWEEP-1; that `--terminate_existing_session` ends a consumer-less orphan is not yet proven on the venue -- the logman fallback and `remaining` cover a miss).* On Ultra-Magnus an orphaned default-named `PresentMon` ETW session made every
other-named session lose all of its events (15-17k "ETW events were lost" per 12 s), so no CSV was written; the per-job `--session_name` meant `--stop_existing_session` no
longer cleared it. Before the spawn the job now terminates the default `PresentMon` session and every `MLVAttr3-*` session that `logman query -ets` lists, through the pinned
PresentMon's own `--terminate_existing_session` (`logman stop <name> -ets` only for a session still listed afterwards) -- but only when no PresentMon process is alive on the host
(checked before the listing and again right after it); otherwise it records that it did not run. "A PresentMon process" is every `PresentMon*` process except one POSITIVELY
identified as not a capture (UM-SWEEP-OWNER-PRESENTMONSERVICE-1): the owner's always-running `PresentMonService` is recognised on a host where it is a registered Windows service, because its pid is the `ProcessId` of that
service (`Win32_Service`); on Bachelor it is no registered service and is recognised by the Intel parent identity below. Every other candidate process (r3 below: not only a
`PresentMon*` name) is live: the pinned capture executable (image name equal to the pinned one, case-insensitive, or the pinned
cache path), a foreign capture image, a process whose path cannot be read, and (since BACHELOR-CUDA-PRESENTMON-CSV-MISSING-1 r2) a readable-path process that is no capture image -- a
readable path is no identity, because a second harness under the same agent account has one. The reasons are recorded in `orphanSweep.livePresentMonProcesses` (name, pid, `pathReadable`,
reason, `nonCaptureIdentity`, `parentName`, `parentPid`, `identityError`). Excluded processes are recorded in
`orphanSweep.excludedPresentMonProcesses` (name, pid, service, `pathReadable`, `nonCaptureIdentity = registered_service`; never a path). A process list or a service lookup that cannot be read stops the sweep with
`error`. A job-issued `Kill()` is followed by the terminate of the job's own named
session (both stop paths). `presentmon-capture.json` carries `orphanSweep` (ran, skippedReason, live pids, listed, matching listing lines, every action with its exit code,
what remains) and `eventsLost` (PresentMon's stderr reported lost events: message count and largest count); the failure terminals' PresentMon reason gains a typed
`PRESENTMON_EVENTS_LOST` detail, so a recurrence reads as its cause instead of "output does not exist".

*The harness's own sessions are swept even beside a positively identified non-capture PresentMon (BACHELOR-CUDA-PRESENTMON-CSV-MISSING-1).* On Bachelor the `PresentMonService` is
no registered service: it is a child of `IntelGraphicsSoftware.Service.exe`, and the agent cannot read its path. So it stayed live and skipped the whole sweep on every leg. On
2026-10-27 at 20:06:20Z a lease demotion tree-killed a cpu leg mid-capture, leaving `MLVAttr3-...-150416` running, and every later capture on the host wrote no CSV (16 of 16
cuda legs, `PRESENTMON_UNAVAILABLE`). A live process is left out of the `MLVAttr3-*` blockers only on POSITIVE identity (r2; a name test is not enough: a second harness may run the
permitted `-PresentMonName PresentMon-custom.exe`, which no capture-image pattern matches). The identity is `nonCaptureIdentity = intel_graphics_presentmonservice`: image name exactly
`PresentMonService` AND, per `Win32_Process`, a parent named exactly `IntelGraphicsSoftware.Service.exe` that started no later than the child. A parent read that fails, finds no row or
no `CreationDate`, or names another parent leaves the process a blocker (`identityError` says why). So when every live process is positively identified, the sweep runs in
`orphanSweep.scope = harness_sessions`: it terminates the `MLVAttr3-*` orphans, leaves the default `PresentMon` session (recorded in `orphanSweep.deferred`), and stops on a re-check
(the same blocker helper before every terminate and every `logman stop`) for any process without that identity. With no candidate process alive (r3: not only a `PresentMon*` name) the scope is `all`, as before.
`newlyListed` is what the full initial listing lacked, so a deferred session is never reported as new.
r3: the processes examined are no longer only `PresentMon*`, because `-PresentMonName` accepts any `<name>.exe` (a live `capture.exe` beside the Intel child was invisible, and
the sweep stopped its `MLVAttr3-*` session). Every process is enumerated, and one is a candidate when ANY of these holds: a `PresentMon*` name, the configured `-PresentMonName`, the
pinned cache path, the pinned SHA-256 (read best-effort), or a command line (`Win32_Process.CommandLine`) naming an `MLVAttr3-` session or a `--session_name`/`-session_name`
argument (reason `capture_session_command_line`). The sweeping job itself is never a candidate. One snapshot serves the scope choice and every re-check. If the command-line query fails,
the sweep fails closed: `skippedReason = capture_owner_command_lines_unreadable` at the scope choice, and an `error` with that prefix on a re-check. Command lines that read empty are
counted in `orphanSweep.unreadableCommandLineCount`.
r4: a process with no readable command line, under a name, path and hash no route matches, is an UNIDENTIFIED possible owner, whether its path reads or not. Before r4 it was
dropped without a record, so beside the Intel child the sweep could stop that capture's live `MLVAttr3-*` session. Only positive non-ownership evidence clears it, and the one kind is a
registered service's pid (one `Win32_Service` query per snapshot). The session is recorded but is no evidence: another harness may run its job, and so its capture, in session 0. In scope
`harness_sessions` any unidentified owner left stops the sweep: `skippedReason = capture_owner_unidentified` at the scope choice and after the listing, `abortedReason` with that value
before a terminate or a `logman stop`. `orphanSweep.unidentifiedCaptureOwnerIds` names the pids, `unidentifiedCaptureOwners` gives name, pid and session, and
`unidentifiedNonOwnership` holds the job's session, how many processes were held and how many a service registration cleared. Scope `all` is unchanged. A non-elevated agent cannot
read the command line of system processes (csrss, winlogon, dwm, fontdrvhost and most of session 0), and most are no registered service, so beside the Intel child the sweep now
refuses on such a host. The r4 run summary has the measurement.
r5: a process is its pid AND its creation instant, never its pid and name. A `capture.exe` that exits and a later `capture.exe` under the same pid share both, so a command line counts
for an enumerated process only when the row's `CreationDate` equals that process's own `StartTime` (both as UTC, to the microsecond). One instant read before and after the enumeration
means one process held the pid throughout. An unreadable or different instant leaves the command line unread, so the process is held as above. The path is read between two
`StartTime` reads and is dropped when they differ. The Intel child's own `Win32_Process` row must carry that process's name and instant too (`identityError =
process_creation_instant_unbound`). `unidentifiedCaptureOwners` records `startedUtc`. A display-report
failure whose sweep did not leave the host clean (skipped, aborted, `remaining`, `deferred`, `newlyListed`, a listing or sweep error) gains a typed `PRESENTMON_ORPHAN_SWEEP_INCOMPLETE`
detail, and a sweep record that cannot be read names `recordUnreadable=` there instead of being dropped. A dictionary report whose keys differ only by case keeps every entry.

**Report helper contract (r11).** It covers `Add-AttrCudaPresentMonEventsLostDetailToReport` and `Add-AttrCudaPresentMonOrphanSweepDetailToReport`, and replaces the r10
sentence ("none dropped", which a containment dedupe broke). Both helpers carry the same block for it in `AttrCudaArtifacts.psm1`.
- **Nothing to add.** With no detail to write (no sweep record, a clean sweep, no events record, no loss) the helper returns the report it was given.
- **pscustomobject.** This is the job's own shape (`Get-AttrCudaPresentMonDisplayReport`), and r11 does not change it. It comes back as a pscustomobject copy with only `reason`
  different. A reason that already carries the helper's token (`PRESENTMON_EVENTS_LOST`; the `PRESENTMON_ORPHAN_SWEEP_INCOMPLETE:` prefix or bracket) does not get it again.
- **Dictionary.** It comes back as a NEW canonical report and is never returned by reference with the detail added. The input is never mutated.
  - *Reason-like key.* This is a string key that equals `reason` under OrdinalIgnoreCase, or that the report's own public `Comparer` calls equal to `reason`. That second test
    catches `rea<U+00AD>son` under a culture comparer. Some reports have no readable comparer (Hashtable, OrderedDictionary). If such a report's own lookup holds a `reason` that
    no OrdinalIgnoreCase key explains, the one string key holding the text that lookup returns is reason-like.
    A report whose key type is not string and that shows no public `Comparer` (`ReadOnlyDictionary[int,object]`, `ImmutableDictionary[int,object]`) cannot be asked for `reason`
    (r13: the lookup binds to the key type and throws). With no string key among its keys it holds no `reason`, and it takes the canonical route like any other dictionary. A report
    that has string keys and still cannot answer the lookup fails closed (below).
  - *Fold.* All reason-like entries become one key, `reason`, at the place of the first one. Its text is their non-empty texts in enumeration order, joined by a space. A text
    that is ordinally EQUAL to an earlier one is left out; containment never removes a text. Then ` [<detail>]` is appended once. It is skipped only if the folded text already
    carries exactly this detail: it equals the detail, begins with `<detail> [`, or contains `[<detail>]`. No early return skips the write.
  - *Other keys.* Each one is copied with its value. A non-string key is copied under its string form. The copy goes into an `[ordered]` table (OrdinalIgnoreCase on pwsh 7). It
    is returned as a pscustomobject when every key can be a member name (the r3 shape), and as that table otherwise (for example when there is an empty key).
  - *Collision rule (deterministic, no value dropped).* Two keys can collide in that table: case variants such as `status`/`Status`, `U+03A3`/`U+03C2`, or a string form equal
    to another key, such as `1` and `'1'`. The report is then an exact-key `OrderedDictionary` that keeps every original key and value in order. The reason-like keys are still
    folded into `reason`, so `.reason` reads the folded text. A second call keeps the same shape.
  - *Fail closed.* In three cases the input comes back unchanged and the detail is not added: a held reason that no rule can tie to one key (r8: a report with no readable
    comparer whose text two keys hold), a report with string keys whose `reason` lookup throws (r13), and an exact-key copy that its keys cannot build.
- **Not promised.**
  - `.Reason` or `.REASON` on an exact-key copy (only `reason` is spelled there).
  - Lookalike matching for a dictionary whose comparer is not readable, apart from the one-holder rule above.
  - The pscustomobject token rule is not exact-equality: it is the job path, left as it was.
  - Windows PowerShell 5.1's culture-insensitive `[ordered]`: more keys collide there and take the exact-key rule.
  - Comparers that throw: the report is then read as one without a readable comparer (OrdinalIgnoreCase plus the one-holder rule).

The sweep is built not to stop a live capture or a session it did not list as an orphan (round 2; the r4 and r5 ownership refusals above hold the sweep when a capture owner cannot be
identified, which is not a proof that none exists): it acts only on the names listed before its second liveness check -- a name a
later listing shows (another job's capture starting meanwhile) is recorded as `newlyListed` and left alone -- and it re-checks that no PresentMon process exists immediately
before **each** terminate and **each** `logman stop`; the first process that appears ends the sweep (`abortedReason` / `abortedBefore`, with `remaining` still derived from a
final listing). A failing `logman query -ets` is asked for once more (`listAttempts`), a failed middle listing is a recorded verification failure, and every `logman` call runs
under a 15 s deadline (`timedOut` in the action record). The post-`Kill()` session terminate is published, not only run: `presentMonPostKillSessionTerminate` (exit code,
timed out, error) in the KEEPALIVE_FAILED, SMOKE_RUN_FAILED and SMOKE_LOG_UNAVAILABLE summaries, in the trace, and as `postKillTerminate=` in the `PRESENTMON_TIMEOUT` reason,
so a cleanup that failed is visible on the job that caused it. PresentMon's redirected stderr is UTF-16LE with a BOM (the diagnostic's real files); the lost-events scan reads
UTF-8, UTF-16LE and UTF-16BE, with or without a BOM, and keeps its 256 KB tail on a code-unit boundary.

*CPU legs and a PresentMon wait failure (DVE-PRESENTMON-EVIDENCE-1, hardening DVE-CPU-PRESENTMON-WAIT-GATES-1).* PresentMon is informational on a cpu leg, so a cpu job
does **not** take the wait-failure terminal: the run continues through its own gates (backend, source frames, playback), the summary carries `presentMonStatus: "unavailable"`
with the wait failure's reason, and the outcome comes from the leg's own gates. A cuda job is unchanged: its wait failure is still the typed `PRESENTMON_UNAVAILABLE` terminal.

A `legType: "look"` leg takes `look.contactSheetFrames` evenly spaced frames on each backend with
**Look Assist forced on** (the smoke runner is told Look Assist is *required*, so a leg where it did not
apply fails closed; an automation run reads a run-scoped settings store, so the venue's persisted settings are
never inherited). The contact-sheet capture is seek-mode (no Play of its own): the leg's single measured Play
is the one that covers >= 20 s.
The job composes a one-backend sheet; `New-VenueSheetPair.ps1` then pairs the two backends' raw frames
into one `cuda | cpu` sheet, by frame index. Each receipt's `look` block carries the sheet's sha256 and
path; the pair is its own record (`mlv-app/dual-venue-sheet-pair/v1`) because receipts are never edited.

* `lookFlavor` (`classic` default | `cinematic` | `film` | `vision50d` | `alexa`) is in the leg spec and the receipt subject and is passed
  to the app as `MLVAPP_LOOK_ASSIST_FLAVOR`. The app reads it (LOOK-ASSIST-FLAVORS-1,
  [docs/look-assist-flavors.md](look-assist-flavors.md)) and reports the flavor it applied on
  `gui_smoke.visual_state` (`look_assist_flavor`). The job copies that report into its summary as
  `lookFlavorReported`; the receipt's `look` block carries `lookFlavorReported` and
  `lookFlavorHonored` = the report equals the requested flavor (`true`), anything else is `false` (another
  flavor, or an app that reported nothing = `none`). `"unknown"` is only for a job that never ran. The sheet
  pair's `lookFlavorHonored` is `true` only when both legs' receipts say `true`.
  The Cinematic leg ships as `m16-1243-look-cinematic` (VENUE-CINEMATIC-SPEC-1): the Classic leg with `look.lookFlavor` `cinematic` and one
  extra criterion per list, `lookFlavorReported eq "cinematic"`. `lookFlavorReported` is the app's own **applied** flavor, and the app reports `none`
  (never the requested flavor) when the analysis fell back to Classic or its diagnostics are not valid, so a fallback fails the leg instead of
  passing under a Cinematic label.
* Shipped look legs: `m16-1243-look` (Classic, requests scale 4, cuda and cpu), `m16-1243-look-cinematic` (the Classic leg asking for the
  Cinematic flavor, cuda and cpu) and `m16-1243-look-scale2` (the Classic leg at `scaleFactor` 2, cuda and cpu). See "Requested scale and
  rendered scale" below for how the CUDA backend reaches scale 2 and 4.
* **Optional look receipt** (LOOK-ASSIST-FILM-FLAVOR-2 r2). A look leg may name `look.receipt` (a file under
  `tools/profiling/dual-venue/look-receipts/`) with its `look.receiptSha256`; the schema requires both or neither. The runner reads the
  receipt's bytes as **committed** at the admission head, never from the working copy, and refuses the leg `LOOK_RECEIPT_UNBOUND`
  (nothing generated or submitted) unless they hash to `receiptSha256`. Because the spec holds `receiptSha256`, a run receipt's
  `legSpecSha256` also binds the look receipt's bytes. The job embeds the bytes inline (base64 + sha256), re-verifies them in its work dir
  (`LOOK_RECEIPT_SHA_MISMATCH`, exit 31, before the app launches), and passes them to the GUI smoke as `-Receipt`, so the app applies
  them before playback. The success summary records `lookReceiptSha256`, and the receipt validator accepts it only when the committed
  spec names the same hash. It is a **measurement instrument, not a product setting**. `look-receipts/agx-off.marxml` (Look Assist on,
  AgX, LUT and filter off, default curve) was made so a Cinematic capture could be re-graded frame-locked by `look-flavor-diff.py regrade`, because
  gradation is followed only by AgX, the LUT and the filter. Since LOOK-ASSIST-FLAVOR-DISTINCT-1 Film lays its own tone row, so that tool
  refuses every Film re-grade (`REGRADE_INVALID film-tone-unbound`) until a capture-bound input exists (LOOK-REGRADE-CAPTURE-BOUND-STATE-1);
  only its `--illustrative` strip, `valid=false`, is composed. The legs `m16-1243-look-scale2-{cinematic,film}-agxoff` are byte copies of
  their scale-2 sources plus that receipt.
* The sheet copy (`-SheetCopyDir`) and the pair files carry the **leg id** --
  `sheet-<legId>-<venue>-<backend>-<flavor>.png`, `sheet-<legId>-<venue>-cuda-vs-cpu-<flavor>.png`,
  `sheet-pair-<legId>-<venue>-<flavor>.json` -- so the scale-4 and scale-2 look legs of one venue cannot overwrite
  or refuse each other. A pair record also carries `cudaScale` / `cpuScale` (requested and rendered) and `scalesDiffer`.
* Aesthetics are **model-judged** (Amendment 2). Receipts carry `owner_verdict: null` (optional, never
  waited on, never written by the runner) and `model_verdicts: []` (filled by the judge card).
* **Sheets of owner footage stay local under `.claude-state`** (never committed, attached to a PR, published to
  the bus or as an artifact) and need the per-venue owner CLIP line. Since fixtures are
  never venue playback clips, there are no fixture sheets any more.

## EXPORT legs (EXPORT-VENUE-LEG-1)

An export leg (`legType: "export"`) runs a headless CPU batch export of an owner clip on a venue and measures where the export spends its time.
It plays nothing. The job is `tools/profiling/bachelor/export-stage-job.ps1`, which `Invoke-VenueLeg.ps1` selects for an export leg. It loads the
playback generator's resolver, venue-table reader and owner-part path allowlist from that file's AST; it does not copy them.

* **Spec** (`leg-spec.schema.json`, refused again by `Get-DvExportShapeRefusal`). `export` = `{format: "cdng-lossless" | "prores", maxFrames, receipt,
  receiptSha256, dualIsoExpected}`. The rest of the spec is restricted: `backends` must be `["cpu"]`, `scaleFactor` must be 1, and the only allowed
  `generatorArgs` key is `cpuQuiescenceThresholdPercent`. No `look`, `displayMode` or `visualCapture*` field is allowed. `playSeconds` is the clip-length
  floor (the job applies `gui-smoke-length-gate.ps1` with `-ClipOnly`), and `maxFrames` is the measured window. The clip must hold at least `maxFrames`.
  The batch receipt (`look-receipts/export-owner-hq-*.marxml`) is read from the committed blob and must hash to `receiptSha256`, both at generation and
  in the job.
* **Shipped legs**: `m16-1243-export-{cdng-lossless,prores}` (dual-ISO, 480 frames) and `m16-1456-export-{cdng-lossless,prores}` (dual-ISO, 360 frames).
  r11 (fable r9 B1(a)): M16-1456 is declared dual-ISO because that is its measured class: the three Bachelor CDNG receipts of the first declaration (f23fa981, 1e9153b6, 01905cfe)
  each ran dual-ISO processing on 360 of 360 frames and ended INVALID `CLIP_CLASS_MISMATCH`. The likely cause is `src/batch/ReceiptApplier.cpp:326-339`: with no
  `dualIsoAutoCorrected` mark, the batch turns dual-ISO on when the clip's own two ISO levels differ, whatever the receipt asked for, so the `nodualiso` receipt
  (still the one these legs run; its hash is unchanged) does not make the export a no-dual-ISO one. There is therefore no non-dual-ISO export share in this set yet
  (OPEN `EXPORT-NODUALISO-CLIP-CLASS-1`: a clip that really is no dual-ISO, or a receipt the batch honours as no dual-ISO, needs a venue proof). `test_dual_venue_export_leg.py`
  pins each export leg's declared class against `KNOWN_CLIP_DUAL_ISO_CLASS`, the table of the clips' measured classes.
  Plan cells are `cpu-export-<format>`, so both formats of one clip can share a leg set.
* **The job**:
  1. Verifies the staged build against the build manifest, and the owner parts by length and then by identity hash through private neutral-named views.
  2. Applies the length gate.
  3. For ProRes, refuses with `EXPORT_TOOLING_ABSENT` when the package has no `ffmpeg.exe`.
  4. Samples CPU quiescence.
  5. Runs `MLVApp.exe --batch ... --max-frames <maxFrames>` with `QT_QPA_PLATFORM=windows`, under one bounded wait that kills the process tree on expiry.
     CDNG lossless uses `MLVAPP_EXPORT_STAGE_PROFILER` (per-frame `export-profile.json`). ProRes uses `MLVAPP_STAGE_TIMING` (`stage-timing.log`).
  6. Publishes **only** `summary.json`, `batch.log`, the stage file and `output-manifest.json` (output count, total bytes, first and last file sha256).
  7. Deletes the exported frames or `.mov` from its venue-local work dir. **Exported footage never reaches the share or the hub.**
* **Receipt**: `receipt.export` = `{format, maxFrames, dualIsoExpected, receiptSha256, files (sha256 of each published file), stages, problems, containmentAdvisory, verdict}`.
  `scale` and `display` are null. Metrics include `framesExported`, `exportFramesFailed`, `profileFramesSucceeded` (CDNG), `stageFramesSeen` (ProRes),
  `dualIsoActiveFrames`, `dualIsoClassAgrees`, `wallSeconds`, `exportFps`, `outputFileCount`, `outputBytes` and `largestStage`.
  `Test-DvReceiptValid` re-hashes every file and re-derives the metrics, the stage table and the outcome (`Test-DvExportReceiptValid`).
* **Stage shares**:
  * CDNG: the denominator is the producer's `frame_ms`. The producer stages run from `raw_read` to `payload_clone` (including `llrawproc_dual_iso` and
    `dng_compress_encode`). The writer stages (`disk_write`,
    `writer_queue_wait`, `writer_completion_lag`) are reported apart from the producer stages, because the async writer overlaps the producer.
    Each stage must still fit inside the stage that contains it (a producer stage inside `producer_frame`, an `llrawproc_*` child inside `llrawproc`); a stage that does not is
    `INVALID` (`EXPORT_STAGE_CONTAINMENT_MISMATCH`).
  * **CDNG disjoint-stage containment gates (`EXPORT-CDNG-STAGE-CONTAINMENT-1`).** The checks derived from `ExportCdngStageWindowTable` (`DualVenueRunner.psm1`)
    are: disjoint stages held together inside their parent, and the lock times inside the `llrawproc_shared_lock` / `llrawproc_other` that contain them. One they fail is
    an `EXPORT_STAGE_CONTAINMENT_MISMATCH` problem, so the leg is `INVALID`; only the CDNG profile runs them. The table holds only the code path CDNG export runs
    (`dng.c` `applyLLRawProcObject` -> `applyLLRawProcObjectWorker(..., NULL, 0)`): no window of the playback-only scaled path, and none for `llrawproc_pre_dualiso_fix`,
    which export never accrues, so any value published for it is held inside `llrawproc` with the rest. A test re-derives the table from the C sources by call-site
    reachability. (r18 had made these checks advisory while the table carried the scaled-path windows; `containmentAdvisory` stays in the evidence and in
    `receipt.export` as an always-empty array.)
  * **CDNG llrawproc total containment (`EXPORT-CDNG-TOTAL-CONTAINMENT-1`, Dot I5 on #838).** `llrawproc_ms` (the producer's bracket around the llrawproc call, which is the
    published `llrawprocTotal`) is held on **every successful frame**, not on the means alone: inside `producer_frame_ms` (`EXPORT_STAGE_CONTAINMENT_MISMATCH`, so one frame's
    130 ms beside 63 ms of producer work is `INVALID` though the 30-frame mean is not), and the seven timed `llrawproc_*` children plus `llrawproc_other_ms` (the worker's own
    total, `dng.c` `llrawproc_other = max(0, total - timed children)`) inside it. Its own typed reason is `EXPORT_STAGE_SUM_MISMATCH`: children past the total on a frame, or the
    total past that sum on more than a tenth of the frames (the bracket's entry and exit time is outside the worker's clock, so that direction is a systematic-gap rule: one scheduler
    pause in a few frames does not void a run), or a frame's worker `llrawproc_total_ms` (when published) apart from that sum either way (one clock, an exact identity). Same
    tolerance as every pair (5 % + 1 ms, with the one 4e-7 ms epsilon described below). A frame with no `llrawproc_ms` is not judged against it (a stage the
    app did not run is permitted absent). A frame without all eight figures is still held to the ones it carries: they are a **lower bound** on the sum, so they must fit inside
    `llrawproc_ms` and inside the worker total (`EXPORT_STAGE_SUM_MISMATCH`); only "the total is longer than its children" needs all eight. A **present** `llrawproc_total_ms` is
    schema-checked like every timing (a string, null, array, boolean, negative or over-the-24 h-ceiling value is `EXPORT_RECORD_INVALID`, never read as absent). A published worker total is also **inside the `llrawproc_ms` bracket that wraps the
    worker call** (inside `producer_frame_ms` when there is no bracket): `EXPORT_STAGE_CONTAINMENT_MISMATCH`. Every containment comparison (means, disjoint groups, pairs, the wall, each frame) is made in
    unrounded decimal arithmetic on exact decimal means against the exact limit (5 % + 1 ms) plus ONE epsilon of 4e-7 ms, four tenths of the 1e-6 ms the writers emit (the published rows keep their
    6-place means and the 6-place `wallSeconds`, but the gate never rounds the limit and the figure to that precision first: that let an overrun of a full emitted increment read PASS; the wall limit is
    built from the DONE `elapsed` exactly as the log wrote it, up to 9 decimals, plus half its last printed place (r5 of `EXPORT-RENDER-PIPE-TIMING-1`), never from the rounded `wallSeconds`; the epsilon is a policy choice, not a correction of decimal arithmetic), so a figure exactly at the documented tolerance
    is accepted at any magnitude and a mean a sub-precision hair (under four tenths of an increment) past it is not refused, while an overrun of half an increment or more is. Writer, receipt re-derivation and the reader share `Get-DvExportEvidence`, so all three apply it under empty and shipped criteria.
  * ProRes: the denominator is the mean `processed16_total`, the timed per-frame work. The top-level stages are `debayered_frame` and `processing`.
    `raw_uint16` and `llrawproc` nest inside `debayered_frame`, and `llrawproc_dual_iso` nests inside `llrawproc`. The batch's `DONE elapsed` starts before the clip opens
    and also times finish, verify and probe, so it is never a denominator.
  * **ProRes pipe, drain and verify (`EXPORT-RENDER-PIPE-TIMING-1`).** Under `MLVAPP_STAGE_TIMING` the rendered path also emits `llrawproc_dual_iso` per frame (the CDNG
    profile's `llrawproc_dual_iso_ms` by the same name, `0.000` on a frame no dual-ISO ran on), `export_pipe_write` per frame (and `export_scale` when the frame plan is scaled),
    and `export_pipe_drain` and `export_verify` once per clip on its last frame. The per-frame stages are held to `processed16_total`'s frames like every other stage
    (`EXPORT_STAGE_WINDOW_MISMATCH`); the pipe stages follow `processed16_total`, so they are published with no share of it (`largestStage` is unchanged). A once-per-clip stage
    recorded twice is `EXPORT_RECORD_INVALID`, and one on another frame is `EXPORT_STAGE_WINDOW_MISMATCH`; both are listed under `clipRows`. `processed16_total`, plus
    `export_scale` and `export_pipe_write`, plus (drain + verify) / frames exported, must fit inside the batch wall per frame. `untimedPerFrameMs` is the wall per frame minus that
    sum, so what is left is clip open, receipt apply, frame plan and ffmpeg start, from BATCH-SCALE-POOL-HOIST-1 on the start of a scaled clip's one scale pool (see `export_scale` below), the diagnostics read and teardown between the drain and the verify, and the publish.
    `dualIsoClassAgrees` / `dualIsoActiveFrames` are read over `llrawproc_dual_iso` (from r3 they fail closed, see below), and `renderPipeTimed` is true when the pipe write is on every timed frame with one drain and one verify. Both ProRes legs gate
    `dualIsoClassAgrees eq true` and `renderPipeTimed eq true`. A stage log from a build before that card has none of these stages: both metrics are null with a
    `CouldNotCheck` naming that, no problem is added, and `untimedPerFrameMs` is the wall per frame minus `processed16_total` as before. **One exception
    (`EXPORT-RENDER-PIPE-TIMING-2` r4, sol r4 H-DOC):** a PRESENT `RENDER_START` is read by the line grammar and its bindings on every ProRes route, an older or unnamed
    build included (`DualVenueRunner.psm1`, `if ($pipeRoute -or $batch.start.count -gt 0)`), and the capture is `INVALID` when it fails; an absent one adds nothing there.
    From r2 the reader also holds the log to the producer's own sequence and declaration: each `llrawproc_dual_iso` record on a frame that carries `llrawproc` is the record
    right after an `llrawproc` record of that frame and fits inside it; the drain follows every per-frame record and the verify follows the drain (`EXPORT_RECORD_INVALID`);
    `RENDER_START` is read whole, once, for the clip `DONE` names, before `RENDER_VERIFIED` and `DONE`, and its cut is the frame window (the loop times frames
    `cutIn - 1 .. cutOut - 1`, `EXPORT_STAGE_WINDOW_MISMATCH` otherwise). The build identity (the job summary's `sourceCommit`) is classed from that commit's own
    `src/debug/StageTiming.h`: a build that defines these stages with a log carrying none of them is an incomplete capture (`EXPORT_PROFILE_ABSENT`), a build that does not
    with a log carrying them is `EXPORT_PROFILE_FOREIGN`, and a build this repository cannot name keeps the reading above (with the same exception: a present
    `RENDER_START` that fails the grammar or its bindings is `INVALID` on an older or unnamed build too).
    **Batch-line rule G and one verdict (`EXPORT-RENDER-PIPE-TIMING-3` r1, sol r4 B1-B4).** The producer prints the clip, `out=` and `container_probe=` unescaped, so a
    line alone is ambiguous; the writer is not changed. *G1:* `DONE`'s clip is positional (the text between the tag and the right-peeled `exported= skipped= elapsed=`), never
    field-parsed, so `take elapsed=1.0` is a legal clip. It is bound to a witness per format: on ProRes, `RENDER_START` and `RENDER_VERIFIED` must start with
    `<tag> <clip> ` (every ProRes route requires `RENDER_VERIFIED`); on CDNG, every DNG leaf the manifest names (`first.name`, `last.name`) is `<clip>_<frame>.dng`, the
    one form the batch route writes (r2: `BatchRunner.cpp:1393` passes `CODEC_CNDG_DEFAULT`, so `CdngSequenceExport.cpp:269-271` names the frames; the dated form at
    `:275-280` is never written on this route and is refused, since it let a foreign clip's standard leaves certify `DONE view-0`), and both endpoints' stems (the leaf
    less its trailing `_<frame>.dng`) are that clip, or the capture is `EXPORT_BATCH_LOG_UNREADABLE`. No output to bind (no manifest, count 0) adds nothing. *G2:*
    every field key appears at most once per line. A space-delimited token of the verbatim `out=` / `container_probe=` value that starts with that key's `=`, or with another
    key of the line followed by a value of that field's shape, is that field named again (`INVALID`). The domain is fail-closed: a real path whose space-delimited component
    reads as a field of its line in that field's shape is refused, never read as PASS (`C:/kit dimensions=archive/ffprobe.exe` is still clean). The job builds both paths
    under its scratch root from validated tokens. *G3:* the no-probe sentinel rule is unchanged and runs first. *One verdict:* the line order, the `out=` leaf, the verified
    dimensions and the CDNG clip witness are one module function, `Get-DvBatchExportBindingProblems`. The central reader and the Bachelor job
    (`export-stage-job.ps1`, which embeds it verbatim with the declaration reader and its tables) both call it, so a run whose shared bindings fail is
    `EXPORT_OUTPUT_MISMATCH` at the venue, never `EXPORT_CAPTURED`. Parity covers those bindings only (READER-HARDENING-1 r1, sol r2 B2). Three checks are
    central-only, so the job can print `EXPORT_CAPTURED` where the central reader returns `INVALID`: an absent `RENDER_START` (the job reads it only when present,
    key3 r1 row 1), `scaled=true` with no `export_scale` timed (`EXPORT_PROFILE_ABSENT`), and timing outside `cutIn` / `cutOut` (`EXPORT_STAGE_WINDOW_MISMATCH`;
    the last two are pinned by a test). The receipt still reads `INVALID`: the leg's verdict is the central re-derivation (`Invoke-VenueLeg.ps1:760`, `:780`).
    CDNG `<frame>` (sol r2 B1) is a `uint32` padded to six digits: six digits, or seven to ten with no leading zero, at most `4294967295`.
    From r3 `RENDER_START` must also be the ProRes producer's own declaration: `codec=prores container=mov` (the strings `BatchRenderedVideoPlan.h` names for ProRes and
    Mov), source and output dimensions above 0, and an fps that is a finite decimal above 0. Anything else is `EXPORT_PROFILE_FOREIGN`.
    **Dual-ISO fails closed (r3) without the applied signal.** A `llrawproc_dual_iso` time above 0 is the time of the dual-ISO *attempt*. `llrawproc.c` times the attempt,
    and `dualiso.c` can refuse the reconstruction inside it (a receipt's `dualIsoInterpolation 2`). The time alone is no proof the reconstruction was *applied*. So a
    ProRes log with no outcome marker (below) and any frame timed above 0 has `dualIsoActiveFrames` and `dualIsoClassAgrees` null, with `CouldNotCheck`
    `DUALISO_APPLIED_UNKNOWN`, and a dual-ISO leg's shipped `dualIsoClassAgrees eq true` fails on that typed reason. A run timed 0 on every frame ran no reconstruction: the
    class is readable (a dual-ISO leg is `CLIP_CLASS_MISMATCH`). A no-dual-ISO leg whose run attempted dual-ISO stays `CLIP_CLASS_MISMATCH`. The CDNG profile's
    `active = ms > 0` rule above is unchanged (successor `EXPORT-CDNG-DUALISO-APPLIED-SIGNAL-1`).
    **The applied signal (`EXPORT-RENDER-DUALISO-APPLIED-SIGNAL-1`).** `llrawproc.c` records each run's dual-ISO outcome on its thread (`llrpGetLastDualIsoOutcome`:
    applied, attempted and not applied, or not attempted), and `video_mlv.c` writes one marker record right after each `llrawproc_dual_iso` record:
    `llrawproc_dual_iso_applied`, `llrawproc_dual_iso_not_applied` or `llrawproc_dual_iso_not_attempted`, always `ms=0.000`. Markers carry no share and no nesting. A
    marker that does not directly follow a `llrawproc_dual_iso` record of its frame, a second marker after one record, or a marker figure that is not a zero is
    `EXPORT_RECORD_INVALID`. Any marker means the log carries the signal, and then it is read instead of the time. It must mark exactly the frames `processed16_total` is
    timed on (otherwise both metrics are null with `DUALISO_OUTCOME_WINDOW_MISMATCH`, and from r3 the run is INVALID with the problem
    `EXPORT_STAGE_WINDOW_MISMATCH: DUALISO_OUTCOME_WINDOW_MISMATCH: ...`, an incomplete capture, whatever the criteria). On a dual-ISO leg: every frame applied gives `dualIsoActiveFrames` = N and
    `dualIsoClassAgrees` true; any frame not applied is a FAIL typed `DUALISO_NOT_APPLIED` (agrees false, `dualIsoActiveFrames` = the applied count,
    `dualIsoNotAppliedFrames` = k); a frame whose markers disagree, or applied frames beside not-attempted ones, is a FAIL typed `DUALISO_OUTCOME_MIXED`; every frame not
    attempted is `CLIP_CLASS_MISMATCH`. On a no-dual-ISO leg any attempted frame is `CLIP_CLASS_MISMATCH`, and every frame not attempted agrees. The typed reason of a
    read-but-failing metric is `<metric>FailReason`, which `Test-DvCriteria` puts first in the failure text. The build identity decides too: a build whose
    `src/debug/StageTiming.h` defines `MLV_STAGE_LLRAWPROC_DUAL_ISO_APPLIED`, beside a log with `llrawproc_dual_iso` records and no marker, is an incomplete capture
    (`EXPORT_PROFILE_ABSENT`, never the r3 reading); markers beside a build that cannot write them are `EXPORT_PROFILE_FOREIGN`.
    From its r3 the marker is bound to the run it reports. "Directly follows" is among the records **of its frame**: the MLV cache threads decode frames side by side, so
    the stream interleaves frames, but one run's `llrawproc`, `llrawproc_dual_iso` and marker are one thread's notes, in that order. A marker is `EXPORT_RECORD_INVALID`
    when its `llrawproc_dual_iso` record does not itself directly follow that frame's `llrawproc` record (the parentless dual-ISO leaf stays a timing rule and never feeds
    the signal), and a `not_attempted` marker after a `llrawproc_dual_iso` time above 0 is `EXPORT_RECORD_INVALID` too (`llrawproc.c` adds to that time only inside an
    attempt). `DUALISO_NOT_APPLIED` and `DUALISO_OUTCOME_MIXED` are the run's product failure: `Get-DvExportOutcome` returns that FAIL before it reads the leg's
    criteria, so no criteria (or `dualIsoClassAgrees eq false`) turn it into a PASS. A marker-free log keeps the base reader's `DUALISO_APPLIED_UNKNOWN` text byte for
    byte, so a receipt written before the signal re-derives the same metrics. On the producer side, `dual_iso` 1 (full) and 2 (preview) are the only modes:
    `llrpSetDualIsoMode` (and the playback runtime setter) store any other value (a receipt can carry any integer) as 0, so every reader, pixel repair included, runs it
    as `dual_iso` 0 and the run is `not_attempted` with a zero time. The build class reads a build's `StageTiming.h` once and decides both macros from those bytes.
    **r4: the reader follows the real, pipelined producer.** Both r3 Bachelor ProRes legs on `04004b4e` (receipts `82f50eaf`, `43d898b5`) read INVALID on the reader's
    own rules. Before the frame loop's first write, the MLV cache threads decode frames and run `llrawproc` on them without dual-ISO (`not_attempted`, no render), and
    they interleave in the log (frames 0..11 of M16-1243, 0..31 of M16-1456). The loop then renders each of those frames again. The loop itself is one thread
    (`BatchRunner.cpp`: render, scale, write, frame by frame). Three rules now read that shape, each per frame:
    * **Order.** The frame loop's order is held per frame: no scale or write before the frame's `processed16_total`, one total, at most one scale (before the write),
      nothing of the frame after its total but its scale and write, and nothing after its write. Every frame with a record must be written. Records of other frames may
      come in between. The writes still come once each in rising frame order, since one loop writes them.
    * **Pairing.** A `llrawproc_dual_iso` record pairs with the previous record **of its frame**, which must be `llrawproc`. It is never paired with the line before it.
    * **Outcome.** A rendered frame's dual-ISO outcome comes from the runs of its *render's* decode. That decode starts at the frame's last `raw_uint16` record before
      its `processed16_total`. A marker from an earlier decode of the frame (a cache-thread prefetch) is still held to every marker rule, but it never makes the frame
      `DUALISO_OUTCOME_MIXED`, and it never rescues a render that did not apply. Two runs inside the render's own decode that disagree are still `mixed`.
    * **Fix 1 (adversary `25ae968d`).** In a log that carries the applied signal (an outcome marker or a render-decode mark), an earlier decode's timings are never
      summed into the frame's stage figures (A1). A marker-free log is a build's from before that signal, and its earlier decode is summed into its stage as the base
      reader summed it (`raw_uint16` 9 + 9 reads 18), so a base-written receipt still replays over its log (EXPORT-RENDER-DUALISO-APPLIED-SIGNAL-2 r2, hub option
      (a)); it is still kept out of the render decode's window, leaves and per-frame containment, and the start-up skip below needs the signal too. An earlier decode ends at its last
      `llrawproc` record, dual-ISO record or marker before the render's `raw_uint16`. A frame carrying only a whole decode run (`raw_uint16` and `llrawproc`), outside
      the written frames, is a start-up decode of a cache thread. It is skipped by the order and kept out of the sums; a lone stray record is still refused (A2).
      The render decode must come after the write that precedes its `processed16_total`, because the loop decodes a frame only after writing the one before. It must
      also fit inside its `debayered_frame`. Otherwise the frame has no decode of its own render: `EXPORT_RECORD_INVALID` (A3). The render-only records
      (`debayered_frame`, `processing`, `processed16_cache_store`, `processed16_total`, `export_scale`, `export_pipe_write`) are one block per frame (A4). `%:` is read as
      `#` in `StageTiming.h` (A5). In `dualiso.c`, a preview with no regression sample (weight 0, so `a` and `b` are NaN) returns 0 before the rowscale: `NOT_APPLIED`,
      and the frame stays as decoded (A6).
    * **r5: the render-decode mark (adversary `22d1a0a7` A1).** Position alone could not tell a cache thread's decode from the render's. Example: a frame whose only
      decode is a cache thread's run, placed before the first write, read as its render. `video_mlv.c` now writes one `llrawproc_dual_iso_render ms=0.000` record
      (`StageTiming.h` `MLV_STAGE_LLRAWPROC_DUAL_ISO_RENDER`) right after the outcome marker. It writes it for each `llrawproc` run made while the render's
      `getMlvProcessedFrame16` entry is on the thread (a thread-local depth), and never for a cache thread's run. The reader rules on the mark:
      * **What counts as a mark.** A 0.000 record that directly follows (among its frame's records) an outcome marker closing one `llrawproc` run of that frame, before
        the frame's `processed16_total`. Anything else is `EXPORT_RECORD_INVALID`.
      * **Outcome.** A frame's outcome is read from its marked runs only. The render decode starts at the frame's last `raw_uint16` before the first marked run.
      * **Unmarked runs.** Every unmarked run is held to the marker rules, then set aside for the outcome and kept out of the sums, wherever it lies.
      * **Missing mark.** When the log carries the applied signal, a frame its render closes with no marked run is `EXPORT_RECORD_INVALID: DUALISO_RENDER_MARK_MISSING`,
        and the class is not read. A log from a build without the mark (`22d1a0a7` and earlier) is refused that way too, so its legs are re-run on a build that writes it.
    * **r6 (sol r5 B1-B3).** One rule now decides whether the class is published at all:
      * **Unreadable signal.** If any tagged record does not conform, the read is `EXPORT_RECORD_INVALID` and every dual-ISO class metric is null with that reason. This
        covers a malformed or negative figure, a misplaced or repeated mark, and a stage named like the dual-ISO signal that is none of its records (for example
        `llrawproc_dual_iso_appplied`). The receipt writer stores the reader's metrics, so it never copies a class out of an INVALID read.
      * **Foreign evidence.** Render-decode marks beside a build whose `StageTiming.h` lacks `MLV_STAGE_LLRAWPROC_DUAL_ISO_RENDER` (such as `22d1a0a7`) are
        `EXPORT_PROFILE_FOREIGN`. The same rule applies to outcome markers beside a build without the applied-signal macro. In both cases the class is null.
      * **Linear reader.** The stage-log reader indexes writes, other-run spans and render-decode sums in single passes. Its cost grows linearly with the record
        count, so a 100,000-frame window no longer means 10 billion comparisons.
    * **r8 (sol r7 B1, B2 = fable r7 B1).** Two more rules:
      * **Per-frame render containment never depends on one optional stage.** Every frame the render closes is held, whether or not it has a `raw_uint16` record. The
        decode is built from the stages present: `raw_uint16`, or else its `disk_read` + `decompress`; plus `llrawproc`, or else its `llrawproc_dual_iso` leaf. One frame
        whose decode does not fit its `debayered_frame` (`processed16_total` when it has none) is `EXPORT_RECORD_INVALID` and the class is unread. A mean over the other
        frames never hides it.
      * **Ambiguous attribution.** The render-decode mark is a separate record, so a same-frame run written between a run's outcome and its mark would make the mark
        follow the wrong run. An unmarked run of a frame that attempted dual-ISO (`applied` or `not_applied`) before that frame's mark is
        `EXPORT_RECORD_INVALID: DUALISO_ATTRIBUTION_AMBIGUOUS`. The class is then a typed null, never PASS and never FAIL. A `not_attempted` unmarked run (the cache threads'
        start-up pass) is still set aside. A native record that joins the outcome and the mark is the successor card `EXPORT-RENDER-DUALISO-MARK-ATOMIC-RECORD-1`.
    **Writer facts kept from the #908 split (writer r11-r12).** One run's records (`llrawproc`, `llrawproc_dual_iso`, the outcome marker and the render-decode mark)
    reach the stream in one write (`StageTiming.h` `mlv_stage_timing_note_group`, r12, adversary b6751c6b A1), so a run on another thread lands before or after them and
    never between them. `ReceiptApplier.cpp` also treats any `dual_iso` value other than 1 or 2 as 0. A no-fit preview refusal writes nothing, so the frame stays as it
    reached the preview, after the run's earlier raw corrections (adversary 47510cb1 A2); on a restricted-range LJ92 frame that includes the mode-2 range pre-scale.
    **r9 rules carried with the reader.** A render frame whose set-aside records hold more than one record of a raw stage its render decode does not note itself is
    `EXPORT_RECORD_INVALID: DUALISO_OTHER_RUN_SPAN_AMBIGUOUS` (class unread). Only a decode record is set aside as an earlier decode's: a render record inside that span
    is `EXPORT_RECORD_INVALID`. The per-frame decode fits the frame's smallest `debayered_frame` (or `processed16_total`) record, never the sum of repeated ones.
    **EXPORT-RENDER-DUALISO-APPLIED-SIGNAL-2: one normalizing rule (eb3ca0bd A1, A2).** (1) The earlier-span refusal iterates EVERY foreground record, tabled or not:
    the six render-only stages (`debayered_frame`, `processing`, `processed16_cache_store`, `processed16_total`, `export_scale`, `export_pipe_write`, one list shared with
    the frame-order check). An untabled `processed16_cache_store` inside an earlier decode's span is `EXPORT_RECORD_INVALID` (A1). (2) Every containment reads the full
    parent set: a frame's summed `raw_uint16_disk_read` + `raw_uint16_decompress` fit inside EACH `raw_uint16` record of its render decode (its smallest), never the sum
    of repeated records (A2), as the decode fits each `debayered_frame`.
    From r5 a run timed `0.000` on every frame is not read as agreement on a **no**-dual-ISO leg either: the figure is rounded to the microsecond (`StageTiming.h` `%.3f`),
    so an attempt under half a microsecond prints it too. That leg's `dualIsoClassAgrees` is null with `DUALISO_APPLIED_UNKNOWN`, while a dual-ISO leg's all-zero run is still
    `CLIP_CLASS_MISMATCH` (no reconstruction takes under half a microsecond).
    From r6 that mismatch's detail reports the observed rounded figure (`0.000 ms on every one of N timed frame(s)`) and what it shows (no frame was reconstructed). It
    makes no claim that no attempt ran, since the rounded timer cannot show that.
    **r5 evidence binding.** The frame loop's order now also refuses a second `processed16_total` on one frame and a frame that is recorded but never written
    (`EXPORT_RECORD_INVALID`). `RENDER_START` `out=` must name the `.mov` the output manifest lists (the file leaf of the path), and `RENDER_VERIFIED` `dimensions=` must be
    the declared `output=`; otherwise `EXPORT_OUTPUT_MISMATCH`. From r6 `dimensions=` is a required field, read at the producer's token position (between
    `decoded_frame_bytes=` and `bytes=`, `BatchRunner.cpp`). A line without it there is `EXPORT_OUTPUT_MISMATCH`. Text later on the line, such as a
    `container_probe=` path that contains ` dimensions=`, never counts as the field. The declared fps lies inside the producer's uint32-over-uint32 range as QLocale prints it
    (`2.32831e-10 .. 4.29497e+09`); otherwise `EXPORT_PROFILE_FOREIGN`. The wall gates (CDNG and ProRes) build their limit from the largest wall the printed `DONE elapsed`
    rounds from, the figure plus half its last printed place (`elapsed=0.3` is a wall up to 0.35 s; the producer prints tenths), and the ProRes means are taken over each
    record's exact decimal figure, never a double. In a build from before BATCH-SCALE-POOL-HOIST-1 every scaled frame has an avir worker pool of its own, and
    `export_scale` is stamped after the avir worker pool's scope closes, so it includes the pool's start and join, and the untimed residual holds neither. From that card on one
    pool serves the whole clip and `export_scale` times the resize call only. The pool's start, at the first scaled frame, is in the untimed residual. Its join comes after
    `DONE`, so it is in no figure of the clip. The `export_scale` figures of the two kinds of build cannot be compared. The `untimed` text of the stage table is the same for
    both and does not name the pool: a receipt is compared with the whole table, so a changed text would refuse every older receipt with pipe stages.
* **Time budget** (`Get-ExportJobTimeBudget`): the job timeout is one margined identity read of the clip (at the measured cold rate), plus the quiescence
  samples (3 x 12 + 30 = 66 s), plus the export wait, plus a fixed 600 s margin. The export wait is `max(900, 4 x maxFrames)` s plus another identity-read
  allowance, for the app's own re-read. The export wait is the job's own `WaitForExit`, so the smoke runner's 3600 s process ceiling does not cap it.
  **The shared 3600 s smoke ceiling is still enforced on the read allowance** (CoS I1): `export-stage-job.ps1` calls
  `Get-AttrCudaLegTimeBudget -ShareSmokeCeiling` (`AttrCudaArtifacts.psm1`) with every fixed second at 0. The only effect of that switch on an export is the
  **refusal**: when even the **minimum** identity read of the clip (input MB divided by the cold rate, no margin) is over 3600 s, `Get-AttrCudaLegTimeBudget` throws
  `ATTRCUDA_TIMEBUDGET_EXCEEDS_SMOKE_CEILING`, which `Get-ExportJobTimeBudget` catches and reports as `DUAL_VENUE_EXPORT_TIME_BUDGET_EXCEEDED` ("outside the cold-read
  budget model"); the generator writes no job. The function also returns a clamped `appReadAllowanceSec` (held to 3600 s), but the export
  does not use it: `Get-ExportJobTimeBudget` takes the margined, unclamped `identityReadSec` for both the job's read and the export wait's re-read allowance,
  so a clip whose margined read is over 3600 s but whose minimum read is not still gets the longer budget. A time budget above that ceiling is open successor work (A2).
  A budget the **agent** would refuse (`jobTimeoutSec` plus the runner's 120 s submit margin past the agent's 86400 s cap) is refused with
  `DUAL_VENUE_EXPORT_TIME_BUDGET_EXCEEDED` **before any claim or lease**: `Invoke-VenueLeaseBatch.ps1` asks the generator's `-PreflightBudgetOnly` mode
  (the same `Get-ExportJobTimeBudget`, over the resolved clip's real size) in its preflight for every form (`-LegPlan` item, `-LegSet`, `-LegSpec`) and ends
  `EXPORT_TIME_BUDGET_EXCEEDED` with nothing submitted. When this host cannot resolve the clip (its size is unknowable), the preflight asks for the clip-independent floor
  (`-DescribeTimeBudgetBytes 0`, the same function with no identity read). A window whose floor alone is past the cap (for example `maxFrames=100000`) is refused the same
  way. A floor that cannot be evaluated (the floor child ends with no answer) is refused `EXPORT_BUDGET_PREFLIGHT_FAILED`. A window whose floor fits is not refused there,
  and the leg's generator still refuses the unresolvable clip.
  If the preflight cannot read or parse the leg spec it is checking (for example a transient sharing violation after the shape check read it), the batch does not skip the
  budget check: it refuses with `SPEC_READ_FAILED`, before any claim or lease, in every form.* **Frame window**: `EXPORT_CAPTURED` asserts the batch exported the requested `maxFrames`. A different count is `INVALID` (`EXPORT_FRAMES_MISMATCH`) unless the leg's
  criteria carry `framesExported eq <maxFrames>`, which then decides (the shipped legs: `FAIL`). A criterion that only names the metric (`ge 0`, `ne`, `le`, `eq` of
  another value) never switches the check off. Repeated stage-timing records for one frame are summed, and the per-frame sum is held to the same 24 h ceiling as one record
  (`EXPORT_RECORD_INVALID`), so a frame is never silently dropped from a mean.
* **Outcomes**:

  | Job result | Outcome |
  |---|---|
  | `EXPORT_CAPTURED`, exit 0, evidence binds, dual-ISO class agrees | `PASS` or `FAIL` from the criteria |
  | `EXPORT_CAPTURED` with a non-zero exit; a dual-ISO class mismatch (`CLIP_CLASS_MISMATCH`); a profile from another build; output count disagreeing with `[BATCH] DONE`; a profile or stage log with no stage figure (no `producer_frame_ms`, or no `debayered_frame` / `processing` under `processed16_total`); an output manifest that does not say `deleted: true` (`EXPORT_OUTPUT_NOT_DELETED`); a `summary.json` whose `venue` (the host the job measured on) is not the receipt's venue | `INVALID` |
  | `EXPORT_TIMEOUT` (40), `EXPORT_NO_FRAMES` (41), `EXPORT_FRAMES_SHORT` (42), `EXPORT_EXIT_NONZERO` (46) | `FAIL` |
  | `EXPORT_PROFILE_ABSENT` (43), `EXPORT_OUTPUT_MISMATCH` (44), `EXPORT_KILL_UNCONFIRMED` (48: the export timed out and the job could not confirm the app's process tree dead, so it asserts nothing about the product) | `INVALID` |
  | `EXPORT_TOOLING_ABSENT` (45) | `VENUE_TOOLING` |
  | a length refusal (`CLIP_TOO_SHORT`, `CLIP_LENGTH_UNKNOWN`, exit 47); an owner-footage or work-dir refusal (exit 19/20/21/22/24/28); no `RESULT=` line; any other token | `INVALID` |
  | `VENUE_NOT_QUIESCENT` (12) | `VENUE_NOT_QUIESCENT` |

## Requested scale and rendered scale

A leg's `scaleFactor` is the playback scale it **requests**. It is not necessarily the scale the app **renders** at. Until PLAYBACK-CUDA-HONOUR-SCALE-1 the CUDA
texture route clamped every requested scale other than 1 to 1 (three production receipts of `m16-1243-look` on CUDA logged
`playback_scale_clamped_for_gpu_texture_route requested=4 effective=1` and `scale_active_last=1`). It now **honours 2 and 4**: the GPU reconstructs the
dual-ISO frame at the preview size (`mlvDualIsoGpuPreviewScaleReconPlan`) and ends with a same-colour ISO-period notch that removes the 4-row dual-ISO mesh
(a recon DLL without `igpu_recon_set_reduced_iso_notch` makes the plan refuse with "recon DLL lacks the reduced ISO notch"); the reduced Bayer is shrunk on phase-correct same-colour, same-ISO-row tent bins (`pl_downsample_bayer_to_bayer_phase_tent`; both the GPU and the CPU reduced plans use it at x2 and x4 and x8 keeps its decimator, `plan->phaseTentShrink` in `src/mlv/video_mlv.c`; counted with its mean time in `playback_smoke.reduced_phase_tent_summary`), which removes the 2-column comb the old decimator's off-site Gr/Gb gave AMaZE, so the r3 horizontal [1,2,1]/4 AMaZE filter is off (`kReducedHnyquistOnReducedPresents = 0`; with it on, an AMaZE DLL without `igpu_amaze_debayer_set_reduced_hnyquist` is refused, counted in `playback_smoke.reduced_hnyquist_summary`), decided once per play session and logged as
`playback_scale_gpu_texture_route_session requested=<S> effective=<S or 1> reason="..."`. Scale 8 and any session the plan refuses keep the clamp
(`platform/qt/MainWindowGpuPreviewPolicy.h`, pinned by `tests/gui/test_gui_smoke.cpp`), and `scale_active_last` reports the scale actually reconstructed, so a
session that fell back reads 1, never the request.

* **Every receipt carries a `scale` block** (also on a refusal, where the rendered scale is `UNKNOWN`): `requestedScale` (the spec's), `effectiveScale`
  (what the app rendered at, read from its own run log: `scale_active_last` on the measured session's summary line, else the effective= of the clamp
  line, else the string `UNKNOWN` -- never the request, never 1), `acceptedEffectiveScale`, `effectiveScaleSource` and a `verdict`.
* **A leg cannot PASS or FAIL under a scale it did not render at.** A capture whose rendered scale is not the accepted one -- or cannot be read -- ends
  `SCALE_NOT_HONOURED` (no signal, like `INVALID`), and `outcomeDetail` says both numbers. `Test-DvReceiptValid` re-derives the same verdict from the hashed
  run log and the committed spec, so a hand-written PASS over a clamped run is `INVALID` (`OUTCOME_NOT_DERIVED`).
* **A spec may declare the clamp**: `acceptedEffectiveScale.<backend>` (schema: optional, per backend) names the scale that backend is known to render at when it
  is not `scaleFactor`. A declared leg passes only when the app rendered at exactly that scale, the verdict is `DECLARED_CLAMP` (never `HONOURED`), and the outcome detail
  reads "requested scale 4, rendered at 1". Until PLAYBACK-CUDA-HONOUR-SCALE-1, `m16-1243-look`, `-look-cinematic`, `-speed` and the display-matrix scale-2/4 cells declared
  `cuda: 1`; they now declare nothing, so a CUDA run of them that fell back to scale 1 ends `SCALE_NOT_HONOURED` -- it never silently passes. A comparison against a
  pre-honour control runs the control from the control commit's own copy of the spec.
* **`m16-1243-look-scale2` runs cuda and cpu** and declares nothing: the owner's display-meter exposure path runs only when the *effective* playback scale is 2
  (`MainWindow.cpp`, `effectivePlaybackScaleFactorForRequest() == 2`), which both backends now reach.
* The job is generated with `-ExpectedScaleRequest <accepted scale>` so the smoke runner's own scale check is live (`-UsePersistedPlaybackSettings` leaves it at -1 otherwise). The
  runner compares the app's request after the clamp, so the value is the accepted *effective* scale, not the spec's request.

## Display matrix (standard playback benchmark)

Owner (2026-10-03, again 2026-10-05): playback benchmarks must not be full screen only. A leg has an optional `displayMode` (`"fullscreen"` | `"windowed"`; absent = full screen, so every
leg that existed before is unchanged, byte for byte and in its `legSpecSha256`). `windowed` makes the job pass the app's own `--windowed` (a normal maximized window with chrome, PR #248) through
the generator's `-DisplayMode windowed`; `fullscreen` passes nothing, so a full-screen job is the text it always was.

* **The receipt says what happened, next to the `scale` block.** `display` carries `requestedMode` (the spec's), `observedMode` (read from the app's own `gui_smoke.window_placement` line in the
  hashed run log, through the one shared parser `gui-smoke-display-identity.ps1`; `UNKNOWN` when the line is absent), `placementVerified`, the presented window (`windowWidth` x `windowHeight`, the
  preview area `previewWidth` x `previewHeight` inside it, and the screen `presentationPhysical*`, all as the app logs them), a `verdict` (`HONOURED` | `NOT_HONOURED` | `UNKNOWN`) and `blocks`.
  Every receipt carries it, a refusal included (observed `UNKNOWN`).
* **Fail closed.** A requested-windowed leg that ran full screen is **not a valid measurement**: the receipt ends `INVALID` with `DISPLAY_MODE_NOT_HONOURED` and both modes in `outcomeDetail`, never `PASS`
  or `FAIL` (and the reverse: a full-screen leg that ran windowed). A leg whose spec **names** a mode also ends `INVALID` when the log cannot confirm it, or when the app did not verify the placement
  (`verified=0`). A legacy spec (no `displayMode`) keeps its old behaviour when the line is absent (`UNKNOWN` does not block it). `Test-DvReceiptValid` re-derives the same verdict from the hashed log and the
  committed spec (`DISPLAY_MODE_NOT_HONOURED`, `DISPLAY_NOT_FROM_EVIDENCE`, and `INCOMPLETE` for a named mode with no `display` block).
* **The standard leg set** is `legsets/display-matrix.json`: the owner clip M16-1243, Look Assist Cinematic, `{fullscreen, windowed}` x `{scale 1 = full, 2 = half, 4 = quarter}` x `{cuda, cpu}` = **12 cells**.
  Each cell is an ordinary committed leg spec (`legs/m16-1243-display-<mode>-s<scale>.json`, six specs, each listing both backends); the set only names them. Why a set file and not one matrix spec the
  runner expands: a receipt is bound to a committed spec by its sha256 (`Find-DvCommittedLegSpec`), so a cell that is not a committed spec could never validate. The CUDA texture route honours scales 2 and 4
  (PLAYBACK-CUDA-HONOUR-SCALE-1), so no cell declares a clamp: a CUDA cell that rendered at full resolution reads `Half res (0.5x)->Full res (1x)` or `Quarter res (0.25x)->Full res (1x)` in the summary table (receipt fields stay the numbers `2`/`4` and `1`) and ends `SCALE_NOT_HONOURED`.
  Roles are declared in `venues.json` (`DUAL-VENUE-DISPLAY-MATRIX-1`: Bachelor acceptance, Ultra-Magnus supplementary).
* **Run it** (one entry point, the same script; `-LegSet` and `-LegSpec` are different parameter sets):

  ```
  # the plan alone: no venue, commit or build needed, nothing generated or submitted
  pwsh -NoProfile -File tools\profiling\dual-venue\Invoke-VenueLeg.ps1 -LegSet display-matrix -PlanOnly -Repeats 3
  # the run: every cell, 3 repeats, interleaved (36 legs); -Backend cuda|cpu keeps only that backend's cells
  pwsh -NoProfile -File tools\profiling\dual-venue\Invoke-VenueLeg.ps1 -LegSet display-matrix -Repeats 3 `
      -Venue bachelor -SourceCommit <40-hex> -BuildManifestSha256 <64-hex>
  ```

  Repeats are **interleaved**, as the 2026-10-03 matrix was run: repeat 1 walks the cells forward, repeat 2 walks them back, repeat 3 forward again, so a drift of the host lands on both ends of every
  comparison. Each leg runs through the single-leg runner as a child process and writes its own receipt exactly as a lone leg does (a leg that ends in any outcome is a row; the walk does not stop).
* **One summary table** (`<main checkout>\.claude-state\dual-venue\legset-summaries\<set>-<venue>-<stamp>\summary.md`, with the rows in `summary.json`, and printed): a row per cell, aggregated over the
  repeats: measured / ran, **presented fps** (median, min-max), **timeline fps after the first present** (`pace_summary`; the plain `timeline_fps` counts the wait for the first frame as playback),
  **render_work ms**, **dual-ISO ms** (`cpu_summary`), requested -> **effective scale**, observed display mode and the **observed window size** (the app window, with the preview area in it), and the
  outcomes. The numbers are read from each leg's hashed app log, only for a `PASS`/`FAIL` receipt whose log still hashes to it. Production receipts stay **advisory** (see above): the table is a benchmark
  summary, not a verified `PASS`. The first live matrix runs belong to the next playback card; this card ships the tooling and a dry-run plan.

## How to add a leg

1. Copy `legs/m16-1243-speed.json` (or `m16-1243-look.json`, `m16-1243-look-scale2.json`); give it a new `legId`, the `card` that needs the
   evidence and a **consented clip id**. The file validates against `leg-spec.schema.json`. The id needs an
   owner-typed record for each venue that will run it (see "Long clips only").
2. Declare the **roles before the first byte** (kernel K5): add the card to `venues.json` `roles`
   (`bachelor: acceptance`, `ultra-magnus: supplementary` for a card whose acceptance venue is Bachelor).
   A card the table does not name gets `defaultRole` (`supplementary`) on both venues.
   A leg may name a `displayMode` (`fullscreen` | `windowed`; default full screen): see *Display matrix (standard playback benchmark)*, which also says how to add a leg to a leg set.
   A `scaleFactor` of 8 on a `cuda` backend needs `acceptedEffectiveScale.cuda: 1`, because the texture route still clamps x8 (a test enforces it); scales 2 and 4 declare nothing.
3. Put the pass criteria per **role** and per **backend** in `criteria`: `{metric, op, value}` triples
   over the metrics copied verbatim from the job's `summary.json` (`rows`, `gpuFramesTotal`, `cpuFrames`,
   `lookAssistForced`, `presentMon*`, ...). An empty list is informational. A metric the job did not
   write *fails* the criterion -- a missing number is never a passing number.
4. `legSpecSha256` is the sha256 of the file's bytes with line endings normalised (CRLF -> LF), so editing a leg makes a new
   subject and a CRLF checkout does not.

## How to run a leg on a venue

Stage the **same build** on the venue first (assemble once; stage with `playback-attr-3-cuda-stage-job.ps1`
and `attr3-stage-smoke-runner-job.ps1` using `-AgentRoot` from `venues.json`). The runner refuses --
`DEVICE_UNAVAILABLE` -- to substitute a different build. The consented clip is resolved and verified by the job
at the venue, by id; the runner never stages, opens or names it.

```powershell
pwsh -NoProfile -File tools\profiling\dual-venue\Invoke-VenueLeg.ps1 `
    -Venue ultra-magnus -LegSpec tools\profiling\dual-venue\legs\m16-1243-look.json `
    -SourceCommit <40-hex> -BuildManifestSha256 <64-hex of the staged build.json> -Backend cuda
```

A refused leg (fixture id, no consent record for this venue, window under 20 s, an unresolvable id) writes a
receipt with `refusal: <TOKEN>` and `DEVICE_UNAVAILABLE` (no signal) and submits nothing.

Add `-HealthOnly` to probe a venue and stop (the receipt is `UNRESOLVED` -- nothing was measured).
The last lines print `DVE_OUTCOME=`, `DVE_DETAIL=` and `DVE_RECEIPT_PATH=`. **Read the receipt, not the
exit code**: exit 0 means "a receipt was written", exit 2 means the receipt itself could not be written.

The runner no longer snapshots the venue's registry (round 3): master gives an automation run its own run-scoped settings
store, so the app neither reads nor rewrites the venue's `HKCU\Software\magiclantern.MLVApp`. The receipt proves it from the
run log (`playback.settingsIsolated`; a log that does not say `settings_store=run_scoped` is `INVALID`,
`SETTINGS_NOT_ISOLATED`, which also refuses a build that predates the isolation). `registry` is kept as a null field so a
round-2 reader still parses. `-ReceiptRoot` (production) and `-SheetCopyDir` must sit under a `.claude-state` directory: a
receipt, its evidence and a contact sheet name or show an owner clip's run and stay local.

Receipts land in `<main checkout>\.claude-state\dual-venue\receipts\<card>\<legId>\<venue>\<receiptId>.json`,
append-only (created with `CreateNew`; a repeat is refused, never overwritten). Copied evidence
(`summary.json`, `evidence-manifest.json`, the launcher's `result.json`, `logs\smoke-run.log`, `um-run.json` -- each sha256 named in
the receipt -- the contact sheet, and, on a failed smoke run, `smoke-stderr.txt` / `smoke-stdout.txt`) is under `.claude-state\dual-venue\evidence\<receiptId>\`, which in production must sit under
`.claude-state` too (the run log and result name an owner clip's run; they stay local like the receipt).

### Staging a commit on a venue (tracked: `Invoke-VenueStageNightly.ps1`)

`tools\profiling\dual-venue\Invoke-VenueStageNightly.ps1` is the tracked staging path (UM-REGULAR-BASELINE-STAGE-1). It runs the four steps
above in order: the DLL pair on Ultra-Magnus (harvested when its single-use JobId already built the sha), the assemble on the board host under
build-guard, the stage job, and the smoke-runner stage job. It stages at most one commit per night (default: the local `fork/master` ref, no fetch)
and is ready for one scheduled call (UM-REGULAR-BASELINE-SCHEDULE-1: fetch fork, this driver, then `Invoke-VenueBaseline.ps1` on exit 0).

```powershell
pwsh -NoProfile -File tools\profiling\dual-venue\Invoke-VenueStageNightly.ps1 [-Venue ultra-magnus] [-SourceCommit <40-hex>] [-WhatIf]
```

- The cache is the truth, read by name. A sha whose `<agentShare>\cache\playback-attr-3-cuda-<sha12>-build.json` is a sound staged build and whose
  smoke-runner dir is there is `STAGE_SKIP_ALREADY` and is never re-assembled. Sound is decided by the same read the stage reuse and the lease batch
  take (`Get-VenueStagedBuildManifest -VerifyArtifacts`; r4): a build.json with a claim the leg refuses is not "already staged". A re-assemble makes a new manifest (`assembledAtUtc`), so a spent default
  stage JobId whose cache does not hold the assembled manifest is re-staged under `-JobIdSuffix n<yyyyMMddHHmm>` (#508). Every `STAGE_OK` is
  re-hashed by name, and a mismatch is `STAGE_VERIFY_MISMATCH`.
- A staged build is never replaced (VENUE-STAGE-SAME-SHA-RESTAGE-GUARD-1). The driver reads the cache again just before the stage submission; a
  build that another stager staged during the assemble is reused (`STAGE_REUSED_EXISTING`, stage step `reused-existing`). The stage job also
  enforces this on the host for every stager: when the cache already holds a sound build of the sha, it reuses identical manifest bytes (exit 0)
  and refuses any other manifest with `STAGE_REFUSED_STAGED_OTHER_MANIFEST`, exit 7. Neither case writes the cache. Only a staged build that
  is not sound is replaced.
- The incoming manifest is judged before the cache is read (STAGE-JOB-MANIFEST-DLLPAIR-SHA-1). Once the stage lock is held, the stage job runs the
  leg job's own `Assert-AttrCudaBuildManifest` on the manifest it is about to publish. One the leg would refuse (no well-formed
  `dllPairManifestSha256`, another `sourceCommit`, a non-boolean `pendingSymbolPresence`, unparseable) prints
  `STAGE_REFUSED_INCOMING_MANIFEST sha=<12> reason=<code>` and exits 8 (step `incomingManifestJudge`), before any cache write and whatever the cache
  holds. Bytes that are not the ones the job was baked for are `STAGE_REFUSED_INCOMING_UNREADABLE`, exit 7, never a pass. A manifest that is not JSON at
  all never reaches the judge: the arrival read refuses it first as `manifestBinding`, exit 5, with nothing written.
- The receipt row (`<main checkout>\.claude-state\dual-venue\stage-nightly.jsonl`, schema `mlv-app/venue-stage-nightly/v1`) records
  `buildManifestSha256` as that by-name hash. It is the exact file `Invoke-VenueBaseline.ps1` and `Invoke-VenueLeg.ps1` hash.
- The night is reserved before it is spent. Before the first staging step, the driver appends a `STAGE_RESERVED` row (venue, `nightKey`,
  `sourceCommit`, a new `reservationId`). It flushes the row and reads it back. Every later row of that call carries the same `reservationId`.
- The once-per-night check counts `STAGE_OK` rows and reservations. A reservation holds its night for its sha whether its call ended
  `STAGE_OK`, failed, or never wrote its closing row (the call was killed, or its row was lost). For another sha that night:
  - `NIGHT_ALREADY_BUILT` (exit 0) when the holder ended `STAGE_OK`;
  - `NIGHT_RESERVED` (exit 52) otherwise. The hub then inspects the venue cache.

  The same sha resumes, and its row lists, under `reconciled`, every incomplete reservation it took over.
- Receipt I/O fails closed with `RECEIPT_IO_FAILED` (exit 51), never `STAGE_OK`/0, in three cases:
  - a receipt that cannot be read for the night check;
  - a reservation that cannot be persisted (nothing is staged);
  - a closing row that cannot be appended. The result json names the `unpersistedOutcome`, and the persisted reservation still holds the night.
- One driver per venue. The lock is the named mutex `Global\MLV-VenueStageNightly-<venue>`, with no caller-selected path in it. With the real
  venue share, the only receipt accepted is the canonical `<main checkout>\.claude-state\dual-venue\stage-nightly.jsonl`, and any other
  `-ReceiptFile` is `USAGE`. So the night cap has one ledger.
- It refuses over a live venue claim or ticket (`AGENT_BUSY`). It honours the shared board disk floor and commit ceiling
  (`.claude-state\hub-autopilot\disk-floor.ps1`, `host-commit-gate.ps1`): exit 3 with the gate's own text, and a missing gate is
  `GATE_UNAVAILABLE`. It bounds every child by `-MaxTotalSec`. The typed exit table is in the script header.

## The staged-build check over ssh (VENUE-PLAN-CHECK-HASH-WAITER-REDESIGN-1)

A venue whose `venues.json` `stagedBuildCheck.route` is `ssh` hashes the staged build on the venue in one bounded, read-only call
(`venue-staged-build-remote.ps1`); the hub compares the digests. A check that cannot be made is a refusal, never a share read.
The call writes no `known_hosts` (`StrictHostKeyChecking=yes`): a host whose key is not known is refused (`BUILD_CHECK_NO_ANSWER kind=exit`) until an operator has added the key.
Its command line also switches off, whatever the user's ssh configuration says: local and known-hosts commands, DNS and localhost key trust, jump hosts and proxies, shared
connections and forwarding. The configuration is still read, because the plain host name takes its address, user and key file from it. Two things stay with it:

- A `Match exec` line in that configuration runs while it is read.
- That configuration still names the known-hosts files.

An answer in which any object names the same member twice (escapes read, letter case ignored) is refused as `BUILD_CHECK_NO_ANSWER kind=unparsable`: the parser would keep the last value and drop
the first without a word. On this route a lease record that does so makes the busy test unknown, and a build manifest that does so is `ATTRCUDA_BUILD_MANIFEST_UNPARSEABLE`.

A job marker in the venue's `running\` that is never cleared (locked, malformed, or a tmp name the agent does not reconcile) keeps every check `VENUE_BUSY`, as it keeps the quiet
gate busy. The refusal names the file; no age clears it, so an operator removes it after proving that no job runs.
Accepted limits:

- A file replaced after its own hash, inside one call, is not seen by that call. The claim guard and the leg's own job hash the build again before it runs.
- A link, or a name that differs only in case, passes when the bytes are the pinned bytes. The check is about bytes; the leg opens the same path.
- The test of the remote time limit needs sparse files. On a volume without them it fails with a clear text and removes its file, never a false pass.
- The kill of a local ssh does not prove that every process of its tree, or the remote script, ended. A refusal whose kill is not proven says the tree may still run.

## The display-path block (`venue.displayPath`, VENUE-LEG-DISPLAY-PATH-RECEIPT-NARROW-2)

Why it exists: two legs on one venue with a byte-identical exe, clip and spec can still differ, and a receipt that does not say which video
adapters and display device the venue reported cannot show whether its display route was the same on both (Bachelor's 59.56 -> 38.78 fps control,
BACHELOR-1457-NATIVE-GUI-LATE-ENV-DIFF-1, is the case that raised the question; that investigation left the cause open, recorded a cadence change on
identical app inputs and a later display-route sample, and established no earlier adapter route, so this block does not say an adapter caused it).
A receipt therefore carries ONE display-path block, written by ONE writer and read by ONE reader. It replaces the closed PR #904 (VENUE-LEG-DISPLAY-PATH-RECEIPT-1), whose wider collector and
timing work were not carried over: the v2 block adds no venue read, no CIM query, no clock and no wait. (The v3 block below adds eight bounded readings to the same probe job.)

**Writer.** `New-DvDisplayPathBlock -ProbeStdout <the health probe job's stdout>` (`DualVenueRunner.psm1`), called once by `Invoke-VenueLeg.ps1`
right after the health probe job returns and BEFORE the probe's other fields are parsed and copied (so the block is attached even when
`ConvertFrom-DvProbeStdout` later refuses the line, and an unhealthy or host-mismatched leg carries the block too). It reads the same `DVE_PROBE=` line
`ConvertFrom-DvProbeStdout` reads (the first one), but with `System.Text.Json` and strict options, and copies three fields the probe already reports:

| Field | Type | Value |
|---|---|---|
| `schema` | string | exactly `mlv-app/venue-display-path/v2` (`v1` was the closed #904 shape; it reads malformed). The writer now writes `v3`, which adds `displayState` (see below); a `v2` block still reads as described here |
| `source` | string | exactly `health-probe`: the probe's sample, taken before the measurement job is submitted, never re-read during the run |
| `adapters` | list of strings | the probe's `gpuNames` (every `Win32_VideoController` name, in probe order), 1 to 64 of them |
| `firstAdapterDriverVersion` | string or null | the probe's `driverVersion` (the first video controller's driver) |
| `primaryDisplayDevice` | string or null | the probe's `displayDevice` (`Screen.PrimaryScreen.DeviceName`, e.g. `\\.\DISPLAY1`) |

The writer writes **no** block, never a malformed one and never a throw, when the line is missing or not a strict JSON object, or when a field
is missing, appears twice, appears in another letter case or has the wrong type. The same goes for a member name at the root of the probe line
that cannot be read back, for an unreadable string among the three copied values (each `gpuNames` element, `driverVersion`, `displayDevice`), and for
any block its reader would not type `present` (for example an empty adapter list or a name that lost a letter on the way). A receipt written
without a block reads `NO_SIGNAL`. The writer validates exactly those three copied fields and the member names at the root of the line, and no other
probe string: a probe whose `hostName` (not a copied field) is an unreadable escape such as `"\ud800"` still yields a present block, which never
carries that string, so that receipt does not read `NO_SIGNAL`. Since the line is read with `System.Text.Json`, a time-looking device name is copied as the text the probe printed. The block names the
adapters and the primary display device. It does not say which adapter drives that display.
Because the block copies the probe's own report and no hashed artifact carries it, `Test-DvReceiptValid` lists `DISPLAY_PATH_UNBOUND` among the
`unbound` claims of a PASS / FAIL receipt that carries it, and a sheet-pair record lists `venue.displayPath` as unbound. It is never a verdict input.

**The receipt text at the validator.** `ConvertFrom-Json` (object and `-AsHashtable`) keeps only the last of two same-name members, so a parsed
receipt cannot show a first `venue` block that the strict reader types `malformed`. `Test-DvReceiptValid -ReceiptText <the text the receipt was
parsed from>` therefore reads the text too (`Get-DvReceiptTextDisplayPathFacts`, `System.Text.Json`, the same name rule as the reader). The two
file readers that pair receipts (`New-VenueSheetPair.ps1`, `New-VenueFlavorPair.ps1`), `Invoke-VenueBaseline.ps1` and `Write-DvReceipt` pass it.
With the text, the `DISPLAY_PATH_UNBOUND` marker and the duplicate finding come from one of two sources, which are these two cases:
(a) The member scan completes: the text is strict JSON for `System.Text.Json` default options, has an object root and stays within its depth limit.
A lone-surrogate string or member name elsewhere does not stop the scan, which looks only at the `venue` and `displayPath` member names, and it owes no marker
of its own. The marker is owed when ANY `venue` occurrence in the text holds a `displayPath` member, and a PASS / FAIL receipt that names `venue` more than
once, or one `venue` that names `displayPath` more than once, in any letter case, is `INVALID` with `DISPLAY_PATH_DUPLICATE_MEMBER` (it fails closed). The scan keeps
its marker and its duplicate finding even when the readability check then finds a lone surrogate.
(b) The scan yields no facts (a comment, a trailing comma, nesting past its depth limit, a root that is not an object, or a scan that threw): nothing comes from the text,
and the marker follows the parsed object alone (`ConvertFrom-Json` keeps the last of two same-name members), so it is not guaranteed when only an earlier duplicate
`venue` holds the block.
In every case the strict reader cannot inspect (those in (b), and a lone surrogate in (a)) a PASS / FAIL receipt is `INVALID` with `DISPLAY_PATH_TEXT_UNREADABLE`, whatever the marker says. A text that was supplied and that the strict reader cannot inspect
(not strict JSON for `System.Text.Json` default options: a comment, a trailing comma, nesting deeper than 64, which `ConvertFrom-Json` reads up to 1024;
or a root that is not an object, or any name or string that cannot be read back, an escaped lone surrogate) cannot be ruled free of a duplicate member, so a PASS / FAIL receipt carrying it is `INVALID` with
`DISPLAY_PATH_TEXT_UNREADABLE`; the parsed object's own status is never the answer for it. The depth limit is not raised: the strict reader's grammar is
the contract. A caller that omits `-ReceiptText` (or passes an empty one) is judged on the parsed object alone, as before.

**Reader.** `Read-DvReceiptDisplayPath -ReceiptText <the receipt file's text>` reads with `System.Text.Json` and its strict default options
(no comments, no trailing commas, double-quoted names and strings only, depth 64), every string exactly as written. There is no second reader,
no `ConvertFrom-Json` fallback and no recovery rewrite. It returns `{ state; block; reason }` with `state` one of:

* `present`: `block` is the typed block above.
* `NO_SIGNAL`: no `venue` member, or a `venue` object with no `displayPath` member. That is every receipt written before this card, so a legacy
  receipt reads as it did on fork/master. `Test-DvReceiptValid` does not read the block, and its status for a receipt that names `venue` once is unchanged.
* `malformed`: any parse failure of the block. That covers a text that is not strict JSON, a root that is not an object, `venue` or `displayPath`
  twice in any letter case, a `venue` that is not an object, a block member not spelled `displayPath`, a block that is not an object (JSON
  `null` included), and a missing, unknown, doubled or wrongly typed field. So are a `schema`/`source` that is not the exact string, an empty
  adapter list (every Windows host has a video controller, so none is a failed read) or more than 64 adapters, and a name or string anywhere
  in the receipt that cannot be read back (an escaped lone surrogate). So is a block string that carries U+FFFD or `?`. Those are the marks
  of a text that was not carried as reported: a decoder turns a lone surrogate into U+FFFD, and a venue agent that writes its result as ASCII
  turns a non-ASCII letter into `?`. No adapter, driver or display name holds either. Every name and string comparison is ordinal:
  PowerShell's `-ceq` / `-cne` / `-cnotcontains` compare by culture and ignore a NUL or a soft hyphen inside a text.

`ConvertFrom-Json` reads several of those texts differently: it keeps the last of two same-name keys, accepts `//` comments, single quotes and
trailing commas, reads a lone surrogate and turns `2026-11-24T00:00:00Z` into a `[datetime]`. That is why the block is read with one grammar
only (pass-2 A3 of #904). `tools/repo_hygiene/test_venue_leg_display_path.py` pins the four rows: grammar parity, malformed, legacy `NO_SIGNAL`
and the round trip through `Write-DvReceipt` and `Invoke-VenueLeg`.

### The v3 block: `displayState` (VENUE-LEG-DISPLAY-STATE-FIELDS-1)

The v2 block above names the adapters and the primary display device but not which adapter drives the panel, its driver date, the display mode, the
Windows build or the boot, so a cadence change between two legs could not be attributed from the receipt alone. **#915's NARROW cut dropped these
fields because the closed #904's collector read the registry and CIM without a bound (A1, a blocker) and NARROW-2 promised "no change to CIM
sampling"; that reason does not cover a bounded read**, so this card adds them. The writer now writes `mlv-app/venue-display-path/v3`: the five v2 fields
plus one member, `displayState`, of eight readings the health probe takes in the same job (`New-DvDisplayStateProbeText`, appended to the probe job: no
new job, process, write, network call or elevation). A **v2 block (every receipt written before this card) reads exactly as before**: the block's own
`schema` text picks the field set, and only the exact v3 schema reads the six-field set.

Each reading is `{ "value": <typed>, "unknown": null }` or `{ "value": null, "unknown": "<reason>" }`: exactly one is non-null. A read that fails,
times out or returns nothing is a typed unknown, never a guess and never a missing member.

| `displayState` field | Value | Source |
|---|---|---|
| `displayAdapterName` | text | `Win32_VideoController.Name` of the first controller that reports a current mode (width, height and refresh each a whole number from 1 to 2147483647; a null, a 0 or the uint32 sentinel 4294967295 is not usable, so a controller with a resolution and no usable refresh is skipped, like a headless render adapter): the adapter driving a display |
| `displayAdapterDriverVersion` | text | the same controller's `DriverVersion` |
| `displayAdapterDriverDate` | `yyyy-MM-dd` | the same controller's `DriverDate`, the calendar date as reported: CIM hands over a local-kind `DateTime` (the instant shown in the host's zone), so it is converted back to UTC before it is cut to a date, and a driver dated `20240514000000.000000-000` reads `2024-05-14` on a UTC-6 host too. Limit: CIM keeps the instant and not the DMTF offset, so a date reported with a positive offset (`+120`) reads as the UTC day, the day before; Windows reports driver dates as `-000` midnight |
| `displays` | 1 to 64 of `{ adapter; width; height; refreshHz }` | every controller with a current mode (the same rule as the adapter's): `CurrentHorizontalResolution`, `CurrentVerticalResolution`, `CurrentRefreshRate`. One entry per video controller (adapter), not per monitor: a second monitor on the same adapter is not listed (follow-up VENUE-LEG-DISPLAY-STATE-PER-MONITOR-MODES-1) |
| `windowsBuild` | digits | `Win32_OperatingSystem.BuildNumber` |
| `windowsUbr` | int | the registry value `HKLM:\SOFTWARE\Microsoft\Windows NT\CurrentVersion\UBR` (CIM carries no UBR; an in-process read-only registry read) |
| `lastBootUtc` | `yyyy-MM-ddTHH:mm:ssZ` | `Win32_OperatingSystem.LastBootUpTime`, in UTC |
| `hotfixCount` | int | the number of `Win32_QuickFixEngineering` records: the one new CIM read, with its own `-OperationTimeoutSec` (at most 15 s; a 30 s budget gates the start of each of the fragment's two reads, this and the UBR; all inside the probe job's own 120 s deadline) |

The adapter, display, build and boot readings reuse the `Win32_VideoController` and `Win32_OperatingSystem` reads the probe already made. A video-controller
read that errors keeps its error (`-ErrorVariable`), so a failed read is typed `CIM_ERROR` or `CIM_TIMEOUT` and not `CIM_EMPTY`; an error recorded beside
returned controllers makes the enumeration incomplete, so the four adapter readings carry the failure and never a partial list. **Known limit (OPEN, not
introduced here):** the block's `adapters` list keeps its v2 rule (empty is malformed: a sample with no video controller is a failed read), so when the
controller read returns no controller at all the whole block is not written and the receipt reads `NO_SIGNAL`, with the OS readings lost with it.

Typed unknown reasons: `CIM_ERROR` (the read threw), `CIM_TIMEOUT` (the operation timed out), `CIM_EMPTY` (it returned nothing, or a record without the
property; an empty hotfix list is never read as "zero hotfixes"), `NO_ACTIVE_OUTPUT` (no controller reports a current mode: the three adapter readings; `displays` too, unless a controller did report a resolution and no usable refresh, when `displays` is `CIM_EMPTY` and no list is guessed), `REGISTRY_ERROR` (the UBR
value is missing or not a number), `DEADLINE` (the fragment's budget was spent before the read started, so the read was never made), `NOT_REPORTED` (the probe
carried no such reading: an older probe, or the fragment's own catch-all left `displayState` null) and `MALFORMED` (the probe reported the reading in a shape the
reader's rule refuses). Any failure inside the fragment leaves `displayState` null and never fails the probe or the leg.

**Escaping.** A control character (C0, DEL, C1 including U+0085) or U+2028 / U+2029 in a name (`adapters`, `firstAdapterDriverVersion`,
`primaryDisplayDevice`, the adapter and display names of `displayState`) is written as the six characters `\uXXXX`, never raw, so no record line can be split
by one. The v3 reader refuses a name that still holds one (`malformed`). A v2 block's names are read as they always were.

**Reader (v3).** The same one reader, `Read-DvReceiptDisplayPath`, with the same grammar. A v3 block is `malformed` when `displayState` is missing,
doubled or not an object, holds an unknown or missing field, or any reading is not exactly `{ value, unknown }` with one non-null, an `unknown` outside the
typed reasons, a value of the wrong type (text not plain, a date or time that does not parse, a negative or fractional count, an empty or more than 64
display list, a non-positive width, height or refresh), or carries U+FFFD or `?`. `NO_SIGNAL` and `DISPLAY_PATH_UNBOUND` semantics are unchanged, and the
block stays a recorded, unbound claim: never a verdict input.

## How to read the evidence

* **Acceptance** reads only receipts whose `venue.role` is `acceptance` for the card, and only `PASS`/`FAIL`.
  A venue that was unhealthy, not quiescent, unreachable or a mismatch leaves the card *open*, not failed.
* **Supplementary** evidence informs diagnosis -- fails on both: code; fails only on Bachelor: the venue --
  but never closes a card.
* **Every leg runs an owner clip** (fixtures are refused), so every leg needs the owner's CLIP line for that venue
  (consent on one venue never implies the other); the owner-footage cleanup switch is already on. Until the line is
  committed the runner refuses before submitting anything and writes a receipt with
  `refusal: VENUE_CLIP_CONSENT_ABSENT` (or `OWNER_CLIP_REFUSED_PENDING_CROSS_VOLUME_2` should the switch ever be turned
  back off).
* **`INVALID` is not a failure of the product**: the run could not show >= 20 s of distinct source frames (or
  the proof is absent). It carries no signal; the card stays open. Fix the venue or the clip and re-run.
* **Every speed leg keeps window captures** (PLAYBACK-VISUAL-INSPECTION-1): the receipt's `visual` block, the frames under
  `visual/` in the evidence and one strip per leg; a `FROZEN_DISPLAY` leg (one picture over source frames known to differ) is `INVALID`; `FROZEN_DISPLAY_SUSPECTED` and `VISUAL_ASSESSMENT_UNAVAILABLE` are counted and surfaced. Open the strip before approving a playback
  PR. Design, gate and opt-out: [dual-venue-visual-capture.md](dual-venue-visual-capture.md).

## Outcome mapping (job `RESULT=` token -> receipt outcome)

| Job result | Outcome |
|---|---|
| `MEASUREMENT_CAPTURED` (exit 0, valid oracle verdict, the job's own `sourceFrames` block) | `PASS` or `FAIL` from the role/backend criteria |
| `MEASUREMENT_CAPTURED` whose rendered playback scale is not the leg's accepted one, or cannot be read from the run log (checked before everything below) | `SCALE_NOT_HONOURED` (no signal; both numbers in `outcomeDetail`) |
| a `PASS`/`FAIL` whose leg ran in a display mode other than the one it names (a requested-windowed leg that ran full screen), or names a mode the run log cannot confirm (`DISPLAY_MODE_NOT_HONOURED`; see *Display matrix*) | `INVALID` (no signal; both modes in `outcomeDetail`) |
| `MEASUREMENT_CAPTURED` for a LOOK leg whose venue could not compose the contact sheet (`CONTACT_SHEET_COMPOSE_UNAVAILABLE`: no Python + Pillow) | `VENUE_TOOLING` (raw frames kept locally; a venue condition) |
| `MEASUREMENT_CAPTURED` with a non-zero exit, `FIXTURE_REHEARSAL_CAPTURED`, `SOURCE_FRAMES_INVALID`, or a smoke refusal of the length class (`PLAY_WINDOW_TOO_SHORT`, `CLIP_TOO_SHORT`, `INVALID_LOOPED`, ...); or a PASS/FAIL whose receipt lacks a valid oracle verdict | `INVALID` |
| `VENUE_NOT_QUIESCENT` | `VENUE_NOT_QUIESCENT` |
| `VENUE_HOST_MISMATCH` | `VENUE_HOST_MISMATCH` |
| `BACKEND_NOT_AVAILABLE` | `DEVICE_UNAVAILABLE` |
| `DISPLAY_ASLEEP`, `KEEPALIVE_FAILED`, `SCREENSAVER_SECURE_OWNER_ONLY`, `DISPLAY_WAKE_DISMISS_FAILED`, `SESSION_LOCKED_OWNER_ONLY` (exit 30: the venue console was locked, or its lock state unknown, at claim, where no input was sent; it also fires at the three mid-leg keep-alive checkpoints, where input was sent only on earlier unlocked ticks and never while locked) | `VENUE_UNHEALTHY` (a venue condition, not a product result) |
| the health probe reads the console session as locked, or cannot read it (`sessionLocked` not `false`) | `VENUE_UNHEALTHY`, `outcomeDetail` exactly `SESSION_LOCKED`; the leg is not submitted. Signing in is an owner action |
| a product failure the job reaches AFTER it published the run log (`GPU_RECON_FRAMES_ZERO`, `CPU_FALLBACK_DETECTED`, `CPU_BACKEND_PATH_MISMATCH`, `PRESENTMON_UNAVAILABLE`) **with a valid receipt-oracle verdict re-derived from that log** | `FAIL`, with the token in `outcomeDetail` (a production receipt for it is written as an **advisory** `FAIL`: its backend is derived from the summary's nested `gpuSummary` counters and its leg type is `LEG_TYPE_UNSTATED`) |
| any terminal with no run log or a log that does not prove >= 20 s (`SMOKE_LOG_UNAVAILABLE`, or one of the failures above on a short, wrapped, foreign or overridden run) | `INVALID` (no proof, no signal) |
| a PASS/FAIL whose hashed `summary.json` names no backend (e.g. a `PRESENTMON_UNAVAILABLE` whose log has no gpu summary line, or the spawn failure) | `INVALID` (`BACKEND_NOT_DERIVABLE`: the leg ran, so it ends in a typed no-signal receipt, never a refused write) |
| any PASS/FAIL the production validator refuses for any other reason (e.g. `BACKEND_MISMATCH`: a cuda leg whose run fell back entirely to the cpu path and then lost its PresentMon wait, or a cpu leg whose run reached a gpu path) | `INVALID`, written by the runner (`Complete-Receipt`) with the validator's reasons in `outcomeDetail` and the evidence kept: a leg that ran never ends without a receipt. Only a write that fails for another reason (an unwritable path, a repeat receipt id) still ends as `DVE_RECEIPT_WRITE_FAILED`, exit 2 |
| `SMOKE_RUN_FAILED` (the smoke runner exited non-zero: a validation gate, a launch failure) -- **in either backend, with or without a run log** | `INVALID`, with `smoke exit <n>` and which pieces of evidence are kept in `outcomeDetail`. The job publishes the runner's **full** `smoke-stdout.txt` / `smoke-stderr.txt`, the launcher's `result.json` (its `validation` block lists every failed check) and the run log (`logs\smoke-run.log`, or `logs\smoke-failed-app.log` when the run wrote no `result.json`); the runner keeps them beside the other evidence and names the two streams by sha256 in `evidence.smokeStderrSha256` / `smokeStdoutSha256`. `summary.smokeEvidence` says which pieces exist and why one does not |
| um-run `RETRACTED` / `UNRESOLVED` | `RETRACTED` / `UNRESOLVED` |
