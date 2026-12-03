// DUALISO-GPU-AMAZE-RECON-CUDA-1 (round 1, hybrid): the Dual-ISO AMaZE export recon on the GPU.
// The CPU keeps the AMaZE demosaic (dualiso.c amaze_plane_stage); an EXPORT frame hands its clamped
// planes, squeezed map and fullres mask to the backend through the optional
// igpu_recon_set_amaze_frame, and the backend runs the edge stages and the shared downstream.
//
// Host-only (fake backend, no CUDA). The DLL-gated byte-exact matrix lives in
// test_dual_iso_pipeline.cpp (GpuExportAmazeParityMatrixIsByteExact).
//   a. AmazeExportPreparePlanesEqualCpuPlanes*: the export prepare's planes, squeezed map,
//      raw2ev/ev2raw and fullres mask are what diso_get_full20bit's AMaZE path used.
//   b. PlaybackPrepareStillRefusesAmaze: playback never gets an AMaZE GPU recon.
//   c. GpuExportAmazeFakeBackendReceivesPlanes: trusted and replace exports hand the planes over
//      when the symbol is present; without it the frame stays on the CPU.
//   d. GpuExportAmazeKillSwitchFallsBackToCpu: MLVAPP_GPU_EXPORT_AMAZE=0.
#include "../common/minitest.h"
#include "../common/repo_paths.h"

#include "mlv_pipeline_fixture.h"

#include "../../src/mlv/llrawproc/llrawproc.h"
#include "../../src/mlv/llrawproc/dualiso.h"

#include <QByteArray>
#include <QFile>
#include <QString>
#include <QTemporaryDir>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

extern "C" int llrpResetGpuExportBackendForTesting(void);
extern "C" int llrpResetGpuExportRunForTesting(void);
extern "C" int llrpGpuExportLastRunAttemptedForTesting(void);
extern "C" int llrpGpuExportLastTrustedForTesting(void);
extern "C" int llrpGpuExportLastReplacedForTesting(void);
extern "C" int llrpGpuExportLastSkipCodeForTesting(void);
extern "C" int llrpInstallFakeGpuPlaybackReconBackendForTesting(int install);
extern "C" int llrpSetFakeGpuBackendAmazeFrameSymbolForTesting(int present);
extern "C" uint64_t llrpFakeGpuBackendAmazeStateForTesting(int * last_run_interp,
                                                           int * last_run_had_amaze_frame,
                                                           uint64_t * set_calls,
                                                           const float ** red,
                                                           const float ** green,
                                                           const float ** blue,
                                                           const int ** squeezed,
                                                           int * stride,
                                                           int * rows,
                                                           const uint8_t ** mask,
                                                           uint64_t * mask_generation);
extern "C" int dualisoDebugStaticEvLutForTesting(int site, int black, int white, int * raw2ev_out, int * ev2raw_0_out);
extern "C" void llrpSetGpuPlaybackReconAllowedForCurrentThread(int enabled);
extern "C" int llrpResetGpuPlaybackReconRunForTesting(void);
extern "C" void llrpFakeGpuBackendInjectAmazeFrameFailureForTesting(int rc, int cuda_code, const char * name);
extern "C" void llrpFakeGpuBackendInjectRunFailureAfterOutputForTesting(int rc);

