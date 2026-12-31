#ifndef DUALISO_DETECT_H
#define DUALISO_DETECT_H

/* AUTO-DISO-PIXEL-RESCUE-1: does ONE raw frame, not yet touched by llrawproc, hold Dual ISO rows?
 *
 * Dual ISO records two rows at one gain and the next two at another, so the frame repeats every four rows as one of
 * 1100, 1001, 0011 or 0110 (1 = bright). Rows y and y + 2 have the same colour filters, and so have y + 1 and y + 3: in a
 * Dual ISO frame both of these pairs differ by the gain, in an ordinary frame neither does.
 *
 * The central area is cut into four column bands, and every four rows of a band are one tile. The tile rows are cut into four
 * strips from top to bottom. A tile votes for a pattern (both pairs differ clearly, in most of its columns), votes flat, or does
 * not count (too dark to tell, clipped in both fields, or a difference that only some of its columns show).
 *
 * YES needs the same pattern in most of the picture: in a share of ALL tiles, the ones that did not count included, and spread
 * over the bands and the strips. A repeating texture in a part of the picture is ordinary footage, and so is one that is left
 * between clipped or black areas. The price: a Dual ISO frame that is mostly black or clipped is not recognised.
 *
 * Pure: no allocation, no global state, no log. It answers for this frame only. A scene that itself repeats every four
 * sensor rows over most of the picture answers YES too, so a clip is decided over several frames (src/batch/DualIsoPixelCheck.h). */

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

/* The central 60 %: no optical black, no black borders, little vignetting. A row or column that the margin covers in part is margin. */
#define LLRP_DISO_DETECT_MARGIN_PERCENT 20
/* One gain for the whole frame: the column bands and the strips of tile rows must agree. */
#define LLRP_DISO_DETECT_PARTS 4
/* Two gains one stop apart differ by 2.0 in the light. 1.5 leaves room for noise and for a black level a little off. */
#define LLRP_DISO_DETECT_MIN_RATIO 1.5
/* A row mean of a band moves by a few units from read noise; 16 is above that. */
#define LLRP_DISO_DETECT_MIN_DIFFERENCE 16.0
/* Below 32 the brighter row is itself near the noise. Bright rows of 150 over dark rows of 9 must count. */
#define LLRP_DISO_DETECT_MIN_SIGNAL 32.0
/* The gain is in every column, but a few bright columns lift the mean of a whole row. So this share of a tile's columns must step the
 * way the means do, each in both pairs. A single sample is noisy, so a column needs only half of what the means need: a signal of 16, a
 * difference of 8, a ratio of 1.25. */
#define LLRP_DISO_DETECT_COLUMN_SHARE 0.75
#define LLRP_DISO_DETECT_COLUMN_RATIO 1.25
#define LLRP_DISO_DETECT_COLUMN_DIFFERENCE 8.0
#define LLRP_DISO_DETECT_COLUMN_SIGNAL 16.0
/* A sample from 90 % of the range up is clipped: the clipped level lies a little under the white level on some cameras. */
#define LLRP_DISO_DETECT_CLIPPED_SHARE_OF_RANGE 0.90
/* A quarter of the samples of a pair clipped (half of one row) is enough to flatten the ratio of a real Dual ISO pair. */
#define LLRP_DISO_DETECT_CLIPPED_SAMPLE_SHARE 0.25
/* Fewer counted tiles than this, or than one in eight, say nothing about the frame. */
#define LLRP_DISO_DETECT_MIN_TILES 32
#define LLRP_DISO_DETECT_MIN_TILE_DIVISOR 8
/* YES: edges and fine texture spoil some counted tiles of a real Dual ISO frame, hardly one in five. An 8-row pattern has 50 %. */
#define LLRP_DISO_DETECT_YES_SHARE 0.80
/* YES: the pattern in this share of ALL tiles. More than half, so what the picture mostly shows decides. */
#define LLRP_DISO_DETECT_YES_SHARE_OF_ALL 0.60
/* YES: at least three of the four bands, and three of the four strips, hold the pattern in this share of all THEIR tiles. */
#define LLRP_DISO_DETECT_MIN_PARTS 3
#define LLRP_DISO_DETECT_PART_YES_SHARE 0.60
/* A band or a strip with this many counted tiles, and the pattern in less than PART_YES_SHARE of them, stops a YES. */
#define LLRP_DISO_DETECT_MIN_PART_TILES 8
/* NO: more than half of the counted tiles are flat. */
#define LLRP_DISO_DETECT_NO_SHARE 0.50
/* A white level less than 256 above black is not a usable range. */
#define LLRP_DISO_DETECT_MIN_RANGE 256

/* What one pair of rows says: +1 the first row is clearly brighter, -1 the second one, 0 the same, 2 does not count. `first` and
 * `second` are the sums of the rows over `columns` columns. The limits are for the mean, but nothing is divided here: all numbers
 * are exact, and a rounded mean can fall on the wrong side of a limit that the row just meets. */
