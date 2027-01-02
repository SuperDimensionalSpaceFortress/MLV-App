# Batch CLI Implementation Spec (detail)

## Status: Phases 0-6 SHIPPED

The instructions below are design history, kept for context; the batch CDNG CLI has already shipped. Evidence per phase:

| Phase | Status | Scope | Evidence |
|---|---|---|---|
| 0 | SHIPPED | Recon | `66549181` and direct DNG exporter integration |
| 1 | SHIPPED | Foundation | `src/batch/BatchTypes.h`, `BatchContext`, `BatchPrompts`, `BatchLogger`, `BatchRunner` |
| 2 | SHIPPED | CLI | `platform/qt/main.cpp` `runBatch`, `receiptOpt` |
| 3 | SHIPPED | CDNG | `src/batch/BatchRunner.cpp` `BatchRunner::run` and `66549181` |
| 4 | SHIPPED | Prompt handling | `src/batch/BatchPrompts.cpp` |
| 5 | SHIPPED | Runner/logging/exits | `BatchRunner::run` and `skipped=` log records |
| 6 | SHIPPED | Receipts | `ReceiptLoader::loadFromFile`, `ReceiptApplier::applyToMlv`, `main.cpp` `receiptOpt` |

---

Demoted verbatim from [`CLAUDE.md`](../CLAUDE.md) under [docs/22-doc-fragmentation-policy.md](../docs/22-doc-fragmentation-policy.md). Headings are unchanged and remain the stable IDs referenced from the parent index.
## Architecture (Locked — Do Not Deviate)

- **Fork of MLV-App** — not a rewrite, not a new tool
- **Process-per-batch isolation**: .NET orchestrator launches 10 independent
  MLVApp.exe --batch processes. NO internal multi-threading for v1.
- **Use QApplication even in batch mode** (NOT QCoreApplication) — the export
  code path touches widgets, fonts, signal/slot machinery internally
- **Surgical extraction**: refactor the existing GUI CDNG export handler into a
  callable helper. Do NOT invent new exporter APIs or DNG writing code.
- **CDNG likely does not use FFmpeg** — DNG export probably writes TIFF/DNG
  frame files directly rather than using an FFmpeg pipeline. However, do NOT
  treat this as fact. Phase 0 must PROVE it by quoting actual include
  statements and function calls from the codebase.


## Target Export Format
**Cinema DNG sequences** (.dng files, one per frame)
- This is NOT a single-container format like ProRes or H.264
- Output layout: `<outRoot>/<clipBaseName>/clipBaseName_000001.dng`
- Error handling is per-frame (a corrupt frame can be skipped without losing
  the entire clip)
- DNG sequences are large — disk I/O and output volume matter


## Settings / Receipt Strategy (PHASED — Critical Design Decision)
- **v1 (Phases 0-5)**: Use MLV-App's DEFAULT processing settings when opening
  a file. Do NOT attempt .marxml receipt parsing yet. Get the export loop
  working first with whatever defaults the app applies on file open.
- **v1.1 (Phase 6)**: Add --receipt flag for .marxml loading. Extract receipt
  parsing from MainWindow into a standalone loader. Apply to mlvObject_t.
- **Rationale**: Receipts add complexity. Layering them onto a working export
  pipeline is safer than building both simultaneously. The user needs receipts
  eventually but the export loop must work first.


## Build Environment
- Windows 10
- Qt Creator with Qt 5.15 LTS
- MinGW toolchain
- FFmpeg dev libraries in platform/qt/FFmpeg/ (needed for GUI ProRes/H264,
  but likely NOT used by CDNG export path — confirm in Phase 0)


## Key Technical Constraints
- Always `QApplication`, never `QCoreApplication`
- `app.setQuitOnLastWindowClosed(false)` in batch mode
- All new files go in `src/batch/`
- Modified files: `platform/qt/main.cpp`, `platform/qt/MLVApp.pro`, and
  targeted patches in the CDNG export path
- Circular includes between MainWindow.h and batch headers are FORBIDDEN —
  use BatchTypes.h as the shared type header
- Use BatchPrompts helper class for dialog replacement — no inline if/else

---


## File Structure

