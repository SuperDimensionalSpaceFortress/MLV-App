/*!
 * \file DynamicLookBaseKey.h
 * \brief The key of a dynamic look's base settings when the GPU preview config cannot carry them (it is disabled: grain, filter, ...).
 *
 * A digest of the processing object itself. A counter would not do: every frame refresh moves it, the one of a Play start too, and
 * the looks of unchanged settings would go. Qt-free, reads plain memory, allocates nothing.
 */
#ifndef DYNAMICLOOKBASEKEY_H
#define DYNAMICLOOKBASEKEY_H

#include "DynamicLookSet.h"

extern "C" {
#include "../../src/processing/processing_object.h"
}

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace dynamic_look
{

inline uint64_t digestBytes( uint64_t hash, const void *data, size_t size )
{
    const unsigned char *bytes = static_cast<const unsigned char *>( data );
    for( size_t at = 0; at < size; at += sizeof( uint64_t ) )
    {
        uint64_t word = 0;
        std::memcpy( &word, bytes + at, size - at < sizeof( word ) ? size - at : sizeof( word ) );
        hash = ( hash ^ word ) * 0x9E3779B97F4A7C15ULL;
        hash ^= hash >> 32;
    }
    return ( hash ^ size ) * 1099511628211ULL;
}

// Everything in the object counts except what a render writes there and pointers to text or scratch: a field added later re-keys.
// The levels are left out too: a render writes its frame's levels into whatever object it renders through, a clone as well.
// So is the value behind dual_iso: Play start may change it, and a clone reads the clip's own flag, not a copy.
// The gradient mask counts by its revision, the vignette mask, the LUT, the filter and the transfer function by their content.
inline uint64_t liveSettingsKey( const processingObject_t &p, uint64_t gradientMaskRevision )
{
    const struct { size_t from, to; } skipped[] = {
        { offsetof( processingObject_t, black_level ), offsetof( processingObject_t, highlight_reconstruction ) }, // and white_level
        { offsetof( processingObject_t, highest_green_diso ), offsetof( processingObject_t, gcurve_y ) },          // both peaks
        { offsetof( processingObject_t, shadows_highlights.blur_image ), offsetof( processingObject_t, kelvin ) }, // the blur state
        { offsetof( processingObject_t, pre_calc_levels ), offsetof( processingObject_t, pre_calc_gamma ) },
        { offsetof( processingObject_t, denoiser_context ), offsetof( processingObject_t, rbfDenoiserLuma ) },
        { offsetof( processingObject_t, sharpen_mask_gray ), offsetof( processingObject_t, transfer_split ) },
        { offsetof( processingObject_t, transfer_function_string ), sizeof( processingObject_t ) },
    };
    const unsigned char *object = reinterpret_cast<const unsigned char *>( &p );
    uint64_t hash = digestBytes( 14695981039346656037ULL, &object, sizeof( object ) );
    size_t at = 0;
    for( const auto &skip : skipped )
    {
        hash = digestBytes( hash, object + at, skip.from - at );
        at = skip.to;
    }
    if( p.transfer_function_string ) hash = digestBytes( hash, p.transfer_function_string, std::strlen( p.transfer_function_string ) );
    if( p.filter )
    {
        hash = digestBytes( hash, &p.filter->strength, sizeof( p.filter->strength ) );
        hash = digestBytes( hash, &p.filter->filter_option, sizeof( p.filter->filter_option ) );
    }
    if( p.lut )
    {
        const size_t edge = p.lut->dimension;
        hash = digestBytes( hash, p.lut, sizeof( *p.lut ) );
        if( p.lut_on && p.lut->cube ) hash = digestBytes( hash, p.lut->cube, ( p.lut->is3d ? edge * edge * edge : edge ) * 3 * sizeof( float ) );
    }
    if( p.vignette_strength != 0 && p.vignette_mask && p.vignette_end > p.vignette_mask )
    {
        hash = digestBytes( hash, p.vignette_mask, static_cast<size_t>( p.vignette_end - p.vignette_mask ) * sizeof( float ) );
    }
    const uint64_t gradient = unhashedInputsKey( p.gradient_enable != 0 && p.gradient_mask, gradientMaskRevision, p.use_cam_matrix );
    return digestBytes( hash, &gradient, sizeof( gradient ) );
}

} // namespace dynamic_look

#endif // DYNAMICLOOKBASEKEY_H