namespace
{

constexpr std::size_t kLutCount = std::size_t(1) << 20;          // DUALISO_RAW2EV_LUT_COUNT, mask size
constexpr std::size_t kEv2RawCount = std::size_t(24) * 65536;    // DUALISO_EV2RAW_LUT_COUNT
constexpr int kSkipUnsupportedInterpolation = 13;                // LLRP_GPU_EXPORT_SKIP_UNSUPPORTED_INTERPOLATION

// ---- direct (dualiso-level) fixtures: the oracle closed form of tools/gpu/oracle/vectors -----------

struct raw_info amazeRawInfo(int width, int height)
{
    struct raw_info raw = {};
    raw.width = width;
    raw.height = height;
    raw.pitch = width;
    raw.frame_size = width * height * 14 / 8;
    raw.bits_per_pixel = 14;
    raw.black_level = 2047;
    raw.white_level = 15000;
    raw.active_area.x1 = 0;
    raw.active_area.y1 = 0;
    raw.active_area.x2 = width;
    raw.active_area.y2 = height;
    raw.cfa_pattern = 0x02010100;
    return raw;
}

std::vector<uint16_t> amazeOracleFrame(const struct raw_info & raw)
{
    static const int kIsBright[4] = { 1, 1, 0, 0 };
    const int black = raw.black_level;
    const int white = raw.white_level;
    const double span = static_cast<double>(white - black);
    const double pi = 3.14159265358979323846;
    std::vector<uint16_t> frame(static_cast<size_t>(raw.width) * static_cast<size_t>(raw.height));
    for (int y = 0; y < raw.height; y++)
    {
        for (int x = 0; x < raw.width; x++)
        {
            const double gx = static_cast<double>(x) / static_cast<double>(raw.width - 1);
            const double gy = static_cast<double>(y) / static_cast<double>(raw.height - 1);
            const double grad = 0.5 * (gx + gy);
            const double tex = 0.18 * std::sin(x * (2.0 * pi / 64.0) + y * (2.0 * pi / 48.0));
            const double s = std::min(1.0, std::max(0.0, grad + tex));
            const double v = kIsBright[y & 3] ? black + s * span : black + s * (span / 8.0);
            const double p = std::min(static_cast<double>(white),
                                      std::max(static_cast<double>(black), std::floor(v + 0.5)));
            frame[static_cast<size_t>(y) * static_cast<size_t>(raw.width) + static_cast<size_t>(x)] =
                static_cast<uint16_t>(p);
        }
    }
    return frame;
}

// First differing row/column of two planes over the frame's columns [0, w), or "" when equal.
std::string planeDifference(const char * name,
                            const float * expected, int expected_stride,
                            const float * actual, int actual_stride,
                            int w, int h)
{
    for (int r = 0; r < h; ++r)
    {
        const float * e = expected + static_cast<size_t>(r) * static_cast<size_t>(expected_stride);
        const float * a = actual + static_cast<size_t>(r) * static_cast<size_t>(actual_stride);
        if (std::memcmp(e, a, static_cast<size_t>(w) * sizeof(float)) != 0)
        {
            for (int x = 0; x < w; ++x)
            {
                if (std::memcmp(&e[x], &a[x], sizeof(float)) != 0)
                {
                    return std::string(name) + " row " + std::to_string(r) + " x " + std::to_string(x)
                         + " expected " + std::to_string(e[x]) + " actual " + std::to_string(a[x]);
                }
            }
        }
    }
    return std::string();
}

// ---- pipeline (export) helpers --------------------------------------------------------------------

enum class GpuMode { Cpu, Replace, Trusted };

struct AmazeExportOptions
{
    bool symbol_present = true;
    const char * amaze_env = nullptr;   // MLVAPP_GPU_EXPORT_AMAZE, nullptr = unset
    int cores = 0;                      // setMlvCpuCores, 0 = the fixture's default
    int inject_amaze_cuda_code = 0;     // r2 adversary A2: the fake's set_amaze_frame fails noting this code
    int inject_run_after_output_rc = 0; // r2 adversary 92af8544 A1: the fake writes its output, then fails
};

void clearGpuExportEnv()
{
    qunsetenv("MLVAPP_EXPORT_STAGE_PROFILER");
    qunsetenv("MLVAPP_EXPORT_STAGE_PROFILE_FILE");
    qunsetenv("MLVAPP_GPU_EXPORT");
    qunsetenv("MLVAPP_GPU_EXPORT_TRUSTED");
    qunsetenv("MLVAPP_GPU_EXPORT_DLL");
    qunsetenv("MLVAPP_GPU_EXPORT_AMAZE");
}

QByteArray readAll(const QString & path)
{
    QFile file(path);
    ASSERT_TRUE(file.open(QIODevice::ReadOnly));
    return file.readAll();
}

// Exports frame 0 of `clip` as a DNG with the HQ receipt and AMaZE / alias on / full-res on /
// chroma off. GPU modes run against the in-process fake backend, which stays installed so the
// caller can read what it saw; the caller uninstalls it (FakeScope).
QByteArray exportAmazeDng(GpuMode mode,
                          int raw_state,
                          const QString & clip,
                          const QString & receipt,
                          const QString & dng_path,
                          const AmazeExportOptions & opt)
{
    clearGpuExportEnv();
    ASSERT_EQ(1, llrpResetGpuExportBackendForTesting());
    ASSERT_EQ(1, llrpResetGpuExportRunForTesting());

    MlvPipelineFixture fixture;
    QString error_message;
    ASSERT_TRUE(fixture.openClipFile(repo_file_path(clip), &error_message));
    ASSERT_TRUE(fixture.loadReceipt(receipt, &error_message));
    ASSERT_TRUE(fixture.applyReceipt(&error_message));
    llrpSetDualIsoInterpolationMethod(fixture.video(), DISOI_AMAZE);
    llrpSetDualIsoAliasMapMode(fixture.video(), FR_ON);
    llrpSetDualIsoFullResBlendingMode(fixture.video(), FR_ON);
    llrpSetChromaSmoothMode(fixture.video(), CS_OFF);
    if (opt.cores > 0)
        setMlvCpuCores(fixture.video(), opt.cores);
    const std::vector<uint16_t> warm = fixture.renderFrame16(0, opt.cores > 0 ? opt.cores : 1);
    ASSERT_TRUE(!warm.empty());

    if (mode != GpuMode::Cpu)
    {
        ASSERT_EQ(1, llrpInstallFakeGpuPlaybackReconBackendForTesting(1));
        ASSERT_EQ(1, llrpSetFakeGpuBackendAmazeFrameSymbolForTesting(opt.symbol_present ? 1 : 0));
        if (opt.inject_amaze_cuda_code != 0)
            llrpFakeGpuBackendInjectAmazeFrameFailureForTesting(-1, opt.inject_amaze_cuda_code,
                                                               "cudaErrorLaunchTimeout");
        if (opt.inject_run_after_output_rc != 0)
            llrpFakeGpuBackendInjectRunFailureAfterOutputForTesting(opt.inject_run_after_output_rc);
        qputenv("MLVAPP_GPU_EXPORT", QByteArrayLiteral("1"));
        if (mode == GpuMode::Trusted)
            qputenv("MLVAPP_GPU_EXPORT_TRUSTED", QByteArrayLiteral("1"));
        if (opt.amaze_env)
            qputenv("MLVAPP_GPU_EXPORT_AMAZE", QByteArray(opt.amaze_env));
    }

    int32_t par[4] = { 1, 1, 1, 1 };
    dngObject_t * dng = initDngObject(fixture.video(), raw_state, 1.0, par);
    ASSERT_TRUE(dng != nullptr);
    QByteArray dng_path_bytes = dng_path.toLocal8Bit();
    const int save_rc = saveDngFrame(fixture.video(), dng, 0, dng_path_bytes.data(), nullptr);
    freeDngObject(dng);
    clearGpuExportEnv();
    ASSERT_EQ(0, save_rc);
    return readAll(dng_path);
}

class FakeScope
{
public:
    ~FakeScope()
    {
        clearGpuExportEnv();
        llrpInstallFakeGpuPlaybackReconBackendForTesting(0);
        llrpResetGpuExportBackendForTesting();
        llrpResetGpuExportRunForTesting();
    }
};

struct FakeAmazeFrame
{
    uint64_t interp0_runs = 0;
    int last_run_interp = -1;
    int last_run_had_frame = 0;
    uint64_t set_calls = 0;
    int stride = 0;
    int rows = 0;
    std::vector<float> red, green, blue;
    std::vector<int> squeezed;
    std::vector<uint8_t> mask;
};

FakeAmazeFrame takeFakeAmazeFrame()
{
    FakeAmazeFrame f;
    const float * r = nullptr;
    const float * g = nullptr;
    const float * b = nullptr;
    const int * sq = nullptr;
    const uint8_t * m = nullptr;
    uint64_t gen = 0;
    f.interp0_runs = llrpFakeGpuBackendAmazeStateForTesting(&f.last_run_interp, &f.last_run_had_frame,
                                                            &f.set_calls, &r, &g, &b, &sq,
                                                            &f.stride, &f.rows, &m, &gen);
    if (r && g && b && sq && m && f.stride > 0 && f.rows > 0)
    {
        const size_t cells = static_cast<size_t>(f.stride) * static_cast<size_t>(f.rows);
        f.red.assign(r, r + cells);
        f.green.assign(g, g + cells);
        f.blue.assign(b, b + cells);
        f.squeezed.assign(sq, sq + f.rows);
        f.mask.assign(m, m + kLutCount);
    }
    return f;
}

const char * const kTinyClip = "tests/fixtures/clips/tiny_dual_iso.mlv";
const char * const kTinyReceipt = "tests/fixtures/receipts/tiny_dual_iso_hq.marxml";
const char * const kLargeClip = "tests/fixtures/clips/large_dual_iso.mlv";
const char * const kLargeReceipt = "tests/fixtures/receipts/large_dual_iso_hq.marxml";

} // namespace

