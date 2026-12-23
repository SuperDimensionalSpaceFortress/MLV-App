// The key of a disabled base config (platform/qt/DynamicLookBaseKey.h): every setting moves it, and nothing a render or a frame refresh
// does moves it, so the last paused look is still there when Play starts.
#include "../common/minitest.h"

#include "../../platform/qt/DynamicLookBaseKey.h"

#include <cstdlib>
#include <functional>
#include <memory>
#include <utility>
#include <vector>

using namespace dynamic_look;

namespace
{

struct Base
{
    // Zeroed like the engine's own allocation; much too big for the stack.
    std::unique_ptr<processingObject_t, void ( * )( void * )> object{
        static_cast<processingObject_t *>( std::calloc( 1, sizeof( processingObject_t ) ) ), &std::free };
    filterObject_t *filter = static_cast<filterObject_t *>( std::calloc( 1, sizeof( filterObject_t ) ) );
    lut_t lut{};
    std::vector<float> cube = std::vector<float>( 3 * 2 * 2 * 2, 0.5f );
    std::vector<float> vignette = std::vector<float>( 64, 1.0f );
    std::vector<uint16_t> gradient = std::vector<uint16_t>( 64, 7 );
    char transfer[8] = "x";
    int dualIso = 1;

    Base()
    {
        object->grainStrength = 1; // what disables the preview config
        object->filter = filter;
        object->lut = &lut;
        lut.dimension = 2;
        lut.is3d = 1;
        lut.cube = cube.data();
        object->vignette_mask = vignette.data();
        object->vignette_end = vignette.data() + vignette.size();
        object->gradient_mask = gradient.data();
        object->transfer_function_string = transfer;
        object->dual_iso = &dualIso;
    }
    ~Base() { std::free( filter ); }
    uint64_t key( uint64_t gradientRevision = 0 ) const { return liveSettingsKey( *object, gradientRevision ); }
};

} // namespace

TEST(LookAssistDynamicBaseKey, WhatARenderOrPlayStartWritesLeavesTheKey)
{
    Base b;
    processingObject_t &p = *b.object;
    const uint64_t before = b.key();
    ASSERT_EQ( before, b.key() );
    const std::vector<std::function<void()>> writes = {
        [&]() { p.highest_green_diso = 30208; },
        [&]() { p.highest_green_gradient_diso = 30464; },
        [&]() { p.black_level = 8192.0f; p.white_level = 60000; p.pre_calc_levels[1] = 9; p.pre_calc_levels[65535] = 9; },
        [&]() { ++p.shadows_highlights.blur_generation; p.shadows_highlights.quarter_blur_ready = 1; },
        [&]() { p.shadows_highlights.quarter_blur_frame_width = 960; p.shadows_highlights.quarter_blur_frame_height = 540; },
        [&]() { p.denoiser_context = reinterpret_cast<denoise_2d_median_context_t *>( &b ); },
        [&]() { p.sharpen_mask_gray = b.gradient.data(); p.sharpen_mask_contour = b.gradient.data(); p.sharpen_mask_capacity = 64; },
        [&]() { p.x_value = 0.25; },
        [&]() { b.dualIso = 2; }, // the playback mode of a dual-ISO clip
    };
    for( const auto &write : writes )
    {
        write();
        ASSERT_EQ( before, b.key() );
    }
    // The same text at another address is the same function.
    char again[8] = "x";
    p.transfer_function_string = again;
    ASSERT_EQ( before, b.key() );
}

