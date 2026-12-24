// A processing clone that gets no memory is NULL: no crash, and nothing of it stays. The linker sends malloc, calloc and free of this
// program through the three functions below (pipeline_tests.pro, --wrap), so the product has no seam. No real memory is used up.
#include "../common/minitest.h"

#include <cstddef>
#include <cstdint>
extern "C" {
#include "../../src/processing/raw_processing.h"
}
#include "../../platform/qt/DynamicLookSet.h"
#include "../../platform/qt/GpuPreviewProcessing.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <thread>

extern "C" {
void * __real_malloc(size_t bytes);
void * __real_calloc(size_t count, size_t bytes);
void __real_free(void * block);
void * __wrap_malloc(size_t bytes);
void * __wrap_calloc(size_t count, size_t bytes);
void __wrap_free(void * block);
}

namespace {

// While armed, on the test's own thread only: every allocation is counted, number `failAt` fails, and what lives is remembered.
struct Seam
{
    bool armed = false;
    std::thread::id thread;
    int calls = 0;
    int failAt = 0; // 0: none
    uint64_t bytes = 0; // asked for in all
    int lost = 0;   // more live blocks than places
    void * live[256] = {};
};
Seam g_seam;

bool counted()
{
    return g_seam.armed && g_seam.thread == std::this_thread::get_id();
}

bool refused(uint64_t bytes)
{
    if( !counted() ) return false;
    g_seam.bytes += bytes;
    return ++g_seam.calls == g_seam.failAt;
}

void * remember(void * block)
{
    if( !block || !counted() ) return block;
    for( void *& place : g_seam.live )
    {
        if( place ) continue;
        place = block;
        return block;
    }
    ++g_seam.lost;
    return block;
}

int alive()
{
    int n = g_seam.lost;
    for( const void * place : g_seam.live ) n += place != nullptr;
    return n;
}

template <typename Make>
processingObject_t * madeWithFailureAt(int failAt, const Make & make)
{
    g_seam = Seam();
    g_seam.thread = std::this_thread::get_id();
    g_seam.failAt = failAt;
    g_seam.armed = true;
    processingObject_t * made = make();
    g_seam.armed = false;
    return made;
}

processingObject_t * cloneWithFailureAt(const processingObject_t * src, int failAt)
{
    return madeWithFailureAt(failAt, [src]() { return processingCloneForRenderOverride(src); });
}

} // namespace

extern "C" void * __wrap_malloc(size_t bytes)
{
    return refused(bytes) ? nullptr : remember(__real_malloc(bytes));
}

extern "C" void * __wrap_calloc(size_t count, size_t bytes)
{
    return refused(count * bytes) ? nullptr : remember(__real_calloc(count, bytes));
}

extern "C" void __wrap_free(void * block)
{
    if( block && counted() )
    {
        for( void *& place : g_seam.live )
        {
            if( place == block ) place = nullptr;
        }
    }
    __real_free(block);
}

