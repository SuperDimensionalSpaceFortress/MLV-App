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

## Limits

- The AVX2 leaf and its dispatch share one predicate, `(__GNUC__ || __clang__) && (x86_64 || i386)`
  (`MLV_PLAYBACK_RGB16_TO_RGB8_AVX2_PATH`), the same one the test uses. Other architectures take the scalar loop, which writes
  the same bytes. Native ARM execution of that fallback is unverified: no ARM build or run was made.
- Inherited, unchanged: `pixelCount * 3` is signed `int` arithmetic, so counts above `INT_MAX / 3` are not representable.
  Real playback frames are far below it. Widening the count type is a separate API change, out of scope here.
- Nothing here measures performance or changes a playback default.

Run: `tools/testing/run-windows-test.ps1 -Suite console -ExePath <console_tests.exe> -TestArgs '--gtest_filter=PlaybackRgb16ToRgb8*'`.