static inline int llrpDualIsoPairState( double first, double second, double columns, double clippedShare )
{
    const double hi = first > second ? first : second;
    const double lo = first > second ? second : first;
    if( hi < LLRP_DISO_DETECT_MIN_SIGNAL * columns ) return 2;
    if( hi - lo >= LLRP_DISO_DETECT_MIN_DIFFERENCE * columns && hi >= LLRP_DISO_DETECT_MIN_RATIO * ( lo > 0.0 ? lo : 0.0 ) )
        return first > second ? 1 : -1;
    if( clippedShare >= LLRP_DISO_DETECT_CLIPPED_SAMPLE_SHARE ) return 2;
    return 0;
}

/* One column, in 14-bit units above black: is the first sample clearly brighter than the second? */
static inline int llrpDualIsoColumnSteps( double first, double second )
{
    return first >= LLRP_DISO_DETECT_COLUMN_SIGNAL && first - second >= LLRP_DISO_DETECT_COLUMN_DIFFERENCE
        && first >= LLRP_DISO_DETECT_COLUMN_RATIO * ( second > 0.0 ? second : 0.0 );
}

/* Do enough columns of a tile show the pattern that its row means show? `even` and `odd` are the states of the two pairs, 1 or -1. Both
 * steps must be in the same column: a texture that has one step here and the other one there is no Dual ISO. A column whose darker sample is
 * clipped too shows no gain: both fields are at the top, and what is left between them is only how far each one runs over the white level. */
static inline int llrpDualIsoColumnsHold( int even, int odd, const uint16_t * tile, size_t width, int columns, double black, double scale,
                                          double clippedFrom )
{
    const uint16_t * evenBright = even == 1 ? tile : tile + 2 * width;
    const uint16_t * evenDark = even == 1 ? tile + 2 * width : tile;
    const uint16_t * oddBright = odd == 1 ? tile + width : tile + 3 * width;
    const uint16_t * oddDark = odd == 1 ? tile + 3 * width : tile + width;
    int holding = 0, x;
    for( x = 0; x < columns; ++x )
        holding += (double)evenDark[x] < clippedFrom && (double)oddDark[x] < clippedFrom
                && llrpDualIsoColumnSteps( ( (double)evenBright[x] - black ) * scale, ( (double)evenDark[x] - black ) * scale )
                && llrpDualIsoColumnSteps( ( (double)oddBright[x] - black ) * scale, ( (double)oddDark[x] - black ) * scale );
    return (double)holding >= LLRP_DISO_DETECT_COLUMN_SHARE * (double)columns;
}

/* The votes of one frame, or of one band or strip of it. */
typedef struct
{
    int tiles;     /* all tiles, the ones that did not count included */
    int votes[5];  /* 0 = 1100, 1 = 1001, 2 = 0011, 3 = 0110, 4 = flat */
} llrpDualIsoTiles_t;

static inline int llrpDualIsoCountedTiles( const llrpDualIsoTiles_t * part )
{
    return part->votes[0] + part->votes[1] + part->votes[2] + part->votes[3] + part->votes[4];
}

/* One band or strip holds the pattern: it is in enough of ALL its tiles. */
static inline int llrpDualIsoPartHolds( const llrpDualIsoTiles_t * part, int pattern )
{
    return part->tiles > 0 && (double)part->votes[pattern] >= LLRP_DISO_DETECT_PART_YES_SHARE * (double)part->tiles;
}

/* One band or strip is against the pattern: enough of its tiles counted, and they mostly show something else. */
static inline int llrpDualIsoPartIsAgainst( const llrpDualIsoTiles_t * part, int pattern )
{
    const int counted = llrpDualIsoCountedTiles( part );
    return counted >= LLRP_DISO_DETECT_MIN_PART_TILES
        && (double)part->votes[pattern] < LLRP_DISO_DETECT_PART_YES_SHARE * (double)counted;
}

/* raw: width * height samples as the file holds them. black and white are in the units of the file. `counts` (may be NULL)
 * gets the votes of the whole frame. */
