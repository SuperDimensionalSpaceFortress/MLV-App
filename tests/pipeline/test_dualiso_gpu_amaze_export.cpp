// DUALISO-GPU-AMAZE-RECON-CUDA-1 (round 1, hybrid): the Dual-ISO AMaZE export recon on the GPU.
// The CPU keeps the AMaZE demosaic (dualiso.c amaze_plane_stage); an EXPORT frame hands its clamped
// planes, squeezed map and fullres mask to the backend through the optional
// igpu_recon_set_amaze_frame, and the backend runs the edge stages and the shared downstream.
//
// Host-only (fake backend, no CUDA), except the DLL-gated byte-exact matrix
// GpuExportAmazeParityMatrixIsByteExact, which SKIPs without MLVAPP_GPU_EXPORT_TEST_DLL.
//   a. AmazeExportPreparePlanesEqualCpuPlanes*: the export prepare's planes, squeezed map,
//      raw2ev/ev2raw and fullres mask are what diso_get_full20bit's AMaZE path used.
//   b. PlaybackPrepareStillRefusesAmaze: playback never gets an AMaZE GPU recon.
//   c. GpuExportAmazeFakeBackendReceivesPlanes: trusted and replace exports hand the planes over
//      when the symbol is present; without it the frame stays on the CPU.
//   d. GpuExportAmazeKillSwitchFallsBackToCpu: MLVAPP_GPU_EXPORT_AMAZE=0.
//   e. GpuExportReconStateSkipCodeAdmittedNamesUnsupportedInterpolation: the skip code names the
//      interpolation only when AMaZE was not admitted.
//   h. PlaybackWithExportEnvNeverRunsAmazeOnTheGpu: the export environment alone never lets a
//      playback or preview render run AMaZE on the GPU.
//
// r3: test e and the DLL-gated matrix lived in test_dual_iso_pipeline.cpp in r2. That file is a
// pinned golden GENERATOR SOURCE (tests/fixtures/golden/pipeline_hashes.provenance.json,
// lf_normalized sha256), so it stays byte-identical to master and the tests live here instead.
#include "../common/minitest.h"
#include "../common/repo_paths.h"

#include "mlv_pipeline_fixture.h"

#include "../../src/mlv/llrawproc/llrawproc.h"
#include "../../src/mlv/llrawproc/dualiso.h"

#include <QByteArray>
#include <QDir>
#include <QFile>
#include <QString>
#include <QTemporaryDir>

#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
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
// Used by the DLL-gated matrix and test e (moved here from test_dual_iso_pipeline.cpp in r3).
extern "C" int llrpGpuExportBackendAttemptedForTesting(void);
extern "C" int llrpGpuExportBackendUnavailableForTesting(void);
extern "C" int llrpGpuExportLastRunRcForTesting(void);
extern "C" int llrpGpuExportLastMismatchForTesting(void);
extern "C" unsigned long long llrpGpuExportLastMismatchCountForTesting(void);
extern "C" unsigned long long llrpGpuExportLastMismatchFirstIndexForTesting(void);
extern "C" int llrpGpuExportLastMismatchFirstCpuForTesting(void);
extern "C" int llrpGpuExportLastMismatchFirstGpuForTesting(void);
extern "C" int llrpGpuExportLastMismatchMaxAbsForTesting(void);
// DUALISO-GPU-AMAZE-RECON-CUDA-1: the same, with AMaZE admitted (1) or not (0).
extern "C" int llrpGpuExportReconStateSkipCodeAdmittedForTesting(int interp_method, int amaze_admitted);
// r5 (sol r4 B2): the fake's set_amaze_frame, called directly on a width x height clip.
extern "C" int llrpFakeGpuBackendSetAmazeFrameGeometryForTesting(int width, int height, int * armed);
// r6 (adversary 06e05c77 A2): re-reads MLVAPP_DISABLE_DUALISO_PLAYBACK_MEAN23_OVERRIDE.
extern "C" int llrpReinitMean23OverrideDispatchForTesting(void);