TEST(LookAssistDynamicBaseKey, EverySettingMovesTheKey)
{
    Base b;
    processingObject_t &p = *b.object;
    std::vector<uint64_t> keys{ b.key() };
    const std::vector<std::function<void()>> edits = {
        [&]() { p.grainStrength = 2; }, [&]() { p.grainLumaWeight = 1; }, [&]() { p.filter_on = 1; },
        [&]() { b.filter->strength = 0.5; }, [&]() { b.filter->filter_option = 3; },
        [&]() { p.rbfDenoiserLuma = 1; }, [&]() { p.rbfDenoiserChroma = 1; }, [&]() { p.rbfDenoiserRange = 1; },
        [&]() { p.denoiserWindow = 7; }, [&]() { p.denoiserStrength = 1; }, [&]() { p.ca_desaturate = 1; }, [&]() { p.ca_radius = 1; },
        [&]() { p.clarity = 0.5; }, [&]() { p.sharpen = 0.5; }, [&]() { p.sharpen_bias = 0.5; }, [&]() { p.sh_masking = 1; },
        [&]() { p.transformation = TR_ROT180; }, [&]() { p.cs_zone.use_cs = 1; }, [&]() { p.cs_zone.chroma_blur_radius = 200; },
        [&]() { p.exposure_stops = 1.0; }, [&]() { p.kelvin = 5000.0; }, [&]() { p.wb_tint = 1.0; }, [&]() { p.contrast = 0.5; },
        [&]() { p.pivot = 0.5; }, [&]() { p.saturation = 1.5; }, [&]() { p.vibrance = 1.5; }, [&]() { p.gamma_power = 2.2; },
        [&]() { p.shadows_highlights.shadows = 0.5; }, [&]() { p.shadows_highlights.highlights = 0.5; }, [&]() { p.lighten = 0.5; },
        [&]() { p.gcurve_y[65535] = 1; }, [&]() { p.hue_vs_hue[35999] = 1.0f; }, [&]() { p.toning_wet[2] = 1.0f; },
        [&]() { p.highlight_reconstruction = 1; }, [&]() { p.exr_mode = 1; }, [&]() { p.AgX = 1; }, [&]() { p.colour_gamut = 1; },
        [&]() { p.use_cam_matrix = 1; }, [&]() { p.tonemap_function = 1; }, [&]() { p.allow_creative_adjustments = 1; },
        [&]() { p.gradient_exposure_stops = 1.0; }, [&]() { p.gradient_contrast = 1.0; }, [&]() { p.gradient_enable = 1; },
        [&]() { p.transfer_split = 1; }, [&]() { p.transfer_split_value = 1.0; },
        [&]() { p.vignette_strength = 5; }, [&]() { b.vignette[63] = 0.5f; }, [&]() { p.lut_on = 1; }, [&]() { b.cube[23] = 0.25f; },
        [&]() { b.lut.intensity = 50; }, [&]() { b.transfer[0] = 'y'; }, [&]() { b.transfer[1] = '1'; },
    };
    for( const auto &edit : edits )
    {
        edit();
        const uint64_t now = b.key();
        for( const uint64_t earlier : keys ) ASSERT_TRUE( now != earlier );
        keys.push_back( now );
    }
    // A redrawn gradient mask keeps its address: its revision counts, while the gradient is on.
    ASSERT_TRUE( b.key( 1 ) != b.key( 2 ) );
    p.gradient_enable = 0;
    ASSERT_EQ( b.key( 1 ), b.key( 2 ) );
}

TEST(LookAssistDynamicBaseKey, ThePausedLookHoldsFromPlayStartToTheFirstPublication)
{
    // Grain 1, a paused frame with its look, then Play: two frame refreshes and a render before the first playing lookup, and the set
    // publishes nothing yet. A changed setting drops the look, as it should.
    struct Snapshot
    {
        std::vector<Tuple> tuples( const std::function<bool()> & ) const { return { { 300, 6000, 0 } }; }
        std::shared_ptr<int> build( const Tuple & ) const { return std::make_shared<int>( 1 ); }
    };
    Base b;
    LookState<Snapshot, int> looks( false );
    const auto identity = [&b]() {
        Identity id;
        id.baseGen = ( 1ULL << 63 ) | b.key();
        id.totalFrames = 300;
        return id;
    };
    const Tuple paused{ 300, 6000, 0 };
    looks.keepOnly( identity() );
    looks.applyFixed( identity().baseGen, paused, std::make_shared<int>( 0 ) );
    ++b.object->shadows_highlights.blur_generation;
    b.object->highest_green_diso = 29952;
    looks.keepOnly( identity() );
    looks.start( identity(), std::make_shared<Snapshot>(), []() {} );
    ASSERT_TRUE( looks.lookup( paused ).source == Source::Fixed );
    b.object->grainStrength = 2;
    looks.keepOnly( identity() );
    ASSERT_TRUE( looks.lookup( paused ).source == Source::Base );
    ASSERT_FALSE( looks.hasJob );
}
