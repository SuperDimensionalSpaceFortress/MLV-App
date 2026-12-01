/*!
 * \file cube_lut.c
 * \author masc4ii
 * \copyright 2018
 * \brief this module allows loading 1d/3d luts (.cube) and applies them on a picture
 */

#include "cube_lut.h"
#include <stdlib.h>
#include <stdio.h>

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
    float r, g, b;
    float inMin, inMax;

    FILE *fp;
    fp = fopen( filename, "r" );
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

    while( fgets (line, 250, fp) != NULL ) //No more than 250 characters on the line, cube specification
    {
        if(line[0] == '#' || line[0] == '\n' || line[0] == '\r') //Comment, just skip this line
        {
#ifndef STDOUT_SILENT
            printf("Comment line found and ignored\n");
#endif
            continue;
        }
        else if( sscanf(line, "TITLE%*[ \t]%[^\n]", lut->title ) == 1) //Title is set
        {
#ifndef STDOUT_SILENT
            printf("TITLE %s\n", lut->title);
#endif
            continue;
        }
        else if( sscanf(line, "LUT_1D_SIZE%*[ \t]%hu%*[^\n]", &lut->dimension) == 1) //LUT is 1D
        {
#ifndef STDOUT_SILENT
            printf("LUT_1D_SIZE %u\n", lut->dimension);
#endif
            if( size_line_after_data( lut, i, fp, error_message ) ) return -6;
            if( lut_size && lut->cube ) free( lut->cube ); //A size line repeated before the data: the last one counts
            lut_size = lut->dimension * 3;
            lut->is3d = 0;
            lut->cube = malloc( lut_size * sizeof( float ) );
            continue;
        }
        else if( sscanf(line, "LUT_3D_SIZE%*[ \t]%hu%*[^\n]", &lut->dimension) == 1) //LUT is 3D
        {
#ifndef STDOUT_SILENT
            printf("LUT_3D_SIZE %u\n", lut->dimension);
#endif
            if( size_line_after_data( lut, i, fp, error_message ) ) return -6;
            if( lut_size && lut->cube ) free( lut->cube ); //A size line repeated before the data: the last one counts
            lut_size = (uint32_t)lut->dimension * (uint32_t)lut->dimension * (uint32_t)lut->dimension * 3;
            lut->is3d = 1;
            lut->cube = malloc( lut_size * sizeof( float ) );
            continue;
        }
        else if( sscanf(line, "%f%*[ \t]%f%*[ \t]%f%*[^\n]", &r, &g, &b ) == 3) //Read data
        {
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
            printf("Data line #%u values: r = %f, g = %f, b = %f\n", i/3, r, g, b);
#endif
            lut->cube[i+0] = r;
            lut->cube[i+1] = g;
            lut->cube[i+2] = b;
            i+=3;
        }
        else if( sscanf(line, "DOMAIN_MIN%*[ \t]%f%*[ \t]%f%*[ \t]%f%*[^\n]", &lut->domain_min[0], &lut->domain_min[1], &lut->domain_min[2]) == 3) //Read domain min values
        {
#ifndef STDOUT_SILENT
            printf("DOMAIN_MIN %f %f %f\n", lut->domain_min[0], lut->domain_min[1], lut->domain_min[2]);
#endif
            continue;
        }
        else if( sscanf(line, "DOMAIN_MAX%*[ \t]%f%*[ \t]%f%*[ \t]%f%*[^\n]", &lut->domain_max[0], &lut->domain_max[1], &lut->domain_max[2]) == 3) //Read domain max values
        {
#ifndef STDOUT_SILENT
            printf("DOMAIN_MAX %f %f %f\n", lut->domain_max[0], lut->domain_max[1], lut->domain_max[2]);
#endif
            continue;
        }
        else if( sscanf(line, "LUT_1D_INPUT_RANGE%*[ \t]%f%*[ \t]%f%*[^\n]", &inMin, &inMax) == 2) //Read input range values (Resolve created), do nothing with it, because it is not in the specs
        {
#ifndef STDOUT_SILENT
            printf("LUT_1D_INPUT_RANGE %f %f\n", inMin, inMax);
#endif
            continue;
        }
        else if( sscanf(line, "LUT_3D_INPUT_RANGE%*[ \t]%f%*[ \t]%f%*[^\n]", &inMin, &inMax) == 2) //Read input range values (Resolve created), do nothing with it, because it is not in the specs
        {
#ifndef STDOUT_SILENT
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
    float *cube = lut->cube;
    float factorA = ( lut->dimension - 1 ) / 65536.0 / ( lut->domain_max[0] - lut->domain_min[0] );
    float factorB = ( lut->dimension - 1 ) / 65536.0 / ( lut->domain_max[1] - lut->domain_min[1] );
    float factorC = ( lut->dimension - 1 ) / 65536.0 / ( lut->domain_max[2] - lut->domain_min[2] );

    for (uint16_t * pix = image; pix < end; pix += 3)
    {
        //x
        float red   = ( pix[0] * factorA ) - lut->domain_min[0];
        float green = ( pix[1] * factorB ) - lut->domain_min[1];
        float blue  = ( pix[2] * factorC ) - lut->domain_min[2];

        //x0
        uint16_t r0 = (uint16_t)red;
        uint16_t g0 = (uint16_t)green;
        uint16_t b0 = (uint16_t)blue;
        //x1
        uint16_t r1 = r0 + 1;
        uint16_t g1 = g0 + 1;
        uint16_t b1 = b0 + 1;

        //Limit
        if( r0 >= lut->dimension ) r0 = lut->dimension - 1;
        if( g0 >= lut->dimension ) g0 = lut->dimension - 1;
        if( b0 >= lut->dimension ) b0 = lut->dimension - 1;
        if( r1 >= lut->dimension ) r1 = lut->dimension - 1;
        if( g1 >= lut->dimension ) g1 = lut->dimension - 1;
        if( b1 >= lut->dimension ) b1 = lut->dimension - 1;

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