namespace
{

constexpr std::size_t kLutCount = std::size_t(1) << 20;          // DUALISO_RAW2EV_LUT_COUNT, mask size
constexpr std::size_t kEv2RawCount = std::size_t(24) * 65536;    // DUALISO_EV2RAW_LUT_COUNT
constexpr int kSkipUnsupportedInterpolation = 13;                // LLRP_GPU_EXPORT_SKIP_UNSUPPORTED_INTERPOLATION
constexpr int kSkipMissingReconState = LLRP_GPU_EXPORT_SKIP_MISSING_RECON_STATE;
constexpr int kSkipInvalidReconState = LLRP_GPU_EXPORT_SKIP_INVALID_RECON_STATE;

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
    int fullres = FR_ON;                // r5 (sol r4 B1): AMaZE companions that keep a frame ineligible
    int chroma = CS_OFF;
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
    llrpSetDualIsoFullResBlendingMode(fixture.video(), opt.fullres);
    llrpSetChromaSmoothMode(fixture.video(), opt.chroma);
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

// r3 adversary 73fd7925 A1: every CPU consumer of the promoted 20-bit dark noise takes it as an int
// (C truncation). The GPU recon state must publish that truncated value, for the AMaZE export
// prepare and its Mean23 sibling (the playback prepare), or a backend sees 2.61 where the CPU used 2
// (igpu_recon_cuda rounded it to 3: a different final-blend cap, different Bayer16 output).
// Property test: k samples of +1 in each 600-sample noise phase give a sample stdev of
// sqrt(k(N-k)/(N(N-1))); the exact oracle is the largest m with m^2 N(N-1) <= 4096 k(N-k), in
// integers. Cases closer than 1/1000 of N(N-1) to a square boundary are skipped (double sqrt).
TEST(DualIsoGpuAmazeExport, GpuReconStateDarkNoiseIsTheCpuTruncatedValue)
{
    const int width = 512;
    const int height = 340;
    const long long N = 8LL * 75LL;   // x 8..15, rows 20+phase .. 319 step 4
    const int ks[] = { 1, 2, 3, 5, 8, 13, 21, 50, 97, 150, 233, 300 };
    int checked = 0;
    int fractional = 0;
    for (int k : ks)
    {
        const long long r = 4096LL * k * (N - k);
        const long long d = N * (N - 1);
        long long m = 0;
        while ((m + 1) * (m + 1) * d <= r) ++m;
        if (r - m * m * d < d / 1000 || (m + 1) * (m + 1) * d - r < d / 1000) continue;
        if (r != m * m * d) ++fractional;

        struct raw_info raw = amazeRawInfo(width, height);
        raw.active_area.x1 = 24;
        std::vector<uint16_t> frame = amazeOracleFrame(raw);
        for (int y = 0; y < height; ++y)
            for (int x = 0; x < 24; ++x)
                frame[static_cast<size_t>(y) * width + x] = static_cast<uint16_t>(raw.black_level);
        for (int phase = 0; phase < 4; ++phase)
        {
            for (int s = 0; s < k; ++s)
            {
                const int y = 20 + phase + 4 * (s / 8);
                const int x = 8 + (s % 8);
                frame[static_cast<size_t>(y) * width + x] = static_cast<uint16_t>(raw.black_level + 1);
            }
        }

        struct Prep { const char * name; int interp; int alias; };
        const Prep preps[] = { { "amaze-export", DISOI_AMAZE, 0 }, { "mean23-playback", DISOI_MEAN23, 1 } };
        for (const Prep & prep : preps)
        {
            std::vector<uint16_t> image = frame;
            dualiso_full20bit_scratch_t scratch = {};
            dualiso_gpu_recon_state_t state = {};
            int pattern = 0;
            int auto_correction = -1;
            double ev = 1.0;
            int bd = -1;
            int ok = 0;
            if (prep.interp == DISOI_AMAZE)
                ok = diso_prepare_gpu_export_recon_state(raw, image.data(), 0, 100, 800,
                                                         &pattern, &auto_correction, &ev, &bd,
                                                         DISOI_AMAZE, prep.alias, 1, CS_OFF, 0, 1,
                                                         1 /* admit_amaze */, &scratch, &state);
            else
                ok = diso_prepare_gpu_recon_state(raw, image.data(), 0, 100, 800,
                                                  &pattern, &auto_correction, &ev, &bd,
                                                  DISOI_MEAN23, prep.alias, 1, CS_OFF, 0, 1,
                                                  &scratch, &state);
            std::fprintf(stderr, "GpuReconStateDarkNoiseIsTheCpuTruncatedValue %s k=%d ok=%d valid=%d "
                                 "dark_noise=%.17g oracle=%lld\n",
                         prep.name, k, ok, state.valid, state.dark_noise, m);
            ASSERT_EQ(1, ok);
            ASSERT_EQ(1, state.valid);
            ASSERT_TRUE(state.dark_noise == static_cast<double>(m));
            free_dualiso_full20bit_scratch(&scratch);
            ++checked;
        }
    }
    ASSERT_TRUE(checked >= 16);
    ASSERT_TRUE(fractional >= 8);   // discriminates: the oracle values are not already integers
}

// d. MLVAPP_GPU_EXPORT_AMAZE=0 keeps AMaZE on the CPU even with the symbol present. r5 (fable/opus
// r4 note): "false", "FALSE" and "False" trip it too, the false spellings MLVAPP_GPU_EXPORT honours.
TEST(DualIsoGpuAmazeExport, GpuExportAmazeKillSwitchFallsBackToCpu)
{
    FakeScope fake_scope;
    QTemporaryDir temp_dir;
    ASSERT_TRUE(temp_dir.isValid());
    const QString clip = QLatin1String(kTinyClip);
    const QString receipt = QLatin1String(kTinyReceipt);
    AmazeExportOptions cpu_opt;

    const QByteArray cpu = exportAmazeDng(GpuMode::Cpu, UNCOMPRESSED_RAW, clip, receipt,
                                          temp_dir.filePath(QStringLiteral("cpu.dng")), cpu_opt);
    const char * const kill_values[] = { "0", "false", "FALSE", "False" };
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

        for (const char * kill_value : kill_values)
        {
            AmazeExportOptions killed;
            killed.amaze_env = kill_value;
            const QByteArray bytes =
                exportAmazeDng(mode, UNCOMPRESSED_RAW, clip, receipt,
                               temp_dir.filePath(QStringLiteral("%1-killed-%2.dng")
                                                     .arg(QLatin1String(mode_name), QLatin1String(kill_value))),
                               killed);
            const FakeAmazeFrame seen = takeFakeAmazeFrame();
            std::fprintf(stderr, "[amaze-kill-switch] mode=%s value=%s skip=%d run_attempted=%d interp0_runs=%llu\n",
                         mode_name, kill_value, llrpGpuExportLastSkipCodeForTesting(),
                         llrpGpuExportLastRunAttemptedForTesting(),
                         static_cast<unsigned long long>(seen.interp0_runs));
            ASSERT_EQ(kSkipUnsupportedInterpolation, llrpGpuExportLastSkipCodeForTesting());
            ASSERT_EQ(0, llrpGpuExportLastRunAttemptedForTesting());
            ASSERT_EQ(static_cast<uint64_t>(0), seen.interp0_runs);
            ASSERT_EQ(static_cast<uint64_t>(0), seen.set_calls);
            ASSERT_TRUE(bytes == cpu);
        }
    }
}

// f. r5 (sol r4 B2): the fake's set_amaze_frame mirrors the CUDA backend's AMaZE floor
// (igpu_recon.h IGPU_RECON_AMAZE_MIN_DIM, 33 x 33). Called directly, as a direct-ABI caller would:
// the export prepare's own guard never lets a smaller frame reach it. Sol's repro shapes 33 x 1 and
// 33 x 2, plus one dimension short each way, are refused and arm nothing; 33 x 33 is the control.
TEST(DualIsoGpuAmazeExport, FakeBackendAmazeFrameRefusesGeometryUnderTheFloor)
{
    struct Shape { int w, h, accepted; };
    const Shape shapes[] = {
        { 33, 1, 0 }, { 33, 2, 0 }, { 32, 33, 0 }, { 33, 32, 0 }, { 5, 6, 0 }, { 33, 33, 1 }, { 64, 48, 1 },
    };
    for (const Shape & s : shapes)
    {
        int armed = -1;
        const int rc = llrpFakeGpuBackendSetAmazeFrameGeometryForTesting(s.w, s.h, &armed);
        std::fprintf(stderr, "[amaze-fake-floor] %dx%d rc=%d armed=%d expect_accepted=%d\n",
                     s.w, s.h, rc, armed, s.accepted);
        if (s.accepted)
        {
            ASSERT_EQ(0, rc);
            ASSERT_EQ(1, armed);
        }
        else
        {
            ASSERT_EQ(-1, rc);
            ASSERT_EQ(0, armed);
        }
    }
}

