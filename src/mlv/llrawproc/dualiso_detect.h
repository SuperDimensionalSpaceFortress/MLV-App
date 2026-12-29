#ifndef DUALISO_DETECT_H
#define DUALISO_DETECT_H

/* AUTO-DISO-PIXEL-RESCUE-1: does ONE raw frame, not yet touched by llrawproc, hold Dual ISO rows?
 *
 * Dual ISO records two rows at one gain and the next two at another, so the frame repeats every four rows as one of
 * 1100, 1001, 0011 or 0110 (1 = bright). Rows y and y + 2 have the same colour filters, and so have y + 1 and y + 3: in a
 * Dual ISO frame both of these pairs differ by the gain, in an ordinary frame neither does.
 *
 * The central area is cut into four column bands and every four rows of a band are one tile. A tile votes for a pattern
 * (both pairs differ clearly), votes flat, or does not count (too dark to tell, or clipped in both fields).
 *
 * Pure: no allocation, no global state, no log. It answers for this frame only. A scene that itself repeats every four
 * sensor rows over the whole width answers YES too, so a clip is decided over several frames (src/batch/DualIsoPixelCheck.h). */

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum
{
    LLRP_DISO_PIXELS_UNKNOWN = 0, /* not enough to tell */
    LLRP_DISO_PIXELS_NO = 1,
    LLRP_DISO_PIXELS_YES = 2
} llrpDualIsoPixelAnswer_t;

/* Every level below is in 14-bit units above black; 10-bit and 12-bit samples are scaled up to them. */

/* The central 60 %: no optical black, no black borders, little vignetting. */
#define LLRP_DISO_DETECT_MARGIN_PERCENT 20
/* One gain for the whole width: the bands must agree, so a pattern in one part of the picture is not enough. */
#define LLRP_DISO_DETECT_BANDS 4
/* Two gains one stop apart differ by 2.0 in the light. 1.5 leaves room for noise and for a black level a little off. */
#define LLRP_DISO_DETECT_MIN_RATIO 1.5
/* A row mean of a band moves by a few units from read noise; 16 is above that. */
#define LLRP_DISO_DETECT_MIN_DIFFERENCE 16.0
/* Below 32 the brighter row is itself near the noise. Bright rows of 150 over dark rows of 9 must count. */
#define LLRP_DISO_DETECT_MIN_SIGNAL 32.0
/* A sample from 90 % of the range up is clipped: the clipped level lies a little under the white level on some cameras. */
#define LLRP_DISO_DETECT_CLIPPED_SHARE_OF_RANGE 0.90
/* A quarter of the samples of a pair clipped (half of one row) is enough to flatten the ratio of a real Dual ISO pair. */
#define LLRP_DISO_DETECT_CLIPPED_SAMPLE_SHARE 0.25
/* Fewer counted tiles than this, or than one in eight, say nothing about the frame. */
#define LLRP_DISO_DETECT_MIN_TILES 32
#define LLRP_DISO_DETECT_MIN_TILE_DIVISOR 8
/* Fewer counted tiles than this in a band: the band does not vote. */
#define LLRP_DISO_DETECT_MIN_BAND_TILES 8
/* At least two bands must vote: one lit object in one band is not a frame. */
#define LLRP_DISO_DETECT_MIN_BANDS 2
/* YES: edges and fine texture spoil some tiles of a real Dual ISO frame, hardly one in five. An 8-row pattern has 50 %. */
#define LLRP_DISO_DETECT_YES_SHARE 0.80
/* A band holds a quarter of the tiles, so its share scatters more. */
#define LLRP_DISO_DETECT_BAND_YES_SHARE 0.60
/* NO: more than half of the counted tiles are flat. */
#define LLRP_DISO_DETECT_NO_SHARE 0.50
/* A white level less than 256 above black is not a usable range. */
#define LLRP_DISO_DETECT_MIN_RANGE 256

/* What one pair of rows says: +1 the first row is clearly brighter, -1 the second one, 0 the same, 2 does not count. */
static inline int llrpDualIsoPairState( double first, double second, double clippedShare )
{
    const double hi = first > second ? first : second;
    const double lo = first > second ? second : first;
    if( hi < LLRP_DISO_DETECT_MIN_SIGNAL ) return 2;
    if( hi - lo >= LLRP_DISO_DETECT_MIN_DIFFERENCE && hi >= LLRP_DISO_DETECT_MIN_RATIO * ( lo > 0.0 ? lo : 0.0 ) )
        return first > second ? 1 : -1;
    if( clippedShare >= LLRP_DISO_DETECT_CLIPPED_SAMPLE_SHARE ) return 2;
    return 0;
}

