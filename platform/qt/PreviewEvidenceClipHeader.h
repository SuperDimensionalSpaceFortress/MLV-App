#ifndef PREVIEWEVIDENCECLIPHEADER_H
#define PREVIEWEVIDENCECLIPHEADER_H

// GPU-PREVIEW-PRESENTATION-RUNTIME-1 r7 pass 2 (adversary fc79fa4d A4): the producer derives a clip's display size from
// the clip FILE's first blocks (tools/repo_hygiene/gpu_preview_matrix.py read_clip_header: MLVI, then RAWI and RAWC
// before the first VIDF, within the first 1 MiB). The app's digest size comes from the opened clip object, whose RAWI
// and RAWC can come from a .MAPP sidecar, or from a later RAWC block the walk read. This is the producer's rule over the
// same bytes, so the app can require the two sizes to be equal before it publishes. Header-only and Qt-free:
// tests/console/preview_evidence_clip_header_oracle.cpp runs it on generated files against read_clip_header itself.

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>

#include "../../src/batch/RawAspectStretchPolicy.h"

namespace preview_evidence {

// read_clip_header's own read limit
constexpr std::size_t kProducerHeaderReadBytes = std::size_t( 1 ) << 20;

struct ProducerDisplaySize
{
    int width = 0;
    int height = 0;
    const char *refusal = nullptr;   // the producer's refusal code and reason; nullptr when the size is set
};

inline std::uint32_t producerU32At(const unsigned char *d, std::size_t at)
{
    return static_cast<std::uint32_t>( d[at] ) | ( static_cast<std::uint32_t>( d[at + 1] ) << 8 )
         | ( static_cast<std::uint32_t>( d[at + 2] ) << 16 ) | ( static_cast<std::uint32_t>( d[at + 3] ) << 24 );
}

// read_clip_header's _lround: floor(x + 0.5) for x >= 0
inline long long producerRound(double x)
{
    return x >= 0.0 ? static_cast<long long>( std::floor( x + 0.5 ) ) : -static_cast<long long>( std::floor( -x + 0.5 ) );
}

// data holds the file's first bytes, at most kProducerHeaderReadBytes of them (the caller reads no more).
inline ProducerDisplaySize producerDisplaySizeFromHeader(const unsigned char *data, std::size_t length)
{
    ProducerDisplaySize result;
    if( length < 16 || std::memcmp( data, "MLVI", 4 ) != 0 ) { result.refusal = "BAD_CLIP not an MLV file"; return result; }
    const std::uint32_t mlviSize = producerU32At( data, 4 );
    if( mlviSize < 16 || mlviSize > length ) { result.refusal = "BAD_CLIP MLVI block size"; return result; }
    bool haveRawi = false;
    bool haveRawc = false;
    int rawiWidth = 0;
    int rawiHeight = 0;
    int binX = 0, skipX = 0, binY = 0, skipY = 0;
    std::uint64_t off = mlviSize;
    while( off + 16 <= length && ( !haveRawi || !haveRawc ) )
    {
        const unsigned char *block = data + off;
        const std::uint32_t size = producerU32At( data, static_cast<std::size_t>( off ) + 4 );
        if( size < 16 ) { result.refusal = "BAD_CLIP block size"; return result; }
        if( std::memcmp( block, "RAWI", 4 ) == 0 && off + 20 <= length )
        {
            rawiWidth = static_cast<int>( block[16] | ( block[17] << 8 ) );
            rawiHeight = static_cast<int>( block[18] | ( block[19] << 8 ) );
            haveRawi = true;
        }
        else if( std::memcmp( block, "RAWC", 4 ) == 0 && off + 32 <= length )
        {
            binX = block[24]; skipX = block[25]; binY = block[26]; skipY = block[27];
            haveRawc = true;
        }
        else if( std::memcmp( block, "VIDF", 4 ) == 0 )
            break;
        off += size;
    }
    if( !haveRawi ) { result.refusal = "BAD_CLIP no RAWI before the first frame"; return result; }
    // mlv_aspect_ratio: (binning_y + skipping_y) / (binning_x + skipping_x) as float, 0 without RAWC or with x 0
    float aspect = 0.0f;
    if( haveRawc && binX + skipX != 0 )
        aspect = static_cast<float>( binY + skipY ) / static_cast<float>( binX + skipX );
    // stretch_for_aspect: the selection's factors as they are (vertical 1/3 is a height factor of 0.3333 here)
    double stretchX = 1.0;
    double stretchY = 1.0;
    if( aspect != 0.0f )
    {
        if( !std::isfinite( aspect ) || aspect <= 0.0f ) { result.refusal = "BAD_ASPECT aspect"; return result; }
        const RawAspectStretchSelection selection = rawAspectStretchSelectionForRatio( static_cast<double>( aspect ) );
        if( !selection.valid ) { result.refusal = "BAD_ASPECT aspect has no stretch selection"; return result; }
        stretchX = selection.horizontalFactor;
        stretchY = selection.verticalFactor;
    }
    // display_dims
    if( rawiWidth <= 1 || rawiHeight <= 1 ) { result.refusal = "BAD_ASPECT RAWI"; return result; }
    const long long w = producerRound( rawiWidth * stretchX );
    const long long h = producerRound( rawiHeight * stretchY );
    result.width = static_cast<int>( w < 1 ? 1 : w );
    result.height = static_cast<int>( h < 1 ? 1 : h );
    return result;
}

} // namespace preview_evidence

#endif // PREVIEWEVIDENCECLIPHEADER_H