// g. r5 (sol r4 B1): AMaZE is GPU-eligible now, but only with full-res on and chroma off or 2x2,
// as for Mean23. An AMaZE frame with full-res off or chroma 3x3 must still stay on the CPU with
// the backend's AMaZE seam present (admitted): no set_amaze_frame, no run, CPU bytes, and the skip
// code the caller already reports (the interpolation is admitted, so it is not
// unsupported_interpolation). The DLL matrix DualIsoPipeline.GpuExportParityMatrixIneligibleConfigs
// FallBackToCpu pins the same rows on the real backend.
TEST(DualIsoGpuAmazeExport, GpuExportAmazeIneligibleCompanionsFallBackToCpu)
{
    FakeScope fake_scope;
    QTemporaryDir temp_dir;
    ASSERT_TRUE(temp_dir.isValid());
    const QString clip = QLatin1String(kTinyClip);
    const QString receipt = QLatin1String(kTinyReceipt);
    struct Row { const char * name; int fullres; int chroma; int replace_skip; int trusted_skip; };
    const Row rows[] = {
        // replace (verify) mode: the state capture publishes nothing for these configs, so the frame
        // keeps missing_recon_state; trusted mode runs the export prepare, which refuses them:
        // invalid_recon_state.
        { "amaze-fr-off", FR_OFF, CS_OFF, kSkipMissingReconState, kSkipInvalidReconState },
        { "amaze-chroma-3x3", FR_ON, CS_3x3, kSkipMissingReconState, kSkipInvalidReconState },
    };
    for (const Row & row : rows)
    {
        AmazeExportOptions opt;
        opt.fullres = row.fullres;
        opt.chroma = row.chroma;
        const QByteArray cpu = exportAmazeDng(GpuMode::Cpu, UNCOMPRESSED_RAW, clip, receipt,
                                              temp_dir.filePath(QStringLiteral("%1-cpu.dng")
                                                                    .arg(QLatin1String(row.name))), opt);
        const GpuMode modes[] = { GpuMode::Replace, GpuMode::Trusted };
        for (GpuMode mode : modes)
        {
            const bool trusted_mode = mode == GpuMode::Trusted;
            const char * mode_name = trusted_mode ? "trusted" : "replace";
            const QByteArray bytes =
                exportAmazeDng(mode, UNCOMPRESSED_RAW, clip, receipt,
                               temp_dir.filePath(QStringLiteral("%1-%2.dng")
                                                     .arg(QLatin1String(row.name), QLatin1String(mode_name))),
                               opt);
            const FakeAmazeFrame seen = takeFakeAmazeFrame();
            const int skip = llrpGpuExportLastSkipCodeForTesting();
            const int expected_skip = trusted_mode ? row.trusted_skip : row.replace_skip;
            std::fprintf(stderr, "[amaze-ineligible] row=%s mode=%s skip=%d expected=%d run_attempted=%d "
                                 "replaced=%d trusted=%d set_calls=%llu interp0_runs=%llu bytes_equal=%d\n",
                         row.name, mode_name, skip, expected_skip, llrpGpuExportLastRunAttemptedForTesting(),
                         llrpGpuExportLastReplacedForTesting(), llrpGpuExportLastTrustedForTesting(),
                         static_cast<unsigned long long>(seen.set_calls),
                         static_cast<unsigned long long>(seen.interp0_runs), bytes == cpu ? 1 : 0);
            ASSERT_EQ(expected_skip, skip);
            ASSERT_EQ(0, llrpGpuExportLastRunAttemptedForTesting());
            ASSERT_EQ(0, llrpGpuExportLastReplacedForTesting());
            ASSERT_EQ(0, llrpGpuExportLastTrustedForTesting());
            ASSERT_EQ(static_cast<uint64_t>(0), seen.set_calls);
            ASSERT_EQ(static_cast<uint64_t>(0), seen.interp0_runs);
            ASSERT_TRUE(!bytes.isEmpty());
            ASSERT_TRUE(bytes == cpu);
        }
    }
}

namespace
{

// The environment of adversary 06e05c77 A2: GPU export on (plus trusted), GPU playback recon off,
// and the playback "use Mean23 instead of AMaZE" override disabled. Undone on scope exit.
class PlaybackWithExportEnvScope
{
public:
    explicit PlaybackWithExportEnvScope(bool trusted)
    {
        qputenv("MLVAPP_GPU_EXPORT", QByteArrayLiteral("1"));
        if (trusted) qputenv("MLVAPP_GPU_EXPORT_TRUSTED", QByteArrayLiteral("1"));
        else qunsetenv("MLVAPP_GPU_EXPORT_TRUSTED");
        qputenv("MLVAPP_GPU_PLAYBACK_RECON", QByteArrayLiteral("0"));
        qputenv("MLVAPP_DISABLE_DUALISO_PLAYBACK_MEAN23_OVERRIDE", QByteArrayLiteral("1"));
        llrpReinitMean23OverrideDispatchForTesting();
    }
    ~PlaybackWithExportEnvScope()
    {
        clearGpuExportEnv();
        qunsetenv("MLVAPP_GPU_PLAYBACK_RECON");
        qunsetenv("MLVAPP_DISABLE_DUALISO_PLAYBACK_MEAN23_OVERRIDE");
        llrpReinitMean23OverrideDispatchForTesting();
    }
    PlaybackWithExportEnvScope(const PlaybackWithExportEnvScope &) = delete;
    PlaybackWithExportEnvScope & operator=(const PlaybackWithExportEnvScope &) = delete;
};

// Turns the scaled render's early-shrink shortcut off, so a scale-2 render rebuilds the full frame
// first. That is the only way it reaches applyLLRawProcObject in mlv_render_scaled_rgb16_from_raw.
class FullReconScaledRenderScope
{
public:
    FullReconScaledRenderScope()
    {
        qputenv("MLVAPP_DISABLE_PHASE4BV2", QByteArrayLiteral("1"));
        mlv_phase4bv_reset_env_cache_for_testing();
    }
    ~FullReconScaledRenderScope()
    {
        qunsetenv("MLVAPP_DISABLE_PHASE4BV2");
        mlv_phase4bv_reset_env_cache_for_testing();
    }
    FullReconScaledRenderScope(const FullReconScaledRenderScope &) = delete;
    FullReconScaledRenderScope & operator=(const FullReconScaledRenderScope &) = delete;
};

// The three full-frame render calls A2 lists, none of which is a DNG export.
enum class RenderRoute
{
    PlaybackWorker,   // RenderFrameThread.cpp: getMlvRawFrameUint16 + applyLLRawProcObjectWorker
    ProcessedRaw,     // video_mlv.c: getMlvRawFrameProcessedUint16
    ScaledFromRaw     // video_mlv.c: the scale-2 full-recon fallback of mlv_render_scaled_rgb16_from_raw
};

// Renders frame 0 through `route` and returns its output (empty on a failed render). The skip code
// and the run flags of that render are the calling thread's last GPU export state.
std::vector<uint16_t> renderAmazeRoute(MlvPipelineFixture & fixture, RenderRoute route)
{
    const size_t pixels = static_cast<size_t>(fixture.width()) * static_cast<size_t>(fixture.height());
    std::vector<uint16_t> raw(pixels);
    if (route == RenderRoute::ProcessedRaw)
    {
        int bit_shift = 0;
        if (getMlvRawFrameProcessedUint16(fixture.video(), 0, raw.data(), &bit_shift) != 0) raw.clear();
        return raw;
    }
    if (getMlvRawFrameUint16(fixture.video(), 0, raw.data()) != 0) return std::vector<uint16_t>();
    if (route == RenderRoute::PlaybackWorker)
    {
        llrawprocWorkerState_t worker;
        llrpInitWorkerState(&worker);
        applyLLRawProcObjectWorker(fixture.video(), raw.data(), raw.size() * sizeof(uint16_t), &worker, 0);
        llrpFreeWorkerState(&worker);
        return raw;
    }
    std::vector<uint8_t> rgb8(pixels * 3u);
    if (!getMlvProcessedFrame8ScaledFromRaw16(fixture.video(), 0, raw.data(), rgb8.data(), 1, 2))
        return std::vector<uint16_t>();
    return std::vector<uint16_t>(rgb8.begin(), rgb8.end());
}

} // namespace