// a (direct). The export prepare runs the CPU prefix and plane stage verbatim: its planes after the
// clamp, squeezed map, raw2ev/ev2raw and fullres mask are the ones diso_get_full20bit's AMaZE pass
// used. Two geometries (one odd width, odd height) at threads 1 and 4.
TEST(DualIsoGpuAmazeExport, AmazeExportPreparePlanesEqualCpuPlanes)
{
    struct Geometry { int w; int h; };
    const Geometry geometries[] = { { 512, 512 }, { 517, 389 } };
    const int thread_counts[] = { 1, 4 };
    for (const Geometry & geo : geometries)
    {
        for (int threads : thread_counts)
        {
            const struct raw_info raw = amazeRawInfo(geo.w, geo.h);
            const std::vector<uint16_t> source = amazeOracleFrame(raw);

            std::vector<uint16_t> cpu_image = source;
            dualiso_full20bit_scratch_t cpu_scratch = {};
            int cpu_pattern = 0;
            int cpu_auto = -1;
            double cpu_ev = 1.0;
            int cpu_bd = -1;
            ASSERT_EQ(1, diso_get_full20bit(raw, cpu_image.data(), 0, 100, 800,
                                            &cpu_pattern, &cpu_auto, &cpu_ev, &cpu_bd,
                                            DISOI_AMAZE, 1, 1, CS_OFF, 0, threads, &cpu_scratch));

            std::vector<uint16_t> prep_image = source;
            dualiso_full20bit_scratch_t prep_scratch = {};
            dualiso_gpu_recon_state_t state = {};
            int prep_pattern = 0;
            int prep_auto = -1;
            double prep_ev = 1.0;
            int prep_bd = -1;
            ASSERT_EQ(1, diso_prepare_gpu_export_recon_state(raw, prep_image.data(), 0, 100, 800,
                                                             &prep_pattern, &prep_auto, &prep_ev, &prep_bd,
                                                             DISOI_AMAZE, 1, 1, CS_OFF, 0, threads,
                                                             1 /* admit_amaze */,
                                                             &prep_scratch, &state));
            std::fprintf(stderr, "AmazeExportPreparePlanesEqualCpuPlanes %dx%d threads=%d\n",
                         geo.w, geo.h, threads);
            ASSERT_EQ(1, state.valid);
            ASSERT_EQ(0, state.interp_method);
            ASSERT_EQ(geo.w, state.width);
            ASSERT_EQ(geo.h, state.height);
            ASSERT_EQ(geo.w + 16, state.amaze_plane_stride);
            ASSERT_EQ(geo.h, state.amaze_plane_rows);
            ASSERT_TRUE(state.amaze_red && state.amaze_green && state.amaze_blue);
            ASSERT_TRUE(state.amaze_squeezed && state.amaze_fullres_mask);
            ASSERT_TRUE(state.amaze_fullres_mask_generation != 0);
            // The prepare resolves the same pattern and match the CPU recon did.
            ASSERT_EQ(cpu_pattern, prep_pattern);
            ASSERT_EQ(cpu_auto, prep_auto);
            ASSERT_TRUE(cpu_ev == prep_ev);
            ASSERT_EQ(cpu_bd, prep_bd);

            const int cpu_stride = geo.w + 16;
            ASSERT_EQ(std::string(), planeDifference("red", cpu_scratch.amaze_red_storage, cpu_stride,
                                                     state.amaze_red, state.amaze_plane_stride, geo.w, geo.h));
            ASSERT_EQ(std::string(), planeDifference("green", cpu_scratch.amaze_green_storage, cpu_stride,
                                                     state.amaze_green, state.amaze_plane_stride, geo.w, geo.h));
            ASSERT_EQ(std::string(), planeDifference("blue", cpu_scratch.amaze_blue_storage, cpu_stride,
                                                     state.amaze_blue, state.amaze_plane_stride, geo.w, geo.h));
            ASSERT_EQ(0, std::memcmp(cpu_scratch.amaze_squeezed, state.amaze_squeezed,
                                     static_cast<size_t>(geo.h) * sizeof(int)));
            for (int y = 0; y < geo.h; ++y)
            {
                ASSERT_TRUE(state.amaze_squeezed[y] >= 0 && state.amaze_squeezed[y] < geo.h);
            }

            // raw2ev / ev2raw: the GPU reads the state's tables; the CPU edge pass reads the static
            // AMaZE table (#972, keyed on black AND white). They must be the same bytes.
            std::vector<int> static_raw2ev(kLutCount, 0);
            std::vector<int> static_ev2raw(kEv2RawCount, 0);
            ASSERT_EQ(1, dualisoDebugStaticEvLutForTesting(0, state.black_level, state.white_level,
                                                           static_raw2ev.data(), static_ev2raw.data()));
            ASSERT_EQ(0, std::memcmp(static_raw2ev.data(), state.raw2ev, kLutCount * sizeof(int)));
            ASSERT_EQ(0, std::memcmp(static_ev2raw.data(), state.ev2raw, kEv2RawCount * sizeof(int)));

            // fullres mask = the CPU edge pass's test, on its DOUBLE curve (cpu_scratch.fullres_curve).
            ASSERT_TRUE(cpu_scratch.fullres_curve != nullptr);
            size_t mask_mismatch = 0;
            size_t mask_ones = 0;
            for (size_t i = 0; i < kLutCount; ++i)
            {
                const uint8_t expected = cpu_scratch.fullres_curve[i] > 0.8 ? 1 : 0;
                if (state.amaze_fullres_mask[i] != expected) ++mask_mismatch;
                mask_ones += expected;
            }
            ASSERT_EQ(static_cast<size_t>(0), mask_mismatch);
            ASSERT_TRUE(mask_ones > 0 && mask_ones < kLutCount);   // discriminates

            free_dualiso_full20bit_scratch(&cpu_scratch);
            free_dualiso_full20bit_scratch(&prep_scratch);
        }
    }
}

