#include "ojph_decoder_test_stub.h"

#include <atomic>
#include <vector>

namespace {

OjphStubPlan & plan()
{
    static OjphStubPlan value;
    return value;
}

std::atomic<int> & decoderNewCount()
{
    static std::atomic<int> value{0};
    return value;
}

std::atomic<int> & probeCount()
{
    static std::atomic<int> value{0};
    return value;
}

std::atomic<int> & decodeCount()
{
    static std::atomic<int> value{0};
    return value;
}

std::atomic<int> & encoderNewCount()
{
    static std::atomic<int> value{0};
    return value;
}

std::atomic<int> & encoderFreeCount()
{
    static std::atomic<int> value{0};
    return value;
}

/* The real encoders in the order of creation since the last reset; a freed one leaves a null, so a reused address never
 * takes over its number. Written by the creating/freeing thread only; the four encode threads only read it. */
std::vector<void *> & encoders()
{
    static std::vector<void *> value;
    return value;
}

/* Distinct non-null handle so the production branch's null check is exercised
 * the same way it is against the real codec. */
int g_handle = 0;

} // namespace

OjphStubPlan ojphStubQuarterFramePlan(uint32_t quarterWidth, uint32_t quarterHeight)
{
    OjphStubPlan value;
    value.probe_result = 0;
    value.probe_width = quarterWidth;
    value.probe_height = quarterHeight;
    value.probe_components = 1;
    value.probe_bit_depth = 12;
    value.decode_pixels = 0;
    value.fill_value = 1234;
    return value;
}

void ojphStubReset(const OjphStubPlan & new_plan)
{
    plan() = new_plan;
    decoderNewCount().store(0);
    probeCount().store(0);
    decodeCount().store(0);
    encoderNewCount().store(0);
    encoderFreeCount().store(0);
    encoders().clear();
}

OjphRealCodecScope::OjphRealCodecScope()
    : m_previous(plan())
{
    OjphStubPlan real;
    real.real_codec = true;
    ojphStubReset(real);
}

/* r10 (adversary r9 pass 3 A2): restore the plan this scope replaced (an outer scope's real plan, or the stub's) */
OjphRealCodecScope::~OjphRealCodecScope() { ojphStubReset(m_previous); }

int ojphStubDecoderNewCount() { return decoderNewCount().load(); }
int ojphStubProbeCount() { return probeCount().load(); }
int ojphStubDecodeCount() { return decodeCount().load(); }
int ojphStubEncoderNewCount() { return encoderNewCount().load(); }
int ojphStubEncoderFreeCount() { return encoderFreeCount().load(); }

#ifdef ENABLE_JPEG2K

#include "../../src/mlv/OpenJPH/ojph_wrapper.h"
#include "ojph_real_codec.h"

extern "C" {

void * ojph_decoder_new()
{
    decoderNewCount().fetch_add(1);
    if (plan().real_codec) return ojph_real_decoder_new();   // r9: a real handle, never &g_handle
    return &g_handle;
}

int ojph_decoder_probe(void * d, const uint8_t * data, size_t size,
                       uint32_t * w, uint32_t * h,
                       uint32_t * num_comps, uint32_t * bit_depth,
                       int * is_signed)
{
    probeCount().fetch_add(1);
    if (d && d != &g_handle) return ojph_real_decoder_probe(d, data, size, w, h, num_comps, bit_depth, is_signed);
    if (!d || !data || size == 0) return -1;
    const OjphStubPlan & p = plan();
    if (w) *w = p.probe_width;
    if (h) *h = p.probe_height;
    if (num_comps) *num_comps = p.probe_components;
    if (bit_depth) *bit_depth = p.probe_bit_depth;
    if (is_signed) *is_signed = 0;
    return p.probe_result;
}

size_t ojph_decoder_decode_into(void * d, const uint8_t * data, size_t size,
                                int32_t * out_pixels, size_t out_pixels_cap,
                                uint32_t * out_w, uint32_t * out_h,
                                uint32_t * out_num_comps)
{
    decodeCount().fetch_add(1);
    if (d && d != &g_handle)
        return ojph_real_decoder_decode_into(d, data, size, out_pixels, out_pixels_cap, out_w, out_h, out_num_comps);
    if (!d || !data || size == 0 || !out_pixels || out_pixels_cap == 0) return 0;
    const OjphStubPlan & p = plan();
    const size_t produced = p.decode_pixels ? p.decode_pixels : out_pixels_cap;
    /* Never write past what the production branch offered: a stub that
     * overran would hide the very bound this suite is protecting. */
    const size_t written = produced < out_pixels_cap ? produced : out_pixels_cap;
    for (size_t i = 0; i < written; ++i) out_pixels[i] = p.fill_value;
    if (out_w) *out_w = p.probe_width;
    if (out_h) *out_h = p.probe_height;
    if (out_num_comps) *out_num_comps = p.probe_components;
    return produced;
}

void ojph_decoder_free(void * d)
{
    if (d && d != &g_handle) ojph_real_decoder_free(d);
}

/* The JPEG2000 export branch: by default the encoder seam refuses. With a real_codec plan it hands out real encoders, so,
 * as for the decoder, every non-null handle is a real one. */
void * ojph_encoder_new()
{
    if (!plan().real_codec) return nullptr;
    void * e = ojph_real_encoder_new();
    if (e)
    {
        encoderNewCount().fetch_add(1);
        encoders().push_back(e);
    }
    return e;
}

void ojph_encoder_set_image(void * e, uint32_t w, uint32_t h, uint32_t num_comps, uint32_t bit_depth, int is_signed)
{
    if (e) ojph_real_encoder_set_image(e, w, h, num_comps, bit_depth, is_signed);
}

void ojph_encoder_set_lossless(void * e, int lossless) { if (e) ojph_real_encoder_set_lossless(e, lossless); }
void ojph_encoder_set_decompositions(void * e, uint32_t n) { if (e) ojph_real_encoder_set_decompositions(e, n); }
void ojph_encoder_set_quantization(void * e, float q) { if (e) ojph_real_encoder_set_quantization(e, q); }

/* Runs on the export's four OpenMP threads: it only reads the plan and the encoder list. */
size_t ojph_encoder_encode_into(void * e, const int32_t * pixels, uint8_t * out_buf, size_t out_buf_size)
{
    if (!e) return 0;
    const OjphStubPlan & p = plan();
    const std::vector<void *> & list = encoders();
    size_t capacity = out_buf_size;
    if (p.limited_encoder >= 0 && static_cast<size_t>(p.limited_encoder) < list.size() &&
        list[static_cast<size_t>(p.limited_encoder)] == e && p.limited_capacity < capacity)
    {
        capacity = p.limited_capacity;
    }
    return ojph_real_encoder_encode_into(e, pixels, out_buf, capacity);
}

void ojph_encoder_free(void * e)
{
    if (!e) return;
    for (void *& known : encoders())
        if (known == e) known = nullptr;
    encoderFreeCount().fetch_add(1);
    ojph_real_encoder_free(e);
}

} // extern "C"

#endif // ENABLE_JPEG2K