static inline llrpDualIsoPixelAnswer_t llrpCountDualIsoRows( const uint16_t * raw, int width, int height, int bitDepth,
                                                             int black, int white, llrpDualIsoTiles_t * counts )
{
    llrpDualIsoTiles_t frame = { 0, { 0 } };
    llrpDualIsoTiles_t bands[LLRP_DISO_DETECT_PARTS] = { { 0, { 0 } } };
    llrpDualIsoTiles_t strips[LLRP_DISO_DETECT_PARTS] = { { 0, { 0 } } };
    int best = 0, holdingBands = 0, holdingStrips = 0, band, i, tileRow;

    if( counts ) *counts = frame;
    if( !raw || width <= 0 || height <= 0 ) return LLRP_DISO_PIXELS_UNKNOWN;
    if( bitDepth != 10 && bitDepth != 12 && bitDepth != 14 ) return LLRP_DISO_PIXELS_UNKNOWN;

    const double scale = (double)( 1 << ( 14 - bitDepth ) );
    const double range = ( (double)white - (double)black ) * scale;
    if( range < LLRP_DISO_DETECT_MIN_RANGE ) return LLRP_DISO_PIXELS_UNKNOWN;
    const double clippedFrom = (double)black + LLRP_DISO_DETECT_CLIPPED_SHARE_OF_RANGE * ( (double)white - (double)black );

    const int marginX = (int)( ( (int64_t)width * LLRP_DISO_DETECT_MARGIN_PERCENT + 99 ) / 100 );
    const int marginY = (int)( ( (int64_t)height * LLRP_DISO_DETECT_MARGIN_PERCENT + 99 ) / 100 );
    /* Up to the next even column and the next fourth row, so nothing of the left and the upper border counts. The bands and
     * the rows are cut from what is left, so nothing of the right and the lower border counts either. */
    const int x0 = ( marginX + 1 ) & ~1;
    const int y0 = ( marginY + 3 ) & ~3;
    /* an even width, so both colours of a row weigh the same */
    const int bandWidth = ( ( width - marginX - x0 ) / LLRP_DISO_DETECT_PARTS ) & ~1;
    const int tileRows = ( height - marginY - y0 ) / 4;
    if( bandWidth < 2 ) return LLRP_DISO_PIXELS_UNKNOWN;

    for( tileRow = 0; tileRow < tileRows; ++tileRow )
    {
        const int y = y0 + 4 * tileRow;
        llrpDualIsoTiles_t * strip = &strips[(int64_t)tileRow * LLRP_DISO_DETECT_PARTS / tileRows];
        for( band = 0; band < LLRP_DISO_DETECT_PARTS; ++band )
        {
            double light[4];   /* the sum of the row above black */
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
                light[i] = ( (double)sum - (double)black * (double)bandWidth ) * scale;
                clipped[i] = over;
            }
            const double pairSamples = 2.0 * (double)bandWidth;
            const int even = llrpDualIsoPairState( light[0], light[2], (double)bandWidth, (double)( clipped[0] + clipped[2] ) / pairSamples );
            const int odd = llrpDualIsoPairState( light[1], light[3], (double)bandWidth, (double)( clipped[1] + clipped[3] ) / pairSamples );
            ++frame.tiles;
            ++bands[band].tiles;
            ++strip->tiles;
            if( even != 0 && odd != 0 && ( even == 2 || odd == 2 ) ) continue;
            const int vote = even == 0 || odd == 0 ? 4 : even > 0 ? ( odd > 0 ? 0 : 1 ) : ( odd < 0 ? 2 : 3 );
            if( vote != 4 && !llrpDualIsoColumnsHold( even, odd, raw + (size_t)y * (size_t)width + (size_t)( x0 + band * bandWidth ),
                                                      (size_t)width, bandWidth, (double)black, scale, clippedFrom ) ) continue;
            ++frame.votes[vote];
            ++bands[band].votes[vote];
            ++strip->votes[vote];
        }
    }
    if( counts ) *counts = frame;

    const int counted = llrpDualIsoCountedTiles( &frame );
    if( counted < LLRP_DISO_DETECT_MIN_TILES || (int64_t)counted * LLRP_DISO_DETECT_MIN_TILE_DIVISOR < frame.tiles )
        return LLRP_DISO_PIXELS_UNKNOWN;
    if( (double)frame.votes[4] > LLRP_DISO_DETECT_NO_SHARE * (double)counted ) return LLRP_DISO_PIXELS_NO;

    for( i = 1; i < 4; ++i )
        if( frame.votes[i] > frame.votes[best] ) best = i;
    if( (double)frame.votes[best] < LLRP_DISO_DETECT_YES_SHARE * (double)counted ) return LLRP_DISO_PIXELS_UNKNOWN;
    if( (double)frame.votes[best] < LLRP_DISO_DETECT_YES_SHARE_OF_ALL * (double)frame.tiles ) return LLRP_DISO_PIXELS_UNKNOWN;

    for( i = 0; i < LLRP_DISO_DETECT_PARTS; ++i )
    {
        if( llrpDualIsoPartIsAgainst( &bands[i], best ) ) return LLRP_DISO_PIXELS_UNKNOWN;
        if( llrpDualIsoPartIsAgainst( &strips[i], best ) ) return LLRP_DISO_PIXELS_UNKNOWN;
        holdingBands += llrpDualIsoPartHolds( &bands[i], best );
        holdingStrips += llrpDualIsoPartHolds( &strips[i], best );
    }
    return holdingBands >= LLRP_DISO_DETECT_MIN_PARTS && holdingStrips >= LLRP_DISO_DETECT_MIN_PARTS ? LLRP_DISO_PIXELS_YES
                                                                                                     : LLRP_DISO_PIXELS_UNKNOWN;
}

static inline llrpDualIsoPixelAnswer_t llrpDetectDualIsoRows( const uint16_t * raw, int width, int height, int bitDepth,
                                                              int black, int white )
{
    return llrpCountDualIsoRows( raw, width, height, bitDepth, black, white, NULL );
}

#ifdef __cplusplus
}
#endif

#endif /* DUALISO_DETECT_H */