// h. r6 (adversary 06e05c77 A2): AMaZE on the GPU is for a DNG export only. The GPU export
// environment variables alone must not let a playback or preview render run it. Each route is
// rendered once with the export variables off (the CPU answer) and once with them on and the AMaZE
// seam present: the backend must see no AMaZE planes and no AMaZE run, and the pixels must not
// change. A DNG export on the same thread, before and after, is the positive control: it does run
// AMaZE, and it must not leave the thread able to run AMaZE for playback.
TEST(DualIsoGpuAmazeExport, PlaybackWithExportEnvNeverRunsAmazeOnTheGpu)
{
    struct Route { const char * name; RenderRoute route; };
    const Route routes[] = {
        { "playback-worker", RenderRoute::PlaybackWorker },
        { "processed-raw", RenderRoute::ProcessedRaw },
        { "scaled-from-raw", RenderRoute::ScaledFromRaw },
    };
    FakeScope fake_scope;
    FullReconScaledRenderScope full_recon_scope;
    QTemporaryDir temp_dir;
    ASSERT_TRUE(temp_dir.isValid());

    const GpuMode modes[] = { GpuMode::Replace, GpuMode::Trusted };
    int bad = 0;
    for (GpuMode mode : modes)
    {
        const bool trusted = mode == GpuMode::Trusted;
        for (const Route & route : routes)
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
            clearGpuExportEnv();
            ASSERT_TRUE(!renderAmazeRoute(fixture, route.route).empty());   // settles the ISO pattern
            const std::vector<uint16_t> cpu = renderAmazeRoute(fixture, route.route);
            ASSERT_TRUE(!cpu.empty());

            // Positive control: a DNG export on this thread runs AMaZE (and leaves the fake installed).
            (void)exportAmazeDng(mode, UNCOMPRESSED_RAW, QLatin1String(kTinyClip), QLatin1String(kTinyReceipt),
                                 temp_dir.filePath(QStringLiteral("%1-%2.dng")
                                                       .arg(QLatin1String(route.name))
                                                       .arg(trusted ? 1 : 0)), AmazeExportOptions());
            ASSERT_EQ(1, llrpGpuExportLastRunAttemptedForTesting());
            const FakeAmazeFrame exported = takeFakeAmazeFrame();
            ASSERT_EQ(static_cast<uint64_t>(1), exported.interp0_runs);

            PlaybackWithExportEnvScope env(trusted);
            const std::vector<uint16_t> rendered = renderAmazeRoute(fixture, route.route);
            const FakeAmazeFrame seen = takeFakeAmazeFrame();
            const int run_attempted = llrpGpuExportLastRunAttemptedForTesting();
            const int skip = llrpGpuExportLastSkipCodeForTesting();
            const bool ok = run_attempted == 0 && skip == kSkipUnsupportedInterpolation
                && seen.interp0_runs == exported.interp0_runs && seen.set_calls == exported.set_calls
                && rendered == cpu;
            std::fprintf(stderr, "[amaze-playback-env] mode=%s route=%s run_attempted=%d skip=%d new_interp0_runs=%llu "
                                 "new_set_calls=%llu pixels_equal=%d ok=%d\n",
                         trusted ? "trusted" : "replace", route.name, run_attempted, skip,
                         static_cast<unsigned long long>(seen.interp0_runs - exported.interp0_runs),
                         static_cast<unsigned long long>(seen.set_calls - exported.set_calls),
                         rendered == cpu ? 1 : 0, ok ? 1 : 0);
            if (!ok) ++bad;
        }
    }
    ASSERT_EQ(0, bad);
}

namespace
{

// CPU-AUTO-SCALE-RECOVERY-ON-MASTER-1 r5: a frame that the backend can take in every GPU route.
void openEligibleMean23(MlvPipelineFixture & fixture)
{
    QString error_message;
    ASSERT_TRUE(fixture.openClipFile(repo_file_path(QLatin1String(kTinyClip)), &error_message));
    ASSERT_TRUE(fixture.loadReceipt(QLatin1String(kTinyReceipt), &error_message));
    ASSERT_TRUE(fixture.applyReceipt(&error_message));
    llrpSetDualIsoInterpolationMethod(fixture.video(), DISOI_MEAN23);
    llrpSetDualIsoAliasMapMode(fixture.video(), FR_ON);
    llrpSetDualIsoFullResBlendingMode(fixture.video(), FR_ON);
    llrpSetChromaSmoothMode(fixture.video(), CS_OFF);
    clearGpuExportEnv();
    ASSERT_TRUE(!renderAmazeRoute(fixture, RenderRoute::PlaybackWorker).empty());   // settles the ISO pattern
}

uint64_t cudaRebuiltPictures()
{
    return llrpGetCudaRebuiltPictureCountForCurrentThread();
}

// Sets one environment variable and gives back what was there, also when an assertion leaves the row.
class EnvValueScope
{
public:
    EnvValueScope(const char * name, const char * value)
        : m_name(name), m_was_set(qEnvironmentVariableIsSet(name)), m_before(qgetenv(name))
    {
        qputenv(name, QByteArray(value));
    }
    ~EnvValueScope()
    {
        if (m_was_set) qputenv(m_name, m_before);
        else qunsetenv(m_name);
    }
    EnvValueScope(const EnvValueScope &) = delete;
    EnvValueScope & operator=(const EnvValueScope &) = delete;

private:
    const char * m_name;
    bool m_was_set;
    QByteArray m_before;
};

} // namespace

// i. CPU-AUTO-SCALE-RECOVERY-ON-MASTER-1 r5: which full-frame renders of one thread count as
// rebuilt by CUDA. The worker of the player calls the same entry. A frame counts for itself only:
// the CPU frame after a trusted one adds nothing.
TEST(DualIsoGpuAmazeExport, OnlyAPictureThatCudaRebuiltIsCounted)
{
    FakeScope fake_scope;
    MlvPipelineFixture fixture;
    openEligibleMean23(fixture);
    ASSERT_EQ(1, llrpResetGpuExportBackendForTesting());
    ASSERT_EQ(1, llrpInstallFakeGpuPlaybackReconBackendForTesting(1));
    const auto counted = [&fixture](RenderRoute route)
    {
        const uint64_t before = cudaRebuiltPictures();
        ASSERT_TRUE(!renderAmazeRoute(fixture, route).empty());
        return static_cast<int>(cudaRebuiltPictures() - before);
    };

    ASSERT_EQ(0, counted(RenderRoute::PlaybackWorker));
    {
        PlaybackWithExportEnvScope env(/*trusted*/ true);
        ASSERT_EQ(1, counted(RenderRoute::PlaybackWorker));
        ASSERT_EQ(1, llrpGpuExportLastTrustedForTesting());
        ASSERT_EQ(1, counted(RenderRoute::ProcessedRaw));
        // The run fails after it wrote its output: the CPU makes the picture.
        llrpFakeGpuBackendInjectRunFailureAfterOutputForTesting(-1);
        ASSERT_EQ(0, counted(RenderRoute::PlaybackWorker));
        ASSERT_EQ(0, llrpGpuExportLastTrustedForTesting());
    }
    ASSERT_EQ(0, counted(RenderRoute::PlaybackWorker));
    {
        // Verify and replace: the CPU has reconstructed the frame before the backend runs.
        PlaybackWithExportEnvScope env(/*trusted*/ false);
        ASSERT_EQ(0, counted(RenderRoute::PlaybackWorker));
        ASSERT_EQ(1, llrpGpuExportLastRunAttemptedForTesting());
    }
    const EnvValueScope recon("MLVAPP_GPU_PLAYBACK_RECON", "1");
    llrpSetGpuPlaybackReconAllowedForCurrentThread(1);
    const int playback = counted(RenderRoute::PlaybackWorker);
    llrpSetGpuPlaybackReconAllowedForCurrentThread(0);
    ASSERT_EQ(1, llrpResetGpuPlaybackReconRunForTesting());
    ASSERT_EQ(1, playback);
}

