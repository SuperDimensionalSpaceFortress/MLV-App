#ifndef MLVAPP_PLAYBACK_RGB16_TO_RGB8_H
#define MLVAPP_PLAYBACK_RGB16_TO_RGB8_H

// CPU-CONVERT-ACTUAL-TEAM-COVERAGE-1060-1: the playback RGB16 -> RGB8 converter, moved out of MainWindow.cpp so a console test
// runs the production code. Private to MainWindow.cpp and tests/console/test_playback_rgb16_to_rgb8.cpp. Include it at file
// scope, never inside an anonymous namespace: both functions keep internal linkage (static) in every translation unit.

#include <algorithm>
#include <cstdint>

#include <omp.h>

#include "../../src/batch/WorkerThreadCount.h"

// The AVX2 leaf and its dispatch are compiled only for a GNU/Clang compiler targeting x86 (the same predicate
// tests/console/test_playback_rgb16_to_rgb8.cpp uses). Every other architecture takes the scalar loop below, whose result is
// identical. Native ARM execution of that scalar fallback is unverified: no ARM build or run was made for this card.
#if ( defined(__GNUC__) || defined(__clang__) ) && ( defined(__x86_64__) || defined(__i386__) )
#define MLV_PLAYBACK_RGB16_TO_RGB8_AVX2_PATH 1
#include <immintrin.h>
#endif

#ifdef MLV_PLAYBACK_RGB16_TO_RGB8_TEAM_SEAM
#include <atomic>
// Test-only seam (console_tests.pro defines it; MLVApp.pro never does, so the app build carries none of it): the actual
// OpenMP team size the converter's region ran with, recorded by thread 0. 0 = the vector region has not run.
inline std::atomic<int> & mlvPlaybackRgb16ToRgb8ObservedTeam()
{
    static std::atomic<int> observed( 0 );
    return observed;
}
#endif

#ifdef MLV_PLAYBACK_RGB16_TO_RGB8_AVX2_PATH
__attribute__((target("avx2")))
static void convert_rgb16_to_rgb8_avx2_chunk(const uint16_t * src, uint8_t * dst, int count)
{
    int i = 0;
    for (; i + 32 <= count; i += 32)
    {
        const __m256i v0 = _mm256_srli_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(src + i)), 8);
        const __m256i v1 = _mm256_srli_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(src + i + 16)), 8);
        const __m256i packed = _mm256_permute4x64_epi64(_mm256_packus_epi16(v0, v1), 0xD8);
        _mm256_storeu_si256(reinterpret_cast<__m256i *>(dst + i), packed);
    }
    for (; i < count; ++i)
    {
        dst[i] = static_cast<uint8_t>(src[i] >> 8);
    }
}
#endif

static void convert_rgb16_to_rgb8(const uint16_t * source, uint8_t * destination, int pixelCount)
{
    if( !source || !destination || pixelCount <= 0 ) return;
    // Inherited limitation, not changed here: pixelCount * 3 is signed int arithmetic, so a count above INT_MAX / 3 is not
    // representable. Real playback frames are far below it; widening the count type is a separate API change.
    const int totalSamples = pixelCount * 3;
#ifdef MLV_PLAYBACK_RGB16_TO_RGB8_AVX2_PATH
    if ( __builtin_cpu_supports("avx2") && totalSamples >= 32 )
    {
        const int avxThreads = std::max( 1, mlvappPlaybackPrepWorkerThreadCount() );
        #pragma omp parallel num_threads(avxThreads) if(totalSamples >= 65536)
        {
            // The requested thread count is only a request: the runtime may serialize the region (under the sample threshold,
            // OMP_THREAD_LIMIT, a nested region) and give a smaller team. Partition by the team that is actually running, or the
            // suffix the missing threads would have written is left unwritten.
            const int team = omp_get_num_threads();
            const int tid = omp_get_thread_num();
#ifdef MLV_PLAYBACK_RGB16_TO_RGB8_TEAM_SEAM
            if ( tid == 0 ) mlvPlaybackRgb16ToRgb8ObservedTeam().store( team );
#endif
            const int chunk = ( ( totalSamples + team - 1 ) / team + 31 ) & ~31;
            const int start = tid * chunk;
            const int end = std::min( totalSamples, start + chunk );
            if ( start < end )
            {
                convert_rgb16_to_rgb8_avx2_chunk( source + start, destination + start, end - start );
            }
        }
        return;
    }
#endif
    #pragma omp parallel for
    for( int i = 0; i < totalSamples; ++i )
    {
        destination[i] = static_cast<uint8_t>( source[i] >> 8 );
    }
}

#endif // MLVAPP_PLAYBACK_RGB16_TO_RGB8_H
