#ifndef _debayer_
#define _debayer_

#include <stdint.h>

/* Easy debayer types */
void debayerEasy(uint16_t * __restrict debayerto, float * __restrict bayerdata, int width, int height, int threads, int type);
/* Fast none-debayer path for already-processed uint16 raw frames. */
void debayerNoneU16(uint16_t * __restrict debayerto,
                    const uint16_t * __restrict bayerdata,
                    int width,
                    int height,
                    int threads,
                    int bit_shift);
void debayerBasicU16(uint16_t * __restrict debayerto,
                     uint16_t * __restrict bayerdata,
                     int width,
                     int height,
                     int threads,
                     int bit_shift);
/* Returns non-zero if debayerBasicU16 has latched the AVX2 fast path
 * (CPU supports avx2+fma, MLVAPP_DISABLE_AVX2 / MLVAPP_DISABLE_AVX2_DEBAYER
 * not set). Latches via pthread_once on first call. */
int debayerBasicU16Avx2Active(void);
/* PLAYBACK-CUDA-HONOUR-SCALE-1 r3: [1,2,1]/4 along x per channel of interleaved
 * RGB16, mirrored edge columns; the reduced texture route's horizontal Nyquist zero.
 * out and in must not alias. */
void debayer_reduced_hnyquist121_rgb16(uint16_t *out, const uint16_t *in, int w, int h);
/* Quite quick bilinear debayer, floating point sadly; threads argument is unused */
void debayerBasic(uint16_t * __restrict debayerto, float * __restrict bayerdata, int width, int height, int threads);
/* More useable amaze, threads number should be the number of cores(or threads if >= i7) your cpu has */
int debayerAmaze(uint16_t * __restrict debayerto, float * __restrict bayerdata, int width, int height, int threads, int blacklevel);
void debayerAmazeSetThreadCreateFailureForTesting(int thread_index);
/* via librtprocess */
void debayerLibRtProcess(uint16_t *__restrict debayerto, float *__restrict bayerdata, int width, int height, int algorithm, double camMatrix[9]);
/* AHD debayer */
void debayerAhd(uint16_t *__restrict debayerto, float *__restrict bayerdata, int width, int height);

/* None debayer structure for multithread */
typedef struct {
    uint16_t * __restrict debayerto; //output
    float * __restrict bayerdata; //input
    int width; //complete width
    int height; //cropped height to render
    int offsetY; //start of crop for thread in height
} easydebayerinfo_t;

/* AMaZe input as struct for posixz */
typedef struct {
    float ** __restrict rawData;    /* holds preprocessed pixel values, rawData[i][j] corresponds to the ith row and jth column */
    float ** __restrict red;        /* the interpolated red plane */
    float ** __restrict green;      /* the interpolated green plane */
    float ** __restrict blue;       /* the interpolated blue plane */
    int winx; int winy; /* crop window for demosaicing */
    int winw; int winh;
    int cfa;
    int blacklevel;
    /* Tile share: tile_stride > 1 runs only tiles tile_first, tile_first + tile_stride,
     * ... of the window's row-major 160x160 tile grid (step 128), so tile_stride workers
     * over one window give the bytes a single call gives; their writes are disjoint.
     * Any int tile_first is honoured: a tile is run iff its index i satisfies
     * i >= tile_first and (i - tile_first) % tile_stride == 0, so tile_first >= tile_stride
     * starts the share at tile tile_first. A share that names no tile of the grid (for
     * example tile_first >= the tile count) writes nothing and demosaic returns 0. The
     * grid has ceil((winh+16)/128) x ceil((winw+16)/128) tiles; a tile lying wholly in
     * the 16-pixel margin past the window's bottom or right edge is in the grid but
     * writes no pixel.
     * tile_stride <= 1 (the default): every tile, tile_first ignored. */
    int tile_first;
    int tile_stride;
} amazeinfo_t;

/* Amaze demosaic */
int
#ifdef __MINGW32__
/* Needed for win32/mingw (might need include gaurd with another compiler) */
__attribute__ ((force_align_arg_pointer))
#endif

/*AMaZE algo*/
demosaic(amazeinfo_t * inputdata);

/* Test-only fault injection for the AMaZE worker's private tile allocation.
 * Production leaves this disabled. */
void amazeDemosaicSetAllocationFailureForTesting(int enabled);

/* Test-only fault injection for debayerAmaze's wrapper allocations. */
void debayerAmazeSetAllocationFailureForTesting(int enabled);

/* Test-only ordinal fault injection for multithread helper allocations. */
void debayerAmazeSetAuxAllocationFailureForTesting(int allocation_index);

#endif
