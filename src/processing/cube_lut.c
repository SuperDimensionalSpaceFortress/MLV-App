/*!
 * \file cube_lut.c
 * \author masc4ii
 * \copyright 2018
 * \brief this module allows loading 1d/3d luts (.cube) and applies them on a picture
 */

#include "cube_lut.h"
#include <errno.h>
#include <float.h>
#include <math.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

#define MIN(X, Y) (((X) < (Y)) ? (X) : (Y))
#define MAX(X, Y) (((X) > (Y)) ? (X) : (Y))
#define LIMIT16(X) MAX(MIN(X, 65535), 0)

//Switch here between trilinear and tetrahedral interpolation
//#define USE_TRILIN_INT

#define LUT3D_INDEX(r, g, b, dim, dim2) (((r) + (g)*(dim) + (b)*(dim2)) * 3)

// //////////////
//Interpolation functions
#if QT_NO_DEBUG
inline float lerp(float x, float x1, float x2, float q00, float q01) {
#else
float lerp(float x, float x1, float x2, float q00, float q01) {
#endif
    if( ( x2 - x1 ) == 0 ) return q00;
    else return ( ( ( x2 - x ) / ( x2 - x1 ) ) * q00 ) + ( ( ( x - x1 ) / ( x2 - x1 ) ) * q01 );
}

inline float biLerp(float x, float y, float q11, float q12, float q21, float q22, float x1, float x2, float y1, float y2) {
  float r1 = lerp(x, x1, x2, q11, q21);
  float r2 = lerp(x, x1, x2, q12, q22);

  return lerp(y, y1, y2, r1, r2);
}

inline float triLerp(float x, float y, float z, float q000, float q001, float q010, float q011, float q100, float q101, float q110, float q111, float x1, float x2, float y1, float y2, float z1, float z2) {
  float x00 = lerp(x, x1, x2, q000, q100);
  float x10 = lerp(x, x1, x2, q010, q110);
  float x01 = lerp(x, x1, x2, q001, q101);
  float x11 = lerp(x, x1, x2, q011, q111);
  float r0 = lerp(y, y1, y2, x00, x10);
  float r1 = lerp(y, y1, y2, x01, x11);

  return lerp(z, z1, z2, r0, r1);
}
// //////////////

//Initialize LUT object
lut_t * init_lut( void )
{
    lut_t *lut = calloc( 1, sizeof( lut_t ) );
    lut->intensity = 100;
    return lut;
}

//Unload the whole lut object
void free_lut(lut_t *lut)
{
    if( lut )
    {
        unload_lut( lut );
        free( lut );
    }
}

typedef struct {
    int had_nul;
    int overflow_any;
    int overflow_valid_after_value;
} lut_line_info_t;

/* Read one physical line from fp through '\n' or EOF, storing at most cap-1 bytes in buf
 * (always NUL-terminated). Embedded NUL bytes are replaced with '\x01' and set info->had_nul = 1
 * so NUL bytes can never masquerade as end-of-line. Any remainder past cap-1 bytes is drained
 * completely through '\n' or EOF so a long physical line can never split into a bogus next line. */
static int lut_read_line( FILE *fp, char *buf, size_t cap, lut_line_info_t *info )
{
    info->had_nul = 0;
    info->overflow_any = 0;
    info->overflow_valid_after_value = 1;
    size_t len = 0;
    int ch = EOF;
    while( len + 1 < cap && ( ch = fgetc( fp ) ) != EOF )
    {
        if( ch == '\0' )
        {
            info->had_nul = 1;
            buf[len++] = '\x01';
        }
        else
        {
            buf[len++] = (char)ch;
        }
        if( ch == '\n' ) break;
    }
    if( len == 0 && ch == EOF )
    {
        buf[0] = '\0';
        return 0;
    }
    buf[len] = '\0';
    if( ch != '\n' && ch != EOF )
    {
        int overflow_in_comment = 0;
        int overflow_saw_cr = 0;
        while( ( ch = fgetc( fp ) ) != EOF && ch != '\n' )
        {
            info->overflow_any = 1;
            if( ch == '\0' )
            {
                info->had_nul = 1;
                info->overflow_valid_after_value = 0;
            }
            if( !overflow_in_comment )
            {
                if( overflow_saw_cr )
                {
                    info->overflow_valid_after_value = 0;
                }
                else if( ch == '#' )
                {
                    overflow_in_comment = 1;
                }
                else if( ch == '\r' )
                {
                    overflow_saw_cr = 1;
                }
                else if( ch != ' ' && ch != '\t' )
                {
                    info->overflow_valid_after_value = 0;
                }
            }
        }
    }
    return 1;
}

static int lut_line_tail_valid( int dim_status, const lut_line_info_t *info )
{
    if( info->had_nul ) return 0;
    if( dim_status == 2 ) return 1;
    if( dim_status == 3 ) return !info->overflow_any;
    return info->overflow_valid_after_value;
}

/* Validate the remainder of a buffered non-comment line after its parsed tokens.
 * Returns: -1 if trailing junk is present,
 *           1 if cleanly terminated (whitespace / '\n' / "\r\n" / '\0'),
 *           2 if '#' comment starts inside line[],
 *           3 if '\r' sits at the end of line[] (caller must verify !overflow_any). */
static int lut_tail_status( const char *end )
{
    while( *end == ' ' || *end == '\t' ) ++end;
    if( *end == '#' ) return 2;
    if( *end == '\r' )
    {
        if( end[1] == '\n' ) return 1;
        if( end[1] == '\0' ) return 3;
        return -1;
    }
    if( *end == '\0' || *end == '\n' ) return 1;
    return -1;
}

/* Parse LUT_1D_SIZE / LUT_3D_SIZE into unsigned long BEFORE narrowing to uint16_t
 * so oversized tokens (e.g. 65538) cannot wrap modulo 65536 into a small valid size.
 * Returns: 0 if line is not this directive,
 *         -1 if line starts with this directive but the value/line is malformed or out of range,
 *          1 on valid dimension ending cleanly (or whitespace/'\n'/"\r\n"),
 *          2 on valid dimension followed by '#' comment inside line[],
 *          3 on valid dimension followed by '\r' at the end of line[] (caller must verify !overflow_any). */
static int parse_lut_dimension( const char *line, FILE *fp, const char *keyword, unsigned long max_dim, uint16_t *out_dim )
{
    (void)fp;
    const size_t key_len = strlen( keyword );
    if( strncmp( line, keyword, key_len ) != 0 ) return 0;
    const char *p = line + key_len;
    if( *p != ' ' && *p != '\t' ) return 0;
    while( *p == ' ' || *p == '\t' ) ++p;
    if( *p < '0' || *p > '9' ) return -1;
    errno = 0;
    char *end = NULL;
    const unsigned long val = strtoul( p, &end, 10 );
    if( errno != 0 || end == p || val == 0 || val > max_dim ) return -1;
    const int status = lut_tail_status( end );
    if( status < 0 ) return -1;
    *out_dim = (uint16_t)val;
    return status;
}

/* Parse `count` space/tab-separated finite floats via strtod (validating against FLT_MAX
 * before narrowing double -> float so oversized tokens like 1e100 cannot trigger sscanf("%f") UB).
 * Returns 1 on success and writes the end pointer to *end_out, 0 otherwise. */
static int parse_lut_floats( const char *p, float *out, int count, const char **end_out )
{
    for( int idx = 0; idx < count; ++idx )
    {
        while( *p == ' ' || *p == '\t' ) ++p;
        if( *p == '\0' || *p == '\r' || *p == '\n' || *p == '#' ) return 0;
        errno = 0;
        char *end = NULL;
        const double d = strtod( p, &end );
        if( end == p || !isfinite( d ) || fabs( d ) > (double)FLT_MAX ) return 0;
        if( errno == ERANGE && fabs( d ) > 1.0 ) return 0;
        if( idx + 1 < count && *end != ' ' && *end != '\t' ) return 0;
        out[idx] = (float)d;
        p = end;
    }
    *end_out = p;
    return 1;
}

static int parse_lut_keyword_floats( const char *line, const char *keyword, float *out, int count, const char **end_out )
{
    const size_t key_len = strlen( keyword );
    if( strncmp( line, keyword, key_len ) != 0 ) return 0;
    if( line[key_len] != ' ' && line[key_len] != '\t' ) return 0;
    return parse_lut_floats( line + key_len, out, count, end_out );
}

/* INAPP-BATCH-SPLIT-A-ENGINE-1 r2 (adversary a41b56cb advisory A2): a size line after table data used to allocate a
 * new, uninitialized table and keep counting rows into it, so the file loaded with garbage (and leaked the first
 * table). It is an error: the table this load allocated is freed (data_rows > 0 means it did), the stream closed. */
static int size_line_after_data( lut_t *lut, unsigned int data_rows, FILE *fp, char *error_message )
{
    if( data_rows == 0 ) return 0;
    sprintf(error_message, "LUT size line after table data.");
#ifndef STDOUT_SILENT
    printf("%s\n", error_message);
#endif
    free( lut->cube );
    lut->cube = NULL;
    lut->dimension = 0;
    fclose( fp );
    return 1;
}

//Load the LUT
int load_lut( lut_t *lut, char *filename, char *error_message )
{
    unsigned int i = 0;
    char line[250];
    uint32_t lut_size = 0;
    float rgb[3];
    float input_range[2];

    FILE *fp;
    fp = fopen( filename, "rb" );
    /* INAPP-BATCH-SPLIT-A-ENGINE-1 r1 (adversary 11c87cea A1): a path that exists but cannot be opened as a file
     * (a directory, a file held without read sharing) is an error, never a NULL stream handed to fgets. */
    if( !fp )
    {
        sprintf(error_message, "Could not open file.");
        return -4;
    }

    //Settings standard parameters, which mustn't be in cube file
    for( int i = 0; i < 3; i++ )
    {
        lut->domain_min[i] = 0.0;
        lut->domain_max[i] = 1.0;
    }

    lut_line_info_t line_info;
    while( lut_read_line( fp, line, sizeof( line ), &line_info ) ) //Read one complete physical line at a time
    {
        if( line[0] == '#' ) //Comment, just skip this line
        {
#ifndef STDOUT_SILENT
            printf("Comment line found and ignored\n");
#endif
            continue;
        }
        if( line_info.had_nul )
        {
            sprintf(error_message, "Invalid file.");
            unload_lut( lut );
            fclose( fp );
            return -2;
        }
        if( line[0] == '\n'
         || ( line[0] == '\r' && ( line[1] == '\n' || ( line[1] == '\0' && !line_info.overflow_any ) ) ) )
        {
            continue;
        }
        else if( strncmp( line, "TITLE", 5 ) == 0 && ( line[5] == ' ' || line[5] == '\t' ) ) //Title is set
        {
            const char *src = line + 5;
            while( *src == ' ' || *src == '\t' ) ++src;
            size_t ti = 0;
            while( ti + 1 < sizeof( lut->title )
                && src[ti] != '\0' && src[ti] != '\r' && src[ti] != '\n' )
            {
                lut->title[ti] = src[ti];
                ++ti;
            }
            lut->title[ti] = '\0';
#ifndef STDOUT_SILENT
            printf("TITLE %s\n", lut->title);
#endif
            continue;
        }
        else
        {
            uint16_t parsed_dim = 0;
            const int dim1d_status = parse_lut_dimension( line, fp, "LUT_1D_SIZE", 65535ul, &parsed_dim );
            if( dim1d_status != 0 )
            {
                if( size_line_after_data( lut, i, fp, error_message ) ) return -6;
                if( dim1d_status < 0 || !lut_line_tail_valid( dim1d_status, &line_info ) )
                {
                    sprintf(error_message, "Unsupported LUT_1D_SIZE dimension.");
                    unload_lut( lut );
                    fclose( fp );
                    return -1;
                }
                lut->dimension = parsed_dim;
#ifndef STDOUT_SILENT
                printf("LUT_1D_SIZE %u\n", lut->dimension);
#endif
                if( lut_size && lut->cube ) free( lut->cube ); //A size line repeated before the data: the last one counts
                lut_size = (uint32_t)lut->dimension * 3u;
                lut->is3d = 0;
                lut->cube = malloc( (size_t)lut_size * sizeof( float ) );
                continue;
            }
            const int dim3d_status = parse_lut_dimension( line, fp, "LUT_3D_SIZE", 709ul, &parsed_dim );
            if( dim3d_status != 0 )
            {
                if( size_line_after_data( lut, i, fp, error_message ) ) return -6;
                if( dim3d_status < 0 || !lut_line_tail_valid( dim3d_status, &line_info ) )
                {
                    sprintf(error_message, "Unsupported LUT_3D_SIZE dimension.");
                    unload_lut( lut );
                    fclose( fp );
                    return -1;
                }
                lut->dimension = parsed_dim;
#ifndef STDOUT_SILENT
                printf("LUT_3D_SIZE %u\n", lut->dimension);
#endif
                if( lut_size && lut->cube ) free( lut->cube ); //A size line repeated before the data: the last one counts
                lut_size = (uint32_t)lut->dimension * (uint32_t)lut->dimension * (uint32_t)lut->dimension * 3u;
                lut->is3d = 1;
                lut->cube = malloc( (size_t)lut_size * sizeof( float ) );
                continue;
            }
        }
        const char *end_ptr = NULL;
        if( parse_lut_floats( line, rgb, 3, &end_ptr ) ) //Read data
        {
            const int tail_status = lut_tail_status( end_ptr );
            if( tail_status < 0 || !lut_line_tail_valid( tail_status, &line_info ) )
            {
                sprintf(error_message, "Invalid file.");
                unload_lut( lut );
                fclose( fp );
                return -2;
            }
            if(!lut_size || i >= lut_size || !lut->cube) //File with invalid header, file is too long, or no memory for the table
            {
                sprintf(error_message, "File with invalid header or file is too long.");
#ifndef STDOUT_SILENT
                printf("%s\n", error_message);
#endif
                unload_lut( lut );
                fclose( fp );
                return -1;
            }
#ifndef STDOUT_SILENT
            printf("Data line #%u values: r = %f, g = %f, b = %f\n", i/3, rgb[0], rgb[1], rgb[2]);
#endif
            lut->cube[i+0] = rgb[0];
            lut->cube[i+1] = rgb[1];
            lut->cube[i+2] = rgb[2];
            i+=3;
        }
        else if( parse_lut_keyword_floats( line, "DOMAIN_MIN", lut->domain_min, 3, &end_ptr ) ) //Read domain min values
        {
            const int tail_status = lut_tail_status( end_ptr );
            if( tail_status < 0 || !lut_line_tail_valid( tail_status, &line_info ) )
            {
                sprintf(error_message, "Invalid file.");
                unload_lut( lut );
                fclose( fp );
                return -2;
            }
#ifndef STDOUT_SILENT
            printf("DOMAIN_MIN %f %f %f\n", lut->domain_min[0], lut->domain_min[1], lut->domain_min[2]);
#endif
            continue;
        }
        else if( parse_lut_keyword_floats( line, "DOMAIN_MAX", lut->domain_max, 3, &end_ptr ) ) //Read domain max values
        {
            const int tail_status = lut_tail_status( end_ptr );
            if( tail_status < 0 || !lut_line_tail_valid( tail_status, &line_info ) )
            {
                sprintf(error_message, "Invalid file.");
                unload_lut( lut );
                fclose( fp );
                return -2;
            }
#ifndef STDOUT_SILENT
            printf("DOMAIN_MAX %f %f %f\n", lut->domain_max[0], lut->domain_max[1], lut->domain_max[2]);
#endif
            continue;
        }
        else if( parse_lut_keyword_floats( line, "LUT_1D_INPUT_RANGE", input_range, 2, &end_ptr ) ) //Read input range values (Resolve created), do nothing with it, because it is not in the specs
        {
            const int tail_status = lut_tail_status( end_ptr );
            if( tail_status < 0 || !lut_line_tail_valid( tail_status, &line_info ) )
            {
                sprintf(error_message, "Invalid file.");
                unload_lut( lut );
                fclose( fp );
                return -2;
            }
#ifndef STDOUT_SILENT
            float inMin = input_range[0];
            float inMax = input_range[1];
            printf("LUT_1D_INPUT_RANGE %f %f\n", inMin, inMax);
#endif
            continue;
        }
        else if( parse_lut_keyword_floats( line, "LUT_3D_INPUT_RANGE", input_range, 2, &end_ptr ) ) //Read input range values (Resolve created), do nothing with it, because it is not in the specs
        {
            const int tail_status = lut_tail_status( end_ptr );
            if( tail_status < 0 || !lut_line_tail_valid( tail_status, &line_info ) )
            {
                sprintf(error_message, "Invalid file.");
                unload_lut( lut );
                fclose( fp );
                return -2;
            }
#ifndef STDOUT_SILENT
            float inMin = input_range[0];
            float inMax = input_range[1];
            printf("LUT_3D_INPUT_RANGE %f %f\n", inMin, inMax);
#endif
            continue;
        }
        else //Invalid file
        {
            sprintf(error_message, "Invalid file.");
#ifndef STDOUT_SILENT
            printf("%s\n", error_message);
#endif
            unload_lut( lut );
            fclose( fp );
            return -2;
        }
    }

    /* INAPP-BATCH-SPLIT-A-ENGINE-1 r2 (adversary a423ff7f A3): a file without a size line (an empty file, only a
     * title or comments) or with a table apply_lut skips (size 0 or 1) is no LUT. It used to return 0 with the
     * dimension of whatever table was loaded before, so an empty file kept an earlier LUT or applied nothing. */
    if( !lut_size || lut->dimension < 2 || !lut->cube )
    {
        sprintf(error_message, "No LUT table.");
#ifndef STDOUT_SILENT
        printf("%s\n", error_message);
#endif
        unload_lut( lut );
        fclose( fp );
        return -5;
    }

    for( int ch = 0; ch < 3; ++ch )
    {
        if( !isfinite( lut->domain_min[ch] ) || !isfinite( lut->domain_max[ch] )
         || !( lut->domain_min[ch] < lut->domain_max[ch] ) )
        {
            sprintf(error_message, "Invalid LUT domain range.");
            unload_lut( lut );
            fclose( fp );
            return -2;
        }
    }

    if(i < lut_size) //File is too short
    {
        sprintf(error_message, "File too short.");
#ifndef STDOUT_SILENT
        printf("%s\n", error_message);
#endif
        unload_lut( lut );
        fclose( fp );
        return -3;
    }

    fclose( fp );
    return 0;
}

//Unload the LUT
void unload_lut( lut_t *lut )
{
    if( !lut ) return;
    /* r3 (sol H1): no early return at dimension 0: "LUT_3D_SIZE 0" leaves a malloc(0) block that must go too */
    if( lut->cube ) free( lut->cube );
    lut->cube = NULL; /* r2: never a freed pointer left behind for a later free or a "!cube" check */
    lut->dimension = 0;
}

//Apply LUT on picture
void apply_lut(lut_t *lut, int width, int height, uint16_t *image)
{
    if( lut->dimension <= 1 || !lut->cube ) return;
    if( lut->intensity > 100 ) lut->intensity = 100;

    uint16_t * end = image + (width * height * 3);
    float factor1 = (float)lut->intensity / 100.0f;
    float factor2 = 1.0 - factor1;

    const uint32_t dim = lut->dimension;
    const uint32_t dim2 = dim * dim;
    const double maxCoord = (double)( dim - 1u );
    float *cube = lut->cube;
    const double dminA = (double)lut->domain_min[0];
    const double dminB = (double)lut->domain_min[1];
    const double dminC = (double)lut->domain_min[2];
    const double spanA = (double)lut->domain_max[0] - dminA;
    const double spanB = (double)lut->domain_max[1] - dminB;
    const double spanC = (double)lut->domain_max[2] - dminC;
    if( !isfinite( spanA ) || !isfinite( spanB ) || !isfinite( spanC )
     || !( spanA > 0.0 ) || !( spanB > 0.0 ) || !( spanC > 0.0 ) )
    {
        return;
    }

    for (uint16_t * pix = image; pix < end; pix += 3)
    {
        //x normalized in double into [0, dim - 1] (no float span overflow for [-1e38, 1e38])
        //and clamped BEFORE uint16_t conversion (no negative-to-unsigned UB)
        double redD   = ( ( (double)pix[0] / 65535.0 ) - dminA ) / spanA * maxCoord;
        double greenD = ( ( (double)pix[1] / 65535.0 ) - dminB ) / spanB * maxCoord;
        double blueD  = ( ( (double)pix[2] / 65535.0 ) - dminC ) / spanC * maxCoord;
        if( !isfinite( redD ) || redD < 0.0 ) redD = 0.0;
        else if( redD > maxCoord ) redD = maxCoord;
        if( !isfinite( greenD ) || greenD < 0.0 ) greenD = 0.0;
        else if( greenD > maxCoord ) greenD = maxCoord;
        if( !isfinite( blueD ) || blueD < 0.0 ) blueD = 0.0;
        else if( blueD > maxCoord ) blueD = maxCoord;
        float red   = (float)redD;
        float green = (float)greenD;
        float blue  = (float)blueD;

        //x0
        uint16_t r0 = (uint16_t)red;
        uint16_t g0 = (uint16_t)green;
        uint16_t b0 = (uint16_t)blue;
        //x1 (bounded without uint16_t wraparound even at 1D dim == 65535)
        uint16_t r1 = ( (uint32_t)r0 + 1u < dim ) ? (uint16_t)( r0 + 1u ) : (uint16_t)( dim - 1u );
        uint16_t g1 = ( (uint32_t)g0 + 1u < dim ) ? (uint16_t)( g0 + 1u ) : (uint16_t)( dim - 1u );
        uint16_t b1 = ( (uint32_t)b0 + 1u < dim ) ? (uint16_t)( b0 + 1u ) : (uint16_t)( dim - 1u );

        if( lut->is3d == 0 )
        {
            //Linear Interpolation
            //y0 & //y1
            float pix00 = cube[r0 * 3 + 0];
            float pix01 = cube[r1 * 3 + 0];
            float pix10 = cube[g0 * 3 + 1];
            float pix11 = cube[g1 * 3 + 1];
            float pix20 = cube[b0 * 3 + 2];
            float pix21 = cube[b1 * 3 + 2];
            //3x Linear Interpolation
            float a = lerp( red,   r0, r1, pix00, pix01 );
            float b = lerp( green, g0, g1, pix10, pix11 );
            float c = lerp( blue,  b0, b1, pix20, pix21 );
            //Output
            pix[0] = pix[0] * factor2 + LIMIT16( a * 65535.0 ) * factor1;
            pix[1] = pix[1] * factor2 + LIMIT16( b * 65535.0 ) * factor1;
            pix[2] = pix[2] * factor2 + LIMIT16( c * 65535.0 ) * factor1;
        }
        else
        {
#ifdef USE_TRILIN_INT
            //Trilinear Interpolation
            for( int i = 0; i < 3; i++ )
            {
                float q000 = cube[LUT3D_INDEX(r0, g0, b0, dim, dim2) + i];
                float q001 = cube[LUT3D_INDEX(r0, g0, b1, dim, dim2) + i];
                float q010 = cube[LUT3D_INDEX(r0, g1, b0, dim, dim2) + i];
                float q011 = cube[LUT3D_INDEX(r0, g1, b1, dim, dim2) + i];
                float q100 = cube[LUT3D_INDEX(r1, g0, b0, dim, dim2) + i];
                float q101 = cube[LUT3D_INDEX(r1, g0, b1, dim, dim2) + i];
                float q110 = cube[LUT3D_INDEX(r1, g1, b0, dim, dim2) + i];
                float q111 = cube[LUT3D_INDEX(r1, g1, b1, dim, dim2) + i];

                float out = triLerp(red, green, blue, q000, q001, q010, q011, q100, q101, q110, q111, r0, r1, g0, g1, b0, b1);

                //Output
                pix[i] = LIMIT16( out * 65535.0 );
            }
#else
            //Tetrahedral Interpolation
            red = red - r0;
            blue = blue - b0;
            green = green - g0;

            for( uint8_t i = 0; i < 3; i++ )
            {
                float q000 = cube[LUT3D_INDEX(r0, g0, b0, dim, dim2) + i];
                float q001 = cube[LUT3D_INDEX(r0, g0, b1, dim, dim2) + i];
                float q010 = cube[LUT3D_INDEX(r0, g1, b0, dim, dim2) + i];
                float q011 = cube[LUT3D_INDEX(r0, g1, b1, dim, dim2) + i];
                float q100 = cube[LUT3D_INDEX(r1, g0, b0, dim, dim2) + i];
                float q101 = cube[LUT3D_INDEX(r1, g0, b1, dim, dim2) + i];
                float q110 = cube[LUT3D_INDEX(r1, g1, b0, dim, dim2) + i];
                float q111 = cube[LUT3D_INDEX(r1, g1, b1, dim, dim2) + i];

                float out;
                if( green >= blue && blue >= red ) //T1
                {
                    out = ( (1.0 - green) * q000 ) + ( ( green - blue ) * q010 )
                                + ( ( blue - red ) * q011 ) + ( red * q111 );
                }
                else if( blue > red && red > green ) //T2
                {
                    out = ( (1.0 - blue) * q000 ) + ( ( blue - red ) * q001 )
                                + ( ( red - green ) * q101 ) + ( green * q111 );
                }
                else if( blue > green && green >= red ) //T3
                {
                    out = ( (1.0 - blue) * q000 ) + ( ( blue - green ) * q001 )
                                + ( ( green - red ) * q011 ) + ( red * q111 );
                }
                else if( red >= green && green > blue ) //T4
                {
                    out = ( (1.0 - red) * q000 ) + ( ( red - green ) * q100 )
                                + ( ( green - blue ) * q110 ) + ( blue * q111 );
                }
                else if( green > red && red >= blue ) //T5
                {
                    out = ( (1.0 - green) * q000 ) + ( ( green - red ) * q010 )
                                + ( ( red - blue ) * q110 ) + ( blue * q111 );
                }
                else //T6
                {
                    out = ( (1.0 - red) * q000 ) + ( ( red - blue ) * q100 )
                                + ( ( blue - green ) * q101 ) + ( green * q111 );
                }
                //Output
                pix[i] = pix[i] * factor2 + LIMIT16( out * 65535.0 ) * factor1;
            }
#endif
        }
    }
}