### New Files (create these)
```
src/batch/
  BatchTypes.h        — Shared structs (ProcessingProfile, ProcessResult)
                        NOTE: ProcessingProfile fields are TBD until Phase 0
                        discovers the real internal setting names/types.
                        Do NOT pre-specify fields like "debayerAlgorithm = 4"
                        or "whiteBalanceKelvin" — these are guesses that may
                        not match MLV-App's actual API.
  BatchContext.h       — Static singleton for batch mode flags
  BatchContext.cpp     — Static member definitions
  BatchPrompts.h      — Helper class for dialog replacement in batch mode
  BatchPrompts.cpp    — shouldSkipFrame(), shouldContinue() implementations
  BatchRunner.h       — CLI batch orchestration class
  BatchRunner.cpp     — Enumerate MLVs, call export helper, log results
```

### Modified Files (surgical patches only)
```
platform/qt/main.cpp       — CLI/GUI branching before MainWindow creation
platform/qt/MLVApp.pro     — Add new HEADERS and SOURCES entries
platform/qt/MainWindow.cpp — Extract CDNG export into callable helper
                            — Replace QMessageBox calls with BatchPrompts
platform/qt/MainWindow.h   — Declare new static/public export helper method
```

---


## Implementation Phases (Execute In Order — Do Not Skip Ahead)

### Phase 0: Recon — Map the Real Code
Before writing ANY new code:
1. Find the CDNG export QAction handler in MainWindow.cpp
2. Trace the FULL call chain down to DNG file writing
3. **Confirm whether this path uses FFmpeg or direct TIFF/DNG writing**
4. Find every QMessageBox, QProgressDialog, QFileDialog, and ui-> reference
5. Find how output folder and frame filenames are determined
6. Identify the per-frame export loop structure
7. Report: file paths, function names, line numbers, call graph

### Phase 1: Foundation Files (No Export Logic Yet)
Create BatchTypes.h, BatchContext.h/.cpp, BatchPrompts.h/.cpp (stubs).
Update MLVApp.pro.
Verify: compiles clean, GUI still launches normally.

### Phase 2: CLI Entry Point
Modify main.cpp:
- Early --batch detection via raw argv scan
- QCommandLineParser for: --input, --output, --skip-errors, --log, --verbose
- Note: --receipt is NOT included yet (deferred to Phase 6)
- BatchContext flags set before BatchRunner call
- Stub BatchRunner that prints args and exits
Verify: `MLVApp --batch --help` shows usage, no GUI window appears.

### Phase 3: CDNG Export Helper Extraction (THE HARD PART)
Refactor the GUI CDNG export handler into two layers:
1. Original UI handler remains (calls helper internally)
2. New helper callable from batch mode:
   - Opens MLV with default processing settings (no receipt yet)
   - Creates `<outDir>/<clipBaseName>/` subfolder automatically
   - Writes frame sequence: clipBaseName_NNNNNN.dng
   - Uses the EXACT same DNG writing code as GUI
   - No dialogs, no progress UI
   - Returns ProcessResult with frames exported/skipped/errors
Verify: single MLV file exports to DNG sequence from CLI with defaults.

### Phase 4: Dialog/Prompt Patching via BatchPrompts
Create BatchPrompts utility class:
```cpp
class BatchPrompts {
public:
    // Returns true = skip and continue, false = abort
    static bool shouldSkipFrame(const QString& clipName, int frameIndex,
                                const QString& errorDetail);
    // Returns true = continue processing, false = abort
    static bool shouldContinue(const QString& context,
                               const QString& message);
};
```
Implementation logic:
- BatchContext::isBatchMode() && skipErrors → log warning, return true
- BatchContext::isBatchMode() && !skipErrors → log error, return false
- !BatchContext::isBatchMode() → show original QMessageBox, return user choice

Replace ONLY the QMessageBox calls in the CDNG export path.
Replace QProgressDialog with stdout logging in batch mode.
Do NOT globally disable all message boxes.
Verify: corrupt frame is skipped or causes exit based on --skip-errors flag.

### Phase 5: BatchRunner + Logging + Exit Codes
Complete BatchRunner:
1. Enumerate *.mlv files in input path (single file or folder)
2. For each file: open, export CDNG with defaults, log result
3. Structured stdout logging (parseable by .NET orchestrator):
   [BATCH] START input=<path> output=<path>
   [BATCH] FILE <filename> frames=<N>
   [BATCH] SKIP <filename> frame=<N> error=<description>
   [BATCH] DONE <filename> exported=<N> skipped=<N> elapsed=<seconds>
   [BATCH] COMPLETE files=<N> succeeded=<N> failed=<N> total_elapsed=<seconds>