// a (fixture clips). The planes the trusted export prepare hands over equal the planes the CPU recon
// used (the replace-mode capture of the same frame), for the tiny and large Dual-ISO fixtures with
// the HQ receipts, at 1 and 4 cores.
TEST(DualIsoGpuAmazeExport, AmazeExportPreparePlanesEqualCpuPlanesOnFixtureClips)
{
    FakeScope fake_scope;
    QTemporaryDir temp_dir;
    ASSERT_TRUE(temp_dir.isValid());
    struct Clip { const char * name; const char * clip; const char * receipt; };
    const Clip clips[] = { { "tiny", kTinyClip, kTinyReceipt }, { "large", kLargeClip, kLargeReceipt } };
    const int core_counts[] = { 1, 4 };
    for (const Clip & clip : clips)
    {
        for (int cores : core_counts)
        {
            AmazeExportOptions opt;
            opt.cores = cores;
            const QString base = temp_dir.filePath(QStringLiteral("%1-c%2").arg(QLatin1String(clip.name)).arg(cores));

            (void)exportAmazeDng(GpuMode::Replace, UNCOMPRESSED_RAW, QLatin1String(clip.clip),
                                 QLatin1String(clip.receipt), base + QStringLiteral("-replace.dng"), opt);
            const FakeAmazeFrame cpu = takeFakeAmazeFrame();
            (void)exportAmazeDng(GpuMode::Trusted, UNCOMPRESSED_RAW, QLatin1String(clip.clip),
                                 QLatin1String(clip.receipt), base + QStringLiteral("-trusted.dng"), opt);
            const FakeAmazeFrame prep = takeFakeAmazeFrame();

            std::fprintf(stderr, "AmazeExportPreparePlanesEqualCpuPlanesOnFixtureClips %s cores=%d "
                                 "cpu_stride=%d cpu_rows=%d prep_stride=%d prep_rows=%d\n",
                         clip.name, cores, cpu.stride, cpu.rows, prep.stride, prep.rows);
            ASSERT_TRUE(!cpu.red.empty());
            ASSERT_TRUE(!prep.red.empty());
            ASSERT_EQ(cpu.stride, prep.stride);
            ASSERT_EQ(cpu.rows, prep.rows);
            const int w = cpu.stride - 16;
            ASSERT_EQ(std::string(), planeDifference("red", cpu.red.data(), cpu.stride,
                                                     prep.red.data(), prep.stride, w, cpu.rows));
            ASSERT_EQ(std::string(), planeDifference("green", cpu.green.data(), cpu.stride,
                                                     prep.green.data(), prep.stride, w, cpu.rows));
            ASSERT_EQ(std::string(), planeDifference("blue", cpu.blue.data(), cpu.stride,
                                                     prep.blue.data(), prep.stride, w, cpu.rows));
            ASSERT_TRUE(cpu.squeezed == prep.squeezed);
            ASSERT_TRUE(cpu.mask == prep.mask);
        }
    }
}