TEST(LookAssistClone, ACloneWithoutMemoryAtAnyAllocationIsNullAndLeavesNothing)
{
    // The first one has every node kind of a transfer function (number, x, a sign, + * ^, a comma, functions of 0, 1 and 2 arguments); the
    // second goes the way of a split curve. With a LUT and both masks: every copy the clone makes.
    char every[] = "(0, abs(-x) * 0.5 + pow(x, 2) ^ 1 - e * 0 + pi() * 0)";
    char split[] = "x < 0.25 ? x * 2 : pow(x, 0.5)";
    for( char * function : { every, split } )
    {
        processingObject_t * src = initProcessingObject();
        ASSERT_TRUE(src != nullptr);
        ASSERT_EQ(0, processingSetTransferFunction(src, function));
        src->lut->dimension = 2;
        src->lut->is3d = 1;
        src->lut->cube = static_cast<float *>(std::calloc(24, sizeof(float)));
        src->vignette_strength = 10;
        src->vignette_mask_pixels = 64;
        src->vignette_mask = static_cast<float *>(std::calloc(64, sizeof(float)));
        src->vignette_end = src->vignette_mask + 64;
        src->gradient_enable = 1;
        src->gradient_mask_pixels = 64;
        src->gradient_mask = static_cast<uint16_t *>(std::calloc(64, sizeof(uint16_t)));
        ASSERT_TRUE(src->lut->cube && src->vignette_mask && src->gradient_mask);

        processingObject_t * clone = cloneWithFailureAt(src, 0);
        const int allocations = g_seam.calls;
        ASSERT_TRUE(clone != nullptr);
        ASSERT_TRUE(clone->lut->cube && clone->vignette_mask && clone->gradient_mask && clone->transfer_function);
        // The object, the filter and its 9 nets, the LUT, 18 matrix tables, 3 buffers with 3 images, 11 zone tables, the cube, 2 strings
        // and 2 masks, without the nodes of the function.
        ASSERT_TRUE(allocations > 52);
        ASSERT_TRUE(alive() > 52);
        g_seam.armed = true;
        processingFreeClone(clone);
        g_seam.armed = false;
        ASSERT_EQ(0, alive());

        for( int n = 1; n <= allocations; ++n )
        {
            clone = cloneWithFailureAt(src, n);
            ASSERT_TRUE(clone == nullptr);
            ASSERT_TRUE(g_seam.calls >= n); // the failure did happen
            ASSERT_EQ(0, alive());
        }
        std::printf("[clone-no-memory] allocations=%d\n", allocations);

        // The source is untouched, and the next clone has everything again.
        clone = cloneWithFailureAt(src, 0);
        ASSERT_TRUE(clone != nullptr);
        ASSERT_EQ(0, std::strcmp(function, clone->transfer_function_string));
        ASSERT_EQ(0, std::memcmp(src->pre_calc_gamma, clone->pre_calc_gamma, sizeof(src->pre_calc_gamma)));
        processingFreeClone(clone);
        freeProcessingObject(src);
    }
}

TEST(LookAssistClone, TheAppStillStartsWithoutAFilmNetOrAFirstBlurImage)
{
    // The order of the full init: the object, the filter, its 9 nets (3 to 11), the LUT, 18 tables, 3 buffers, their images (34 to 36).
    for( const int n : { 3, 4, 5, 6, 7, 8, 9, 10, 11, 34, 35, 36 } )
    {
        processingObject_t * made = madeWithFailureAt(n, []() { return initProcessingObject(); });
        ASSERT_TRUE(made != nullptr);
        ASSERT_TRUE(made->transfer_function != nullptr);
        processingObject_t * clone = processingCloneForRenderOverride(made); // has what the source is missing
        ASSERT_TRUE(clone != nullptr);
        processingFreeClone(clone);
        freeProcessingObject(made);
    }
}

TEST(LookAssistClone, ASourceThatGotNoTransferFunctionHasNoClone)
{
    processingObject_t * src = initProcessingObject();
    ASSERT_TRUE(src != nullptr);
    char * const string = src->transfer_function_string;
    src->transfer_function_string = nullptr;
    processingObject_t * clone = cloneWithFailureAt(src, 0);
    ASSERT_TRUE(clone == nullptr);
    ASSERT_EQ(0, alive());
    src->transfer_function_string = string;
    freeProcessingObject(src);
}