4. Optional --log <file> mirrors stdout to file
5. Exit codes (see table below)
Verify: full batch run, parseable log, correct exit codes, .dng files exist.

### Phase 6: Receipt Loading (v1.1 — AFTER export loop is proven stable)
NOW add --receipt flag, in two sub-steps with separate gates:

**6A — Parse receipt headlessly:**
1. Find the .marxml parsing code in MainWindow
2. Extract into standalone ReceiptLoader function (no MainWindow dependency)
3. Add --receipt (-r) to QCommandLineParser
4. In BatchRunner, load receipt and PRINT parsed settings to stdout
5. Do NOT apply settings to export yet — just verify parsing works
Gate 6A: receipt loads, settings print correctly, bad XML returns error

**6B — Apply parsed settings to export:**
1. Apply loaded settings to mlvObject_t / processingObject_t before export
2. Use the EXACT same setter functions the GUI uses (discovered in Phase 0)
3. If --receipt not provided: use defaults (current v1 behavior preserved)
4. If --receipt provided: load, apply, then export
Gate 6B: export WITH receipt produces visibly different .dng output than
WITHOUT receipt (compare file sizes, visual appearance, or metadata).
Additionally, log a "settings fingerprint" after applying receipt — read back
actual processing state values (exposure, WB, dual ISO, debayer) from the
mlvObject_t/processingObject_t and print them. This proves settings reached
the pipeline, not just the parser.
This split prevents the classic trap of "receipt parsed but never applied."

---


## Exit Code Reference
| Code | Meaning                                        | .NET Orchestrator Action    |
|------|------------------------------------------------|-----------------------------|
| 0    | All files exported successfully                 | Mark batch as complete      |
| 1    | Some failures occurred (with --skip-errors)     | Log warnings, review output |
| 2    | Bad arguments / usage error                     | Fix command and retry       |
| 3    | Cannot open input file or folder                | Check paths, retry          |
| 4    | Export failure (without --skip-errors, fatal; with it, only in a rendered run of one clip), or a rendered run that was cancelled (also with --skip-errors; see RENDER_CANCELLED for a cancelled clip and BATCH_CANCELLED for a cancelled run of several clips in the log). A cancel that comes after the last check before the last clip's file is published is too late: the run keeps its ordinary exit code | Investigate, manual retry   |
| 5    | Receipt file not found or invalid (Phase 6+)    | Check receipt path/format   |

---


## CLI Usage (Target)

```bash
# v1: Single file with defaults (Phases 0-5)
MLVApp.exe --batch --input "C:/footage/clip.mlv" --output "C:/exports" --skip-errors

# v1: Folder of MLVs with defaults
MLVApp.exe --batch --input "C:/temp/batch_01/" --output "C:/exports" --skip-errors --log "batch_01.log"

# v1: Verbose logging
MLVApp.exe --batch --input "C:/footage/" --output "C:/exports" --skip-errors --verbose

# v1.1: With receipt (Phase 6, after export loop is stable)
MLVApp.exe --batch --input "C:/footage/clip.mlv" --output "C:/exports" --receipt "settings.marxml" --skip-errors
```


`--debayer-advisor-apply` (rendered only; CDNG: usage error, exit 2) renders the advisor's medium/high-confidence pick; logs one `[BATCH] DEBAYER_ADVISOR <clip> <fields>` per clip after its export (`status=not-reached` when it failed before the advice; `applied=1` only once the pick rendered a frame), `DEBAYER_ADVISOR_SUMMARY` pre-COMPLETE. Exit codes unchanged. A receipt debayer outside None..DCB is never replaced: the receipt's own `debayer-out-of-range` refusal still stands (`debayerAdvisorShouldApply`). A CURV clip (non-null `linearise_lut`) is advised at Low, `reason=curv-domain` (any status), so it is never applied. In the clean band a detail-grade receipt pick (IGV, AMaZE, AHD, RCD, DCB) is a match, never overridden.

## .NET Orchestrator Integration (Later — Not Claude Code's Job)
- Hardlink .mlv files to temp batch folders (same NTFS volume required)
- Launch N processes with ProcessStartInfo + CreateNoWindow
- Parse [BATCH] log lines from stdout for progress monitoring
- Read exit codes to determine per-batch success/failure
- Track exact batch folders created in List<string>, clean up only those