// b. Playback keeps refusing AMaZE: the playback prepare returns 0 for interp 0, and a playback
// render of an AMaZE receipt with the GPU playback recon enabled never hands the backend an
// interp-0 run.
TEST(DualIsoGpuAmazeExport, PlaybackPrepareStillRefusesAmaze)
{
    {
        const struct raw_info raw = amazeRawInfo(512, 512);
        std::vector<uint16_t> image = amazeOracleFrame(raw);
        dualiso_full20bit_scratch_t scratch = {};
        dualiso_gpu_recon_state_t state = {};
        int pattern = 0;
        int auto_correction = -1;
        double ev = 1.0;
        int bd = -1;
        ASSERT_EQ(0, diso_prepare_gpu_recon_state(raw, image.data(), 0, 100, 800,
                                                  &pattern, &auto_correction, &ev, &bd,
                                                  DISOI_AMAZE, 1, 1, CS_OFF, 0, 4, &scratch, &state));
        ASSERT_EQ(0, state.valid);
        // The export prepare without admission is the same refusal.
        ASSERT_EQ(0, diso_prepare_gpu_export_recon_state(raw, image.data(), 0, 100, 800,
                                                         &pattern, &auto_correction, &ev, &bd,
                                                         DISOI_AMAZE, 1, 1, CS_OFF, 0, 4,
                                                         0 /* admit_amaze */, &scratch, &state));
        // Positive control: the refusal is the playback prepare's, not the frame's. The admitted
        // export prepare takes the same frame.
        ASSERT_EQ(1, diso_prepare_gpu_export_recon_state(raw, image.data(), 0, 100, 800,
                                                         &pattern, &auto_correction, &ev, &bd,
                                                         DISOI_AMAZE, 1, 1, CS_OFF, 0, 4,
                                                         1 /* admit_amaze */, &scratch, &state));
        ASSERT_EQ(0, state.interp_method);
        free_dualiso_full20bit_scratch(&scratch);
    }

    FakeScope fake_scope;
    clearGpuExportEnv();
    ASSERT_EQ(1, llrpResetGpuExportBackendForTesting());
    ASSERT_EQ(1, llrpResetGpuPlaybackReconRunForTesting());
    ASSERT_EQ(1, llrpInstallFakeGpuPlaybackReconBackendForTesting(1));
    qputenv("MLVAPP_GPU_PLAYBACK_RECON", QByteArrayLiteral("1"));
    {
        MlvPipelineFixture fixture;
        QString error_message;
        ASSERT_TRUE(fixture.openClipFile(repo_file_path(QLatin1String(kTinyClip)), &error_message));
        ASSERT_TRUE(fixture.loadReceipt(QLatin1String(kTinyReceipt), &error_message));
        ASSERT_TRUE(fixture.applyReceipt(&error_message));
        llrpSetDualIsoInterpolationMethod(fixture.video(), DISOI_AMAZE);
        llrpSetDualIsoAliasMapMode(fixture.video(), FR_ON);
        llrpSetDualIsoFullResBlendingMode(fixture.video(), FR_ON);
        llrpSetChromaSmoothMode(fixture.video(), CS_OFF);
        llrpSetGpuPlaybackReconAllowedForCurrentThread(1);
        const std::vector<uint16_t> frame = fixture.renderFrame16(0, 1);
        llrpSetGpuPlaybackReconAllowedForCurrentThread(0);
        ASSERT_TRUE(!frame.empty());
    }
    qunsetenv("MLVAPP_GPU_PLAYBACK_RECON");
    const FakeAmazeFrame seen = takeFakeAmazeFrame();
    ASSERT_EQ(static_cast<uint64_t>(0), seen.interp0_runs);
    ASSERT_EQ(static_cast<uint64_t>(0), seen.set_calls);
    ASSERT_EQ(1, llrpResetGpuPlaybackReconRunForTesting());
}