// j. r5: the frame cache is filled by its own threads. A cached picture carries who rebuilt it, so
// the thread that reads it counts it without a run of its own.
TEST(DualIsoGpuAmazeExport, ACachedPictureCarriesThatCudaRebuiltIt)
{
    for (const bool trusted : { false, true })
    {
        FakeScope fake_scope;
        MlvPipelineFixture fixture;
        openEligibleMean23(fixture);
        ASSERT_EQ(1, llrpResetGpuExportBackendForTesting());
        ASSERT_EQ(1, llrpInstallFakeGpuPlaybackReconBackendForTesting(1));
        PlaybackWithExportEnvScope env(trusted);
        mlvObject_t * video = fixture.video();
        video->cache_limit_mb = 1024;
        enableMlvCaching(video);
        bool cached = false;
        const auto give_up = std::chrono::steady_clock::now() + std::chrono::minutes(2);
        while (!cached && std::chrono::steady_clock::now() < give_up)
        {
            pthread_mutex_lock(&video->g_mutexFind);
            cached = video->cached_frames[0] != MLV_FRAME_NOT_CACHED
                && video->cached_frames[0] != MLV_FRAME_BEING_CACHED;
            pthread_mutex_unlock(&video->g_mutexFind);
            if (!cached) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        ASSERT_TRUE(cached);
        ASSERT_TRUE(video->cached_frames[0] != MLV_FRAME_BAD);

        std::vector<uint16_t> rgb(static_cast<size_t>(fixture.width()) * static_cast<size_t>(fixture.height()) * 3u);
        const uint64_t runs = llrpGetRunGenerationForCurrentThread();
        const uint64_t before = cudaRebuiltPictures();
        getMlvRawFrameDebayered(video, 0, rgb.data());
        const uint64_t counted = cudaRebuiltPictures() - before;
        ASSERT_EQ(runs, llrpGetRunGenerationForCurrentThread());
        disableMlvCaching(video);
        ASSERT_EQ(static_cast<uint64_t>(trusted ? 1 : 0), counted);
    }
}

// k. r5: the same for a frame that the processed8 prefetch thread rendered ahead.
TEST(DualIsoGpuAmazeExport, APrefetchedPictureCarriesThatCudaRebuiltIt)
{
    for (const bool trusted : { false, true })
    {
        FakeScope fake_scope;
        FullReconScaledRenderScope full_recon_scope;
        MlvPipelineFixture fixture;
        openEligibleMean23(fixture);
        fixture.processing()->use_cam_matrix = 0;   // rendered ahead by the indirect route at scale 4
        ASSERT_EQ(1, llrpResetGpuExportBackendForTesting());
        ASSERT_EQ(1, llrpInstallFakeGpuPlaybackReconBackendForTesting(1));
        PlaybackWithExportEnvScope env(trusted);
        const EnvValueScope prefetch("MLVAPP_EXPERIMENTAL_PROCESSED8_PREFETCH", "1");
        const uint64_t frames = getMlvFrames(fixture.video());
        ASSERT_TRUE(frames >= 2);
        int hits = 0;
        uint64_t counted = 0;
        for (int pass = 0; pass < 8 && hits == 0; ++pass)
        {
            for (uint64_t f = 0; f < frames && f < 8; ++f)
            {
                const uint64_t runs = llrpGetRunGenerationForCurrentThread();
                const uint64_t before = cudaRebuiltPictures();
                ASSERT_TRUE(!fixture.renderFrame8Scaled(f, 1, 4).empty());
                if (getMlvLastProcessed8PrefetchHit())
                {
                    ++hits;
                    counted += cudaRebuiltPictures() - before;
                    ASSERT_EQ(runs, llrpGetRunGenerationForCurrentThread());
                }
                ASSERT_TRUE(mlvWaitForProcessed8PrefetchIdleForTesting(fixture.video(), 120000) != 0);
            }
        }
        std::fprintf(stderr, "[cuda-rebuilt-prefetch] trusted=%d hits=%d counted=%llu\n",
                     trusted ? 1 : 0, hits, static_cast<unsigned long long>(counted));
        ASSERT_TRUE(hits >= 1);
        ASSERT_EQ(static_cast<uint64_t>(trusted ? hits : 0), counted);
    }
}

// l. r5 (adversary 010bf5b9 A2): a picture shown again out of a cache for one or two frames. No
// repeat runs llrawproc, and each one says who rebuilt the picture that it shows.
TEST(DualIsoGpuAmazeExport, ARepeatedPictureCarriesThatCudaRebuiltIt)
{
    const EnvValueScope no_prefetch("MLVAPP_EXPERIMENTAL_PROCESSED8_PREFETCH", "0");
    for (const bool trusted : { false, true })
    {
        FakeScope fake_scope;
        MlvPipelineFixture fixture;
        openEligibleMean23(fixture);
        fixture.processing()->use_cam_matrix = 0;   // the 8-bit picture is packed from the 16-bit one
        ASSERT_EQ(1, llrpResetGpuExportBackendForTesting());
        ASSERT_EQ(1, llrpInstallFakeGpuPlaybackReconBackendForTesting(1));
        PlaybackWithExportEnvScope env(trusted);
        mlvObject_t * video = fixture.video();
        ASSERT_TRUE(getMlvFrames(video) >= 2);
        const uint64_t expected = trusted ? 1 : 0;
        const auto check = [&](const char * name, bool runs_here, const auto & render)
        {
            const uint64_t runs = llrpGetRunGenerationForCurrentThread();
            const uint64_t before = cudaRebuiltPictures();
            ASSERT_TRUE(!render().empty());
            const uint64_t counted = cudaRebuiltPictures() - before;
            const bool ran = llrpGetRunGenerationForCurrentThread() != runs;
            std::fprintf(stderr, "[cuda-rebuilt-repeat] trusted=%d %s ran=%d counted=%llu\n", trusted ? 1 : 0,
                         name, ran ? 1 : 0, static_cast<unsigned long long>(counted));
            ASSERT_EQ(runs_here, ran);
            ASSERT_EQ(expected, counted);
        };
        const auto debayered = [&]() { return fixture.renderDebayeredFrame16(0); };
        const auto frame0 = [&]() { return fixture.renderFrame16(0, 1); };
        const auto frame1 = [&]() { return fixture.renderFrame16(1, 1); };
        const auto packed = [&]() { return fixture.renderFrame8(0, 1); };

        check("debayered-new", true, debayered);
        check("debayered-current", false, debayered);
        video->current_cached_frame_active = 0;
        check("processed16-new", true, frame0);
        // Without this a miss would still be served, by the debayered picture.
        video->current_cached_frame_active = 0;
        check("processed16-current", false, frame0);
        check("processed8-over-current", false, packed);
        check("processed8-slot", false, packed);
        check("processed16-other-frame", true, frame1);
        video->current_cached_frame_active = 0;
        check("processed16-slot", false, frame0);
        check("processed16-current-after-slot", false, frame0);
    }
}

// m. r5 (adversary 010bf5b9 A2): the 8-bit entry of a reconstruction that the recon worker handed
// over. The render thread says whose it is, and the entry keeps that.
TEST(DualIsoGpuAmazeExport, AHandedReconstructionLeavesItsMarkInTheCache)
{
    const EnvValueScope no_prefetch("MLVAPP_EXPERIMENTAL_PROCESSED8_PREFETCH", "0");
    for (const bool by_cuda : { false, true })
    {
        FakeScope fake_scope;
        MlvPipelineFixture fixture;
        openEligibleMean23(fixture);
        const std::vector<uint16_t> bayer = renderAmazeRoute(fixture, RenderRoute::PlaybackWorker);
        ASSERT_TRUE(!bayer.empty());
        int out_w = 0, out_h = 0;
        mlvFrameOutputDimensions(fixture.video(), 4, &out_w, &out_h);
        std::vector<uint8_t> out(static_cast<size_t>(out_w) * static_cast<size_t>(out_h) * 3u);
        const uint64_t runs = llrpGetRunGenerationForCurrentThread();
        const uint64_t before = cudaRebuiltPictures();
        mlvSetHandedReconRebuiltByCudaForCurrentThread(by_cuda ? 1 : 0);
        const int rendered =
            getMlvProcessedFrame8ScaledFromReconnedRaw16(fixture.video(), 0, bayer.data(), out.data(), 1, 4, 0);
        mlvSetHandedReconRebuiltByCudaForCurrentThread(0);
        ASSERT_EQ(1, rendered);
        ASSERT_EQ(before, cudaRebuiltPictures());   // the frame says it itself, see RenderFrameThread
        const std::vector<uint8_t> repeated = fixture.renderFrame8Scaled(0, 1, 4);
        ASSERT_EQ(runs, llrpGetRunGenerationForCurrentThread());
        ASSERT_TRUE(repeated == out);
        ASSERT_EQ(static_cast<uint64_t>(by_cuda ? 1 : 0), cudaRebuiltPictures() - before);
    }
}

// n. r6: the same for a reconstruction that the worker handed over at the reduced size. No render
// asks for the signature of that entry today, so this row reads the mark from the entry itself.
TEST(DualIsoGpuAmazeExport, AReducedHandedReconstructionLeavesItsMarkInTheCache)
{
    const EnvValueScope no_prefetch("MLVAPP_EXPERIMENTAL_PROCESSED8_PREFETCH", "0");
    for (const bool by_cuda : { false, true })
    {
        FakeScope fake_scope;
        MlvPipelineFixture fixture;
        openEligibleMean23(fixture);
        mlvObject_t * video = fixture.video();
        int out_w = 0, out_h = 0;
        mlvFrameOutputDimensions(video, 4, &out_w, &out_h);
        ASSERT_TRUE(out_w < fixture.width() && out_h < fixture.height());
        const size_t pixels = static_cast<size_t>(out_w) * static_cast<size_t>(out_h);
        const std::vector<uint16_t> reduced(pixels, 4096);
        std::vector<uint8_t> out(pixels * 3u);
        mlvSetHandedReconRebuiltByCudaForCurrentThread(by_cuda ? 1 : 0);
        const int rendered = getMlvProcessedFrame8ScaledFromReducedReconnedRaw16(
            video, 0, reduced.data(), out_w, out_h, 4, out.data(), 1, 4);
        mlvSetHandedReconRebuiltByCudaForCurrentThread(0);
        ASSERT_EQ(1, rendered);
        int entries = 0;
        for (int slot = 0; slot < MLV_PROCESSED_8BIT_CACHE_SLOTS; ++slot)
        {
            if (!video->processed_8bit_cache_active[slot]
             || video->processed_8bit_cache_signature[slot] != video->current_processed_frame_8bit_signature) continue;
            ++entries;
            ASSERT_EQ(by_cuda ? 1 : 0, static_cast<int>(video->processed_8bit_cache_cuda_rebuilt[slot]));
        }
        ASSERT_EQ(1, entries);
    }
}

// o. r8 (adversary 40603556 A2): the draw reads a frame for the GPU debayer, which refuses it, and
// makes the picture again. CUDA rebuilt the frame that was dropped. The picture that is shown counts
// only when CUDA rebuilt it too. The draw itself is not linked here, so its source says whether it
// takes the count again between the two calls.
TEST(DualIsoGpuAmazeExport, ADroppedCudaPictureDoesNotCountForTheShownOne)
{
    const QByteArray render = readAll(repo_file_path(QLatin1String("platform/qt/RenderFrameThread.cpp")));
    const qsizetype dropped = render.indexOf("getMlvRawFrameFloat(");
    const qsizetype shown = render.indexOf("renderDebayered16FromSlot(", dropped);
    ASSERT_TRUE(dropped >= 0 && shown > dropped);
    const bool taken_again = render.mid(dropped, shown - dropped).contains(
        "cudaRebuiltBeforeDraw = llrpGetCudaRebuiltPictureCountForCurrentThread();");

    FakeScope fake_scope;
    MlvPipelineFixture fixture;
    openEligibleMean23(fixture);
    ASSERT_EQ(1, llrpResetGpuExportBackendForTesting());
    ASSERT_EQ(1, llrpInstallFakeGpuPlaybackReconBackendForTesting(1));
    PlaybackWithExportEnvScope env(/*trusted*/ true);
    for (const bool refused : { true, false })
    {
        uint64_t before = cudaRebuiltPictures();
        ASSERT_TRUE(!fixture.renderRawFrameFloat(0).empty());
        ASSERT_EQ(before + 1, cudaRebuiltPictures());
        ASSERT_EQ(1, llrpGpuExportLastTrustedForTesting());

        if (taken_again) before = cudaRebuiltPictures();
        if (refused) llrpFakeGpuBackendInjectRunFailureAfterOutputForTesting(-1);
        fixture.video()->current_cached_frame_active = 0;
        ASSERT_TRUE(!fixture.renderDebayeredFrame16(0).empty());
        ASSERT_EQ(refused ? 0 : 1, llrpGpuExportLastTrustedForTesting());
        ASSERT_EQ(0, llrpGpuCudaSuppressed());   // the device is not lost
        ASSERT_EQ(!refused, cudaRebuiltPictures() != before);
    }
}

// e (r2 C1, moved here in r3). DUALISO-GPU-AMAZE-INTERP-EXPORT-1 r1 (T3) pinned that a recon state
// refused under an interpolation the GPU cannot run reports unsupported_interpolation
// (DualIsoPipeline.GpuExportReconStateSkipCodeNamesUnsupportedInterpolation). AMaZE now runs on the
// GPU for an export frame when admitted (the backend has igpu_recon_set_amaze_frame and
// MLVAPP_GPU_EXPORT_AMAZE is not 0), so the code names the interpolation only when AMaZE was NOT
// admitted; an admitted AMaZE frame whose state was refused keeps the caller's code.
TEST(DualIsoGpuAmazeExport, GpuExportReconStateSkipCodeAdmittedNamesUnsupportedInterpolation)
{
    ASSERT_EQ(LLRP_GPU_EXPORT_SKIP_UNSUPPORTED_INTERPOLATION,
              llrpGpuExportReconStateSkipCodeAdmittedForTesting(DISOI_AMAZE, 0));
    ASSERT_EQ(LLRP_GPU_EXPORT_SKIP_INVALID_RECON_STATE,
              llrpGpuExportReconStateSkipCodeAdmittedForTesting(DISOI_AMAZE, 1));
    ASSERT_EQ(LLRP_GPU_EXPORT_SKIP_INVALID_RECON_STATE,
              llrpGpuExportReconStateSkipCodeAdmittedForTesting(DISOI_MEAN23, 0));
    ASSERT_EQ(LLRP_GPU_EXPORT_SKIP_INVALID_RECON_STATE,
              llrpGpuExportReconStateSkipCodeAdmittedForTesting(DISOI_MEAN23, 1));
    // Admission is AMaZE's only: an unknown interpolation stays unsupported.
    ASSERT_EQ(LLRP_GPU_EXPORT_SKIP_UNSUPPORTED_INTERPOLATION,
              llrpGpuExportReconStateSkipCodeAdmittedForTesting(2, 1));
}

namespace
{

// Copies of test_dual_iso_pipeline.cpp's make_gpu_export_test_overrides,
// export_dng_for_gpu_export_gate_cfg and preserve_gpu_export_parity_artifacts (static there; that
// file is a pinned golden generator source, so the matrix cannot stay beside them). Same values,
// same environment handling, same export call, so the matrix runs exactly as it did in r2.
dngExportOverrides_t makeGpuExportTestOverrides()
{
    dngExportOverrides_t overrides;
    memset(&overrides, 0, sizeof(overrides));
    overrides.enabled = 1;
    overrides.black_level_enabled = 1;
    overrides.black_level = 2048;
    overrides.white_level_enabled = 1;
    overrides.white_level = 15000;
    overrides.baseline_exposure_enabled = 1;
    overrides.baseline_exposure[0] = 50;   // +0.50 EV as a rational (50/100)
    overrides.baseline_exposure[1] = 100;
    overrides.as_shot_neutral_enabled = 1;
    overrides.as_shot_neutral[0] = 473;    // R numerator
    overrides.as_shot_neutral[1] = 1000;   // R denominator
    overrides.as_shot_neutral[2] = 1;      // G numerator
    overrides.as_shot_neutral[3] = 1;      // G denominator
    overrides.as_shot_neutral[4] = 624;    // B numerator
    overrides.as_shot_neutral[5] = 1000;   // B denominator
    return overrides;
}

QByteArray exportAmazeDngWithDll(int raw_state,
                                 bool gpu_enabled,
                                 const QString & dll_path,
                                 const QString & dng_path,
                                 const QString & clip_relative_path,
                                 const QString & receipt_relative_path,
                                 const dngExportOverrides_t * overrides,
                                 bool gpu_trusted)
{
    qunsetenv("MLVAPP_EXPORT_STAGE_PROFILER");
    qunsetenv("MLVAPP_EXPORT_STAGE_PROFILE_FILE");
    qunsetenv("MLVAPP_EXPORT_STAGE_PROFILE_BUILD_ID");
    qunsetenv("MLVAPP_GPU_EXPORT");
    qunsetenv("MLVAPP_GPU_EXPORT_TRUSTED");
    qunsetenv("MLVAPP_GPU_EXPORT_DLL");
    ASSERT_EQ(1, llrpResetGpuExportBackendForTesting());
    ASSERT_EQ(1, llrpResetGpuExportRunForTesting());

    MlvPipelineFixture fixture;
    QString error_message;
    ASSERT_TRUE(fixture.openClipFile(repo_file_path(clip_relative_path), &error_message));
    ASSERT_TRUE(fixture.loadReceipt(receipt_relative_path, &error_message));
    ASSERT_TRUE(fixture.applyReceipt(&error_message));
    llrpSetDualIsoInterpolationMethod(fixture.video(), DISOI_AMAZE);
    llrpSetDualIsoAliasMapMode(fixture.video(), FR_ON);
    llrpSetDualIsoFullResBlendingMode(fixture.video(), FR_ON);
    llrpSetChromaSmoothMode(fixture.video(), CS_OFF);
    std::vector<uint16_t> frame = fixture.renderFrame16(0, 1);
    ASSERT_TRUE(!frame.empty());

    if (gpu_enabled) {
        qputenv("MLVAPP_GPU_EXPORT", QByteArrayLiteral("1"));
        if (gpu_trusted) {
            qputenv("MLVAPP_GPU_EXPORT_TRUSTED", QByteArrayLiteral("1"));
        }
        qputenv("MLVAPP_GPU_EXPORT_DLL", dll_path.toLocal8Bit());
    }

    int32_t par[4] = { 1, 1, 1, 1 };
    dngObject_t * dng = initDngObject(fixture.video(), raw_state, 1.0, par);
    ASSERT_TRUE(dng != nullptr);
    if (overrides != nullptr) {
        setDngExportOverrides(dng, overrides);
    }

    QByteArray dng_path_bytes = dng_path.toLocal8Bit();
    ASSERT_EQ(0, saveDngFrame(fixture.video(), dng, 0, dng_path_bytes.data(), nullptr));
    freeDngObject(dng);
    return readAll(dng_path);
}

// r6 (adversary 06e05c77 A3): unsets MLVAPP_GPU_EXPORT_AMAZE for a scope, then restores the caller's
// value and clears the export variables. A failed ASSERT throws, so cleanup lines at the end of the
// test would be skipped; a destructor is not. (Same idea as test_dual_iso_pipeline.cpp's guard.)
class ScopedAmazeMatrixEnv
{
public:
    ScopedAmazeMatrixEnv()
        : saved_(qgetenv("MLVAPP_GPU_EXPORT_AMAZE"))
        , had_(qEnvironmentVariableIsSet("MLVAPP_GPU_EXPORT_AMAZE"))
    {
        qunsetenv("MLVAPP_GPU_EXPORT_AMAZE");
    }
    ~ScopedAmazeMatrixEnv()
    {
        qunsetenv("MLVAPP_GPU_EXPORT");
        qunsetenv("MLVAPP_GPU_EXPORT_TRUSTED");
        qunsetenv("MLVAPP_GPU_EXPORT_DLL");
        if (had_) qputenv("MLVAPP_GPU_EXPORT_AMAZE", saved_);
        else qunsetenv("MLVAPP_GPU_EXPORT_AMAZE");
    }
    ScopedAmazeMatrixEnv(const ScopedAmazeMatrixEnv &) = delete;
    ScopedAmazeMatrixEnv & operator=(const ScopedAmazeMatrixEnv &) = delete;

private:
    QByteArray saved_;
    bool had_;
};

void preserveGpuExportParityArtifacts(const QString & suffix,
                                      const QString & cpu_dng,
                                      const QString & gpu_dng)
{
    const QByteArray preserve_dir_env = qgetenv("MLVAPP_GPU_EXPORT_PARITY_TEST_PRESERVE_DIR");
    if (preserve_dir_env.isEmpty()) return;

    QDir dir(QString::fromLocal8Bit(preserve_dir_env));
    ASSERT_TRUE(dir.mkpath(QStringLiteral(".")));

    const QString preserved_cpu_dng = dir.filePath(suffix + QStringLiteral("-cpu.dng"));
    const QString preserved_gpu_dng = dir.filePath(suffix + QStringLiteral("-gpu.dng"));

    QFile::remove(preserved_cpu_dng);
    QFile::remove(preserved_gpu_dng);

    ASSERT_TRUE(QFile::copy(cpu_dng, preserved_cpu_dng));
    ASSERT_TRUE(QFile::copy(gpu_dng, preserved_gpu_dng));
}

} // namespace

// r2 C4 (moved here in r3; was DualIsoPipeline.GpuExportAmazeParityMatrixIsByteExact): the AMaZE
// export recon on the real CUDA backend (round 1, hybrid: CPU demosaic planes + CUDA edge stages +
// the shared CUDA downstream) is byte-exact. tiny/large x Look Assist on/off x
// compressed/uncompressed x {replace, trusted}, cfg {DISOI_AMAZE, FR_ON, FR_ON, CS_OFF}. Replace mode
// needs replaced==1 and mismatch==0 (the full-frame memcmp inside try_replace); trusted mode needs
// trusted==1 and DNG bytes equal to the CPU export. Gated on MLVAPP_GPU_EXPORT_TEST_DLL (a DLL with
// igpu_recon_set_amaze_frame), so it SKIPs on the hub. The caller's MLVAPP_GPU_EXPORT_AMAZE is
// restored on exit, so a run that sets it for other tests keeps it.
TEST(DualIsoGpuAmazeExport, GpuExportAmazeParityMatrixIsByteExact)
{
    const QByteArray dll_env = qgetenv("MLVAPP_GPU_EXPORT_TEST_DLL");
    if (dll_env.isEmpty()) {
        SKIP_TEST("Set MLVAPP_GPU_EXPORT_TEST_DLL=<path-to-igpu_recon_cuda.dll> to run.");
    }
    const QString dll_path = QString::fromLocal8Bit(dll_env);
    ASSERT_TRUE(QFile::exists(dll_path));
    const QByteArray dll_path_bytes = dll_path.toLocal8Bit();
    std::fprintf(stderr, "[gpu-export-amaze-matrix] dll=%s\n", dll_path_bytes.constData());
    const ScopedAmazeMatrixEnv matrix_env;

    QTemporaryDir temp_dir;
    ASSERT_TRUE(temp_dir.isValid());

    struct AmazeClip {
        const char * name;
        const char * clip_path;
        const char * receipt_path;
    };
    const AmazeClip clips[] = {
        { "tiny-hq", kTinyClip, kTinyReceipt },
        { "large-hq", kLargeClip, kLargeReceipt },
    };
    const int raw_states[] = { UNCOMPRESSED_RAW, COMPRESSED_RAW };
    const dngExportOverrides_t look_assist = makeGpuExportTestOverrides();

    bool all_ok = true;
    for (const AmazeClip & clip : clips) {
        for (int override_on = 0; override_on <= 1; ++override_on) {
            const dngExportOverrides_t * overrides = override_on ? &look_assist : nullptr;
            for (int raw_state : raw_states) {
                for (int trusted_mode = 0; trusted_mode <= 1; ++trusted_mode) {
                    const QString suffix = QString::fromLatin1(clip.name)
                        + (override_on ? QStringLiteral("-la") : QStringLiteral("-nola"))
                        + (raw_state == COMPRESSED_RAW ? QStringLiteral("-compressed") : QStringLiteral("-uncompressed"))
                        + (trusted_mode ? QStringLiteral("-trusted") : QStringLiteral("-replace"));
                    const QString cpu_dng = temp_dir.filePath(suffix + QStringLiteral("-cpu.dng"));
                    const QString gpu_dng = temp_dir.filePath(suffix + QStringLiteral("-gpu.dng"));
                    const QByteArray cpu_bytes = exportAmazeDngWithDll(
                        raw_state, false, QString(), cpu_dng,
                        QString::fromLatin1(clip.clip_path), QString::fromLatin1(clip.receipt_path),
                        overrides, false);
                    const QByteArray gpu_bytes = exportAmazeDngWithDll(
                        raw_state, true, dll_path, gpu_dng,
                        QString::fromLatin1(clip.clip_path), QString::fromLatin1(clip.receipt_path),
                        overrides, trusted_mode != 0);
                    const int backend_attempted = llrpGpuExportBackendAttemptedForTesting();
                    const int backend_unavailable = llrpGpuExportBackendUnavailableForTesting();
                    const int run_attempted = llrpGpuExportLastRunAttemptedForTesting();
                    const int run_rc = llrpGpuExportLastRunRcForTesting();
                    const int replaced = llrpGpuExportLastReplacedForTesting();
                    const int trusted = llrpGpuExportLastTrustedForTesting();
                    const int mismatch = llrpGpuExportLastMismatchForTesting();
                    const unsigned long long mismatch_count = llrpGpuExportLastMismatchCountForTesting();
                    const int skip_code = llrpGpuExportLastSkipCodeForTesting();
                    const bool bytes_equal = (cpu_bytes == gpu_bytes);
                    const bool ok = backend_attempted == 1 && backend_unavailable == 0
                        && run_attempted == 1 && run_rc == 0 && replaced == 1
                        && trusted == trusted_mode && mismatch == 0
                        && bytes_equal && !gpu_bytes.isEmpty();
                    if (!ok) all_ok = false;
                    const QByteArray sb = suffix.toLocal8Bit();
                    std::fprintf(stderr,
                                 "[gpu-export-amaze-matrix] case=%s backend_attempted=%d "
                                 "backend_unavailable=%d run_attempted=%d run_rc=%d replaced=%d "
                                 "trusted=%d mismatch=%d mismatch_count=%llu first_index=%llu "
                                 "first_cpu=%d first_gpu=%d max_abs=%d skip_code=%d bytes_equal=%d ok=%d\n",
                                 sb.constData(), backend_attempted, backend_unavailable, run_attempted,
                                 run_rc, replaced, trusted, mismatch, mismatch_count,
                                 llrpGpuExportLastMismatchFirstIndexForTesting(),
                                 llrpGpuExportLastMismatchFirstCpuForTesting(),
                                 llrpGpuExportLastMismatchFirstGpuForTesting(),
                                 llrpGpuExportLastMismatchMaxAbsForTesting(),
                                 skip_code, bytes_equal ? 1 : 0, ok ? 1 : 0);
                    if (!bytes_equal) {
                        preserveGpuExportParityArtifacts(QStringLiteral("amaze-") + suffix, cpu_dng, gpu_dng);
                    }
                }
            }
        }
    }
    ASSERT_EQ(1, llrpResetGpuExportBackendForTesting());
    ASSERT_EQ(1, llrpResetGpuExportRunForTesting());
    ASSERT_TRUE(all_ok);
}
