#ifndef MLV_CHUNK_NAMES_H
#define MLV_CHUNK_NAMES_H

/* The names of a spanned clip's continuation parts, as the reader derives them.
 *
 * This is a statement of the rule load_all_chunks applies in src/mlv/video_mlv.c:3324-3357, which this header mirrors
 * and does not yet replace: the rule is stated twice until the follow-up card INAPP-BATCH-CHUNK-NAME-DEDUP-1 makes
 * load_all_chunks call mlv_chunk_file_name. Until then a change to one must be made to the other; the console test
 * MlvChunkNames.* checks this helper row by row against the rule as written there.
 *
 * The rule, on the clip path exactly as it is handed to the reader (bytes, not characters):
 * - the text after the LAST '.' anywhere in the path (strrchr, so a '.' in a directory name counts) must equal the
 *   three letters m, l, v in any case (strcasecmp), or the clip has no parts;
 * - a path with no '.' at all does have parts;
 * - part `seq` is the path with its last two bytes replaced by `seq` as two decimal digits (sprintf "%02d");
 * - the reader probes seq 0, 1, ... and stops at the first part that does not open or after seq 98
 *   (MLV_CHUNK_SEQ_COUNT names in all).
 * The reader overwrites the last two bytes of a path shorter than two bytes out of bounds; this helper names no parts
 * for such a path instead.
 *
 * Header-only and plain C, so the C reader and the C++ callers (platform/qt/ReceiptParityPaths.h) can both include it. */

#include <stddef.h>
#include <string.h>

#define MLV_CHUNK_SEQ_COUNT 99

/* Writes the name of continuation part `seq` of `base` into `out` (out_size bytes) and returns 1. Returns 0, writing
 * nothing, when `base` has no continuation parts by the rule above, `seq` is outside 0 .. MLV_CHUNK_SEQ_COUNT - 1,
 * `base` is shorter than two bytes, or `out` cannot hold the name and its terminating zero. */
static inline int mlv_chunk_file_name( const char *base, int seq, char *out, size_t out_size )
{
    if( !base || !out || seq < 0 || seq >= MLV_CHUNK_SEQ_COUNT ) return 0;
    const size_t len = strlen( base );
    if( len < 2 || out_size < len + 1 ) return 0;

    const char *dot = strrchr( base, '.' );
    if( dot )
    {
        const char *ext = dot + 1;
        /* strcasecmp( ext, "mlv" ) == 0, written out: strcasecmp is not in strict C++ or MSVC */
        if( !( ( ext[0] == 'm' || ext[0] == 'M' ) && ( ext[1] == 'l' || ext[1] == 'L' )
               && ( ext[2] == 'v' || ext[2] == 'V' ) && ext[3] == '\0' ) )
            return 0;
    }

    memcpy( out, base, len - 2 );
    out[len - 2] = (char)( '0' + seq / 10 );
    out[len - 1] = (char)( '0' + seq % 10 );
    out[len] = '\0';
    return 1;
}

#endif /* MLV_CHUNK_NAMES_H */