// c. With the optional symbol the export hands the AMaZE planes over in both modes and the backend
// sees an interp-0 run carrying them. Without it the frame stays on the CPU: skip
// unsupported_interpolation, no run, and the DNG equals the CPU one.
TEST(DualIsoGpuAmazeExport, GpuExportAmazeFakeBackendReceivesPlanes)
{
    FakeScope fake_scope;
    QTemporaryDir temp_dir;
    ASSERT_TRUE(temp_dir.isValid());
    const QString clip = QLatin1String(kTinyClip);
    const QString receipt = QLatin1String(kTinyReceipt);
    AmazeExportOptions present;
    AmazeExportOptions absent;
    absent.symbol_present = false;

    const QByteArray cpu = exportAmazeDng(GpuMode::Cpu, UNCOMPRESSED_RAW, clip, receipt,
                                          temp_dir.filePath(QStringLiteral("cpu.dng")), present);
    ASSERT_TRUE(!cpu.isEmpty());

    const GpuMode modes[] = { GpuMode::Replace, GpuMode::Trusted };
    for (GpuMode mode : modes)
    {
        const char * mode_name = mode == GpuMode::Trusted ? "trusted" : "replace";
        (void)exportAmazeDng(mode, UNCOMPRESSED_RAW, clip, receipt,
                             temp_dir.filePath(QStringLiteral("%1-present.dng").arg(QLatin1String(mode_name))),
                             present);
        const int run_attempted = llrpGpuExportLastRunAttemptedForTesting();
        const int skip_code = llrpGpuExportLastSkipCodeForTesting();
        const FakeAmazeFrame seen = takeFakeAmazeFrame();
        std::fprintf(stderr, "GpuExportAmazeFakeBackendReceivesPlanes %s present: run_attempted=%d "
                             "skip=%d interp0_runs=%llu last_interp=%d had_frame=%d set_calls=%llu\n",
                     mode_name, run_attempted, skip_code,
                     static_cast<unsigned long long>(seen.interp0_runs), seen.last_run_interp,
                     seen.last_run_had_frame, static_cast<unsigned long long>(seen.set_calls));
        ASSERT_EQ(1, run_attempted);
        ASSERT_EQ(0, seen.last_run_interp);
        ASSERT_EQ(1, seen.last_run_had_frame);
        ASSERT_EQ(static_cast<uint64_t>(1), seen.interp0_runs);
        ASSERT_EQ(static_cast<uint64_t>(1), seen.set_calls);
        ASSERT_TRUE(!seen.red.empty());
        ASSERT_TRUE(seen.rows > 0);
        if (mode == GpuMode::Trusted)
        {
            ASSERT_EQ(1, llrpGpuExportLastTrustedForTesting());
        }

        const QByteArray absent_bytes =
            exportAmazeDng(mode, UNCOMPRESSED_RAW, clip, receipt,
                           temp_dir.filePath(QStringLiteral("%1-absent.dng").arg(QLatin1String(mode_name))),
                           absent);
        const FakeAmazeFrame unseen = takeFakeAmazeFrame();
        ASSERT_EQ(kSkipUnsupportedInterpolation, llrpGpuExportLastSkipCodeForTesting());
        ASSERT_EQ(0, llrpGpuExportLastRunAttemptedForTesting());
        ASSERT_EQ(0, llrpGpuExportLastReplacedForTesting());
        ASSERT_EQ(static_cast<uint64_t>(0), unseen.interp0_runs);
        ASSERT_TRUE(absent_bytes == cpu);
    }
}

