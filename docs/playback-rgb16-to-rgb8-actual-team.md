# Playback RGB16 to RGB8: partition by the actual OpenMP team

Card CPU-CONVERT-ACTUAL-TEAM-COVERAGE-1060-1.

## Contract

`convert_rgb16_to_rgb8` (`platform/qt/PlaybackRgb16ToRgb8.h`, included by `platform/qt/MainWindow.cpp`) writes every output
sample, whatever team the OpenMP runtime gives its region. The converter still REQUESTS
`mlvappPlaybackPrepWorkerThreadCount()` threads. The AVX2 path still runs parallel only from 65536 samples; the scalar fallback
is a plain `omp parallel for` with no such threshold. The runtime may give fewer
threads: the AVX2 region is serialized under the threshold, `OMP_THREAD_LIMIT` caps it, and a region nested in an *active*
outer team (more than one thread) under `OMP_MAX_ACTIVE_LEVELS=1` runs on one thread. The chunk size is therefore computed inside
the region from `omp_get_num_threads()`, never from the request before it. Computed from the request, a smaller team left the suffix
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
- Both children use the `--rgb16to8-child <limit2|nested>` mode of `tests/console/test_main.cpp`. It returns before `main` takes
  its snapshot of the user's `Playback` settings, so a child that outlives a stopped parent cannot undo a later save. The child
  reports how many snapshots it took and the parent requires 0; a source-order test pins the route. A helper mode is the first
  argument as given: `main` reads it before Qt removes its own options from `argv`, and a second source-order test pins that.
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

`tools/repo_hygiene/test_playback_rgb16_include_scope.py` pins the placement. It is not a C++ parser. Rounds r3 to r6 lexed the
whole file, and each gap in that model (raw strings, literals in directives, GNU splices) could hide a second include: the r5
adversary showed four. r7 replaces it with the two checks below; they have known limits. No line number is pinned.

### Guard model: prefix plus mention count

1. **Prefix.** A small lexer reads the start of the file. It accepts only whitespace, `//` and `/* */` comments, one U+FEFF at
   offset 0, and directives. Exactly one include of the header must be inside this prefix (any path prefix, quote or angle form,
   any letter case, comments allowed between the tokens). This proves only that, in `MainWindow.cpp`'s own text as this lexer
   reads it, nothing but whitespace, comments, that U+FEFF and directives comes before the include. It does not prove what scope
   the include is compiled in: nothing is preprocessed and no earlier included file is read. Known hole: a file that includes
   itself through a conditional that opens a scope is not detected (A1, card INCLUDE-SCOPE-COMPILER-BACKED-1). The prefix ends
   at the first of:
   - a code token, or anything else outside this grammar;
   - a backslash, optional blanks, then a line end; `??/`; or a CR that is not part of CRLF. Splices are not modelled;
   - an unterminated block comment;
   - a directive other than `#include` that holds `"`, `'` or `\` outside a comment;
   - an `#include` that is not one header-name closed on its line and followed only by blanks or comments.
2. **Mentions.** `PlaybackRgb16ToRgb8.h` (any letter case, optional trailing dots or spaces) followed by `"` or `>` must occur
   exactly once in the whole file, in each of three views: the raw text; the text with backslash-newline deleted; and the text
   with `??/` read as a backslash and GNU-style splices (blanks allowed before a CR, LF or CRLF) deleted. The first check
   already accounts for one mention, so a second include that spells the name in any view is rejected without knowing whether the
   text around it is a raw string, a comment or code.

In the following respects this is stricter than the contract, on purpose. A quoted or bracketed mention in a comment or
string, a spliced include in the prefix, and a string, character literal or digit separator in a directive before the include
are all rejected even when they are harmless. A mention with no closing delimiter, like the comment further down `MainWindow.cpp`, passes.

Known limits:

- a header name built by macros (`#include MACRO`, stringizing) is not seen;
- 8.3 short names, hard links and symlinks are not resolved. Nor are other Windows path spellings of the same file: on this host
  `PlaybackRgb16ToRgb8.h/.`, `PlaybackRgb16ToRgb8.h/x/..` and `PlaybackRgb16ToRgb8.h::$DATA` all open the header, and a
  duplicate spelled that way passes the guard (whether the compiler accepts them was not tested);
- a name split by a backslash, a character outside space, tab, FF and VT (for example NUL), and a newline is not joined;
- an include under `#if 0`, or in either branch of an `#if`, in the prefix still counts;
- only `MainWindow.cpp` is read: a header it includes could include the converter header itself;
- no compiler-semantics claim: rejection is a conservative union of views. The Windows letter-case rule is an assumption about
  the supported filesystem.

Test layout: `ScannerFalsePassTests` holds the shapes that must be rejected, each as a minimal fixture and injected in memory
into the real `MainWindow.cpp`. `IncludeScopeFixtureTests` holds the shapes that must pass, checks which clause a rejection
names, and compares 600 seeded random programs with an oracle that never runs the scanner: while a program is generated it records
whether the include was placed in an open prefix and whether another delimited mention was emitted.

## Evidence

r7 changed only the guard and this page; `MainWindow.cpp` (`9f8eff0c`), `PlaybackRgb16ToRgb8.h` (`f0c9d7e3`) and the console tests
are unchanged. With the r5/r6 scanner, the r7 tests fail for every A1 to A4 variant, both minimal and in the real file, and 238 of
the 600 generated programs disagree with the oracle (`red-1.txt`, exit 1). With the r7 guard all 26 tests pass (`green-1.txt`, exit
0). Both files are in the r7 run directory. The rest of this section is the r5 record; it describes the scanner that r7 removed.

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
  The AVX2 chunk arithmetic (rounding up to 32 samples, start plus chunk) also overflows near `INT_MAX` for counts that do fit:
  715827873 pixels are 2147483619 samples, and adding 31 passes `INT_MAX`. Real playback frames are far below it. Widening the
  types is a separate change, out of scope here.
- Nothing here measures performance or changes a playback default.

Run: `tools/testing/run-windows-test.ps1 -Suite console -ExePath <console_tests.exe> -TestArgs '--gtest_filter=PlaybackRgb16ToRgb8*'`.