namespace {

// What startDynamicLookSet asks the worker's room for: the clone, and the config the builder made of the same settings.
uint64_t gradeEstimate(const processingObject_t & clone, const processingObject_t * settings)
{
    return dynamic_look::bytesOfAClone(clone) + gpuPreviewProcessingConfigBytes(gpuPreviewProcessingBuildConfig(settings));
}

bool roomAt(uint64_t freeBytes, uint64_t estimate)
{
    return dynamic_look::roomForAnotherGrade(freeBytes, estimate, dynamic_look::kFreeMemoryFloor);
}

void putLut(processingObject_t * src, std::size_t side, bool is3d)
{
    src->lut_on = 1;
    src->lut->dimension = static_cast<uint16_t>(side);
    src->lut->is3d = is3d;
    src->lut->cube = static_cast<float *>(std::calloc((is3d ? side * side * side : side) * 3, sizeof(float)));
    ASSERT_TRUE(src->lut->cube != nullptr);
}

// Every stage of the preview config that has a table of its own.
void switchEveryTableOn(processingObject_t * src, std::size_t pixels)
{
    src->allow_creative_adjustments = 1;
    src->contrast = 0.5;
    src->hue_vs_hue_used = 1;
    src->shadows_highlights.shadows = 0.5;
    src->vignette_strength = 10;
    src->vignette_mask_pixels = pixels;
    src->vignette_mask = static_cast<float *>(std::calloc(pixels, sizeof(float)));
    src->vignette_end = src->vignette_mask + pixels;
    src->gradient_enable = 1;
    src->gradient_exposure_stops = 1.0;
    src->gradient_contrast = 0.5;
    src->gradient_mask_pixels = pixels;
    src->gradient_mask = static_cast<uint16_t *>(std::calloc(pixels, sizeof(uint16_t)));
    ASSERT_TRUE(src->vignette_mask && src->gradient_mask);
}

// Grain 1 (the config builder refuses it) and an enabled 3D LUT, no masks: the grade fits into freeBytes. With Grain off the config is
// built and copies the LUT again: fitsWithConfig.
void aGradeWithGrainFits(std::size_t side, uint64_t freeBytes, bool fitsWithConfig)
{
    processingObject_t * src = initProcessingObject();
    ASSERT_TRUE(src != nullptr);
    putLut(src, side, true);
    src->grainStrength = 1;
    processingObject_t * clone = cloneWithFailureAt(src, 0);
    ASSERT_TRUE(clone != nullptr);
    const uint64_t needed = g_seam.bytes;
    const uint64_t withGrain = gradeEstimate(*clone, src);
    src->grainStrength = 0;
    const uint64_t withoutGrain = gradeEstimate(*clone, src);
    std::printf("[grade-bytes] lut=%d needed=%llu estimate=%llu without_grain=%llu above_the_floor=%llu\n", static_cast<int>(side),
                static_cast<unsigned long long>(needed), static_cast<unsigned long long>(withGrain),
                static_cast<unsigned long long>(withoutGrain), static_cast<unsigned long long>(freeBytes - dynamic_look::kFreeMemoryFloor));
    ASSERT_TRUE(roomAt(freeBytes, withGrain));
    ASSERT_FALSE(roomAt(dynamic_look::kFreeMemoryFloor + needed - 1, withGrain));
    ASSERT_EQ(fitsWithConfig, roomAt(freeBytes, withoutGrain));
    processingFreeClone(clone);
    freeProcessingObject(src);
}

} // namespace

// Sol's two inputs.
TEST(LookAssistClone, AGradeWithA33CubeThatFitsIsNotRefusedForAConfigThatIsNotBuilt)
{
    aGradeWithGrainFits(33, dynamic_look::kFreeMemoryFloor + (uint64_t(20) << 20), true);
}

TEST(LookAssistClone, AGradeWithA129CubeThatFitsIsNotRefusedForAConfigThatIsNotBuilt)
{
    aGradeWithGrainFits(129, 1124073472, false);
}