// r2 adversary A2 (8965a8a7): a device-loss code noted by igpu_recon_set_amaze_frame must reach the
// suppression scan before the backend mutex is released, as every other captured call's does. Before
// the fix the setter had no capture event: the run was skipped, nothing was scanned, and the next
// export submitted CUDA work with suppression still off.
namespace
{
std::vector<std::string> g_amaze_sink_stages;
std::vector<int> g_amaze_sink_codes;
void amazeTelemetrySink(const char * stage, int rc, double, int cuda_code, const char *,
                        const char *, const char *, unsigned long long, double)
{
    (void)rc;
    g_amaze_sink_stages.push_back(stage ? stage : "");
    g_amaze_sink_codes.push_back(cuda_code);
}
int classifyLaunchTimeout(int cuda_code) { return cuda_code == 702 ? 1 : 0; }
struct SuppressionScope
{
    SuppressionScope()
    {
        g_amaze_sink_stages.clear();
        g_amaze_sink_codes.clear();
        llrpSetGpuCudaSuppressed(0);
        llrpSetGpuDeviceLossClassifier(&classifyLaunchTimeout);
        llrpSetGpuStageTelemetrySink(&amazeTelemetrySink);
    }
    ~SuppressionScope()
    {
        llrpSetGpuStageTelemetrySink(nullptr);
        llrpSetGpuDeviceLossClassifier(nullptr);
        llrpSetGpuCudaSuppressed(0);
    }
};
} // namespace

TEST(DualIsoGpuAmazeExport, AmazeFrameDeviceLossSuppressesBeforeTheUnlock)
{
    FakeScope fake_scope;
    SuppressionScope suppression_scope;
    QTemporaryDir temp_dir;
    ASSERT_TRUE(temp_dir.isValid());
    AmazeExportOptions opt;
    opt.inject_amaze_cuda_code = 702;
    const QByteArray bytes = exportAmazeDng(GpuMode::Trusted, UNCOMPRESSED_RAW, QLatin1String(kTinyClip),
                                            QLatin1String(kTinyReceipt),
                                            temp_dir.filePath(QStringLiteral("amaze-loss.dng")), opt);
    const FakeAmazeFrame seen = takeFakeAmazeFrame();
    bool amaze_stage_reported = false;
    for (size_t i = 0; i < g_amaze_sink_stages.size(); ++i)
    {
        if (g_amaze_sink_stages[i] == "recon:set_amaze_frame" && g_amaze_sink_codes[i] == 702)
            amaze_stage_reported = true;
    }
    std::fprintf(stderr, "AmazeFrameDeviceLossSuppressesBeforeTheUnlock suppressed=%d set_calls=%llu "
                         "interp0_runs=%llu sink_records=%zu amaze_stage_reported=%d\n",
                 llrpGpuCudaSuppressed(), static_cast<unsigned long long>(seen.set_calls),
                 static_cast<unsigned long long>(seen.interp0_runs), g_amaze_sink_stages.size(),
                 amaze_stage_reported ? 1 : 0);
    ASSERT_EQ(static_cast<uint64_t>(1), seen.set_calls);       // the setter was reached and failed
    ASSERT_EQ(static_cast<uint64_t>(0), seen.interp0_runs);    // no run after the failed handoff
    ASSERT_EQ(1, llrpGpuCudaSuppressed());                     // suppressed under the lock
    ASSERT_TRUE(amaze_stage_reported);                         // the sink got the setter's own record
    ASSERT_TRUE(!bytes.isEmpty());                             // the frame fell back to the CPU
}

