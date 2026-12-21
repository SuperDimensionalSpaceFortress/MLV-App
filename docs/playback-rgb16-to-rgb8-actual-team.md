# Playback RGB16 to RGB8: partition by the actual OpenMP team

Card CPU-CONVERT-ACTUAL-TEAM-COVERAGE-1060-1.

## Contract

`convert_rgb16_to_rgb8` (`platform/qt/PlaybackRgb16ToRgb8.h`, included by `platform/qt/MainWindow.cpp`) writes every output
sample, whatever team the OpenMP runtime gives its region. The converter still REQUESTS
`mlvappPlaybackPrepWorkerThreadCount()` threads and still runs parallel only from 65536 samples. The runtime may give fewer
threads: the region is serialized under the threshold, `OMP_THREAD_LIMIT` caps it, a nested region under
`OMP_MAX_ACTIVE_LEVELS=1` runs on one thread. The chunk size is therefore computed inside the region from
`omp_get_num_threads()`, never from the request before it. Computed from the request, a smaller team left the suffix
unwritten (65535 samples with a request of 4 wrote only the first 16384).

## Test

`tests/console/test_playback_rgb16_to_rgb8.cpp` (suite `PlaybackRgb16ToRgb8`, registered in `tests/console/console_tests.pro`)
runs the production header against a scalar `source >> 8` oracle. The destination is pre-filled with the per-byte complement
of the expected output and has a guard band on both sides. A test-only seam (`MLV_PLAYBACK_RGB16_TO_RGB8_TEAM_SEAM`, defined by
`console_tests.pro` only, never by `MLVApp.pro`) reports the actual team.

- 21845 pixels (65535 samples): actual team 1, request 4. 21847 pixels: odd count, covers the vector tail. 21846 pixels: first
  size over the threshold. Sizes 1, 5, 6, 10, 11, 21, 22, 31, 32, 33: scalar and sub-vector boundaries.
- Fresh child of the same executable with `OMP_THREAD_LIMIT=2`, `OMP_DYNAMIC=FALSE`, `OMP_MAX_ACTIVE_LEVELS=1`: actual team 2,
  request 4. The limit is read once at runtime start, so it needs a fresh process.
- Fresh child with limit 4 and an active outer team of 2, converter called once from `omp single`: actual inner team 1.
  `OMP_THREAD_LIMIT=4` equals the request and would also bound a hypothetical active nested request; the proof of the
  serialized inner region is the observed team of 1 under `max-active-levels 1`.
- Without AVX2 the vector cases are skipped with a reason, not passed.

## Where the header is included, and why

`platform/qt/MainWindow.cpp` includes `PlaybackRgb16ToRgb8.h` exactly once, in its leading top-level include block, before the
first namespace body. The header defines `static` functions and says to include it at file scope, never inside an anonymous
namespace. r2 had the include at line 2429, inside an anonymous namespace (brace depth 1). It compiled only because every system
and project header the converter header pulls in had already been included earlier, so their include guards turned the nested
includes into no-ops. Reordering an earlier include would have put those headers inside `namespace { }`. Moving the one line to
the top-level block removes that dependency. The converter header, its callers, the worker-count policy and the output are
unchanged; this is a placement change only, with no behaviour or performance change.

### Structural test

`tools/repo_hygiene/test_playback_rgb16_include_scope.py` pins the placement. It requires, together: exactly one include of the
header (any path prefix, quote or angle form) outside comments; brace depth 0, so not inside a namespace, `extern "C"`, function
or class; and a position before the first namespace BODY (`namespace [name] {`; `using namespace x;` and `namespace a = b;` do
not count). The before-first-namespace clause is stricter than "not inside a namespace": an include placed after an earlier
namespace has been opened and closed is file scope but is rejected as late. No line number is pinned.

It is a structural checker, not a C++ parser. It strips `//` and `/* */` comments and string, char and raw-string literals, reads
directives as whole lines and counts braces and `namespace` tokens. Known limits:

- no preprocessor-condition evaluation: an include under `#if 0` or in either branch of an `#if` still counts as one include;
- no macro expansion and no digraph or trigraph handling: a brace written through a macro or as `<%` is not seen;
- directive state follows translation phase 3: a comment is one space, so a multi-line block comment neither starts nor ends a
  line. A directive counts only when nothing but whitespace and comments precede it on its logical line. Code before the
  comment on the opening line makes a `#include` on the closing line plain text (the compiler reports a stray `#`), and the scan
  does not count it. A fixture pins this.

## Evidence

Measured in r4 on source pinned by SHA-256 (`MainWindow.cpp` `9f8eff0c`, test `f6939c9c`), each step run through the bounded
helper in the r4 run directory with a 4 GiB job limit and a `*.validation.json` record carrying actual and expected exit:

- `scope-edge-red`: a suspected scanner edge (line-start state not restored after a multi-line block comment, hiding a duplicate
  directive after earlier code) did NOT reproduce. Actual exit 0, expected 1, 16 tests OK. The scanner is correct as written, so
  it was left unchanged and no RED was forced. One pin test, which fails if a later change makes the scan disagree with the
  preprocessor, was added.
- `scope-green` exit 0 (16 tests). `collection` (`test_ci_collects_every_test`) exit 0 (37 tests).
- `console-focused` exit 0: `PlaybackRgb16ToRgb8.*` including the thread-limit-2 child (observed team 2) and the nested child
  (observed team 1), `failed=0`. It reused an existing console executable built after the converter header and console test
  sources were last written; those files are unchanged in git.
- `mainwindow` exit 0: `obj/MainWindow.o` compiled from the working-tree `MainWindow.cpp` with one requested job.
- Ad hoc, not saved as a receipt: running the guard on f97's `MainWindow.cpp` reports the include at line 2429, depth 1, in a
  namespace body (first namespace body at line 125); on the working tree it reports line 55, depth 0, with the first namespace body
  at line 130 and no violations.

Producer-reported only, from the r3 transcript: a RED of the new include-scope test on f97 and a GREEN after the move. No raw
output for those two runs was saved, so they are narrative and not independent receipts; the r4 steps above replace them as the
measured evidence.

Not done: no full linked build or startup, no playback, no benchmark, no GUI, no ARM build or run, no output or hardware proof,
and no independent adversary, review or CI on this head. Those remain owed.

## Limits

- The AVX2 leaf and its dispatch share one predicate, `(__GNUC__ || __clang__) && (x86_64 || i386)`
  (`MLV_PLAYBACK_RGB16_TO_RGB8_AVX2_PATH`), the same one the test uses. Other architectures take the scalar loop, which writes
  the same bytes. Native ARM execution of that fallback is unverified: no ARM build or run was made.
- Inherited, unchanged: `pixelCount * 3` is signed `int` arithmetic, so counts above `INT_MAX / 3` are not representable.
  Real playback frames are far below it. Widening the count type is a separate API change, out of scope here.
- Nothing here measures performance or changes a playback default.

Run: `tools/testing/run-windows-test.ps1 -Suite console -ExePath <console_tests.exe> -TestArgs '--gtest_filter=PlaybackRgb16ToRgb8*'`.
