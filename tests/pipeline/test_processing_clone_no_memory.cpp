// A processing clone that gets no memory is NULL: no crash, and nothing of it stays. The linker sends malloc, calloc and free of this
// program through the three functions below (pipeline_tests.pro, --wrap), so the product has no seam. No real memory is used up.
#include "../common/minitest.h"

#include <cstddef>
#include <cstdint>
extern "C" {
#include "../../src/processing/raw_processing.h"
}
#include "../../platform/qt/DynamicLookSet.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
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

TEST(LookAssistClone, TheEstimateOfAGradeCoversItsCloneTwiceWithMasksAndEitherKindOfLut)
{
    // Twice: the config of a grade copies the tables, the vignette and the LUT again. The film nets (half a megabyte) are left out of the
    // estimate: that is what the two megabytes are for. Without the LUT it is short by more than that.
    for( const int is3d : { 0, 1 } )
    {
        processingObject_t * src = initProcessingObject();
        ASSERT_TRUE(src != nullptr);
        const std::size_t side = is3d ? 64 : 65535;
        const std::size_t pixels = 1920 * 1080;
        src->lut->dimension = static_cast<uint16_t>(side);
        src->lut->is3d = is3d;
        src->lut->cube = static_cast<float *>(std::calloc((is3d ? side * side * side : side) * 3, sizeof(float)));
        src->vignette_strength = 10;
        src->vignette_mask_pixels = pixels;
        src->vignette_mask = static_cast<float *>(std::calloc(pixels, sizeof(float)));
        src->vignette_end = src->vignette_mask + pixels;
        src->gradient_enable = 1;
        src->gradient_mask_pixels = pixels;
        src->gradient_mask = static_cast<uint16_t *>(std::calloc(pixels, sizeof(uint16_t)));
        ASSERT_TRUE(src->lut->cube && src->vignette_mask && src->gradient_mask);
        processingObject_t * clone = cloneWithFailureAt(src, 0);
        ASSERT_TRUE(clone != nullptr);
        const uint64_t estimate = dynamic_look::bytesOfAGrade(*clone);
        std::printf("[clone-bytes] is3d=%d clone=%llu estimate=%llu\n", is3d, static_cast<unsigned long long>(g_seam.bytes),
                    static_cast<unsigned long long>(estimate));
        ASSERT_TRUE(2 * g_seam.bytes <= estimate + (2u << 20));
        ASSERT_TRUE(estimate <= 2 * g_seam.bytes);
        processingFreeClone(clone);
        freeProcessingObject(src);
    }
}