TEST(LookAssistClone, TheEstimateOfAGradeCoversWhatItsBuildAllocatesAndLittleMore)
{
    // The clone and its two setters are measured (malloc and calloc); the tables of the config are added up from what the stages copy.
    // With no LUT, a 1D and a 3D one, each on and off, with the plain settings and with every table, with and without a config.
    const uint64_t table16 = 65536 * sizeof(uint16_t);
    const uint64_t table32 = 65536 * sizeof(float);
    const std::size_t pixels = 1920 * 1080;
    int cases = 0;
    for( const int lut : { 0, 1, 2, 3, 4 } ) // none, 1D, 3D, 1D off, 3D off
    {
        for( const bool every : { false, true } )
        {
            for( const bool grain : { false, true } )
            {
                processingObject_t * src = initProcessingObject();
                ASSERT_TRUE(src != nullptr);
                src->allow_creative_adjustments = 0;
                const bool is3d = lut == 2 || lut == 4;
                const uint64_t side = is3d ? 64 : 65535;
                const uint64_t lutBytes = lut ? (is3d ? side * side * side : side) * 3 * sizeof(float) : 0;
                if( lut ) putLut(src, side, is3d);
                if( lut > 2 ) src->lut_on = 0;
                if( every ) switchEveryTableOn(src, pixels);
                src->grainStrength = grain ? 1 : 0;

                // Levels, matrix, gamma; and curves, hue curves, two floats, the vignette, and the gradient's own six.
                uint64_t config = 5 * table16 + 3 * table32;
                if( every ) config += 5 * table16 + 4 * 36000 * sizeof(float) + 2 * table32 + pixels * sizeof(float) + 4 * table16 + table32;
                if( lut == 1 || lut == 2 ) config += lutBytes;
                if( grain ) config = 0;

                const uint64_t configEstimate = gpuPreviewProcessingConfigBytes(gpuPreviewProcessingBuildConfig(src));
                for( const double stops : { -4.0, 0.0, 4.0 } )
                {
                    processingObject_t * clone = madeWithFailureAt(0, [src, stops]() {
                        processingObject_t * c = processingCloneForRenderOverride(src);
                        if( !c ) return c;
                        processingSetExposureStops(c, stops);
                        processingSetWhiteBalance(c, 6000.0 + 1000.0 * stops, stops);
                        return c;
                    });
                    ASSERT_TRUE(clone != nullptr);
                    // No grade of the job changes whether the builder makes a config, or how large it is.
                    const GpuPreviewProcessingConfig built = gpuPreviewProcessingBuildConfig(clone);
                    ASSERT_EQ(!grain, built.enabled);
                    ASSERT_EQ(configEstimate, gpuPreviewProcessingConfigBytes(built));
                    const uint64_t estimate = gradeEstimate(*clone, src);
                    const uint64_t needed = g_seam.bytes + config;
                    ASSERT_TRUE(estimate >= needed);
                    // At most 1 MiB over the clone, and what resize() rounds up in the tables that are filled in place.
                    ASSERT_TRUE(dynamic_look::bytesOfAClone(*clone) <= g_seam.bytes + (1u << 20));
                    ASSERT_TRUE(configEstimate >= config && configEstimate <= config + (config ? 3u << 20 : 0u));
                    if( stops == 0.0 )
                    {
                        std::printf("[grade-bytes] lut=%d every=%d grain=%d clone=%llu config=%llu/%llu estimate=%llu\n", lut, every, grain,
                                    static_cast<unsigned long long>(g_seam.bytes), static_cast<unsigned long long>(config),
                                    static_cast<unsigned long long>(configEstimate), static_cast<unsigned long long>(estimate));
                    }
                    processingFreeClone(clone);
                    ++cases;
                }
                freeProcessingObject(src);
            }
        }
    }
    ASSERT_EQ(5 * 2 * 2 * 3, cases);
}

TEST(LookAssistClone, EverySettingTheBuilderRefusesChargesNoConfig)
{
    processingObject_t * src = initProcessingObject();
    ASSERT_TRUE(src != nullptr);
    ASSERT_TRUE(gpuPreviewProcessingConfigBytes(gpuPreviewProcessingBuildConfig(src)) > 0);
    const auto refuses = [src](const char * name, const std::function<void(processingObject_t *)> & set) {
        const auto before = std::make_unique<processingObject_t>(*src); // some megabytes: not on the stack
        set(src);
        std::printf("[no-config] %s\n", name);
        ASSERT_FALSE(gpuPreviewProcessingIsSupported(src));
        ASSERT_EQ(uint64_t(0), gpuPreviewProcessingConfigBytes(gpuPreviewProcessingBuildConfig(src)));
        *src = *before;
    };
    refuses("grain", [](processingObject_t * p) { p->grainStrength = 1; });
    refuses("film filter", [](processingObject_t * p) { p->filter_on = 1; });
    refuses("clarity", [](processingObject_t * p) { p->clarity = 0.5; });
    refuses("rbf denoiser", [](processingObject_t * p) { p->rbfDenoiserLuma = 1; });
    refuses("ca correction", [](processingObject_t * p) { p->ca_desaturate = 1; });
    refuses("upside down", [](processingObject_t * p) { p->transformation = TR_ROT180; });
    refuses("LUT without a cube", [](processingObject_t * p) { p->lut_on = 1; });
    refuses("gradient without a mask", [](processingObject_t * p) { p->gradient_enable = 1; });
    freeProcessingObject(src);
}