/* raw: width * height samples as the file holds them. black and white are in the units of the file. */
static inline llrpDualIsoPixelAnswer_t llrpDetectDualIsoRows( const uint16_t * raw, int width, int height, int bitDepth,
                                                              int black, int white )
{
    /* [band][pattern]: 0 = 1100, 1 = 1001, 2 = 0011, 3 = 0110, 4 = flat */
    int votes[LLRP_DISO_DETECT_BANDS][5] = { { 0 } };
    int patternVotes[4] = { 0, 0, 0, 0 };
    int flat = 0, counted = 0, tiles = 0, best = 0, band, i, y;

    if( !raw || width <= 0 || height <= 0 ) return LLRP_DISO_PIXELS_UNKNOWN;
    if( bitDepth != 10 && bitDepth != 12 && bitDepth != 14 ) return LLRP_DISO_PIXELS_UNKNOWN;

    const double scale = (double)( 1 << ( 14 - bitDepth ) );
    const double range = ( (double)white - (double)black ) * scale;
    if( range < LLRP_DISO_DETECT_MIN_RANGE ) return LLRP_DISO_PIXELS_UNKNOWN;
    const double clippedFrom = (double)black + LLRP_DISO_DETECT_CLIPPED_SHARE_OF_RANGE * ( (double)white - (double)black );

    const int marginX = (int)( (int64_t)width * LLRP_DISO_DETECT_MARGIN_PERCENT / 100 );
    const int marginY = (int)( (int64_t)height * LLRP_DISO_DETECT_MARGIN_PERCENT / 100 );
    /* Up to the next even column and the next fourth row, so nothing of the left and the upper border counts. The bands and
     * the rows are cut from what is left, so nothing of the right and the lower border counts either. */
    const int x0 = ( marginX + 1 ) & ~1;
    const int y0 = ( marginY + 3 ) & ~3;
    /* an even width, so both colours of a row weigh the same */
    const int bandWidth = ( ( width - marginX - x0 ) / LLRP_DISO_DETECT_BANDS ) & ~1;
    const int y1 = height - marginY;
    if( bandWidth < 2 ) return LLRP_DISO_PIXELS_UNKNOWN;

    for( y = y0; y + 4 <= y1; y += 4 )
    {
        for( band = 0; band < LLRP_DISO_DETECT_BANDS; ++band )
        {
            double mean[4];
            int clipped[4];
            for( i = 0; i < 4; ++i )
            {
                const uint16_t * row = raw + (size_t)( y + i ) * (size_t)width + (size_t)( x0 + band * bandWidth );
                uint64_t sum = 0;
                int over = 0, x;
                for( x = 0; x < bandWidth; ++x )
                {
                    sum += row[x];
                    over += ( (double)row[x] >= clippedFrom );
                }
                mean[i] = ( (double)sum / (double)bandWidth - (double)black ) * scale;
                clipped[i] = over;
            }
            const double pairSamples = 2.0 * (double)bandWidth;
            const int even = llrpDualIsoPairState( mean[0], mean[2], (double)( clipped[0] + clipped[2] ) / pairSamples );
            const int odd = llrpDualIsoPairState( mean[1], mean[3], (double)( clipped[1] + clipped[3] ) / pairSamples );
            ++tiles;
            if( even == 0 || odd == 0 ) ++votes[band][4];
            else if( even == 2 || odd == 2 ) continue;
            else if( even > 0 ) ++votes[band][odd > 0 ? 0 : 1];
            else ++votes[band][odd < 0 ? 2 : 3];
        }
    }

    for( band = 0; band < LLRP_DISO_DETECT_BANDS; ++band )
    {
        for( i = 0; i < 4; ++i ) patternVotes[i] += votes[band][i];
        flat += votes[band][4];
    }
    counted = flat + patternVotes[0] + patternVotes[1] + patternVotes[2] + patternVotes[3];
    if( counted < LLRP_DISO_DETECT_MIN_TILES || (int64_t)counted * LLRP_DISO_DETECT_MIN_TILE_DIVISOR < tiles )
        return LLRP_DISO_PIXELS_UNKNOWN;
    if( (double)flat > LLRP_DISO_DETECT_NO_SHARE * (double)counted ) return LLRP_DISO_PIXELS_NO;

    for( i = 1; i < 4; ++i )
        if( patternVotes[i] > patternVotes[best] ) best = i;
    if( (double)patternVotes[best] < LLRP_DISO_DETECT_YES_SHARE * (double)counted ) return LLRP_DISO_PIXELS_UNKNOWN;

    int votingBands = 0;
    for( band = 0; band < LLRP_DISO_DETECT_BANDS; ++band )
    {
        int bandTiles = 0;
        for( i = 0; i < 5; ++i ) bandTiles += votes[band][i];
        if( bandTiles < LLRP_DISO_DETECT_MIN_BAND_TILES ) continue;
        if( (double)votes[band][best] < LLRP_DISO_DETECT_BAND_YES_SHARE * (double)bandTiles ) return LLRP_DISO_PIXELS_UNKNOWN;
        ++votingBands;
    }
    return votingBands >= LLRP_DISO_DETECT_MIN_BANDS ? LLRP_DISO_PIXELS_YES : LLRP_DISO_PIXELS_UNKNOWN;
}

#ifdef __cplusplus
}
#endif

#endif /* DUALISO_DETECT_H */