// r2 adversary 92af8544 A1: a trusted run that wrote its output into the frame buffer and then
// failed must not leave that output for the CPU fallback to reconstruct: the DNG equals the CPU one.
TEST(DualIsoGpuAmazeExport, TrustedRunFailingAfterItsOutputFallsBackOnTheOriginalFrame)
{
    FakeScope fake_scope;
    QTemporaryDir temp_dir;
    ASSERT_TRUE(temp_dir.isValid());
    AmazeExportOptions plain;
    const QByteArray cpu = exportAmazeDng(GpuMode::Cpu, UNCOMPRESSED_RAW, QLatin1String(kTinyClip),
                                          QLatin1String(kTinyReceipt),
                                          temp_dir.filePath(QStringLiteral("cpu.dng")), plain);
    AmazeExportOptions failing;
    failing.inject_run_after_output_rc = -1;
    const QByteArray bytes = exportAmazeDng(GpuMode::Trusted, UNCOMPRESSED_RAW, QLatin1String(kTinyClip),
                                            QLatin1String(kTinyReceipt),
                                            temp_dir.filePath(QStringLiteral("trusted-failed.dng")), failing);
    const FakeAmazeFrame seen = takeFakeAmazeFrame();
    std::fprintf(stderr, "TrustedRunFailingAfterItsOutputFallsBackOnTheOriginalFrame run_attempted=%d trusted=%d "
                         "interp0_runs=%llu bytes_equal=%d\n",
                 llrpGpuExportLastRunAttemptedForTesting(), llrpGpuExportLastTrustedForTesting(),
                 static_cast<unsigned long long>(seen.interp0_runs), bytes == cpu ? 1 : 0);
    ASSERT_EQ(static_cast<uint64_t>(1), seen.interp0_runs);   // the GPU run happened and failed
    ASSERT_EQ(0, llrpGpuExportLastTrustedForTesting());
    ASSERT_TRUE(!cpu.isEmpty());
    ASSERT_TRUE(bytes == cpu);
}

// r2 adversary 92af8544 A2: histogram matching (auto_correction -2) publishes a black_delta rounded
// through the 14-bit domain, which the backend cannot turn back into the CPU's post-match buffer.
// The AMaZE export prepare refuses it and commits nothing.
TEST(DualIsoGpuAmazeExport, AmazeExportPrepareRefusesHistogramMatching)
{
    const struct raw_info raw = amazeRawInfo(512, 512);
    std::vector<uint16_t> image = amazeOracleFrame(raw);
    dualiso_full20bit_scratch_t scratch = {};
    dualiso_gpu_recon_state_t state = {};
    int pattern = 1;
    int auto_correction = -2;
    double ev = 1.0;
    int bd = -1;
    ASSERT_EQ(0, diso_prepare_gpu_export_recon_state(raw, image.data(), 0, 100, 800,
                                                     &pattern, &auto_correction, &ev, &bd,
                                                     DISOI_AMAZE, 1, 1, CS_OFF, 0, 1,
                                                     1 /* admit_amaze */, &scratch, &state));
    ASSERT_EQ(0, state.valid);
    ASSERT_EQ(-2, auto_correction);
    ASSERT_TRUE(ev == 1.0);
    ASSERT_EQ(-1, bd);
    ASSERT_EQ(1, pattern);
    free_dualiso_full20bit_scratch(&scratch);
}

// d. MLVAPP_GPU_EXPORT_AMAZE=0 keeps AMaZE on the CPU even with the symbol present.
TEST(DualIsoGpuAmazeExport, GpuExportAmazeKillSwitchFallsBackToCpu)
{
    FakeScope fake_scope;
    QTemporaryDir temp_dir;
    ASSERT_TRUE(temp_dir.isValid());
    const QString clip = QLatin1String(kTinyClip);
    const QString receipt = QLatin1String(kTinyReceipt);
    AmazeExportOptions killed;
    killed.amaze_env = "0";

    const QByteArray cpu = exportAmazeDng(GpuMode::Cpu, UNCOMPRESSED_RAW, clip, receipt,
                                          temp_dir.filePath(QStringLiteral("cpu.dng")), killed);
    const GpuMode modes[] = { GpuMode::Replace, GpuMode::Trusted };
    for (GpuMode mode : modes)
    {
        const char * mode_name = mode == GpuMode::Trusted ? "trusted" : "replace";
        // Positive control: without the switch the same export runs AMaZE on the backend.
        AmazeExportOptions live;
        (void)exportAmazeDng(mode, UNCOMPRESSED_RAW, clip, receipt,
                             temp_dir.filePath(QStringLiteral("%1-live.dng").arg(QLatin1String(mode_name))),
                             live);
        ASSERT_EQ(1, llrpGpuExportLastRunAttemptedForTesting());
        ASSERT_EQ(static_cast<uint64_t>(1), takeFakeAmazeFrame().interp0_runs);

        const QByteArray bytes =
            exportAmazeDng(mode, UNCOMPRESSED_RAW, clip, receipt,
                           temp_dir.filePath(QStringLiteral("%1-killed.dng").arg(QLatin1String(mode_name))),
                           killed);
        const FakeAmazeFrame seen = takeFakeAmazeFrame();
        ASSERT_EQ(kSkipUnsupportedInterpolation, llrpGpuExportLastSkipCodeForTesting());
        ASSERT_EQ(0, llrpGpuExportLastRunAttemptedForTesting());
        ASSERT_EQ(static_cast<uint64_t>(0), seen.interp0_runs);
        ASSERT_EQ(static_cast<uint64_t>(0), seen.set_calls);
        ASSERT_TRUE(bytes == cpu);
    }
}
