# Playback RGB16 to RGB8: partition by the actual OpenMP team

Card CPU-CONVERT-ACTUAL-TEAM-COVERAGE-1060-1.

## Contract

`convert_rgb16_to_rgb8` (`platform/qt/PlaybackRgb16ToRgb8.h`, included by `platform/qt/MainWindow.cpp`) writes every output
sample, whatever team the OpenMP runtime gives its region. The converter still REQUESTS
`mlvappPlaybackPrepWorkerThreadCount()` threads. The AVX2 path still runs parallel only from 65536 samples; the scalar fallback
is a plain `omp parallel for` with no such threshold. The runtime may give fewer
threads: the AVX2 region is serialized under the threshold, `OMP_THREAD_LIMIT` caps it, a nested region under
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
header (any path prefix, quote or angle form, any letter case) outside comments; brace depth 0, so not inside a namespace,
`extern "C"`, function or class; a position before the first namespace BODY (`namespace [name] {`; `using namespace x;` and
`namespace a = b;` do not count); and a position inside the LEADING include block. The before-first-namespace clause is stricter
than "not inside a namespace": an include placed after an earlier namespace has been opened and closed is file scope but is
rejected as late. The leading block ends at the first token that is not part of a directive or a comment, so an ordinary
declaration, `static_assert`, `using`, `extern "C" {` or `namespace` before the include is rejected even when no namespace has
been opened yet. No line number is pinned.

### Supported lexical semantics

It is a structural checker, not a C++ parser, but it follows translation phases 1 to 3 for the cases below. Each was a false
pass in r4 (all five found by the r4 adversary, each reproduced in r5 before the fix):

1. A1, a multi-line block comment inside a directive. `#include /* x` newline `y */ "PlaybackRgb16ToRgb8.h"` is one logical
   directive. The old scan cut the directive at the first newline and never saw the include, so a duplicate nested include
   passed. A directive now runs to the newline that is not inside a comment, and a header-name is read as a header-name, not as
   text that may hold `//` or `/*`.
2. A2, a backslash-newline inside the directive keyword. `#inclu\` newline `de "..."` is `#include`: splices are deleted before
   anything else (the old scan replaced them with a space, giving `inclu de`). The same phase makes a `//` comment that ends in a
   backslash swallow the next line. Physical line numbers are kept through a splice map, so reported lines are file lines.
3. A3, a digit separator. In `1'000`, `0x1'FF`, `1'000'000ull` the apostrophe belongs to a number (a preprocessing number is
   read as one token), so it never opens a character literal. The old scan opened one, consumed the rest of the line including
   the newline, and the next line's directive stopped being at a line start. An unterminated literal now stops at the end of its
   line and no longer consumes the newline. Real character literals (`'{'`, `u8'}'`, `L'{'`, `'\''`) still hide what they contain.
4. A4, the leading block. See above: any non-directive token before the include ends the block.
5. A5, header-name case. `is_converter_header` compares the last path component with `/` and `\` both understood and letter case
   folded, because the supported Windows filesystem reads both spellings as one file. Not handled: 8.3 short names, trailing
   dots or spaces, hard links and symlinks.

Also fixed in the same scanner (r4 advisory A6): an identifier is read with Unicode letters allowed, so `static int π = 0;`
no longer crashes the scan. Raw strings are recognised only after an encoding prefix (`R`, `LR`, `uR`, `UR`, `u8R`).

Known limits, all unchanged in kind:

- no preprocessor-condition evaluation: an include under `#if 0` or in either branch of an `#if` still counts as one include;
- no macro expansion and no digraph or trigraph handling: a brace written through a macro or as `<%` is not seen, and
  `#include MACRO_NAME` is not an include of the header;
- directive state follows translation phase 3: a comment is one space, so a multi-line block comment neither starts nor ends a
  line. A directive counts only when nothing but whitespace and comments precede it on its logical line. Code before the
  comment on the opening line makes a `#include` on the closing line plain text (the compiler reports a stray `#`), and the scan
  does not count it. A fixture pins this;
- splices are deleted everywhere, including inside raw strings, where a compiler reverts them. That can only end a raw string
  early (a possible false reject), never hide an include;
- the Windows case rule is an assumption about the supported filesystem, not something the test measures.

Test layout: `ScannerFalsePassTests` holds one test per case above (each runs a minimal fixture and the real `MainWindow.cpp`
with the offending line injected in memory), positive controls for the legitimate shapes, and a differential test that checks
600 seeded random programs against an oracle written during generation, which records each include's line, depth and
namespace nesting, the first namespace body and the first code token without running the scanner.

## Evidence

Measured in r5 on source pinned by SHA-256 (`MainWindow.cpp` `9f8eff0c`, `PlaybackRgb16ToRgb8.h` `f0c9d7e3`, test
`5c4fd80d`), each step run through the bounded `Save-RunOutput.ps1` helper into the r5 run directory (`r5-*.txt`, one file per
step, exit code in the helper's `SAVED` line). The two product files and the console test sources are byte-identical to r4, so the
r4 native results (`PlaybackRgb16ToRgb8.*`, `MainWindow.o`) remain prior evidence and were not re-run.

- RED, on the unfixed scanner with the new tests added: `r5-red-a1` exit 1, `a2` exit 1 (two subtests), `a4` exit 1, `a5` exit 1
  (assertion failures). `r5-red-a3` exit 0 was a fixture error of mine (two apostrophes on the line pair up and do not
  reproduce; the adversary's input has one); corrected and re-run as `r5-red-a3-v2` exit 1. `r5-red-full-v2`: exit 1, 25 tests,
  failures=17 errors=1. The error is A6, a crash on a legal identifier. The differential test reported 414 of 600 generated
  programs disagreeing with the oracle. `r5-red-full` (first run) is kept; its differential test crashed on the same A6 identifier.
- GREEN: `r5-green-scope` exit 0, 26 tests OK. `r5-green-collection` (`test_ci_collects_every_test`) exit 0, 37 tests OK (the
  collection table lists test files; it is not a count of executed tests). `r5-compile` (`py_compile`) exit 0. `r5-diffcheck`
  (`git diff --check`) exit 0.
- Fixtures changed because the new leading-block rule applies to them, each keeping its purpose: the quoted/commented-mention test
  and the `using namespace` test now place the real include first, and the no-line-number test pads with directives instead of
  `int a;`. The `using` test additionally asserts that the include AFTER a using/alias line is rejected as late.

Not done: no full linked build or startup, no playback, no benchmark, no GUI, no ARM build or run, no output or hardware proof,
and no independent adversary, review or CI on this head. Those remain owed. Nothing here changes product behavior or performance.

## Limits

- The AVX2 leaf and its dispatch share one predicate, `(__GNUC__ || __clang__) && (x86_64 || i386)`
  (`MLV_PLAYBACK_RGB16_TO_RGB8_AVX2_PATH`), the same one the test uses. Other architectures take the scalar loop, which writes
  the same bytes. Native ARM execution of that fallback is unverified: no ARM build or run was made.
- Inherited, unchanged: `pixelCount * 3` is signed `int` arithmetic, so counts above `INT_MAX / 3` are not representable.
  Real playback frames are far below it. Widening the count type is a separate API change, out of scope here.
- Nothing here measures performance or changes a playback default.

Run: `tools/testing/run-windows-test.ps1 -Suite console -ExePath <console_tests.exe> -TestArgs '--gtest_filter=PlaybackRgb16ToRgb8*'`.
